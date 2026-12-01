#pragma once

/*
 * Line protocol on the local console (UART0 115200 8N1, or the S3's USB-Serial/JTAG)
 * and on TCP port 2323 (one client at a time; on the S3 in usb_eth mode, TCP only). One command per line; arguments are
 * bare words or "quoted strings" with \" \\ \n \t \xHH escapes.
 * Every reply is one line starting with '@' followed by JSON:
 *   @{"cmd":"<name>","ok":true,...}   or   @{"cmd":"<name>","ok":false,"err":"..."}
 * Unsolicited events: @{"evt":"state",...}
 * Lines without '@' are ESP-IDF log output and can be ignored by tools.
 *
 *   help | version | status | list | scan | get
 *   add "<ssid>" ["<pass>"] [hidden]   append (or update if the SSID exists)
 *   del <i> | move <from> <to> | clear
 *   connect <i>                        force this network until it drops
 *   trust <i> 0|1                      trusted network: fwd_ports reach the head unit
 *   set <key> <value>                  see settings.h
 *   setup on|off                       setup hotspot on for 15 min / closed now
 *   reboot | factory                   factory = wipe list + settings
 *   flashmode                          S3: reboot into ROM download mode (USB)
 *   usbstat                            AX88772 emulation counters
 */
#include <stdbool.h>
/* First thing in app_main: redirect stdout/logs. local_console=false when the
 * local console's port is unusable (S3 USB taken by the AX88772). */
void console_early_init(bool local_console);
void console_start(void);
