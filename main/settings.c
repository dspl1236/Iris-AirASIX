#include <string.h>
#include <stdlib.h>
#include <strings.h>
#include "settings.h"
#include "util.h"
#include "nvs.h"
#include "esp_netif.h"
#include "esp_log.h"
#include "esp_wifi.h"
#include "sdkconfig.h"
#include "carside.h"
#include "web.h"

static const char *TAG = "settings";
static const char *NS = "iris";

settings_t g_cfg;

static void defaults(settings_t *c)
{
    memset(c, 0, sizeof(*c));
    c->version = SETTINGS_VERSION;
    c->min_rssi = -85;
    c->roam_rssi = -72;
    c->roam_interval_s = 60;
    c->inet_check = 1;
    c->inet_interval_s = 20;
    c->inet_fail_max = 3;
    c->noinet_penalty_s = 300;
    strcpy(c->inet_target, "1.1.1.1");
    strcpy(c->car_ip, "10.42.0.1");
    strcpy(c->car_mask, "255.255.255.0");
    strcpy(c->dns, "1.1.1.1");
#if CONFIG_IDF_TARGET_ESP32
    c->test_ap = 1;   /* no USB device on the classic ESP32: bench via SoftAP */
#else
    c->test_ap = 0;
#endif
#if CONFIG_SOC_USB_OTG_SUPPORTED
    c->usb_eth = 1;
    c->tx_power = 60;   /* 15 dBm: S3 Super Mini uplink collapses at 20 dBm */
#endif
    strcpy(c->fwd_ports, "23");
    strcpy(c->fwd_host, "10.42.0.2");
    strcpy(c->admin_user, ADMIN_DEFAULT_USER);
    strcpy(c->admin_pass, ADMIN_DEFAULT_PASS);
    c->setup_auto_s = 0;   /* BOOT or an empty list only: a missing hotspot on a trip must not open setup */
    strcpy(c->test_ap_ssid, "IRIS-TEST");
    strcpy(c->test_ap_pass, "iris-test");
}

void settings_load(void)
{
    defaults(&g_cfg);
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) return;
    settings_t tmp;
    size_t len = sizeof(tmp);
    /* Older versions are a prefix of this struct: keep their fields, default the rest. */
    if (nvs_get_blob(h, "cfg", &tmp, &len) == ESP_OK && len <= sizeof(tmp) && len >= 2 &&
        tmp.version >= 1 && tmp.version <= SETTINGS_VERSION) {
        settings_t def = g_cfg;
        memcpy(&g_cfg, &tmp, len);
        /* v1 blobs can be the same size (tail padding), so restore v2 defaults explicitly. */
        if (tmp.version < 2) {
            g_cfg.usb_eth = def.usb_eth;
            g_cfg.tx_power = def.tx_power;
        }
        if (tmp.version < 3) g_cfg.console_lan = def.console_lan;
        if (tmp.version < 4) {
            strcpy(g_cfg.fwd_ports, def.fwd_ports);
            strcpy(g_cfg.fwd_host, def.fwd_host);
        }
        if (tmp.version < 5) {
            strcpy(g_cfg.admin_user, def.admin_user);
            strcpy(g_cfg.admin_pass, def.admin_pass);
            g_cfg.setup_auto_s = def.setup_auto_s;
            g_cfg.setup_pass[0] = 0;
        }
        /* v6: the automatic "not found for N s" trigger became opt-in. Units that
         * stored the old 120 s default get the new default once. */
        if (tmp.version < 6) g_cfg.setup_auto_s = 0;
        g_cfg.version = SETTINGS_VERSION;
    } else {
        ESP_LOGI(TAG, "no stored settings, using defaults");
    }
    nvs_close(h);
}

esp_err_t settings_save(void)
{
    nvs_handle_t h;
    esp_err_t e = nvs_open(NS, NVS_READWRITE, &h);
    if (e != ESP_OK) return e;
    e = nvs_set_blob(h, "cfg", &g_cfg, sizeof(g_cfg));
    if (e == ESP_OK) e = nvs_commit(h);
    nvs_close(h);
    return e;
}

esp_err_t settings_reset(void)
{
    defaults(&g_cfg);
    return settings_save();
}

static bool parse_int(const char *v, long lo, long hi, long *out)
{
    char *end;
    long x = strtol(v, &end, 10);
    if (*v == 0 || *end != 0 || x < lo || x > hi) return false;
    *out = x;
    return true;
}

static bool valid_ip(const char *v)
{
    esp_ip4_addr_t a;
    return strlen(v) < 16 && esp_netif_str_to_ip4(v, &a) == ESP_OK;
}

bool settings_set(const char *key, const char *val, bool *reboot, char *err, size_t errlen)
{
    long x;
    *reboot = false;
#define INTKEY(name, field, lo, hi)                                           \
    if (strcmp(key, name) == 0) {                                             \
        if (!parse_int(val, lo, hi, &x)) {                                    \
            snprintf(err, errlen, "%s must be %d..%d", name, (int)(lo), (int)(hi)); \
            return false;                                                     \
        }                                                                     \
        g_cfg.field = x;                                                      \
        goto save;                                                            \
    }
#define IPKEY(name, field, rb)                                                \
    if (strcmp(key, name) == 0) {                                             \
        if (!valid_ip(val)) { snprintf(err, errlen, "bad IPv4 address"); return false; } \
        strcpy(g_cfg.field, val);                                             \
        *reboot = rb;                                                         \
        goto save;                                                            \
    }
    INTKEY("min_rssi", min_rssi, -100, -30)
    INTKEY("roam_rssi", roam_rssi, -100, -30)
    INTKEY("roam_interval", roam_interval_s, 15, 3600)
    INTKEY("inet_check", inet_check, 0, 1)
    INTKEY("inet_interval", inet_interval_s, 5, 3600)
    INTKEY("inet_fail_max", inet_fail_max, 1, 20)
    INTKEY("noinet_penalty", noinet_penalty_s, 0, 3600)
    IPKEY("inet_target", inet_target, false)
    IPKEY("car_ip", car_ip, true)
    IPKEY("car_mask", car_mask, true)
    IPKEY("dns", dns, true)
    if (strcmp(key, "test_ap") == 0) {
        if (!parse_int(val, 0, 1, &x)) { snprintf(err, errlen, "test_ap must be 0 or 1"); return false; }
        g_cfg.test_ap = x;
        *reboot = true;
        goto save;
    }
    if (strcmp(key, "tx_power") == 0) {
        if (!parse_int(val, 0, 84, &x) || (x != 0 && x < 8)) {
            snprintf(err, errlen, "tx_power is 0 (default) or 8..84 quarter-dBm");
            return false;
        }
        g_cfg.tx_power = x;
        if (x) esp_wifi_set_max_tx_power((int8_t)x);   /* live; 0 takes effect after reboot */
        else *reboot = true;
        goto save;
    }
    if (strcmp(key, "fwd_ports") == 0) {
        if (!carside_parse_ports(val, NULL, 0)) {
            snprintf(err, errlen, "fwd_ports: up to 8 TCP ports like 23,21 (not 2323); 'none' = off");
            return false;
        }
        strlcpy(g_cfg.fwd_ports, strcmp(val, "none") ? val : "", sizeof(g_cfg.fwd_ports));
        carside_fwd_refresh();
        goto save;
    }
    if (strcmp(key, "fwd_host") == 0) {
        esp_ip4_addr_t a;
        if (esp_netif_str_to_ip4(val, &a) != ESP_OK) { snprintf(err, errlen, "bad IPv4 address"); return false; }
        strlcpy(g_cfg.fwd_host, val, sizeof(g_cfg.fwd_host));
        carside_fwd_refresh();
        goto save;
    }
    if (strcmp(key, "console_lan") == 0) {
        if (!parse_int(val, 0, 1, &x)) { snprintf(err, errlen, "console_lan must be 0 or 1"); return false; }
        g_cfg.console_lan = x;   /* checked per connection: live */
        goto save;
    }
    if (strcmp(key, "admin_user") == 0) {
        size_t n = strlen(val);
        if (n < 1 || n > 16) { snprintf(err, errlen, "admin_user must be 1..16 bytes"); return false; }
        strcpy(g_cfg.admin_user, val);
        web_drop_sessions();
        goto save;
    }
    if (strcmp(key, "admin_pass") == 0) {
        size_t n = strlen(val);
        if (n < 4 || n > 32) { snprintf(err, errlen, "admin_pass must be 4..32 bytes"); return false; }
        strcpy(g_cfg.admin_pass, val);
        web_drop_sessions();
        goto save;
    }
    if (strcmp(key, "setup_auto") == 0) {
        if (!parse_int(val, 0, 3600, &x)) { snprintf(err, errlen, "setup_auto is 0..3600 s (0 = only when no networks saved, or BOOT)"); return false; }
        g_cfg.setup_auto_s = x;   /* read by the portal task: live */
        goto save;
    }
    if (strcmp(key, "setup_pass") == 0) {
        size_t n = strlen(val);
        if (!strcmp(val, "none")) n = 0, val = "";
        if (n != 0 && (n < 8 || n > 63)) { snprintf(err, errlen, "setup_pass must be 'none' or 8..63"); return false; }
        strcpy(g_cfg.setup_pass, val);   /* applies the next time the hotspot starts */
        goto save;
    }
    if (strcmp(key, "usb_eth") == 0) {
        if (!parse_int(val, 0, 1, &x)) { snprintf(err, errlen, "usb_eth must be 0 or 1"); return false; }
        g_cfg.usb_eth = x;
        *reboot = true;
        goto save;
    }
    if (strcmp(key, "test_ap_ssid") == 0) {
        size_t n = strlen(val);
        if (n < 1 || n > 32) { snprintf(err, errlen, "ssid must be 1..32 bytes"); return false; }
        strcpy(g_cfg.test_ap_ssid, val);
        *reboot = true;
        goto save;
    }
    if (strcmp(key, "test_ap_pass") == 0) {
        size_t n = strlen(val);
        if (n != 0 && (n < 8 || n > 63)) { snprintf(err, errlen, "password must be empty or 8..63"); return false; }
        strcpy(g_cfg.test_ap_pass, val);
        *reboot = true;
        goto save;
    }
#undef INTKEY
#undef IPKEY
    snprintf(err, errlen, "unknown key");
    return false;
save:
    if (settings_save() != ESP_OK) {
        snprintf(err, errlen, "nvs write failed");
        return false;
    }
    return true;
}

void settings_print_json(FILE *f)
{
    fprintf(f, "{\"min_rssi\":%d,\"roam_rssi\":%d,\"roam_interval\":%u,\"inet_check\":%u,"
               "\"inet_interval\":%u,\"inet_fail_max\":%u,\"noinet_penalty\":%u,",
            g_cfg.min_rssi, g_cfg.roam_rssi, g_cfg.roam_interval_s, g_cfg.inet_check,
            g_cfg.inet_interval_s, g_cfg.inet_fail_max, g_cfg.noinet_penalty_s);
    fprintf(f, "\"inet_target\":"); json_str(f, g_cfg.inet_target);
    fprintf(f, ",\"car_ip\":"); json_str(f, g_cfg.car_ip);
    fprintf(f, ",\"car_mask\":"); json_str(f, g_cfg.car_mask);
    fprintf(f, ",\"dns\":"); json_str(f, g_cfg.dns);
    fprintf(f, ",\"test_ap\":%u,\"test_ap_ssid\":", g_cfg.test_ap);
    json_str(f, g_cfg.test_ap_ssid);
    fprintf(f, ",\"usb_eth\":%u,\"tx_power\":%u,\"console_lan\":%u",
            g_cfg.usb_eth, g_cfg.tx_power, g_cfg.console_lan);
    fprintf(f, ",\"fwd_ports\":"); json_str(f, g_cfg.fwd_ports[0] ? g_cfg.fwd_ports : "none");
    fprintf(f, ",\"fwd_host\":"); json_str(f, g_cfg.fwd_host);
    /* passwords are write-only */
    fprintf(f, ",\"admin_user\":"); json_str(f, g_cfg.admin_user);
    fprintf(f, ",\"admin_default\":%s,\"setup_auto\":%u,\"setup_open\":%s",
            settings_admin_is_default() ? "true" : "false", g_cfg.setup_auto_s,
            g_cfg.setup_pass[0] ? "false" : "true");
    fprintf(f, "}");
}

bool settings_admin_is_default(void)
{
    return strcasecmp(g_cfg.admin_user, ADMIN_DEFAULT_USER) == 0 && strcmp(g_cfg.admin_pass, ADMIN_DEFAULT_PASS) == 0;
}
