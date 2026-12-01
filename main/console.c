#include <string.h>
#include <stdlib.h>
#include <ctype.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#else
#include "driver/uart.h"
#endif
#include <stdarg.h>
#include <sys/reent.h>
#include "freertos/semphr.h"
#include "freertos/ringbuf.h"
#include "esp_log.h"
#include "lwip/sockets.h"
#include "lwip/stats.h"
#include "lwip/memp.h"
#include "esp_system.h"
#include "esp_wifi.h"
#if CONFIG_SOC_USB_OTG_SUPPORTED
#include "soc/rtc_cntl_reg.h"
#include "tinyusb.h"
#include "usb_asix.h"
#endif

#define CONSOLE_TCP_PORT 2323
#include "console.h"
#include "netlist.h"
#include "settings.h"
#include "wifi_mgr.h"
#include "carside.h"
#include "portal.h"
#include "util.h"

#define LINE_MAX_LEN 256
#define ARGV_MAX     8

static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    c = tolower((unsigned char)c);
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

/* Splits in place. Quoted args may contain spaces and escapes. */
static int tokenize(char *p, char **argv, int max)
{
    int n = 0;
    while (*p && n < max) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        if (*p == '"') {
            char *o = ++p;
            argv[n++] = o;
            while (*p && *p != '"') {
                if (*p == '\\' && p[1]) {
                    p++;
                    switch (*p) {
                    case 'n': *o++ = '\n'; p++; break;
                    case 't': *o++ = '\t'; p++; break;
                    case 'x':
                        if (hexval(p[1]) >= 0 && hexval(p[2]) >= 0) {
                            *o++ = (char)(hexval(p[1]) * 16 + hexval(p[2]));
                            p += 3;
                        } else {
                            *o++ = *p++;
                        }
                        break;
                    default: *o++ = *p++; break;
                    }
                } else {
                    *o++ = *p++;
                }
            }
            if (*p == '"') p++;
            *o = 0;
        } else {
            argv[n++] = p;
            while (*p && *p != ' ' && *p != '\t') p++;
            if (*p) *p++ = 0;
        }
    }
    return n;
}

static void reply_err(const char *cmd, const char *err)
{
    out_lock();
    printf("@{\"cmd\":");
    json_str(stdout, cmd);
    printf(",\"ok\":false,\"err\":");
    json_str(stdout, err);
    printf("}\n");
    out_unlock();
}

static void reply_ok(const char *cmd)
{
    out_lock();
    printf("@{\"cmd\":\"%s\",\"ok\":true}\n", cmd);
    out_unlock();
}

static bool parse_idx(const char *s, int *out)
{
    char *end;
    long v = strtol(s, &end, 10);
    if (!*s || *end || v < 0 || v >= NET_MAX) return false;
    *out = (int)v;
    return true;
}

static void cmd_list(void)
{
    out_lock();
    printf("@{\"cmd\":\"list\",\"ok\":true,\"nets\":[");
    int n = netlist_count();
    for (int i = 0; i < n; i++) {
        net_t net;
        if (!netlist_get(i, &net)) break;
        printf("%s{\"i\":%d,\"ssid\":", i ? "," : "", i);
        json_str(stdout, net.ssid);
        /* passwords are write-only over the protocol */
        printf(",\"open\":%s,\"hidden\":%s,\"trusted\":%s}", net.pass[0] ? "false" : "true",
               net.hidden ? "true" : "false", net.trusted ? "true" : "false");
    }
    printf("]}\n");
    out_unlock();
}

static void dispatch(int argc, char **argv)
{
    const char *c = argv[0];

    if (!strcmp(c, "help")) {
        out_lock();
        printf("@{\"cmd\":\"help\",\"ok\":true,\"cmds\":[\"version\",\"status\",\"list\",\"scan\",\"get\","
               "\"add\",\"del\",\"move\",\"clear\",\"connect\",\"trust\",\"set\",\"reboot\",\"factory\","
               "\"setup\",\"flashmode\",\"usbstat\"]}\n");
        out_unlock();
    } else if (!strcmp(c, "version")) {
        out_lock();
        printf("@{\"cmd\":\"version\",\"ok\":true,\"fw\":\"%s\",\"target\":\"%s\",\"idf\":\"%s\"}\n",
               IRIS_VERSION, CONFIG_IDF_TARGET, esp_get_idf_version());
        out_unlock();
    } else if (!strcmp(c, "status")) {
        out_lock();
        printf("@{\"cmd\":\"status\",\"ok\":true,");
        wifi_mgr_status_json(stdout);
        printf("}\n");
        out_unlock();
    } else if (!strcmp(c, "list")) {
        cmd_list();
    } else if (!strcmp(c, "scan")) {
        wifi_mgr_request_scan();   /* reply comes from the manager task */
    } else if (!strcmp(c, "get")) {
        out_lock();
        printf("@{\"cmd\":\"get\",\"ok\":true,\"settings\":");
        settings_print_json(stdout);
        printf("}\n");
        out_unlock();
    } else if (!strcmp(c, "add")) {
        if (argc < 2) return reply_err(c, "usage: add \"ssid\" [\"pass\"] [hidden]");
        net_t n = {0};
        size_t sl = strlen(argv[1]);
        if (sl < 1 || sl > 32) return reply_err(c, "ssid must be 1..32 bytes");
        strcpy(n.ssid, argv[1]);
        int a = 2;
        if (argc > a && strcmp(argv[a], "hidden") != 0) {
            size_t pl = strlen(argv[a]);
            if (pl != 0 && (pl < 8 || pl > 64)) return reply_err(c, "password must be empty or 8..64");
            strcpy(n.pass, argv[a]);
            a++;
        }
        if (argc > a && !strcmp(argv[a], "hidden")) n.hidden = 1;
        int idx;
        esp_err_t e = netlist_add(&n, &idx);
        if (e == ESP_ERR_NO_MEM) return reply_err(c, "list full");
        if (e != ESP_OK) return reply_err(c, "nvs write failed");
        out_lock();
        printf("@{\"cmd\":\"add\",\"ok\":true,\"i\":%d}\n", idx);
        out_unlock();
        wifi_mgr_kick();
    } else if (!strcmp(c, "del")) {
        int i;
        if (argc < 2 || !parse_idx(argv[1], &i)) return reply_err(c, "usage: del <index>");
        if (netlist_del(i) != ESP_OK) return reply_err(c, "no such index");
        reply_ok(c);
        wifi_mgr_kick();
    } else if (!strcmp(c, "move")) {
        int f, t;
        if (argc < 3 || !parse_idx(argv[1], &f) || !parse_idx(argv[2], &t))
            return reply_err(c, "usage: move <from> <to>");
        if (netlist_move(f, t) != ESP_OK) return reply_err(c, "no such index");
        reply_ok(c);
        wifi_mgr_kick();
    } else if (!strcmp(c, "clear")) {
        netlist_clear();
        reply_ok(c);
        wifi_mgr_kick();
    } else if (!strcmp(c, "trust")) {
        int i;
        if (argc < 3 || !parse_idx(argv[1], &i) || i >= netlist_count() ||
            (strcmp(argv[2], "0") && strcmp(argv[2], "1")))
            return reply_err(c, "usage: trust <index> 0|1");
        if (netlist_set_trusted(i, argv[2][0] == '1') != ESP_OK) return reply_err(c, "save failed");
        carside_fwd_refresh();
        out_lock();
        printf("@{\"cmd\":\"trust\",\"ok\":true,");
        carside_fwd_json(stdout);
        printf("}\n");
        out_unlock();
    } else if (!strcmp(c, "connect")) {
        int i;
        if (argc < 2 || !parse_idx(argv[1], &i) || i >= netlist_count())
            return reply_err(c, "usage: connect <index>");
        reply_ok(c);
        wifi_mgr_force(i);
    } else if (!strcmp(c, "set")) {
        if (argc < 3) return reply_err(c, "usage: set <key> <value>");
        char err[64];
        bool reboot;
        if (!settings_set(argv[1], argv[2], &reboot, err, sizeof(err))) return reply_err(c, err);
        out_lock();
        printf("@{\"cmd\":\"set\",\"ok\":true,\"reboot\":%s}\n", reboot ? "true" : "false");
        out_unlock();
        wifi_mgr_kick();
    } else if (!strcmp(c, "setup")) {
        /* setup on|off: setup hotspot on for 15 min, or closed now */
        if (argc < 2 || (strcmp(argv[1], "on") && strcmp(argv[1], "off")))
            return reply_err(c, "usage: setup on|off");
        portal_force(strcmp(argv[1], "on") ? 0 : 900);
        reply_ok(c);
    } else if (!strcmp(c, "reboot")) {
        reply_ok(c);
        vTaskDelay(pdMS_TO_TICKS(100));
        esp_restart();
    } else if (!strcmp(c, "flashmode")) {
        /* Reboot into the ROM download mode on the native USB port, so a PC can
         * flash without the BOOT button even while the port is the AX88772. */
#if CONFIG_IDF_TARGET_ESP32S3
        reply_ok(c);
        vTaskDelay(pdMS_TO_TICKS(200));
        tinyusb_driver_uninstall();
        REG_WRITE(RTC_CNTL_OPTION1_REG, RTC_CNTL_FORCE_DOWNLOAD_BOOT);
        esp_restart();
#else
        reply_err(c, "S3 only; use the BOOT button / esptool auto-reset");
#endif
    } else if (!strcmp(c, "usbstat")) {
#if CONFIG_SOC_USB_OTG_SUPPORTED
        asix_stats_t st;
        asix_get_stats(&st);
        out_lock();
        printf("@{\"cmd\":\"usbstat\",\"ok\":true,\"ready\":%s,\"rx\":%lu,\"rx_bad\":%lu,"
               "\"tx\":%lu,\"tx_drop\":%lu,\"ctrl_unknown\":%lu,\"ip_drop\":%lu,\"rx_cut\":%lu}\n",
               asix_host_ready() ? "true" : "false", (unsigned long)st.rx_frames,
               (unsigned long)st.rx_bad, (unsigned long)st.tx_frames, (unsigned long)st.tx_drops,
               (unsigned long)st.ctrl_unknown, (unsigned long)carside_rx_drops(),
               (unsigned long)st.rx_cut);
        out_unlock();
#else
        reply_err(c, "no USB device on this chip");
#endif
    } else if (!strcmp(c, "usbreqs")) {
#if CONFIG_SOC_USB_OTG_SUPPORTED
        static asix_req_t h[96];
        uint32_t n = asix_history(h, 96);
        out_lock();
        printf("@{\"cmd\":\"usbreqs\",\"ok\":true,\"reqs\":[");
        for (uint32_t i = 0; i < n; i++) {
            printf("%s[%lu,%u,%u,%u,%u,%u,\"%02x%02x%02x%02x%02x%02x%02x%02x\"]", i ? "," : "",
                   (unsigned long)h[i].ms, h[i].type, h[i].req, h[i].val, h[i].idx, h[i].len,
                   h[i].data[0], h[i].data[1], h[i].data[2], h[i].data[3],
                   h[i].data[4], h[i].data[5], h[i].data[6], h[i].data[7]);
        }
        printf("]}\n");
        out_unlock();
#else
        reply_err(c, "no USB device on this chip");
#endif
    } else if (!strcmp(c, "usbraw")) {
#if CONFIG_SOC_USB_OTG_SUPPORTED
        /* usbraw <i>: capture i (raw bytes + the OUT transfer log), one per call */
        uint32_t i = argc > 1 ? (uint32_t)atoi(argv[1]) : 0;
        const uint8_t *d;
        uint32_t st, n = asix_raw_capture(i, &d);
        const uint32_t *xo;
        const uint16_t *xlen;
        if (!n || !asix_xfer_log(i, &st, &xo, &xlen)) return reply_err(c, "no such capture");
        out_lock();
        printf("@{\"cmd\":\"usbraw\",\"ok\":true,\"i\":%lu,\"raw\":\"", (unsigned long)i);
        for (uint32_t k = 0; k < n; k++) printf("%02x", d[k]);
        printf("\",\"xfers\":[");
        for (uint32_t k = 0; k < 64; k++)
            printf("%s[%ld,%u]", k ? "," : "", (long)(int32_t)(xo[k] - st), xlen[k]);
        printf("]}\n");
        out_unlock();
#else
        reply_err(c, "no USB device on this chip");
#endif
    } else if (!strcmp(c, "netstat")) {
#if LWIP_STATS
        out_lock();
        printf("@{\"cmd\":\"netstat\",\"ok\":true,"
               "\"link\":{\"xmit\":%u,\"recv\":%u,\"drop\":%u,\"memerr\":%u,\"err\":%u},"
               "\"ip\":{\"xmit\":%u,\"recv\":%u,\"fw\":%u,\"drop\":%u,\"err\":%u,\"memerr\":%u,\"rterr\":%u,\"proterr\":%u}"
               "}\n",
               (unsigned)lwip_stats.link.xmit, (unsigned)lwip_stats.link.recv, (unsigned)lwip_stats.link.drop,
               (unsigned)lwip_stats.link.memerr, (unsigned)lwip_stats.link.err,
               (unsigned)lwip_stats.ip.xmit, (unsigned)lwip_stats.ip.recv, (unsigned)lwip_stats.ip.fw,
               (unsigned)lwip_stats.ip.drop, (unsigned)lwip_stats.ip.err, (unsigned)lwip_stats.ip.memerr,
               (unsigned)lwip_stats.ip.rterr, (unsigned)lwip_stats.ip.proterr);
        out_unlock();
#else
        reply_err(c, "built without CONFIG_LWIP_STATS");
#endif
    } else if (!strcmp(c, "txpower")) {
        /* txpower [quarter-dBm 8..84]: runtime only (not saved), for antenna tests */
        if (argc > 1) {
            int q = atoi(argv[1]);
            if (q < 8 || q > 84) return reply_err(c, "txpower is 8..84 (quarter dBm)");
            esp_err_t e = esp_wifi_set_max_tx_power((int8_t)q);
            if (e != ESP_OK) return reply_err(c, esp_err_to_name(e));
        }
        int8_t cur = 0;
        esp_wifi_get_max_tx_power(&cur);
        out_lock();
        printf("@{\"cmd\":\"txpower\",\"ok\":true,\"qdbm\":%d}\n", cur);
        out_unlock();
    } else if (!strcmp(c, "factory")) {
        netlist_clear();
        settings_reset();
        reply_ok(c);
        vTaskDelay(pdMS_TO_TICKS(100));
        esp_restart();
    } else {
        reply_err(c, "unknown command (try help)");
    }
}

/* ------------------------------------------------------------------ transports
 *
 * Output: stdout is replaced by a FILE that fans out to
 *   - the local console (UART0 / USB-Serial/JTAG), unless the USB port is the
 *     AX88772 (then the local console is gone), and
 *   - a ring buffer drained by a task into the connected TCP client.
 * The ring buffer keeps socket calls out of whatever task logged (lwIP's own
 * thread logs too, and a send() from there would deadlock).
 *
 * Input: one parser per source; commands run under one lock.
 */

typedef struct {
    char line[LINE_MAX_LEN];
    size_t len;
    bool overflow;
} linebuf_t;

static SemaphoreHandle_t s_cmd_lock;
static FILE *s_orig_out;
static FILE *s_out;
static bool s_local_out = true;
static RingbufHandle_t s_net_rb;
static volatile int s_client = -1;

static void feed(linebuf_t *lb, uint8_t ch)
{
    if (ch == '\r' || ch == '\n') {
        if (lb->len == 0) return;
        lb->line[lb->len] = 0;
        xSemaphoreTake(s_cmd_lock, portMAX_DELAY);
        if (lb->overflow) {
            reply_err("?", "line too long");
        } else {
            char *argv[ARGV_MAX];
            int argc = tokenize(lb->line, argv, ARGV_MAX);
            if (argc > 0) dispatch(argc, argv);
        }
        xSemaphoreGive(s_cmd_lock);
        lb->len = 0;
        lb->overflow = false;
    } else if (lb->len < LINE_MAX_LEN - 1) {
        lb->line[lb->len++] = (char)ch;
    } else {
        lb->overflow = true;
    }
}

static int out_write(void *cookie, const char *buf, int n)
{
    (void)cookie;
    if (s_local_out && s_orig_out) {
        fwrite(buf, 1, n, s_orig_out);
        fflush(s_orig_out);
    }
    if (s_net_rb && s_client >= 0) xRingbufferSend(s_net_rb, buf, n, 0);   /* drop if full */
    return n;
}

static int log_vprintf(const char *fmt, va_list ap)
{
    return vfprintf(s_out, fmt, ap);
}

void console_early_init(bool local_console)
{
    s_cmd_lock = xSemaphoreCreateMutex();
    s_local_out = local_console;
    s_net_rb = xRingbufferCreate(16384, RINGBUF_TYPE_BYTEBUF);
    s_orig_out = stdout;
    s_out = fwopen(NULL, out_write);
    setvbuf(s_out, NULL, _IOLBF, 256);
    /* New tasks copy the global stdout; this task needs its own set too. */
    _GLOBAL_REENT->_stdout = s_out;
    stdout = s_out;
    esp_log_set_vprintf(log_vprintf);
}

/* ---- local console ---- */

static int console_read(uint8_t *ch)
{
#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
    return usb_serial_jtag_read_bytes(ch, 1, portMAX_DELAY);
#else
    return uart_read_bytes(UART_NUM_0, ch, 1, portMAX_DELAY);
#endif
}

static void local_task(void *arg)
{
    static linebuf_t lb;
    for (;;) {
        uint8_t ch;
        if (console_read(&ch) == 1) feed(&lb, ch);
    }
}

/* ---- TCP console ---- */

static void net_tx_task(void *arg)
{
    for (;;) {
        size_t n;
        char *p = xRingbufferReceiveUpTo(s_net_rb, &n, portMAX_DELAY, 1024);
        if (!p) continue;
        int c = s_client;
        if (c >= 0) send(c, p, n, 0);
        vRingbufferReturnItem(s_net_rb, p);
    }
}

/* The console can add networks, factory-reset and force flashmode, so by
 * default only the car side may use it: the head unit (or a laptop on the
 * USB link) is trusted anyway, the upstream Wi-Fi (a shared hotspot, a home
 * LAN) is not. `set console_lan 1` opens it to the upstream side as well. */
static bool peer_allowed(const struct sockaddr_in *peer)
{
    if (g_cfg.console_lan) return true;
    uint32_t ip = peer->sin_addr.s_addr;
    if (ip == htonl(INADDR_LOOPBACK)) return true;
    uint32_t car = inet_addr(g_cfg.car_ip), mask = inet_addr(g_cfg.car_mask);
    return (ip & mask) == (car & mask);
}

static void net_rx_task(void *arg)
{
    int ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    int one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(CONSOLE_TCP_PORT),
                             .sin_addr.s_addr = htonl(INADDR_ANY) };
    if (bind(ls, (struct sockaddr *)&a, sizeof(a)) != 0 || listen(ls, 1) != 0) {
        ESP_LOGE("console", "tcp console: bind/listen failed");
        vTaskDelete(NULL);
    }
    ESP_LOGI("console", "tcp console on port %d", CONSOLE_TCP_PORT);
    static linebuf_t lb;
    for (;;) {
        struct sockaddr_in peer;
        socklen_t plen = sizeof(peer);
        int c = accept(ls, (struct sockaddr *)&peer, &plen);
        if (c < 0) continue;
        if (!peer_allowed(&peer)) {
            close(c);
            continue;
        }
        setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        setsockopt(c, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
        int idle = 10, intvl = 5, cnt = 3;
        setsockopt(c, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
        setsockopt(c, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof(intvl));
        setsockopt(c, IPPROTO_TCP, TCP_KEEPCNT, &cnt, sizeof(cnt));
        struct timeval tv = { .tv_sec = 5 };
        setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        s_client = c;
        lb.len = 0;
        lb.overflow = false;
        out_lock();
        printf("@{\"evt\":\"hello\",\"fw\":\"%s\",\"target\":\"%s\"}\n", IRIS_VERSION, CONFIG_IDF_TARGET);
        out_unlock();
        uint8_t buf[128];
        int n;
        while ((n = recv(c, buf, sizeof(buf), 0)) > 0) {
            for (int i = 0; i < n; i++) feed(&lb, buf[i]);
        }
        s_client = -1;
        close(c);
    }
}

void console_start(void)
{
    if (s_local_out) {
#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
        usb_serial_jtag_driver_config_t cfg = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
        cfg.rx_buffer_size = 1024;
        cfg.tx_buffer_size = 1024;
        ESP_ERROR_CHECK(usb_serial_jtag_driver_install(&cfg));
        usb_serial_jtag_vfs_use_driver();   /* local output goes through the driver too */
#else
        ESP_ERROR_CHECK(uart_driver_install(UART_NUM_0, 1024, 0, 0, NULL, 0));
#endif
        xTaskCreate(local_task, "console", 4096, NULL, 4, NULL);
    }
    xTaskCreate(net_tx_task, "con_tx", 3072, NULL, 3, NULL);
    xTaskCreate(net_rx_task, "con_rx", 4096, NULL, 4, NULL);
}
