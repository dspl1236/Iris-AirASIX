#pragma once

/*
 * Line protocol on UART0 (115200 8N1). One command per line; arguments are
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
 *   set <key> <value>                  see settings.h
 *   reboot | factory                   factory = wipe list + settings
 */
void console_start(void);
