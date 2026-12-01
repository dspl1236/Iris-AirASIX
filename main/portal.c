#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "esp_mac.h"
#include "esp_log.h"
#include "esp_system.h"
#include "driver/gpio.h"
#include "dhcpserver/dhcpserver.h"
#include "dhcpserver/dhcpserver_options.h"
#include "lwip/sockets.h"
#include "portal.h"
#include "carside.h"
#include "netlist.h"
#include "settings.h"
#include "wifi_mgr.h"
#include "util.h"

static const char *TAG = "setup";

#define BOOT_GPIO        GPIO_NUM_0
#define BOOT_FORCE_S     900      /* a BOOT press keeps the hotspot up this long */
#define FACTORY_HOLD_MS  10000
#define IDLE_DOWN_MS     60000    /* unwanted + empty this long -> down */

static esp_netif_t *s_ap;
static char s_ssid[33];
static volatile bool s_on;
static volatile int s_clients;
static volatile int64_t s_force_until;
static volatile bool s_close_req;
static int64_t s_last_wanted;
static bool s_dismissed;   /* closed from the page: don't reopen for "not found" until we connect again */

void portal_init(void)
{
    if (carside_uses_ap()) {
        ESP_LOGI(TAG, "no setup hotspot: the SoftAP is the car side (test_ap); admin page at %s", g_cfg.car_ip);
        return;
    }
    s_ap = esp_netif_create_default_wifi_ap();
    esp_netif_ip_info_t ip = {0};
    esp_netif_str_to_ip4(SETUP_AP_IP, &ip.ip);
    esp_netif_str_to_ip4(SETUP_AP_IP, &ip.gw);
    esp_netif_str_to_ip4("255.255.255.0", &ip.netmask);
    esp_netif_dhcps_stop(s_ap);
    esp_netif_set_ip_info(s_ap, &ip);
    /* Phones resolve through us: every name answers with the admin page. */
    dhcps_offer_t offer = OFFER_DNS;
    esp_netif_dhcps_option(s_ap, ESP_NETIF_OP_SET, ESP_NETIF_DOMAIN_NAME_SERVER, &offer, sizeof(offer));
    esp_netif_dns_info_t dns = {0};
    dns.ip.type = ESP_IPADDR_TYPE_V4;
    dns.ip.u_addr.ip4 = ip.ip;
    esp_netif_set_dns_info(s_ap, ESP_NETIF_DNS_MAIN, &dns);
    esp_netif_dhcps_start(s_ap);

    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
    snprintf(s_ssid, sizeof(s_ssid), "Iris-Setup-%02X%02X", mac[4], mac[5]);
}

/* Called with the driver initialised but not started: load the AP config
 * once so the hotspot never comes up under the driver's default name. */
void portal_configure_wifi(void)
{
    if (!s_ap) return;
    wifi_mode_t m;
    esp_wifi_get_mode(&m);
    esp_wifi_set_mode(WIFI_MODE_APSTA);
    wifi_config_t ap = {0};
    size_t n = strlen(s_ssid);
    memcpy(ap.ap.ssid, s_ssid, n);
    ap.ap.ssid_len = n;
    size_t p = strlen(g_cfg.setup_pass);
    memcpy(ap.ap.password, g_cfg.setup_pass, p);
    ap.ap.authmode = p >= 8 ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    ap.ap.max_connection = 4;
    ap.ap.channel = 6;   /* follows the STA channel while it is connected */
    esp_wifi_set_config(WIFI_IF_AP, &ap);
    esp_wifi_set_mode(m);
}

static void ap_up(const char *why)
{
    portal_configure_wifi();   /* picks up a changed setup_pass */
    esp_err_t e = esp_wifi_set_mode(WIFI_MODE_APSTA);
    s_on = e == ESP_OK;
    ESP_LOGI(TAG, "hotspot \"%s\" %s (%s), admin page http://%s/", s_ssid,
             s_on ? "up" : esp_err_to_name(e), why, SETUP_AP_IP);
}

static void ap_down(void)
{
    esp_wifi_set_mode(WIFI_MODE_STA);
    s_on = false;
    s_clients = 0;
    ESP_LOGI(TAG, "hotspot down");
}

void portal_force(int secs)
{
    if (secs > 0) {
        s_force_until = now_ms() + (int64_t)secs * 1000;
        s_close_req = false;
    } else {
        s_force_until = 0;
        s_close_req = true;
    }
}

bool portal_busy(void)
{
    return s_on && s_clients > 0;
}

bool portal_is_local_addr(uint32_t addr_n)
{
    static uint32_t ap_ip;
    if (!ap_ip) ap_ip = inet_addr(SETUP_AP_IP);
    return s_ap && addr_n == ap_ip;
}

void portal_json(FILE *f)
{
    int64_t left = s_force_until - now_ms();
    fprintf(f, "\"setup\":{\"available\":%s,\"on\":%s,\"ssid\":", s_ap ? "true" : "false", s_on ? "true" : "false");
    json_str(f, s_ssid);
    fprintf(f, ",\"open\":%s,\"clients\":%d,\"forced_s\":%lld,\"auto_s\":%u}",
            g_cfg.setup_pass[0] ? "false" : "true", s_clients, left > 0 ? (long long)(left / 1000) : 0LL,
            g_cfg.setup_auto_s);
}

/* ---- captive DNS: every A query -> 192.168.4.1, anything else -> no answer ---- */

static void dns_task(void *arg)
{
    int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(53) };
    a.sin_addr.s_addr = inet_addr(SETUP_AP_IP);   /* the car side keeps its real DNS */
    if (s < 0 || bind(s, (struct sockaddr *)&a, sizeof(a)) != 0) {
        ESP_LOGE(TAG, "dns: bind failed");
        vTaskDelete(NULL);
    }
    uint8_t buf[512];
    for (;;) {
        struct sockaddr_in from;
        socklen_t fl = sizeof(from);
        int n = recvfrom(s, buf, sizeof(buf), 0, (struct sockaddr *)&from, &fl);
        if (n < 12 || (buf[2] & 0x80)) continue;   /* short, or a response */
        int p = 12;
        while (p < n && buf[p]) {
            if (buf[p] & 0xC0) { p = n; break; }   /* no compression in questions */
            p += buf[p] + 1;
        }
        p++;
        if (p + 4 > n || p + 4 + 16 > (int)sizeof(buf)) continue;
        uint16_t qtype = (buf[p] << 8) | buf[p + 1];
        p += 4;
        bool a_rec = qtype == 1;
        buf[2] = 0x84 | (buf[2] & 0x01);   /* response, authoritative, RD copied */
        buf[3] = 0x80;                     /* RA, NOERROR */
        buf[4] = 0; buf[5] = 1;            /* one question */
        buf[6] = 0; buf[7] = a_rec ? 1 : 0;
        memset(buf + 8, 0, 4);
        if (a_rec) {
            static const uint8_t ans[] = { 0xC0, 0x0C, 0, 1, 0, 1, 0, 0, 0, 30, 0, 4 };
            memcpy(buf + p, ans, sizeof(ans));
            p += sizeof(ans);
            memcpy(buf + p, &a.sin_addr.s_addr, 4);
            p += 4;
        }
        sendto(s, buf, p, 0, (struct sockaddr *)&from, fl);
    }
}

/* ---- decision loop + BOOT button ---- */

static void factory_reset(void)
{
    ESP_LOGW(TAG, "BOOT held %d s: factory reset (networks, settings, login)", FACTORY_HOLD_MS / 1000);
    netlist_clear();
    settings_reset();
    vTaskDelay(pdMS_TO_TICKS(200));
    esp_restart();
}

static void portal_task(void *arg)
{
    gpio_config_t io = { .pin_bit_mask = 1ULL << BOOT_GPIO, .mode = GPIO_MODE_INPUT,
                         .pull_up_en = GPIO_PULLUP_ENABLE };
    gpio_config(&io);
    /* Ignore a BOOT already low at start (strapping / a programmer holding it). */
    bool armed = gpio_get_level(BOOT_GPIO) != 0;
    int64_t held_since = 0, next_eval = 0;

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(50));
        int64_t now = now_ms();

        bool down = gpio_get_level(BOOT_GPIO) == 0;
        if (!armed) {
            armed = !down;
        } else if (down) {
            if (!held_since) held_since = now;
            if (now - held_since >= FACTORY_HOLD_MS) factory_reset();
        } else if (held_since) {
            int64_t d = now - held_since;
            held_since = 0;
            if (d >= 50 && s_ap) {
                ESP_LOGI(TAG, "BOOT pressed: setup hotspot on for %d min", BOOT_FORCE_S / 60);
                portal_force(BOOT_FORCE_S);
                next_eval = 0;
            }
        }

        if (!s_ap || now < next_eval) continue;
        next_eval = now + 500;

        if (s_on) {
            wifi_sta_list_t l;
            s_clients = esp_wifi_ap_get_sta_list(&l) == ESP_OK ? l.num : 0;
        }
        bool forced = s_force_until > now;
        bool empty = netlist_count() == 0;
        int64_t searching = wifi_mgr_search_ms();
        if (!searching) s_dismissed = false;
        bool lost = g_cfg.setup_auto_s && !s_dismissed && searching >= (int64_t)g_cfg.setup_auto_s * 1000;
        bool want = forced || empty || lost;

        if (s_close_req) {
            s_close_req = false;
            if (s_on && !empty) {
                ap_down();
                s_dismissed = searching > 0;
                continue;
            }
        }
        if (want || s_clients > 0) s_last_wanted = now;
        if (!s_on && want) {
            ap_up(forced ? "requested" : empty ? "no networks saved" : "no saved network found");
        } else if (s_on && !want && s_clients == 0 && now - s_last_wanted > IDLE_DOWN_MS) {
            ap_down();
        }
    }
}

void portal_start(void)
{
    if (s_ap) xTaskCreate(dns_task, "dns", 3072, NULL, 4, NULL);
    xTaskCreate(portal_task, "setup", 3072, NULL, 4, NULL);
}
