#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

/*
 * Setup hotspot "Iris-Setup-XXXX" (XXXX = end of the MAC) for configuring a
 * dongle from a phone. Captive: its DNS answers every name with its own
 * address and the web server redirects every unknown URL to the admin page,
 * so phones pop the page up on joining ("kiosk").
 *
 * Up when: no networks are saved, or none has been found for setup_auto
 * seconds, or BOOT was pressed (15 min), or `setup on`. Stays up while a phone
 * is on it; goes down a minute after it is no longer wanted and empty.
 * Holding BOOT for 10 s wipes networks + settings (login back to Iris/Iris).
 *
 * Not on a classic ESP32 bench in test_ap mode: there the one SoftAP is the
 * car side, and the admin page is on it at car_ip.
 */

#define SETUP_AP_IP "192.168.4.1"

/* After the STA/carside netifs exist, before esp_wifi_start. */
void portal_init(void);
/* After esp_wifi_set_mode, before esp_wifi_start: loads the hotspot config. */
void portal_configure_wifi(void);
/* After esp_wifi_start: starts the decision task, DNS and the BOOT button. */
void portal_start(void);
/* Force the hotspot on for `secs` (0 = release the force and let it go down). */
void portal_force(int secs);
/* The hotspot is up and someone is connected to it. */
bool portal_busy(void);
/* JSON fragment "setup":{...} */
void portal_json(FILE *f);
/* True if the local address is the setup hotspot's (a request arrived on it). */
bool portal_is_local_addr(uint32_t addr_n);
