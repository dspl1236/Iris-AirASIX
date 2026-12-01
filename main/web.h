#pragma once

/*
 * Admin web page on port 80: login (default Iris/Iris), status, saved
 * networks (add/scan/priority/trust), settings, reboot. Reachable from the
 * setup hotspot, the car side, and a trusted upstream network (or any
 * upstream network with console_lan 1); refused elsewhere.
 */
void web_start(void);
/* Log everybody out (login changed). */
void web_drop_sessions(void);
