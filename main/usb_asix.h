#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

/*
 * Emulated ASIX AX88772 USB 2.0 Fast Ethernet adapter (0b95:7720), full speed.
 * Spec: D:\PCM\ghidra_out_asix\asix772_emulation_spec.md (QNX devn-asix) plus the
 * Linux asix driver. The host's stock AX88772 driver binds to it unmodified.
 *
 * Frames are plain Ethernet frames (no FCS) up to 1514 bytes. The USB side adds
 * and strips the 4-byte AX88772 length header.
 */

/* Called from the TinyUSB task with one complete frame from the host. */
typedef void (*asix_rx_cb_t)(const uint8_t *frame, uint16_t len);

/* host_mac: the MAC the host's NIC reports (READ_NODE_ID). Takes over the USB PHY. */
esp_err_t asix_start(const uint8_t host_mac[6], asix_rx_cb_t rx);

/* Queue one frame to the host. Copies; returns false if dropped (host not ready/queue full). */
bool asix_send(const void *frame, uint16_t len);

/* Host has configured the device and enabled its receiver. */
bool asix_host_ready(void);

typedef struct {
    uint32_t rx_frames, rx_bad, tx_frames, tx_drops, ctrl_unknown;
    uint32_t rx_cut;   /* records cut short at a transfer boundary (dropped) */
} asix_stats_t;
void asix_get_stats(asix_stats_t *s);

/* Recent control requests (bmRequestType in type; 0xDA = OUT data stage,
 * 0xEE = bus reset, 0xCF = configured). Oldest first. */
typedef struct {
    uint32_t ms;
    uint8_t type, req;
    uint16_t val, idx, len;
    uint8_t data[8];
} asix_req_t;
uint32_t asix_history(asix_req_t *out, uint32_t max);

/* Raw OUT bytes leading up to the i-th unexplained resync (bring-up aid). */
uint32_t asix_raw_capture(uint32_t i, const uint8_t **out);
uint32_t asix_xfer_log(uint32_t i, uint32_t *start, const uint32_t **off, const uint16_t **len);
