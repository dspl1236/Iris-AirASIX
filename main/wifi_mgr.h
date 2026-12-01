#pragma once
#include <stdio.h>

/*
 * Wi-Fi client manager: connects to the highest-priority visible network from
 * the netlist, reconnects with backoff, roams up to a higher-priority network
 * when one appears (with hysteresis), and drops a network that has no internet
 * when an alternative exists.
 */

void wifi_mgr_start(void);
void wifi_mgr_kick(void);          /* netlist/settings changed */
void wifi_mgr_request_scan(void);  /* mgr prints an @{"cmd":"scan"...} response */
void wifi_mgr_force(int idx);      /* connect to entry idx now; no roaming until it drops */
void wifi_mgr_status_json(FILE *f);
/* JSON fragment "age":s,"aps":[...] from the last scan (any scan, ours or requested). */
void wifi_mgr_scan_json(FILE *f);
/* How long the manager has been searching without a connection (0 = connected/connecting). */
#include <stdint.h>
int64_t wifi_mgr_search_ms(void);
