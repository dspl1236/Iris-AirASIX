#include <string.h>
#include "carside.h"
#include "settings.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "esp_log.h"
#include "dhcpserver/dhcpserver.h"
#include "dhcpserver/dhcpserver_options.h"

static const char *TAG = "carside";
static esp_netif_t *s_ap;

bool carside_uses_ap(void)
{
    return g_cfg.test_ap != 0;
}

void carside_init(void)
{
    if (!carside_uses_ap()) {
        ESP_LOGW(TAG, "no car-side interface yet (USB AX88772 emulation is S3-only, not built)");
        return;
    }
    s_ap = esp_netif_create_default_wifi_ap();

    esp_netif_ip_info_t ip = {0};
    esp_netif_str_to_ip4(g_cfg.car_ip, &ip.ip);
    esp_netif_str_to_ip4(g_cfg.car_ip, &ip.gw);
    esp_netif_str_to_ip4(g_cfg.car_mask, &ip.netmask);

    esp_netif_dhcps_stop(s_ap);
    ESP_ERROR_CHECK(esp_netif_set_ip_info(s_ap, &ip));

    /* Hand the car a fixed public DNS so it survives upstream network switches. */
    dhcps_offer_t offer = OFFER_DNS;
    esp_netif_dhcps_option(s_ap, ESP_NETIF_OP_SET, ESP_NETIF_DOMAIN_NAME_SERVER, &offer, sizeof(offer));
    esp_netif_dns_info_t dns = {0};
    dns.ip.type = ESP_IPADDR_TYPE_V4;
    esp_netif_str_to_ip4(g_cfg.dns, &dns.ip.u_addr.ip4);
    esp_netif_set_dns_info(s_ap, ESP_NETIF_DNS_MAIN, &dns);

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
    if (!s_ap) return -1;
    wifi_sta_list_t l;
    if (esp_wifi_ap_get_sta_list(&l) != ESP_OK) return -1;
    return l.num;
}
