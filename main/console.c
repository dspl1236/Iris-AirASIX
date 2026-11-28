#include <string.h>
#include <stdlib.h>
#include <ctype.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/uart.h"
#include "esp_system.h"
#include "console.h"
#include "netlist.h"
#include "settings.h"
#include "wifi_mgr.h"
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
        printf(",\"open\":%s,\"hidden\":%s}", net.pass[0] ? "false" : "true",
               net.hidden ? "true" : "false");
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
               "\"add\",\"del\",\"move\",\"clear\",\"connect\",\"set\",\"reboot\",\"factory\"]}\n");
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
    } else if (!strcmp(c, "reboot")) {
        reply_ok(c);
        vTaskDelay(pdMS_TO_TICKS(100));
        esp_restart();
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

static void console_task(void *arg)
{
    static char line[LINE_MAX_LEN];
    size_t len = 0;
    bool overflow = false;
    for (;;) {
        uint8_t ch;
        if (uart_read_bytes(UART_NUM_0, &ch, 1, portMAX_DELAY) != 1) continue;
        if (ch == '\r' || ch == '\n') {
            if (len == 0) continue;
            line[len] = 0;
            if (overflow) {
                reply_err("?", "line too long");
            } else {
                char *argv[ARGV_MAX];
                int argc = tokenize(line, argv, ARGV_MAX);
                if (argc > 0) dispatch(argc, argv);
            }
            len = 0;
            overflow = false;
        } else if (len < LINE_MAX_LEN - 1) {
            line[len++] = (char)ch;
        } else {
            overflow = true;
        }
    }
}

void console_start(void)
{
    ESP_ERROR_CHECK(uart_driver_install(UART_NUM_0, 1024, 0, 0, NULL, 0));
    xTaskCreate(console_task, "console", 4096, NULL, 4, NULL);
}
