#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stddef.h>
#include "esp_err.h"

#define SETTINGS_VERSION 6

typedef struct {
    uint16_t version;
    int8_t   min_rssi;          /* ignore APs weaker than this (dBm) */
    int8_t   roam_rssi;         /* a higher-priority AP must be at least this strong to switch */
    uint16_t roam_interval_s;   /* background scan period while on a lower-priority network */
    uint8_t  inet_check;        /* 1 = ping inet_target to verify real internet */
    uint16_t inet_interval_s;
    uint8_t  inet_fail_max;     /* consecutive failed checks before "no internet" */
    uint16_t noinet_penalty_s;  /* how long a no-internet network is skipped */
    char     inet_target[16];   /* IPv4 literal */
    char     car_ip[16];        /* ESP address on the car side; also the car's gateway */
    char     car_mask[16];
    char     dns[16];           /* DNS server handed to the car */
    uint8_t  test_ap;           /* classic-ESP32 bench mode: SoftAP stands in for the car */
    char     test_ap_ssid[33];
    char     test_ap_pass[65];
    /* v2 */
    uint8_t  usb_eth;           /* S3: present the AX88772 on USB (the USB console goes away) */
    uint8_t  tx_power;          /* Wi-Fi max TX power, quarter dBm (8..84); 0 = driver default */
    /* v3 */
    uint8_t  console_lan;       /* 1 = TCP console also answers on the upstream Wi-Fi; 0 = car side only */
    /* v4 */
    char     fwd_ports[48];     /* TCP ports forwarded to fwd_host on trusted networks, "23,21"; "" = none */
    char     fwd_host[16];      /* the head unit on the car side (first DHCP lease) */
    /* v5 */
    char     admin_user[17];    /* web admin login (user name is case-insensitive) */
    char     admin_pass[33];
    uint16_t setup_auto_s;      /* >0: setup hotspot also comes up after this long with no saved network found.
                                 * 0 (default since v6) = only when the list is empty or BOOT is pressed,
                                 * so a phone hotspot left off on a trip never opens it. */
    char     setup_pass[65];    /* setup hotspot WPA2 key; "" = open */
} settings_t;

extern settings_t g_cfg;

void settings_load(void);
esp_err_t settings_save(void);
esp_err_t settings_reset(void);
/* Returns true on success; *reboot set if the change only applies after reboot. */
bool settings_set(const char *key, const char *val, bool *reboot, char *err, size_t errlen);
void settings_print_json(FILE *f);
#define ADMIN_DEFAULT_USER "Iris"
#define ADMIN_DEFAULT_PASS "Iris"
/* Still the printed-on-the-label Iris/Iris login. */
bool settings_admin_is_default(void);
