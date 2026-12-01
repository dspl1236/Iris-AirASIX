#include <string.h>
#include "netlist.h"
#include "nvs.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char *TAG = "netlist";
static const char *NS = "iris";

#define NETLIST_VERSION 2

/* v1 entries had no trusted flag. */
typedef struct {
    char ssid[33];
    char pass[65];
    uint8_t hidden;
} net_v1_t;
typedef struct {
    uint16_t version;
    uint16_t count;
    net_v1_t nets[NET_MAX];
} store_v1_t;

typedef struct {
    uint16_t version;
    uint16_t count;
    net_t nets[NET_MAX];
} store_t;

static store_t s;
static SemaphoreHandle_t s_mx;

static void lock(void) { xSemaphoreTake(s_mx, portMAX_DELAY); }
static void unlock(void) { xSemaphoreGive(s_mx); }

static esp_err_t save_locked(void)
{
    nvs_handle_t h;
    esp_err_t e = nvs_open(NS, NVS_READWRITE, &h);
    if (e != ESP_OK) return e;
    e = nvs_set_blob(h, "nets", &s, sizeof(s));
    if (e == ESP_OK) e = nvs_commit(h);
    nvs_close(h);
    return e;
}

void netlist_load(void)
{
    s_mx = xSemaphoreCreateMutex();
    memset(&s, 0, sizeof(s));
    s.version = NETLIST_VERSION;
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) return;
    static store_t tmp;   /* static: 1.6 KB */
    size_t len = sizeof(tmp);
    if (nvs_get_blob(h, "nets", &tmp, &len) == ESP_OK) {
        if (len == sizeof(store_t) && tmp.version == NETLIST_VERSION && tmp.count <= NET_MAX) {
            s = tmp;
        } else if (len == sizeof(store_v1_t) && tmp.version == 1 && tmp.count <= NET_MAX) {
            const store_v1_t *o = (const store_v1_t *)&tmp;
            s.count = o->count;
            for (int i = 0; i < o->count; i++) {
                memcpy(s.nets[i].ssid, o->nets[i].ssid, sizeof(s.nets[i].ssid));
                memcpy(s.nets[i].pass, o->nets[i].pass, sizeof(s.nets[i].pass));
                s.nets[i].hidden = o->nets[i].hidden;
            }
            ESP_LOGI(TAG, "network list migrated from v1");
        }
    }
    nvs_close(h);
    ESP_LOGI(TAG, "%u known network(s)", s.count);
}

int netlist_count(void)
{
    lock();
    int n = s.count;
    unlock();
    return n;
}

bool netlist_get(int i, net_t *out)
{
    bool ok = false;
    lock();
    if (i >= 0 && i < s.count) {
        *out = s.nets[i];
        ok = true;
    }
    unlock();
    return ok;
}

static int find_locked(const char *ssid)
{
    for (int i = 0; i < s.count; i++)
        if (strcmp(s.nets[i].ssid, ssid) == 0) return i;
    return -1;
}

int netlist_find(const char *ssid)
{
    lock();
    int i = find_locked(ssid);
    unlock();
    return i;
}

esp_err_t netlist_add(const net_t *n, int *index_out)
{
    esp_err_t e;
    lock();
    int i = find_locked(n->ssid);
    if (i < 0) {
        if (s.count >= NET_MAX) {
            unlock();
            return ESP_ERR_NO_MEM;
        }
        i = s.count++;
        s.nets[i] = *n;
    } else {
        uint8_t trusted = s.nets[i].trusted;   /* re-adding (new password) keeps trust */
        s.nets[i] = *n;
        s.nets[i].trusted = trusted;
    }
    e = save_locked();
    unlock();
    if (index_out) *index_out = i;
    return e;
}

esp_err_t netlist_del(int i)
{
    esp_err_t e;
    lock();
    if (i < 0 || i >= s.count) {
        unlock();
        return ESP_ERR_INVALID_ARG;
    }
    memmove(&s.nets[i], &s.nets[i + 1], (s.count - i - 1) * sizeof(net_t));
    s.count--;
    memset(&s.nets[s.count], 0, sizeof(net_t));
    e = save_locked();
    unlock();
    return e;
}

esp_err_t netlist_move(int from, int to)
{
    esp_err_t e;
    lock();
    if (from < 0 || from >= s.count || to < 0 || to >= s.count) {
        unlock();
        return ESP_ERR_INVALID_ARG;
    }
    net_t tmp = s.nets[from];
    if (from < to)
        memmove(&s.nets[from], &s.nets[from + 1], (to - from) * sizeof(net_t));
    else if (from > to)
        memmove(&s.nets[to + 1], &s.nets[to], (from - to) * sizeof(net_t));
    s.nets[to] = tmp;
    e = save_locked();
    unlock();
    return e;
}

esp_err_t netlist_clear(void)
{
    esp_err_t e;
    lock();
    memset(s.nets, 0, sizeof(s.nets));
    s.count = 0;
    e = save_locked();
    unlock();
    return e;
}

esp_err_t netlist_set_trusted(int i, bool trusted)
{
    esp_err_t e;
    lock();
    if (i < 0 || i >= s.count) {
        unlock();
        return ESP_ERR_INVALID_ARG;
    }
    s.nets[i].trusted = trusted ? 1 : 0;
    e = save_locked();
    unlock();
    return e;
}

bool netlist_is_trusted(const char *ssid)
{
    lock();
    int i = find_locked(ssid);
    bool t = i >= 0 && s.nets[i].trusted;
    unlock();
    return t;
}
