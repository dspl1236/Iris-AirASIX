#include "sdkconfig.h"
#if CONFIG_SOC_USB_OTG_SUPPORTED

#include <string.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/message_buffer.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "tinyusb.h"
#include "device/usbd_pvt.h"
#include "usb_asix.h"

static const char *TAG = "asix";

/* ------------------------------------------------------------ descriptors */

#define EP_INT   0x81
#define EP_IN    0x82
#define EP_OUT   0x03
#define FS_MPS   64

static const tusb_desc_device_t s_dev_desc = {
    .bLength = sizeof(tusb_desc_device_t),
    .bDescriptorType = TUSB_DESC_DEVICE,
    .bcdUSB = 0x0200,
    .bDeviceClass = 0xff,
    .bDeviceSubClass = 0xff,
    .bDeviceProtocol = 0x00,
    .bMaxPacketSize0 = CFG_TUD_ENDPOINT0_SIZE,
    .idVendor = 0x0b95,
    .idProduct = 0x7720,
    .bcdDevice = 0x0001,
    .iManufacturer = 1,
    .iProduct = 2,
    .iSerialNumber = 3,
    .bNumConfigurations = 1,
};

#define CFG_LEN (9 + 9 + 3 * 7)
static const uint8_t s_cfg_desc[CFG_LEN] = {
    /* configuration: 1 interface, bus powered, 200 mA */
    9, TUSB_DESC_CONFIGURATION, CFG_LEN, 0, 1, 1, 0, 0x80, 100,
    /* interface 0: vendor specific, 3 endpoints (as the real AX88772) */
    9, TUSB_DESC_INTERFACE, 0, 0, 3, 0xff, 0xff, 0x00, 0,
    /* interrupt IN: 8-byte link status */
    7, TUSB_DESC_ENDPOINT, EP_INT, TUSB_XFER_INTERRUPT, 8, 0, 11,
    /* bulk IN: frames to the host */
    7, TUSB_DESC_ENDPOINT, EP_IN, TUSB_XFER_BULK, FS_MPS, 0, 0,
    /* bulk OUT: frames from the host */
    7, TUSB_DESC_ENDPOINT, EP_OUT, TUSB_XFER_BULK, FS_MPS, 0, 0,
};

static char s_serial[13];
static const char *s_strings[] = {
    (const char[]){0x09, 0x04},   /* English (US) */
    "Haus of Dub",
    "Iris-AirASIX",
    s_serial,
};

/* ------------------------------------------------------------ chip state */

static void hist_add(uint8_t type, uint8_t req, uint16_t val, uint16_t idx, uint16_t len, const uint8_t *data);

static uint8_t  s_node_id[6];
static uint16_t s_rx_ctl;          /* 0x80 = SO: receiver on */
static uint16_t s_medium = 0x0336; /* FD | AC | RFC | TFC | PS | RE */
static uint8_t  s_gpio;
static uint8_t  s_monitor;
static uint8_t  s_ipg[3] = {0x15, 0x0c, 0x12};   /* IPG0, IPG1, IPG2 (read back as written) */
static uint16_t s_mii[32];
#define PHY_ADDR 0x10

static asix_rx_cb_t s_rx_cb;
static volatile bool s_mounted;
static asix_stats_t s_stats;

static void phy_reset(void)
{
    memset(s_mii, 0, sizeof(s_mii));
    s_mii[0] = 0x3100;   /* BMCR: 100 Mb/s, autoneg on, full duplex */
    s_mii[1] = 0x786d;   /* BMSR: 10/100 caps, autoneg done, link up */
    s_mii[2] = 0x003b;   /* PHYID1 (ASIX OUI) */
    s_mii[3] = 0x18f1;   /* PHYID2: no specific PHY driver → generic */
    s_mii[4] = 0x05e1;   /* ANAR: 10/100 HD/FD + pause */
    s_mii[5] = 0xc5e1;   /* ANLPAR: partner same, ack */
    s_mii[6] = 0x0001;   /* ANER: partner autoneg able */
}

/* ------------------------------------------------------------ TX to host */

typedef struct {
    uint16_t len;           /* bytes in data incl. 4-byte header */
    uint8_t data[];
} txbuf_t;

static QueueHandle_t s_txq;

/* OUT path (host to device): ISR -> message buffer -> rx_task. */
#define OUT_MB_SIZE 12288
/* Each message: 1 flag byte (bit0 = last packet of a USB transfer) + payload. */
#define OUT_MSG_MAX (1 + FS_MPS)
#define OUT_MB_NEED (OUT_MSG_MAX + sizeof(size_t))
static MessageBufferHandle_t s_out_mb;
static volatile bool s_out_parked;    /* ISR stopped re-arming: buffer was full */
/* Every host driver seen accepts 2 KB per transfer (QNX: 2048 buffer; Linux
 * 2048; Windows asks for 4 KB via RX_CTL MFB), so pack records up to 2 KB. */
#define IN_MAX 2048
static uint8_t s_in_buf[IN_MAX] __attribute__((aligned(4)));
static txbuf_t *s_pending;   /* dequeued but did not fit the last transfer */
static volatile bool s_need_zlp;
static uint8_t s_int_buf[8] __attribute__((aligned(4)));

/* Threading: every IN and interrupt transfer is started from the TinyUSB task.
 * Completions are taken in xfer_isr (which then owns nothing: busy/claimed are
 * already clear) and turned into a deferred call. Starting transfers from other
 * tasks raced with TinyUSB's own busy/claimed bookkeeping on the other core and
 * could wedge the IN endpoint (seen as a stalled download, tx_drop climbing). */
static void kick_in(void);
static void send_link_status(void);
static void kick_cb(void *arg) { (void)arg; kick_in(); }
static void int_cb(void *arg) { (void)arg; send_link_status(); kick_in(); }

static void kick_in(void)
{
    for (;;) {
        if (!s_mounted) return;
        if (!usbd_edpt_claim(0, EP_IN)) return;     /* busy: xfer_cb will kick again */
        if (s_need_zlp) {
            s_need_zlp = false;
            usbd_edpt_xfer(0, EP_IN, NULL, 0, false);
            return;
        }
        uint16_t n = 0;
        txbuf_t *t;
        for (;;) {
            if (s_pending) { t = s_pending; s_pending = NULL; }
            else if (xQueueReceive(s_txq, &t, 0) != pdTRUE) break;
            uint16_t rec = (t->len + 1) & ~1;   /* records start on even offsets */
            if (n + rec > IN_MAX) { s_pending = t; break; }
            memcpy(s_in_buf + n, t->data, t->len);
            if (rec != t->len) s_in_buf[n + t->len] = 0;
            n += rec;
            free(t);
        }
        if (n) {
            /* A transfer that fills whole packets must end with a ZLP. */
            s_need_zlp = (n % FS_MPS) == 0;
            usbd_edpt_xfer(0, EP_IN, s_in_buf, n, false);
            return;
        }
        usbd_edpt_release(0, EP_IN);
        /* A frame may have been queued while we held the claim. */
        if (!s_pending && uxQueueMessagesWaiting(s_txq) == 0) return;
    }
}

bool asix_host_ready(void)
{
    return s_mounted && (s_rx_ctl & 0x80);
}

bool asix_send(const void *frame, uint16_t len)
{
    if (!asix_host_ready() || len < 14 || len > 1514) {
        s_stats.tx_drops++;
        return false;
    }
    txbuf_t *t = malloc(sizeof(txbuf_t) + len + 4);
    if (!t) { s_stats.tx_drops++; return false; }
    t->len = len + 4;
    t->data[0] = len & 0xff;
    t->data[1] = len >> 8;
    t->data[2] = ~len & 0xff;
    t->data[3] = (~len >> 8) & 0xff;
    memcpy(t->data + 4, frame, len);
    if (xQueueSend(s_txq, &t, 0) != pdTRUE) {
        free(t);
        s_stats.tx_drops++;
        return false;
    }
    s_stats.tx_frames++;
    usbd_defer_func(kick_cb, NULL, false);
    return true;
}

static void send_link_status(void)
{
    if (!s_mounted || !usbd_edpt_claim(0, EP_INT)) return;
    memset(s_int_buf, 0, sizeof(s_int_buf));
    s_int_buf[0] = 0xa1;
    s_int_buf[2] = 0x01;   /* PPLS: primary PHY link up */
    usbd_edpt_xfer(0, EP_INT, s_int_buf, sizeof(s_int_buf), false);
}

/* ------------------------------------------------------------ RX from host */

/* The host sends [len][~len][frame] records, possibly packed, possibly split
 * across packets, with no ZLP. Linux may add a 0xffff0000 pad word; Windows
 * pads odd-length frames with one byte. Parse as a byte stream.
 *
 * Packets are taken one 64-byte transfer at a time (a bigger transfer would
 * stall on a record that ends on a packet boundary, since hosts send no ZLP).
 * To keep the endpoint busy, the transfer is re-armed from the ISR and the
 * bytes go through a stream buffer to the parser task. */
static bool s_after_odd;              /* last frame had odd length: a pad byte may follow */

/* Raw capture of the bytes before an unexplained resync (bring-up aid). */
#define RAW_N 2048
static uint8_t s_raw[RAW_N];
static uint32_t s_rx_total;           /* bytes stored into s_raw so far */
static uint32_t s_parse_pos;          /* stream offset of the next byte to parse */
static uint32_t s_hdr_pos[4];         /* stream offsets of the last accepted headers */
#define CAP_N 4
#define CAP_LEN 1024
static uint8_t s_cap[CAP_N][CAP_LEN + 16];
static uint32_t s_cap_n;
#define XL_N 64
static volatile uint32_t s_xl_off[XL_N];   /* stream offset where this transfer's bytes start */
static volatile uint16_t s_xl_len[XL_N];
static volatile uint32_t s_xl_n, s_isr_total;
static uint32_t s_cap_xl_off[CAP_N][XL_N];
static uint16_t s_cap_xl_len[CAP_N][XL_N];
static uint32_t s_cap_start[CAP_N];
static uint8_t s_out_pkt[FS_MPS] __attribute__((aligned(4)));
static uint8_t s_hdr[4];
static uint8_t s_hdr_n;
static uint8_t s_frame[1518];
static uint16_t s_frame_len, s_frame_n, s_last_frame_len;

static void rx_bytes(const uint8_t *p, uint32_t n)
{
    for (uint32_t k = 0; k < n; k++) s_raw[(s_rx_total + k) % RAW_N] = p[k];
    s_rx_total += n;
    while (n) {
        if (s_frame_len == 0) {
            s_hdr[s_hdr_n++] = *p++;
            n--;
            s_parse_pos++;
            if (s_hdr_n < 4) continue;
            uint16_t a = s_hdr[0] | s_hdr[1] << 8, b = s_hdr[2] | s_hdr[3] << 8;
            if (a == 0x0000 && b == 0xffff) { s_hdr_n = 0; continue; }   /* Linux pad word */
            /* Length is 11 bits: the top 5 bits of a real header are always 0.
             * (Without that check, Windows' odd-frame pad byte plus the first
             * 3 bytes of the real header can pass as a bogus header.) */
            if ((a ^ b) == 0xffff && (a & 0xf800) == 0 && a >= 14 && a <= sizeof(s_frame)) {
                s_frame_len = a;
                s_frame_n = 0;
                s_hdr_n = 0;
                s_after_odd = false;
                memmove(s_hdr_pos, s_hdr_pos + 1, 3 * sizeof(uint32_t));
                s_hdr_pos[3] = s_parse_pos - 4;
            } else if (s_after_odd) {
                /* Windows' even-padding byte after an odd frame: expected. */
                s_after_odd = false;
                memmove(s_hdr, s_hdr + 1, 3);
                s_hdr_n = 3;
            } else {
                /* Resync: drop one byte. Keep the raw bytes of the first few. */
                if (s_cap_n < CAP_N && (s_stats.rx_bad == 0 || s_last_frame_len)) {
                    /* window: 960 bytes before the failing header's first byte, 64 after */
                    uint32_t fail = s_parse_pos - 4, start = fail - 960;
                    for (int k = 0; k < CAP_LEN; k++) {
                        uint32_t at = start + k;
                        s_cap[s_cap_n][k] = (at < s_rx_total && s_rx_total - at <= RAW_N) ? s_raw[at % RAW_N] : 0xEE;
                    }
                    s_cap_start[s_cap_n] = start;
                    for (int k = 0; k < XL_N; k++) {
                        uint32_t j = (s_xl_n + k) % XL_N;   /* oldest first */
                        s_cap_xl_off[s_cap_n][k] = s_xl_off[j];
                        s_cap_xl_len[s_cap_n][k] = s_xl_len[j];
                    }
                    /* trailer: offsets of the last 4 headers relative to the window start (signed) */
                    for (int k = 0; k < 4; k++) {
                        int32_t rel = (int32_t)(s_hdr_pos[k] - start);
                        memcpy(&s_cap[s_cap_n][CAP_LEN + 4 * k], &rel, 4);
                    }
                    hist_add(0xBB, 0, s_last_frame_len, (uint16_t)s_cap_n, 4, s_hdr);
                    s_cap_n++;
                    s_last_frame_len = 0;   /* one capture per burst */
                }
                s_stats.rx_bad++;
                memmove(s_hdr, s_hdr + 1, 3);
                s_hdr_n = 3;
            }
            continue;
        }
        uint32_t take = s_frame_len - s_frame_n;
        if (take > n) take = n;
        memcpy(s_frame + s_frame_n, p, take);
        s_frame_n += take;
        s_parse_pos += take;
        p += take;
        n -= take;
        if (s_frame_n == s_frame_len) {
            s_stats.rx_frames++;
            if (s_rx_cb) s_rx_cb(s_frame, s_frame_len);
            s_last_frame_len = s_frame_len;
            s_after_odd = s_frame_len & 1;
            s_frame_len = 0;
        }
    }
}

static void arm_out(void)
{
    if (s_mounted && usbd_edpt_claim(0, EP_OUT)) {
        usbd_edpt_xfer(0, EP_OUT, s_out_pkt, sizeof(s_out_pkt), false);
    }
}

/* ------------------------------------------------------------ class driver */

static void drv_init(void) {}
static bool drv_deinit(void) { return true; }

static void drv_reset(uint8_t rhport)
{
    (void)rhport;
    hist_add(0xEE, 0, 0, 0, 0, NULL);   /* 0xEE: bus reset */
    s_mounted = false;
    s_need_zlp = false;
    s_hdr_n = 0;
    s_frame_len = 0;
    s_after_odd = false;
    s_out_parked = false;
    s_rx_ctl = 0;
    txbuf_t *t;
    while (s_txq && xQueueReceive(s_txq, &t, 0) == pdTRUE) free(t);
    free(s_pending);
    s_pending = NULL;
}

static uint16_t drv_open(uint8_t rhport, tusb_desc_interface_t const *itf, uint16_t max_len)
{
    TU_VERIFY(itf->bInterfaceClass == 0xff && itf->bInterfaceNumber == 0, 0);
    uint16_t len = sizeof(tusb_desc_interface_t);
    uint8_t const *p = tu_desc_next(itf);
    for (int i = 0; i < itf->bNumEndpoints && len < max_len; ) {
        if (tu_desc_type(p) == TUSB_DESC_ENDPOINT) {
            TU_ASSERT(usbd_edpt_open(rhport, (tusb_desc_endpoint_t const *)p), 0);
            i++;
        }
        len += tu_desc_len(p);
        p = tu_desc_next(p);
    }
    s_mounted = true;
    hist_add(0xCF, 0, 0, 0, 0, NULL);   /* 0xCF: configured */
    arm_out();
    send_link_status();
    return len;
}

static bool drv_xfer_isr(uint8_t rhport, uint8_t ep, xfer_result_t res, uint32_t n)
{
    if (ep == EP_IN) {
        usbd_defer_func(kick_cb, NULL, true);
        return true;
    }
    if (ep == EP_INT) {
        /* Re-arm "link up" for the next poll; also a periodic kick for IN, in
         * case a deferred kick was dropped on a full event queue. */
        usbd_defer_func(int_cb, NULL, true);
        return true;
    }
    if (ep != EP_OUT) return false;
    BaseType_t woken = pdFALSE;
    if (res == XFER_RESULT_SUCCESS) {
        /* A short packet (or ZLP) ends the host's transfer: every known host
         * driver submits whole frames per transfer, so it is a frame boundary. */
        static uint8_t msg[OUT_MSG_MAX];
        msg[0] = n < FS_MPS ? 1 : 0;
        memcpy(msg + 1, s_out_pkt, n);
        size_t sent = xMessageBufferSendFromISR(s_out_mb, msg, n + 1, &woken);
        sent = sent ? sent - 1 : 0;
        uint32_t i = s_xl_n++ % XL_N;
        s_xl_off[i] = s_isr_total;
        s_xl_len[i] = (uint16_t)(n | (sent != n ? 0x8000 : 0));   /* 0x8000: stream buffer overflow */
        s_isr_total += n;
    } else {
        uint32_t i = s_xl_n++ % XL_N;
        s_xl_off[i] = s_isr_total;
        s_xl_len[i] = 0x4000 | (res & 0xff);   /* 0x4000: failed transfer */
    }
    if (s_mounted && xMessageBufferSpacesAvailable(s_out_mb) >= OUT_MB_NEED) {
        usbd_edpt_xfer(rhport, EP_OUT, s_out_pkt, sizeof(s_out_pkt), true);
    } else {
        s_out_parked = true;   /* NAK the host until the parser catches up */
    }
    portYIELD_FROM_ISR(woken);
    return true;
}

/* End of a host transfer: the parser must be between records. If it is not,
 * the record in progress is damaged (or a false header was taken): drop it
 * and start clean with the next transfer instead of scanning through data. */
static void rx_transfer_end(void)
{
    if (s_frame_len == 0 && (s_hdr_n == 0 || (s_hdr_n == 1 && s_after_odd))) {
        s_hdr_n = 0;          /* (a lone byte after an odd frame is Windows' pad) */
        s_after_odd = false;
        return;
    }
    s_stats.rx_cut++;
    hist_add(0xCC, 0, s_frame_len, s_frame_n, s_hdr_n, s_hdr);
    s_frame_len = 0;
    s_hdr_n = 0;
    s_after_odd = false;
}

static void rx_task(void *arg)
{
    static uint8_t buf[OUT_MSG_MAX];
    for (;;) {
        size_t n = xMessageBufferReceive(s_out_mb, buf, sizeof(buf), portMAX_DELAY);
        if (n) {
            rx_bytes(buf + 1, n - 1);
            if (buf[0] & 1) rx_transfer_end();
        }
        if (s_out_parked && xMessageBufferSpacesAvailable(s_out_mb) >= OUT_MB_NEED) {
            s_out_parked = false;
            arm_out();
        }
    }
}

static bool drv_xfer_cb(uint8_t rhport, uint8_t ep, xfer_result_t res, uint32_t n)
{
    (void)rhport;
    if (ep == EP_OUT) {
        if (res == XFER_RESULT_SUCCESS) rx_bytes(s_out_pkt, n);
        arm_out();
    } else if (ep == EP_IN) {
        kick_in();
    } else if (ep == EP_INT) {
        /* Re-arm so the host always gets "link up" when it polls. */
        send_link_status();
    }
    return true;
}

static bool drv_ctrl_cb(uint8_t rhport, uint8_t stage, tusb_control_request_t const *req)
{
    (void)rhport; (void)stage; (void)req;
    return false;   /* no class/interface requests: everything is vendor-to-device */
}

static const usbd_class_driver_t s_driver = {
    .name = "AX88772",
    .init = drv_init,
    .deinit = drv_deinit,
    .reset = drv_reset,
    .open = drv_open,
    .control_xfer_cb = drv_ctrl_cb,
    .xfer_cb = drv_xfer_cb,
    .xfer_isr = drv_xfer_isr,
    .sof = NULL,
};

usbd_class_driver_t const *usbd_app_driver_get_cb(uint8_t *count)
{
    *count = 1;
    return &s_driver;
}

/* ------------------------------------------------------------ vendor commands */

static uint8_t s_ctrl[64] __attribute__((aligned(4)));

/* History of the last requests, for bring-up against new host drivers. */
#define HIST_N 96
static asix_req_t s_hist[HIST_N];
static uint32_t s_hist_n;

static void hist_add(uint8_t type, uint8_t req, uint16_t val, uint16_t idx, uint16_t len, const uint8_t *data)
{
    asix_req_t *h = &s_hist[s_hist_n++ % HIST_N];
    h->ms = (uint32_t)(esp_timer_get_time() / 1000);
    h->type = type; h->req = req; h->val = val; h->idx = idx; h->len = len;
    memset(h->data, 0, sizeof(h->data));
    if (data) memcpy(h->data, data, len < sizeof(h->data) ? len : sizeof(h->data));
}

uint32_t asix_history(asix_req_t *out, uint32_t max)
{
    uint32_t n = s_hist_n < HIST_N ? s_hist_n : HIST_N;
    if (n > max) n = max;
    uint32_t start = s_hist_n - n;
    for (uint32_t i = 0; i < n; i++) out[i] = s_hist[(start + i) % HIST_N];
    return n;
}
static uint64_t s_unknown_seen;    /* one log line per unknown request */

static void eeprom_word(uint16_t w, uint8_t out[2])
{
    out[0] = out[1] = 0;
    if (w >= 4 && w <= 6) {           /* node ID, as the Linux FLAG_EEPROM_MAC path reads it */
        out[0] = s_node_id[(w - 4) * 2];
        out[1] = s_node_id[(w - 4) * 2 + 1];
    }
}

/* Finish a host-to-device request. If the host sent a data stage, it must be
 * read before the status stage: acking straight away leaves those bytes NAKed
 * until the host times out. The PCM 3.1 devn-asix sends WRITE_IPG (0x12) with
 * 3 data bytes (Windows/Linux send none), and its ax_io marks the whole device
 * dead on one failed transfer: no RX_CTL, MII or bulk URBs ever follow. */
static bool ack(uint8_t rhport, tusb_control_request_t const *req)
{
    if (req->bmRequestType_bit.direction == TUSB_DIR_OUT && req->wLength)
        return tud_control_xfer(rhport, req, s_ctrl,
                                req->wLength > sizeof(s_ctrl) ? sizeof(s_ctrl) : req->wLength);
    return tud_control_status(rhport, req);
}

static bool reply(uint8_t rhport, tusb_control_request_t const *req, uint16_t n)
{
    if (n > req->wLength) n = req->wLength;
    return tud_control_xfer(rhport, req, s_ctrl, n);
}

bool tud_vendor_control_xfer_cb(uint8_t rhport, uint8_t stage, tusb_control_request_t const *req)
{
    const bool in = req->bmRequestType_bit.direction == TUSB_DIR_IN;
    const uint16_t val = req->wValue, idx = req->wIndex;

    if (stage == CONTROL_STAGE_SETUP) hist_add(req->bmRequestType, req->bRequest, val, idx, req->wLength, NULL);
    if (stage == CONTROL_STAGE_DATA && !in) {
        hist_add(0xDA, req->bRequest, val, idx, req->wLength, s_ctrl);   /* 0xDA: data stage */
        /* Data for a host-to-device write has arrived in s_ctrl. */
        switch (req->bRequest) {
        case 0x14: memcpy(s_node_id, s_ctrl, 6); break;                       /* WRITE_NODE_ID */
        case 0x08:                                                             /* WRITE_MII_REG */
            if ((val & 0x1f) == PHY_ADDR && idx < 32) {
                uint16_t v = s_ctrl[0] | s_ctrl[1] << 8;
                if (idx == 0) v = (v & ~(0x8000 | 0x0200)) | 0x2100;   /* self-clear reset/restart-AN; stay 100/FD */
                if (idx != 1 && idx != 2 && idx != 3) s_mii[idx] = v;
            }
            break;
        default: break;   /* multicast filter (0x16), EEPROM writes ... ignored */
        }
        return true;
    }
    if (stage != CONTROL_STAGE_SETUP) return true;

    if (in) {
        memset(s_ctrl, 0, sizeof(s_ctrl));
        switch (req->bRequest) {
        case 0x07: {                                                   /* READ_MII_REG */
            uint16_t v = ((val & 0x1f) == PHY_ADDR && idx < 32) ? s_mii[idx] : 0xffff;
            s_ctrl[0] = v; s_ctrl[1] = v >> 8;
            return reply(rhport, req, 2);
        }
        case 0x09: s_ctrl[0] = 0x01; return reply(rhport, req, 1);    /* STATMNGSTS: host owns MII */
        case 0x0b: eeprom_word(val, s_ctrl); return reply(rhport, req, 2);   /* READ_EEPROM */
        case 0x0f: s_ctrl[0] = s_rx_ctl; s_ctrl[1] = s_rx_ctl >> 8; return reply(rhport, req, 2);
        case 0x11: memcpy(s_ctrl, s_ipg, 3); return reply(rhport, req, 3);   /* READ_IPG */
        case 0x13: memcpy(s_ctrl, s_node_id, 6); return reply(rhport, req, 6);   /* READ_NODE_ID */
        case 0x19: s_ctrl[0] = 0xe0; s_ctrl[1] = PHY_ADDR; return reply(rhport, req, 2);  /* PHY IDs */
        case 0x1a: s_ctrl[0] = s_medium; s_ctrl[1] = s_medium >> 8; return reply(rhport, req, 2);
        case 0x1c: s_ctrl[0] = s_monitor; return reply(rhport, req, 1);
        case 0x1e: s_ctrl[0] = s_gpio; return reply(rhport, req, 1);
        case 0x21: s_ctrl[0] = 0x01; return reply(rhport, req, 1);    /* SW PHY status: internal */
        default:
            break;
        }
    } else {
        switch (req->bRequest) {
        case 0x10:                                                     /* WRITE_RX_CTL */
            if ((val & 0x80) && !(s_rx_ctl & 0x80)) ESP_LOGI(TAG, "host receiver on (rx_ctl 0x%04x)", val);
            s_rx_ctl = val;
            return ack(rhport, req);
        case 0x1b: s_medium = val; return ack(rhport, req);           /* WRITE_MEDIUM_MODE */
        case 0x1d: s_monitor = val; return ack(rhport, req);
        case 0x1f: s_gpio = val; return ack(rhport, req);
        case 0x20:                                                     /* SW_RESET */
            if (val & 0x40) phy_reset();
            return ack(rhport, req);
        case 0x12:                                                     /* WRITE_IPG: val=IPG0|IPG1<<8, idx=IPG2 */
            s_ipg[0] = val & 0xff; s_ipg[1] = val >> 8; s_ipg[2] = idx & 0xff;
            return ack(rhport, req);
        case 0x06: case 0x0a: case 0x0d: case 0x0e:                    /* SW/HW MII, EEPROM wr en/dis */
        case 0x22:                                                     /* SW_PHY_SELECT */
            return ack(rhport, req);
        case 0x08: case 0x0c: case 0x14: case 0x16:                    /* writes with a data stage */
            if (req->wLength == 0) return ack(rhport, req);
            return tud_control_xfer(rhport, req, s_ctrl,
                                    req->wLength > sizeof(s_ctrl) ? sizeof(s_ctrl) : req->wLength);
        default:
            break;
        }
    }

    /* Unknown: log once, then behave like a register that reads 0 / ignores writes. */
    s_stats.ctrl_unknown++;
    if (req->bRequest < 64 && !(s_unknown_seen & (1ULL << req->bRequest))) {
        s_unknown_seen |= 1ULL << req->bRequest;
        ESP_LOGW(TAG, "unknown vendor req 0x%02x %s val 0x%04x idx 0x%04x len %u",
                 req->bRequest, in ? "IN" : "OUT", val, idx, req->wLength);
    }
    if (in) return reply(rhport, req, req->wLength > sizeof(s_ctrl) ? sizeof(s_ctrl) : req->wLength);
    if (req->wLength) return tud_control_xfer(rhport, req, s_ctrl,
                                              req->wLength > sizeof(s_ctrl) ? sizeof(s_ctrl) : req->wLength);
    return ack(rhport, req);
}

/* ------------------------------------------------------------ start */

uint32_t asix_xfer_log(uint32_t i, uint32_t *start, const uint32_t **off, const uint16_t **len)
{
    if (i >= s_cap_n) return 0;
    *start = s_cap_start[i];
    *off = s_cap_xl_off[i];
    *len = s_cap_xl_len[i];
    return XL_N;
}

uint32_t asix_raw_capture(uint32_t i, const uint8_t **out)
{
    if (i >= s_cap_n) return 0;
    *out = s_cap[i];
    return CAP_LEN + 16;
}

void asix_get_stats(asix_stats_t *s)
{
    *s = s_stats;
}

esp_err_t asix_start(const uint8_t host_mac[6], asix_rx_cb_t rx)
{
    memcpy(s_node_id, host_mac, 6);
    snprintf(s_serial, sizeof(s_serial), "%02X%02X%02X%02X%02X%02X",
             host_mac[0], host_mac[1], host_mac[2], host_mac[3], host_mac[4], host_mac[5]);
    s_rx_cb = rx;
    phy_reset();
    s_txq = xQueueCreate(64, sizeof(txbuf_t *));
    s_out_mb = xMessageBufferCreate(OUT_MB_SIZE);
    if (!s_txq || !s_out_mb) return ESP_ERR_NO_MEM;
    xTaskCreate(rx_task, "asix_rx", 4096, NULL, 6, NULL);

    const tinyusb_config_t cfg = {
        .device_descriptor = &s_dev_desc,
        .string_descriptor = s_strings,
        .string_descriptor_count = sizeof(s_strings) / sizeof(s_strings[0]),
        .external_phy = false,
        .configuration_descriptor = s_cfg_desc,
        .self_powered = false,
    };
    esp_err_t e = tinyusb_driver_install(&cfg);
    ESP_LOGI(TAG, "AX88772 0b95:7720 on USB: %s", esp_err_to_name(e));
    return e;
}

#endif /* CONFIG_SOC_USB_OTG_SUPPORTED */
