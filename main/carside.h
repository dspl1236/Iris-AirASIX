#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

/*
 * The "car side": the network the head unit sees.
 *  - ESP32-S3 (product): emulated AX88772 USB Ethernet (usb_asix.c).
 *  - Classic ESP32 bench: a SoftAP that a laptop/phone joins in place of the car.
 * Either way it gets a fixed subnet + DHCP + DNS, and is NATed out the Wi-Fi STA.
 */

/* Before esp_wifi_init: create netifs. */
void carside_init(void);
/* True when the car side is the emulated USB adapter (the USB console is gone). */
bool carside_uses_usb(void);
/* True when the Wi-Fi driver must run in APSTA mode. */
bool carside_uses_ap(void);
/* After esp_wifi_set_mode, before esp_wifi_start. */
void carside_configure_wifi(void);
/* WIFI_EVENT_AP_START handler. */
void carside_on_ap_start(void);
/* Number of clients currently on the car side (-1 = unknown). */
int carside_client_count(void);
/* Port forwards to the head unit: on only while the upstream network is
 * saved as trusted. Re-evaluated on IP/connection changes and setting edits. */
void carside_fwd_refresh(void);
/* Parse "23,21": true if valid (up to out_max ports; out may be NULL). */
bool carside_parse_ports(const char *s, uint16_t *out, int *n_out);
/* JSON fragment: "fwd":{"on":true,"ip":"...","ports":[23]} */
void carside_fwd_json(FILE *f);
/* Frames from the car the IP stack refused (queue full / no memory). */
#include <stdint.h>
uint32_t carside_rx_drops(void);
