#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <ctype.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_http_server.h"
#include "esp_wifi.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_system.h"
#include "lwip/sockets.h"
#include "sdkconfig.h"
#include "web.h"
#include "portal.h"
#include "carside.h"
#include "netlist.h"
#include "settings.h"
#include "wifi_mgr.h"
#include "util.h"

static const char *TAG = "web";

extern const char index_html_start[] asm("_binary_index_html_start");
extern const char index_html_end[] asm("_binary_index_html_end");

#define SESS_MAX      4
#define SESS_IDLE_MS  (30 * 60 * 1000)
#define FAILS_MAX     5          /* wrong logins before a lockout */
#define BODY_MAX      512

typedef struct { char tok[33]; int64_t last; } sess_t;
static sess_t s_sess[SESS_MAX];
static int s_fails, s_lockouts;
static int64_t s_block_until;

typedef enum { VIA_NONE, VIA_SETUP, VIA_CAR, VIA_LAN } via_t;
static const char *via_name[] = { "none", "setup", "car", "lan" };

void web_drop_sessions(void)
{
    memset(s_sess, 0, sizeof(s_sess));
}

/* ------------------------------------------------------------ helpers */

static uint32_t v4_of(const struct sockaddr_storage *ss)
{
    if (ss->ss_family == AF_INET) return ((const struct sockaddr_in *)ss)->sin_addr.s_addr;
#if CONFIG_LWIP_IPV6
    if (ss->ss_family == AF_INET6) {   /* IPv4-mapped ::ffff:a.b.c.d */
        const struct sockaddr_in6 *s6 = (const struct sockaddr_in6 *)ss;
        uint32_t v;
        memcpy(&v, &s6->sin6_addr.s6_addr[12], 4);
        return v;
    }
#endif
    return 0;
}

static bool upstream_trusted(void)
{
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) != ESP_OK) return false;
    char ssid[33] = "";
    memcpy(ssid, ap.ssid, 32);
    return netlist_is_trusted(ssid);
}

static via_t req_via(httpd_req_t *r)
{
    int fd = httpd_req_to_sockfd(r);
    struct sockaddr_storage peer, local;
    socklen_t pl = sizeof(peer), ll = sizeof(local);
    if (getpeername(fd, (struct sockaddr *)&peer, &pl) != 0 || getsockname(fd, (struct sockaddr *)&local, &ll) != 0)
        return VIA_NONE;
    uint32_t p = v4_of(&peer), l = v4_of(&local);
    if (portal_is_local_addr(l)) return VIA_SETUP;
    if (p == htonl(INADDR_LOOPBACK)) return VIA_CAR;
    uint32_t car = inet_addr(g_cfg.car_ip), mask = inet_addr(g_cfg.car_mask);
    if ((p & mask) == (car & mask)) return VIA_CAR;
    if (g_cfg.console_lan || upstream_trusted()) return VIA_LAN;
    return VIA_NONE;
}

static bool host_is_setup(httpd_req_t *r)
{
    char h[64];
    if (httpd_req_get_hdr_value_str(r, "Host", h, sizeof(h)) != ESP_OK) return false;
    size_t n = strlen(SETUP_AP_IP);
    return strncmp(h, SETUP_AP_IP, n) == 0 && (h[n] == 0 || h[n] == ':');
}

static esp_err_t redirect_home(httpd_req_t *r)
{
    httpd_resp_set_status(r, "302 Found");
    httpd_resp_set_hdr(r, "Location", "http://" SETUP_AP_IP "/");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    return httpd_resp_sendstr(r, "Iris setup");
}

static sess_t *session_of(httpd_req_t *r)
{
    char tok[40];
    size_t n = sizeof(tok);
    if (httpd_req_get_cookie_val(r, "iris", tok, &n) != ESP_OK || strlen(tok) != 32) return NULL;
    int64_t now = now_ms();
    for (int i = 0; i < SESS_MAX; i++) {
        sess_t *s = &s_sess[i];
        if (!s->tok[0]) continue;
        if (now - s->last > SESS_IDLE_MS) { memset(s, 0, sizeof(*s)); continue; }
        if (!strcmp(s->tok, tok)) { s->last = now; return s; }
    }
    return NULL;
}

static void session_new(httpd_req_t *r)
{
    static char cookie[96];   /* must outlive the handler's send */
    int slot = 0;
    for (int i = 1; i < SESS_MAX; i++)
        if (s_sess[i].last < s_sess[slot].last) slot = i;   /* free (0) or least recent */
    uint8_t rnd[16];
    esp_fill_random(rnd, sizeof(rnd));
    for (int i = 0; i < 16; i++) sprintf(&s_sess[slot].tok[i * 2], "%02x", rnd[i]);
    s_sess[slot].last = now_ms();
    snprintf(cookie, sizeof(cookie), "iris=%s; Path=/; HttpOnly; SameSite=Strict", s_sess[slot].tok);
    httpd_resp_set_hdr(r, "Set-Cookie", cookie);
}

/* JSON reply built in memory. */
typedef struct { FILE *f; char *buf; size_t len; } jout_t;

static void j_begin(jout_t *j) { j->buf = NULL; j->len = 0; j->f = open_memstream(&j->buf, &j->len); }

static esp_err_t j_send(httpd_req_t *r, jout_t *j, const char *status)
{
    fclose(j->f);
    if (status) httpd_resp_set_status(r, status);
    httpd_resp_set_type(r, "application/json");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    esp_err_t e = httpd_resp_send(r, j->buf ? j->buf : "{}", j->buf ? j->len : 2);
    free(j->buf);
    return e;
}

static esp_err_t reply(httpd_req_t *r, const char *status, bool ok, const char *err)
{
    jout_t j;
    j_begin(&j);
    fprintf(j.f, "{\"ok\":%s", ok ? "true" : "false");
    if (err) { fprintf(j.f, ",\"err\":"); json_str(j.f, err); }
    fprintf(j.f, "}");
    return j_send(r, &j, status);
}

/* application/x-www-form-urlencoded field, decoded. */
static bool form_get(const char *body, const char *key, char *out, size_t outlen)
{
    size_t kl = strlen(key);
    const char *p = body;
    while (p && *p) {
        if (!strncmp(p, key, kl) && p[kl] == '=') {
            p += kl + 1;
            size_t o = 0;
            while (*p && *p != '&' && o + 1 < outlen) {
                if (*p == '+') { out[o++] = ' '; p++; }
                else if (*p == '%' && isxdigit((unsigned char)p[1]) && isxdigit((unsigned char)p[2])) {
                    char h[3] = { p[1], p[2], 0 };
                    out[o++] = (char)strtol(h, NULL, 16);
                    p += 3;
                } else out[o++] = *p++;
            }
            out[o] = 0;
            return *p == 0 || *p == '&';   /* false if truncated */
        }
        p = strchr(p, '&');
        if (p) p++;
    }
    return false;
}

static bool form_int(const char *body, const char *key, int lo, int hi, int *out)
{
    char v[12];
    if (!form_get(body, key, v, sizeof(v)) || !*v) return false;
    char *end;
    long x = strtol(v, &end, 10);
    if (*end || x < lo || x > hi) return false;
    *out = (int)x;
    return true;
}

/* ------------------------------------------------------------ API */

static void nets_json(FILE *f)
{
    fprintf(f, "\"nets\":[");
    int n = netlist_count();
    for (int i = 0; i < n; i++) {
        net_t net;
        if (!netlist_get(i, &net)) break;
        fprintf(f, "%s{\"i\":%d,\"ssid\":", i ? "," : "", i);
        json_str(f, net.ssid);
        fprintf(f, ",\"open\":%s,\"hidden\":%s,\"trusted\":%s}", net.pass[0] ? "false" : "true",
                net.hidden ? "true" : "false", net.trusted ? "true" : "false");
    }
    fprintf(f, "]");
}

static esp_err_t api_get(httpd_req_t *r, const char *name, via_t via, bool authed)
{
    jout_t j;
    if (!strcmp(name, "me")) {
        j_begin(&j);
        fprintf(j.f, "{\"ok\":true,\"auth\":%s,\"via\":\"%s\",\"fw\":\"%s\",\"target\":\"%s\",\"default_login\":%s",
                authed ? "true" : "false", via_name[via], IRIS_VERSION, CONFIG_IDF_TARGET,
                settings_admin_is_default() ? "true" : "false");
        if (authed) { fprintf(j.f, ",\"user\":"); json_str(j.f, g_cfg.admin_user); }
        fprintf(j.f, "}");
        return j_send(r, &j, NULL);
    }
    if (!authed) return reply(r, "401 Unauthorized", false, "log in");
    j_begin(&j);
    if (!strcmp(name, "status")) {
        fprintf(j.f, "{\"ok\":true,");
        wifi_mgr_status_json(j.f);
        fprintf(j.f, ",");
        nets_json(j.f);
        fprintf(j.f, "}");
    } else if (!strcmp(name, "scan")) {
        fprintf(j.f, "{\"ok\":true,");
        wifi_mgr_scan_json(j.f);
        fprintf(j.f, "}");
    } else if (!strcmp(name, "settings")) {
        fprintf(j.f, "{\"ok\":true,\"settings\":");
        settings_print_json(j.f);
        fprintf(j.f, "}");
    } else {
        fclose(j.f);
        free(j.buf);
        return reply(r, "404 Not Found", false, "no such call");
    }
    return j_send(r, &j, NULL);
}

static esp_err_t api_login(httpd_req_t *r, const char *body)
{
    int64_t now = now_ms();
    if (now < s_block_until) {
        char m[64];
        snprintf(m, sizeof(m), "too many tries, wait %lld s", (long long)((s_block_until - now) / 1000 + 1));
        return reply(r, "429 Too Many Requests", false, m);
    }
    char u[20], p[36];
    if (!form_get(body, "user", u, sizeof(u)) || !form_get(body, "pass", p, sizeof(p)))
        return reply(r, "400 Bad Request", false, "user and pass");
    if (strcasecmp(u, g_cfg.admin_user) == 0 && strcmp(p, g_cfg.admin_pass) == 0) {
        s_fails = 0;
        s_lockouts = 0;
        session_new(r);
        ESP_LOGI(TAG, "login ok");
        return reply(r, NULL, true, NULL);
    }
    if (++s_fails >= FAILS_MAX) {
        s_fails = 0;
        int secs = 30 << (s_lockouts < 4 ? s_lockouts : 4);   /* 30 s .. 8 min */
        s_lockouts++;
        s_block_until = now + (int64_t)secs * 1000;
        ESP_LOGW(TAG, "%d wrong logins: locked for %d s", FAILS_MAX, secs);
    }
    vTaskDelay(pdMS_TO_TICKS(500));
    return reply(r, "401 Unauthorized", false, "wrong user name or password");
}

static esp_err_t api_post(httpd_req_t *r, const char *name, const char *body, sess_t *sess)
{
    if (!strcmp(name, "login")) return api_login(r, body);
    if (!sess) return reply(r, "401 Unauthorized", false, "log in");
    int i, k;

    if (!strcmp(name, "logout")) {
        memset(sess, 0, sizeof(*sess));
        return reply(r, NULL, true, NULL);
    }
    if (!strcmp(name, "scan")) {
        wifi_mgr_request_scan();
        return reply(r, NULL, true, NULL);
    }
    if (!strcmp(name, "add")) {
        net_t n = {0};
        if (!form_get(body, "ssid", n.ssid, sizeof(n.ssid)) || !n.ssid[0])
            return reply(r, "400 Bad Request", false, "network name must be 1..32 bytes");
        if (!form_get(body, "pass", n.pass, sizeof(n.pass)))
            return reply(r, "400 Bad Request", false, "password too long");
        size_t pl = strlen(n.pass);
        if (pl && (pl < 8 || pl > 64)) return reply(r, "400 Bad Request", false, "password must be empty (open) or 8..64");
        int h = 0, t = 0;
        form_int(body, "hidden", 0, 1, &h);
        form_int(body, "trusted", 0, 1, &t);
        n.hidden = h;
        int idx;
        esp_err_t e = netlist_add(&n, &idx);
        if (e == ESP_ERR_NO_MEM) return reply(r, "400 Bad Request", false, "list full (16)");
        if (e != ESP_OK) return reply(r, "500 Internal Server Error", false, "save failed");
        if (t) netlist_set_trusted(idx, true);
        wifi_mgr_kick();
        carside_fwd_refresh();
        return reply(r, NULL, true, NULL);
    }
    if (!strcmp(name, "del")) {
        if (!form_int(body, "i", 0, NET_MAX - 1, &i) || netlist_del(i) != ESP_OK)
            return reply(r, "400 Bad Request", false, "no such network");
        wifi_mgr_kick();
        carside_fwd_refresh();
        return reply(r, NULL, true, NULL);
    }
    if (!strcmp(name, "move")) {
        if (!form_int(body, "i", 0, NET_MAX - 1, &i) || !form_int(body, "to", 0, NET_MAX - 1, &k) ||
            netlist_move(i, k) != ESP_OK)
            return reply(r, "400 Bad Request", false, "no such network");
        wifi_mgr_kick();
        return reply(r, NULL, true, NULL);
    }
    if (!strcmp(name, "trust")) {
        if (!form_int(body, "i", 0, NET_MAX - 1, &i) || i >= netlist_count() || !form_int(body, "v", 0, 1, &k))
            return reply(r, "400 Bad Request", false, "no such network");
        if (netlist_set_trusted(i, k) != ESP_OK) return reply(r, "500 Internal Server Error", false, "save failed");
        carside_fwd_refresh();
        return reply(r, NULL, true, NULL);
    }
    if (!strcmp(name, "connect")) {
        if (!form_int(body, "i", 0, NET_MAX - 1, &i) || i >= netlist_count())
            return reply(r, "400 Bad Request", false, "no such network");
        wifi_mgr_force(i);
        return reply(r, NULL, true, NULL);
    }
    if (!strcmp(name, "set")) {
        char key[24], val[72], err[80];
        if (!form_get(body, "key", key, sizeof(key)) || !form_get(body, "val", val, sizeof(val)))
            return reply(r, "400 Bad Request", false, "key and val");
        if (!strncmp(key, "admin_", 6)) return reply(r, "400 Bad Request", false, "use the login form");
        bool reboot;
        if (!settings_set(key, val, &reboot, err, sizeof(err))) return reply(r, "400 Bad Request", false, err);
        wifi_mgr_kick();
        jout_t j;
        j_begin(&j);
        fprintf(j.f, "{\"ok\":true,\"reboot\":%s}", reboot ? "true" : "false");
        return j_send(r, &j, NULL);
    }
    if (!strcmp(name, "account")) {
        char old[36], u[20], p[36], err[80];
        bool rb;
        if (!form_get(body, "old", old, sizeof(old)) || strcmp(old, g_cfg.admin_pass))
            return reply(r, "403 Forbidden", false, "current password is wrong");
        if (form_get(body, "user", u, sizeof(u)) && *u && !settings_set("admin_user", u, &rb, err, sizeof(err)))
            return reply(r, "400 Bad Request", false, err);
        if (form_get(body, "pass", p, sizeof(p)) && *p && !settings_set("admin_pass", p, &rb, err, sizeof(err)))
            return reply(r, "400 Bad Request", false, err);
        session_new(r);   /* everyone else was logged out; keep this browser in */
        return reply(r, NULL, true, NULL);
    }
    if (!strcmp(name, "setup")) {
        if (!form_int(body, "on", 0, 1, &k)) return reply(r, "400 Bad Request", false, "on=0|1");
        portal_force(k ? 900 : 0);
        return reply(r, NULL, true, NULL);
    }
    if (!strcmp(name, "reboot")) {
        reply(r, NULL, true, NULL);
        vTaskDelay(pdMS_TO_TICKS(300));
        esp_restart();
    }
    return reply(r, "404 Not Found", false, "no such call");
}

/* ------------------------------------------------------------ handlers */

static esp_err_t refuse(httpd_req_t *r)
{
    httpd_resp_set_status(r, "403 Forbidden");
    httpd_resp_set_type(r, "text/plain");
    return httpd_resp_sendstr(r, "Iris admin answers only on the car side, the setup hotspot, or a trusted network.\n");
}

static esp_err_t on_get(httpd_req_t *r)
{
    via_t via = req_via(r);
    if (via == VIA_NONE) return refuse(r);
    if (via == VIA_SETUP && !host_is_setup(r)) return redirect_home(r);   /* captive-portal probes */

    char path[48];
    size_t pl = strcspn(r->uri, "?");
    if (pl >= sizeof(path)) pl = sizeof(path) - 1;
    memcpy(path, r->uri, pl);
    path[pl] = 0;

    if (!strcmp(path, "/") || !strcmp(path, "/index.html")) {
        httpd_resp_set_type(r, "text/html; charset=utf-8");
        httpd_resp_set_hdr(r, "Cache-Control", "no-store");
        httpd_resp_set_hdr(r, "X-Frame-Options", "DENY");
        return httpd_resp_send(r, index_html_start, index_html_end - index_html_start);
    }
    if (!strncmp(path, "/api/", 5)) return api_get(r, path + 5, via, session_of(r) != NULL);
    if (via == VIA_SETUP) return redirect_home(r);
    httpd_resp_send_404(r);
    return ESP_OK;
}

static esp_err_t on_post(httpd_req_t *r)
{
    via_t via = req_via(r);
    if (via == VIA_NONE) return refuse(r);
    /* Custom header: a page on another site can't send it without a CORS
     * preflight we never answer, so no cross-site form posts. */
    char x[4];
    if (httpd_req_get_hdr_value_str(r, "X-Iris", x, sizeof(x)) != ESP_OK)
        return reply(r, "403 Forbidden", false, "missing X-Iris header");
    if (strncmp(r->uri, "/api/", 5)) return reply(r, "404 Not Found", false, "no such call");
    if (r->content_len > BODY_MAX) return reply(r, "413 Payload Too Large", false, "too long");
    char body[BODY_MAX + 1];
    size_t got = 0;
    while (got < r->content_len) {
        int n = httpd_req_recv(r, body + got, r->content_len - got);
        if (n == HTTPD_SOCK_ERR_TIMEOUT) continue;
        if (n <= 0) return ESP_FAIL;
        got += n;
    }
    body[got] = 0;
    char name[24];
    size_t nl = strcspn(r->uri + 5, "?");
    if (nl >= sizeof(name)) nl = sizeof(name) - 1;
    memcpy(name, r->uri + 5, nl);
    name[nl] = 0;
    return api_post(r, name, body, session_of(r));
}

void web_start(void)
{
    httpd_handle_t srv = NULL;
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.uri_match_fn = httpd_uri_match_wildcard;
    cfg.max_open_sockets = 4;
    cfg.lru_purge_enable = true;
    cfg.stack_size = 6144;
    cfg.recv_wait_timeout = 5;
    cfg.send_wait_timeout = 5;
    if (httpd_start(&srv, &cfg) != ESP_OK) {
        ESP_LOGE(TAG, "http server failed to start");
        return;
    }
    static const httpd_uri_t get = { .uri = "/*", .method = HTTP_GET, .handler = on_get };
    static const httpd_uri_t post = { .uri = "/*", .method = HTTP_POST, .handler = on_post };
    httpd_register_uri_handler(srv, &get);
    httpd_register_uri_handler(srv, &post);
    ESP_LOGI(TAG, "admin page on port 80");
}
