#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "esp_event.h"
#include "esp_log.h"
#include "ping/ping_sock.h"
#include "lwip/ip_addr.h"
#include "wifi_mgr.h"
#include "netlist.h"
#include "settings.h"
#include "carside.h"
#include "util.h"
#include "portal.h"

static const char *TAG = "wifimgr";

#define SCAN_MAX           64
#define CONNECT_TIMEOUT_MS 20000
#define ROAM_CONFIRM_SCANS 2      /* higher-priority AP must be seen this many scans in a row */
#define ROAM_SETTLE_MS     30000  /* no roaming this soon after connecting */
#define WEAK_SAMPLES_MAX   3      /* consecutive below-min_rssi samples before dropping */

typedef enum { EV_STA_CONNECTED, EV_STA_DISCONNECTED, EV_GOT_IP, EV_LOST_IP,
               EV_KICK, EV_SCAN_REQ, EV_FORCE } ev_type_t;
typedef struct { ev_type_t t; int arg; } ev_t;

typedef enum { ST_SEARCH, ST_CONNECTING, ST_CONNECTED } st_t;

typedef struct {
    uint8_t fails;
    int64_t next_ok;       /* backoff: don't try before this */
    int64_t noinet_until;  /* skipped (if alternatives exist) until this */
} netrt_t;

static QueueHandle_t s_q;
static esp_netif_t *s_sta;
static SemaphoreHandle_t s_mx;   /* guards the status fields below */

/* --- status (read by console) --- */
static st_t s_st = ST_SEARCH;
static char s_cur_ssid[33];
static int s_cur_idx = -1;
static int s_cur_ch;
static int s_cur_rssi;
static uint32_t s_ip;
static int s_online = -1;        /* -1 unknown, 0 no internet, 1 ok */
static int s_last_reason;
static bool s_forced;

/* --- manager-task private --- */
static netrt_t s_rt[NET_MAX];
static wifi_ap_record_t s_recs[SCAN_MAX];
static uint16_t s_nrec;
static int s_conn_idx = -1;
static int64_t s_search_since, s_next_scan, s_conn_deadline, s_next_inet, s_next_roam, s_connected_at;
static int s_inet_fails, s_weak_samples;
static int s_roam_cand = -1, s_roam_hits;
static bool s_scan_pending;
static int s_force_idx = -1;

/* Last scan, compact, for the web page (guarded by s_mx). */
#define SCAN_CACHE 32
typedef struct { char ssid[33]; int8_t rssi; uint8_t ch, auth; } scan_row_t;
static scan_row_t s_cache[SCAN_CACHE];
static int s_ncache;
static int64_t s_cache_at;

static SemaphoreHandle_t s_ping_done;
static volatile uint32_t s_ping_recv;

static void lock(void) { xSemaphoreTake(s_mx, portMAX_DELAY); }
static void unlock(void) { xSemaphoreGive(s_mx); }

static const char *state_name(void)
{
    switch (s_st) {
    case ST_SEARCH: return "searching";
    case ST_CONNECTING: return "connecting";
    case ST_CONNECTED:
        return s_online == 1 ? "online" : s_online == 0 ? "no_internet" : "connected";
    }
    return "?";
}

void wifi_mgr_status_json(FILE *f)
{
    lock();
    char ip[16];
    esp_ip4_addr_t a = { .addr = s_ip };
    snprintf(ip, sizeof(ip), IPSTR, IP2STR(&a));
    fprintf(f, "\"state\":\"%s\",\"ssid\":", state_name());
    json_str(f, s_st == ST_SEARCH ? "" : s_cur_ssid);
    fprintf(f, ",\"idx\":%d,\"rssi\":%d,\"ch\":%d,\"ip\":\"%s\",\"forced\":%s,\"last_reason\":%d,"
               "\"car_clients\":%d,\"nets\":%d,\"uptime\":%lld",
            s_st == ST_SEARCH ? -1 : s_cur_idx, s_st == ST_CONNECTED ? s_cur_rssi : 0,
            s_st == ST_SEARCH ? 0 : s_cur_ch, s_st == ST_CONNECTED ? ip : "",
            s_forced ? "true" : "false", s_last_reason, carside_client_count(),
            netlist_count(), (long long)(now_ms() / 1000));
    fprintf(f, ",");
    carside_fwd_json(f);
    fprintf(f, ",");
    portal_json(f);
    unlock();
}

static void emit_state(void)
{
    out_lock();
    printf("@{\"evt\":\"state\",");
    wifi_mgr_status_json(stdout);
    printf("}\n");
    out_unlock();
}

static void set_state(st_t st)
{
    lock();
    bool changed = s_st != st;
    s_st = st;
    unlock();
    if (changed) emit_state();
}

/* ------------------------------------------------------------------ events */

static void on_evt(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    ev_t e = {0};
    if (base == WIFI_EVENT) {
        if (id == WIFI_EVENT_STA_CONNECTED) {
            e.t = EV_STA_CONNECTED;
        } else if (id == WIFI_EVENT_STA_DISCONNECTED) {
            e.t = EV_STA_DISCONNECTED;
            e.arg = ((wifi_event_sta_disconnected_t *)data)->reason;
        } else if (id == WIFI_EVENT_AP_START) {
            carside_on_ap_start();
            return;
        } else {
            return;
        }
    } else if (base == IP_EVENT) {
        if (id == IP_EVENT_STA_GOT_IP) {
            e.t = EV_GOT_IP;
            e.arg = (int)((ip_event_got_ip_t *)data)->ip_info.ip.addr;
        } else if (id == IP_EVENT_STA_LOST_IP) {
            e.t = EV_LOST_IP;
        } else {
            return;
        }
    } else {
        return;
    }
    xQueueSend(s_q, &e, 0);
}

void wifi_mgr_kick(void)          { ev_t e = { EV_KICK, 0 };     xQueueSend(s_q, &e, 0); }
void wifi_mgr_request_scan(void)  { ev_t e = { EV_SCAN_REQ, 0 }; xQueueSend(s_q, &e, 0); }
void wifi_mgr_force(int idx)      { ev_t e = { EV_FORCE, idx };  xQueueSend(s_q, &e, 0); }

/* -------------------------------------------------------------- helpers */

static int best_rec_for(const char *ssid);

static void cache_scan(void)
{
    lock();
    s_ncache = 0;
    for (int i = 0; i < s_nrec && s_ncache < SCAN_CACHE; i++) {
        const char *ss = (const char *)s_recs[i].ssid;
        if (!ss[0] || best_rec_for(ss) != i) continue;   /* one row per SSID, strongest BSSID */
        scan_row_t *r = &s_cache[s_ncache++];
        strlcpy(r->ssid, ss, sizeof(r->ssid));
        r->rssi = s_recs[i].rssi;
        r->ch = s_recs[i].primary;
        r->auth = s_recs[i].authmode;
    }
    s_cache_at = now_ms();
    unlock();
}

void wifi_mgr_scan_json(FILE *f)
{
    lock();
    fprintf(f, "\"age\":%lld,\"aps\":[", s_cache_at ? (long long)((now_ms() - s_cache_at) / 1000) : -1LL);
    for (int i = 0; i < s_ncache; i++) {
        fprintf(f, "%s{\"ssid\":", i ? "," : "");
        json_str(f, s_cache[i].ssid);
        fprintf(f, ",\"rssi\":%d,\"ch\":%d,\"auth\":%d,\"known\":%d}", s_cache[i].rssi, s_cache[i].ch,
                s_cache[i].auth, netlist_find(s_cache[i].ssid));
    }
    fprintf(f, "]");
    unlock();
}

int64_t wifi_mgr_search_ms(void)
{
    lock();
    int64_t r = s_st == ST_SEARCH ? now_ms() - s_search_since : 0;
    unlock();
    return r;
}

static bool do_scan(void)
{
    wifi_scan_config_t sc = {0};
    sc.show_hidden = true;
    sc.scan_type = WIFI_SCAN_TYPE_ACTIVE;
    sc.scan_time.active.min = 60;
    sc.scan_time.active.max = 120;
    esp_err_t err = esp_wifi_scan_start(&sc, true);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "scan failed: %s", esp_err_to_name(err));
        s_nrec = 0;
        return false;
    }
    uint16_t n = SCAN_MAX;
    esp_wifi_scan_get_ap_records(&n, s_recs);
    s_nrec = n;
    cache_scan();
    return true;
}

static int best_rec_for(const char *ssid)
{
    int b = -1;
    for (int i = 0; i < s_nrec; i++)
        if (strncmp((const char *)s_recs[i].ssid, ssid, 32) == 0 &&
            (b < 0 || s_recs[i].rssi > s_recs[b].rssi))
            b = i;
    return b;
}

/*
 * Highest-priority usable entry from the last scan. Hidden entries that were not
 * seen by name are tried blind (the driver probes for them); backoff stops them
 * from monopolizing the search. *rec = scan record or -1 for a blind attempt.
 */
static int pick(int64_t now, int *rec, int below, bool ignore_penalty)
{
    int n = netlist_count();
    if (below >= 0 && below < n) n = below;
    for (int i = 0; i < n; i++) {
        net_t net;
        if (!netlist_get(i, &net)) break;
        if (now < s_rt[i].next_ok) continue;
        if (!ignore_penalty && now < s_rt[i].noinet_until) continue;
        int r = best_rec_for(net.ssid);
        if (r >= 0 && s_recs[r].rssi >= g_cfg.min_rssi) {
            *rec = r;
            return i;
        }
        if (r < 0 && net.hidden) {
            *rec = -1;
            return i;
        }
    }
    return -1;
}

static void requeue(ev_t *held, int n)
{
    for (int i = 0; i < n; i++) xQueueSend(s_q, &held[i], 0);
}

/* Disconnect and wait for the driver's DISCONNECTED event so it can't be
 * mistaken for a failure of the next connection attempt. */
static void disconnect_sync(void)
{
    if (esp_wifi_disconnect() != ESP_OK) return;
    ev_t held[8];
    int nh = 0;
    int64_t end = now_ms() + 2000;
    while (now_ms() < end) {
        ev_t e;
        if (xQueueReceive(s_q, &e, pdMS_TO_TICKS(100)) != pdTRUE) continue;
        if (e.t == EV_STA_DISCONNECTED) break;
        if ((e.t == EV_KICK || e.t == EV_SCAN_REQ || e.t == EV_FORCE) && nh < 8) held[nh++] = e;
    }
    requeue(held, nh);
    lock();
    s_ip = 0;
    s_online = -1;
    unlock();
}

static void start_connect(int idx, int rec, int64_t now)
{
    net_t net;
    if (!netlist_get(idx, &net)) return;
    wifi_config_t wc = {0};
    size_t sl = strlen(net.ssid), pl = strlen(net.pass);
    memcpy(wc.sta.ssid, net.ssid, sl > 32 ? 32 : sl);
    memcpy(wc.sta.password, net.pass, pl > 64 ? 64 : pl);
    wc.sta.threshold.authmode = WIFI_AUTH_OPEN;   /* accept whatever security the AP uses */
    wc.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
    wc.sta.failure_retry_cnt = 1;
    int ch = 0;
    if (rec >= 0) {
        memcpy(wc.sta.bssid, s_recs[rec].bssid, 6);
        wc.sta.bssid_set = true;
        wc.sta.channel = s_recs[rec].primary;
        ch = s_recs[rec].primary;
    }
    esp_wifi_set_config(WIFI_IF_STA, &wc);

    lock();
    strlcpy(s_cur_ssid, net.ssid, sizeof(s_cur_ssid));
    s_cur_idx = idx;
    s_cur_ch = ch;
    s_ip = 0;
    s_online = -1;
    unlock();
    s_conn_idx = idx;
    s_conn_deadline = now + CONNECT_TIMEOUT_MS;

    ESP_LOGI(TAG, "connecting to #%d \"%s\"%s", idx, net.ssid, rec < 0 ? " (blind/hidden)" : "");
    esp_err_t e = esp_wifi_connect();
    if (e != ESP_OK) ESP_LOGW(TAG, "esp_wifi_connect: %s", esp_err_to_name(e));
    set_state(ST_CONNECTING);
}

static bool is_auth_failure(int reason)
{
    return reason == WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT || reason == WIFI_REASON_AUTH_FAIL ||
           reason == WIFI_REASON_HANDSHAKE_TIMEOUT || reason == WIFI_REASON_MIC_FAILURE;
}

static void note_failure(int idx, int reason, int64_t now)
{
    if (idx < 0 || idx >= NET_MAX) return;
    netrt_t *r = &s_rt[idx];
    if (r->fails < 10) r->fails++;
    int base = is_auth_failure(reason) ? 30000 : 5000;
    int64_t d = (int64_t)base << (r->fails > 5 ? 5 : r->fails - 1);
    if (d > 120000) d = 120000;
    r->next_ok = now + d;
    ESP_LOGW(TAG, "#%d failed (reason %d), retry in %llds", idx, reason, (long long)(d / 1000));
}

static void go_search(int64_t now)
{
    lock();
    s_search_since = now;
    unlock();
    s_next_scan = now;
    s_roam_cand = -1;
    s_roam_hits = 0;
    lock();
    s_forced = false;
    s_ip = 0;
    s_online = -1;
    unlock();
    set_state(ST_SEARCH);
}

static void ping_end(esp_ping_handle_t h, void *arg)
{
    uint32_t r = 0;
    esp_ping_get_profile(h, ESP_PING_PROF_REPLY, &r, sizeof(r));
    s_ping_recv = r;
    xSemaphoreGive(s_ping_done);
}

static bool inet_ok(void)
{
    ip_addr_t target;
    if (!ipaddr_aton(g_cfg.inet_target, &target)) return true;
    esp_ping_config_t pc = ESP_PING_DEFAULT_CONFIG();
    pc.target_addr = target;
    pc.count = 3;
    pc.interval_ms = 300;
    pc.timeout_ms = 1000;
    pc.interface = esp_netif_get_netif_impl_index(s_sta);
    pc.task_stack_size = 3072;
    esp_ping_callbacks_t cb = { .on_ping_end = ping_end };
    esp_ping_handle_t h;
    if (esp_ping_new_session(&pc, &cb, &h) != ESP_OK) return true;
    xSemaphoreTake(s_ping_done, 0);
    s_ping_recv = 0;
    esp_ping_start(h);
    bool done = xSemaphoreTake(s_ping_done, pdMS_TO_TICKS(6000)) == pdTRUE;
    esp_ping_stop(h);
    esp_ping_delete_session(h);
    return done && s_ping_recv > 0;
}

static void print_scan(void)
{
    out_lock();
    printf("@{\"cmd\":\"scan\",\"ok\":true,\"aps\":[");
    bool first = true;
    for (int i = 0; i < s_nrec; i++) {
        const char *ss = (const char *)s_recs[i].ssid;
        if (best_rec_for(ss) != i) continue;   /* one row per SSID, strongest BSSID */
        printf("%s{\"ssid\":", first ? "" : ",");
        json_str(stdout, ss);
        printf(",\"rssi\":%d,\"ch\":%d,\"auth\":%d,\"known\":%d}",
               s_recs[i].rssi, s_recs[i].primary, s_recs[i].authmode,
               ss[0] ? netlist_find(ss) : -1);
        first = false;
    }
    printf("]}\n");
    out_unlock();
}

/* ------------------------------------------------------------ main loop */

static void handle_event(const ev_t *e, int64_t now)
{
    switch (e->t) {
    case EV_STA_CONNECTED:
        ESP_LOGI(TAG, "associated, waiting for DHCP");
        break;

    case EV_GOT_IP:
        if (s_st == ST_SEARCH) break;
        {
            wifi_ap_record_t ap;
            bool have = esp_wifi_sta_get_ap_info(&ap) == ESP_OK;
            lock();
            s_ip = (uint32_t)e->arg;
            s_online = g_cfg.inet_check ? -1 : 1;
            s_last_reason = 0;
            if (have) {
                s_cur_rssi = ap.rssi;
                s_cur_ch = ap.primary;
            }
            unlock();
        }
        if (s_conn_idx >= 0 && s_conn_idx < NET_MAX) s_rt[s_conn_idx].fails = 0;
        s_connected_at = now;
        s_next_inet = now + 2000;
        s_next_roam = now + ROAM_SETTLE_MS;
        s_inet_fails = 0;
        s_weak_samples = 0;
        s_roam_cand = -1;
        s_roam_hits = 0;
        if (s_st != ST_CONNECTED) set_state(ST_CONNECTED);
        else emit_state();
        break;

    case EV_LOST_IP:
        lock();
        s_ip = 0;
        unlock();
        break;

    case EV_STA_DISCONNECTED:
        lock();
        s_last_reason = e->arg;
        unlock();
        if (s_st == ST_CONNECTING) {
            note_failure(s_conn_idx, e->arg, now);
            go_search(now);
        } else if (s_st == ST_CONNECTED) {
            ESP_LOGW(TAG, "lost \"%s\" (reason %d)", s_cur_ssid, e->arg);
            go_search(now);
        }
        break;

    case EV_KICK:
        memset(s_rt, 0, sizeof(s_rt));
        if (s_st == ST_CONNECTED || s_st == ST_CONNECTING) {
            int i = netlist_find(s_cur_ssid);
            if (i < 0) {
                ESP_LOGI(TAG, "current network removed from list");
                disconnect_sync();
                go_search(now);
            } else {
                lock();
                s_cur_idx = i;
                unlock();
                s_conn_idx = i;
                s_next_roam = now;   /* re-evaluate priority soon */
            }
        } else {
            s_next_scan = now;
        }
        break;

    case EV_SCAN_REQ:
        s_scan_pending = true;
        break;

    case EV_FORCE:
        s_force_idx = e->arg;
        break;
    }
}

static void step_search(int64_t now)
{
    if (now < s_next_scan) return;
    if (netlist_count() == 0) {
        s_next_scan = now + 15000;
        return;
    }
    do_scan();
    int rec = -1;
    int idx = pick(now, &rec, -1, false);
    if (idx < 0) idx = pick(now, &rec, -1, true);
    if (idx >= 0) {
        start_connect(idx, rec, now);
    } else {
        /* phone hotspots appear a while after the car starts: scan fast at first.
         * Each scan takes the radio off the setup hotspot's channel for ~1.5 s,
         * so while a phone is on it, scan rarely. */
        s_next_scan = now + (portal_busy() ? 30000 : now - s_search_since < 60000 ? 4000 : 15000);
    }
}

static void step_connected(int64_t now)
{
    /* RSSI sampling + internet check share one timer */
    if (now >= s_next_inet) {
        wifi_ap_record_t ap;
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
            lock();
            s_cur_rssi = ap.rssi;
            s_cur_ch = ap.primary;
            unlock();
            s_weak_samples = ap.rssi < g_cfg.min_rssi ? s_weak_samples + 1 : 0;
        }
        if (s_weak_samples >= WEAK_SAMPLES_MAX && !s_forced) {
            ESP_LOGW(TAG, "signal too weak (%d dBm), searching", s_cur_rssi);
            disconnect_sync();
            go_search(now);
            return;
        }

        if (g_cfg.inet_check) {
            bool ok = inet_ok();
            int prev = s_online;
            if (ok) {
                s_inet_fails = 0;
                if (s_cur_idx >= 0 && s_cur_idx < NET_MAX) s_rt[s_cur_idx].noinet_until = 0;
                lock();
                s_online = 1;
                unlock();
            } else if (++s_inet_fails >= g_cfg.inet_fail_max) {
                lock();
                s_online = 0;
                unlock();
                if (s_cur_idx >= 0 && s_cur_idx < NET_MAX)
                    s_rt[s_cur_idx].noinet_until = now + (int64_t)g_cfg.noinet_penalty_s * 1000;
                if (!s_forced) {
                    /* only leave if somewhere better exists; no internet beats no network */
                    do_scan();
                    int rec = -1;
                    int j = pick(now, &rec, -1, false);
                    if (j >= 0 && j != s_cur_idx) {
                        ESP_LOGW(TAG, "no internet on \"%s\", switching to #%d", s_cur_ssid, j);
                        disconnect_sync();
                        start_connect(j, rec, now);
                        return;
                    }
                }
            }
            if (prev != s_online) emit_state();
        }
        s_next_inet = now + (int64_t)g_cfg.inet_interval_s * 1000;
    }

    /* Roam up to a higher-priority network once it's reliably there */
    if (!s_forced && s_cur_idx > 0 && now >= s_next_roam && now - s_connected_at >= ROAM_SETTLE_MS) {
        do_scan();
        int best = -1, rec = -1;
        for (int j = 0; j < s_cur_idx; j++) {
            net_t net;
            if (!netlist_get(j, &net)) break;
            if (now < s_rt[j].next_ok || now < s_rt[j].noinet_until) continue;
            int r = best_rec_for(net.ssid);
            if (r >= 0 && s_recs[r].rssi >= g_cfg.roam_rssi) {
                best = j;
                rec = r;
                break;
            }
        }
        if (best >= 0) {
            s_roam_hits = best == s_roam_cand ? s_roam_hits + 1 : 1;
            s_roam_cand = best;
            if (s_roam_hits >= ROAM_CONFIRM_SCANS) {
                ESP_LOGI(TAG, "roaming up to #%d", best);
                disconnect_sync();
                start_connect(best, rec, now);
                return;
            }
            s_next_roam = now + 15000;   /* confirm soon */
        } else {
            s_roam_cand = -1;
            s_roam_hits = 0;
            s_next_roam = now + (int64_t)g_cfg.roam_interval_s * 1000;
        }
    }
}

static void mgr_task(void *arg)
{
    go_search(now_ms());
    for (;;) {
        ev_t e;
        if (xQueueReceive(s_q, &e, pdMS_TO_TICKS(250)) == pdTRUE) handle_event(&e, now_ms());
        int64_t now = now_ms();

        if (s_force_idx >= 0) {
            int idx = s_force_idx;
            s_force_idx = -1;
            if (idx < netlist_count()) {
                if (s_st != ST_SEARCH) disconnect_sync();
                do_scan();
                net_t net;
                netlist_get(idx, &net);
                s_rt[idx].next_ok = 0;
                start_connect(idx, best_rec_for(net.ssid), now);
                lock();
                s_forced = true;
                unlock();
            }
            continue;
        }

        if (s_scan_pending && s_st != ST_CONNECTING) {
            s_scan_pending = false;
            do_scan();
            print_scan();
            continue;
        }

        switch (s_st) {
        case ST_SEARCH:
            step_search(now);
            break;
        case ST_CONNECTING:
            if (now > s_conn_deadline) {
                ESP_LOGW(TAG, "connect timeout");
                disconnect_sync();
                note_failure(s_conn_idx, -1, now);
                go_search(now);
            }
            break;
        case ST_CONNECTED:
            step_connected(now);
            break;
        }
    }
}

void wifi_mgr_start(void)
{
    s_mx = xSemaphoreCreateMutex();
    s_ping_done = xSemaphoreCreateBinary();
    s_q = xQueueCreate(16, sizeof(ev_t));

    s_sta = esp_netif_create_default_wifi_sta();
    carside_init();
    portal_init();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));   /* our own netlist is the source of truth */
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_evt, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, ESP_EVENT_ANY_ID, on_evt, NULL));
    ESP_ERROR_CHECK(esp_wifi_set_mode(carside_uses_ap() ? WIFI_MODE_APSTA : WIFI_MODE_STA));
    carside_configure_wifi();
    portal_configure_wifi();
    ESP_ERROR_CHECK(esp_wifi_start());
    esp_wifi_set_ps(WIFI_PS_NONE);   /* we're a router: latency over power */
    /* Small-antenna boards (S3 Super Mini) lose most uplink frames at the
     * default 20 dBm; 15 dBm delivered 100% (tx_power setting, 0 = default). */
    if (g_cfg.tx_power) esp_wifi_set_max_tx_power((int8_t)g_cfg.tx_power);
    esp_log_level_set("wifi", ESP_LOG_WARN);

    xTaskCreate(mgr_task, "wifimgr", 6144, NULL, 5, NULL);
    portal_start();
}
