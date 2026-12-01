#include <string.h>
#include <stdlib.h>
#include "carside.h"
#include "settings.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "esp_log.h"
#include "dhcpserver/dhcpserver.h"
#include "dhcpserver/dhcpserver_options.h"
#include "esp_event.h"
#include "lwip/lwip_napt.h"
#include "lwip/ip.h"
#include "netlist.h"
#include "util.h"

#include "esp_mac.h"
#include "esp_netif_defaults.h"
#include "sdkconfig.h"
#if CONFIG_SOC_USB_OTG_SUPPORTED
#include "usb_asix.h"
#endif

static const char *TAG = "carside";
static esp_netif_t *s_ap;
static esp_netif_t *s_usb;

/* Valid after carside_init(). */
bool carside_uses_ap(void)
{
    return s_ap != NULL;
}

bool carside_uses_usb(void)
{
#if CONFIG_SOC_USB_OTG_SUPPORTED
    return g_cfg.usb_eth != 0;
#else
    return false;
#endif
}

/* Fixed car-side subnet, DHCP server handing out a fixed public DNS so the car
 * never notices upstream network switches. dhcps must be stopped first. */
static void setup_dhcps(esp_netif_t *n)
{
    dhcps_offer_t offer = OFFER_DNS;
    esp_netif_dhcps_option(n, ESP_NETIF_OP_SET, ESP_NETIF_DOMAIN_NAME_SERVER, &offer, sizeof(offer));
    esp_netif_dns_info_t dns = {0};
    dns.ip.type = ESP_IPADDR_TYPE_V4;
    esp_netif_str_to_ip4(g_cfg.dns, &dns.ip.u_addr.ip4);
    esp_netif_set_dns_info(n, ESP_NETIF_DNS_MAIN, &dns);
}

#if CONFIG_SOC_USB_OTG_SUPPORTED
/* ---- USB AX88772 <-> lwIP glue ---- */

typedef struct {
    esp_netif_driver_base_t base;
} usb_drv_t;
static usb_drv_t s_drv;

static esp_err_t usb_transmit(void *h, void *buf, size_t len)
{
    (void)h;
    asix_send(buf, len);   /* drops are counted in the asix stats; lwIP does not retry */
    return ESP_OK;
}

static void usb_free_rx(void *h, void *buf)
{
    (void)h;
    free(buf);
}

static uint32_t s_rx_drops;   /* frames from the car lwIP could not take */

uint32_t carside_rx_drops(void) { return s_rx_drops; }

static void usb_rx(const uint8_t *frame, uint16_t len)
{
    if (!s_usb) return;
    void *copy = malloc(len);
    if (!copy) { s_rx_drops++; return; }
    memcpy(copy, frame, len);
    if (esp_netif_receive(s_usb, copy, len, copy) != ESP_OK) { s_rx_drops++; free(copy); }
}

static esp_err_t usb_post_attach(esp_netif_t *netif, void *args)
{
    usb_drv_t *d = args;
    d->base.netif = netif;
    const esp_netif_driver_ifconfig_t ifc = {
        .handle = d,
        .transmit = usb_transmit,
        .driver_free_rx_buffer = usb_free_rx,
    };
    return esp_netif_set_driver_config(netif, &ifc);
}

static void usb_init(void)
{
    static esp_netif_ip_info_t ip;
    esp_netif_str_to_ip4(g_cfg.car_ip, &ip.ip);
    esp_netif_str_to_ip4(g_cfg.car_ip, &ip.gw);
    esp_netif_str_to_ip4(g_cfg.car_mask, &ip.netmask);

    esp_netif_inherent_config_t base = ESP_NETIF_INHERENT_DEFAULT_ETH();
    base.flags = ESP_NETIF_DHCP_SERVER | ESP_NETIF_FLAG_AUTOUP;
    base.ip_info = &ip;
    base.get_ip_event = 0;
    base.lost_ip_event = 0;
    base.if_key = "USB_ASIX";
    base.if_desc = "car-usb";
    base.route_prio = 5;   /* below the Wi-Fi STA: the default route stays upstream */
    esp_netif_config_t cfg = { .base = &base, .driver = NULL, .stack = ESP_NETIF_NETSTACK_DEFAULT_ETH };
    s_usb = esp_netif_new(&cfg);

    /* Two MACs: the host's NIC (reported over USB) and ours on the same link. */
    uint8_t host_mac[6], our_mac[6];
    esp_read_mac(our_mac, ESP_MAC_ETH);
    esp_derive_local_mac(host_mac, our_mac);
    esp_netif_set_mac(s_usb, our_mac);

    s_drv.base.post_attach = usb_post_attach;
    ESP_ERROR_CHECK(esp_netif_attach(s_usb, &s_drv));
    setup_dhcps(s_usb);

    esp_netif_action_start(s_usb, NULL, 0, NULL);
    esp_netif_action_connected(s_usb, NULL, 0, NULL);
    esp_err_t e = esp_netif_napt_enable(s_usb);
    ESP_LOGI(TAG, "USB car side %s/%s dns %s, NAT %s", g_cfg.car_ip, g_cfg.car_mask, g_cfg.dns,
             e == ESP_OK ? "on" : esp_err_to_name(e));

    ESP_ERROR_CHECK(asix_start(host_mac, usb_rx));
}
#endif

/* ---- port forwards (upstream Wi-Fi -> head unit), trusted networks only ---- */

#define FWD_MAX 8
#define CONSOLE_PORT 2323
static uint16_t s_fwd_on[FWD_MAX];   /* ports currently mapped */
static int s_fwd_n;
static uint32_t s_fwd_ip;            /* upstream address they are mapped on (0 = off) */

bool carside_parse_ports(const char *s, uint16_t *out, int *n_out)
{
    int n = 0;
    if (!strcmp(s, "none") || !*s) goto done;
    const char *p = s;
    while (*p) {
        char *end;
        long v = strtol(p, &end, 10);
        if (end == p || v < 1 || v > 65535 || v == CONSOLE_PORT || n >= FWD_MAX) return false;
        if (out) out[n] = (uint16_t)v;
        n++;
        if (*end == ',') end++;
        else if (*end) return false;
        p = end;
    }
done:
    if (n_out) *n_out = n;
    return true;
}

static esp_err_t fwd_apply(void *ctx)   /* runs in the lwIP thread */
{
    uint32_t maddr = *(uint32_t *)ctx;
    for (int i = 0; i < s_fwd_n; i++) ip_portmap_remove(IP_PROTO_TCP, s_fwd_on[i]);
    s_fwd_n = 0;
    s_fwd_ip = 0;
    if (!maddr) return ESP_OK;
    uint16_t ports[FWD_MAX];
    int n = 0;
    esp_ip4_addr_t d;
    if (!carside_parse_ports(g_cfg.fwd_ports, ports, &n) || esp_netif_str_to_ip4(g_cfg.fwd_host, &d) != ESP_OK)
        return ESP_OK;
    for (int i = 0; i < n; i++)
        if (ip_portmap_add(IP_PROTO_TCP, maddr, ports[i], d.addr, ports[i])) s_fwd_on[s_fwd_n++] = ports[i];
    if (s_fwd_n) s_fwd_ip = maddr;
    return ESP_OK;
}

void carside_fwd_refresh(void)
{
    if (!s_usb && !s_ap) return;
    uint32_t maddr = 0;
    wifi_ap_record_t ap;
    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t ip;
    char ssid[33] = "";
    if (sta && esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        memcpy(ssid, ap.ssid, 32);
        if (netlist_is_trusted(ssid) && esp_netif_get_ip_info(sta, &ip) == ESP_OK) maddr = ip.ip.addr;
    }
    uint32_t was = s_fwd_ip;
    esp_netif_tcpip_exec(fwd_apply, &maddr);
    if (s_fwd_ip)
        ESP_LOGI(TAG, "port forwards on (\"%s\" is trusted): %s -> %s", ssid, g_cfg.fwd_ports, g_cfg.fwd_host);
    else if (was)
        ESP_LOGI(TAG, "port forwards off");
}

void carside_fwd_json(FILE *f)
{
    fprintf(f, "\"fwd\":{\"on\":%s,\"ports\":[", s_fwd_ip ? "true" : "false");
    for (int i = 0; i < s_fwd_n; i++) fprintf(f, "%s%u", i ? "," : "", s_fwd_on[i]);
    fprintf(f, "],\"host\":");
    json_str(f, g_cfg.fwd_host);
    fprintf(f, "}");
}

static void fwd_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    carside_fwd_refresh();
}

void carside_init(void)
{
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, fwd_event, NULL);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_LOST_IP, fwd_event, NULL);
    esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, fwd_event, NULL);

#if CONFIG_SOC_USB_OTG_SUPPORTED
    if (carside_uses_usb()) usb_init();
#endif
    if (!g_cfg.test_ap) {
        if (!s_usb) ESP_LOGW(TAG, "no car-side interface (usb_eth 0, test_ap 0)");
        return;
    }
    if (s_usb) {
        ESP_LOGW(TAG, "test AP ignored: USB car side is active (one NAT interface)");
        return;
    }
    s_ap = esp_netif_create_default_wifi_ap();

    esp_netif_ip_info_t ip = {0};
    esp_netif_str_to_ip4(g_cfg.car_ip, &ip.ip);
    esp_netif_str_to_ip4(g_cfg.car_ip, &ip.gw);
    esp_netif_str_to_ip4(g_cfg.car_mask, &ip.netmask);

    esp_netif_dhcps_stop(s_ap);
    ESP_ERROR_CHECK(esp_netif_set_ip_info(s_ap, &ip));
    setup_dhcps(s_ap);

    esp_netif_dhcps_start(s_ap);
    ESP_LOGI(TAG, "test AP side %s/%s dns %s", g_cfg.car_ip, g_cfg.car_mask, g_cfg.dns);
}

void carside_configure_wifi(void)
{
    if (!s_ap) return;
    wifi_config_t ap = {0};
    size_t n = strlen(g_cfg.test_ap_ssid);
    memcpy(ap.ap.ssid, g_cfg.test_ap_ssid, n > 32 ? 32 : n);
    ap.ap.ssid_len = n > 32 ? 32 : n;
    size_t p = strlen(g_cfg.test_ap_pass);
    memcpy(ap.ap.password, g_cfg.test_ap_pass, p > 63 ? 63 : p);
    ap.ap.authmode = p >= 8 ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    ap.ap.max_connection = 4;
    ap.ap.channel = 1;  /* follows the STA channel once it associates */
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap));
}

void carside_on_ap_start(void)
{
    if (!s_ap) return;
    esp_err_t e = esp_netif_napt_enable(s_ap);
    ESP_LOGI(TAG, "test AP up, NAT %s", e == ESP_OK ? "on" : esp_err_to_name(e));
}

int carside_client_count(void)
{
#if CONFIG_SOC_USB_OTG_SUPPORTED
    if (s_usb) return asix_host_ready() ? 1 : 0;
#endif
    if (!s_ap) return -1;
    wifi_sta_list_t l;
    if (esp_wifi_ap_get_sta_list(&l) != ESP_OK) return -1;
    return l.num;
}
