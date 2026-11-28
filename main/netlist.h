#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

/* Ordered list of known networks. Index 0 = highest priority. */

#define NET_MAX 16

typedef struct {
    char ssid[33];
    char pass[65];
    uint8_t hidden;
} net_t;

void netlist_load(void);
int netlist_count(void);
bool netlist_get(int i, net_t *out);
int netlist_find(const char *ssid);
/* Same SSID already present -> password/hidden updated in place, priority kept. */
esp_err_t netlist_add(const net_t *n, int *index_out);
esp_err_t netlist_del(int i);
esp_err_t netlist_move(int from, int to);
esp_err_t netlist_clear(void);
