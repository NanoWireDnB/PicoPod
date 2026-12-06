// iAP over USB HID transport. Framing rules ported from oandrew/ipod (MIT):
// hid/hid.go (Encoder/Decoder), packet.go (PacketReader/Writer), crc.go (Checksum).
// Difference: IN reports are chosen among IN reports of the descriptor only (the Go
// encoder can pick OUT report ids for frames > 62 bytes with its default table).

#include "iap_link.h"

#include <string.h>

#include "log/flashlog.h"
#include "usb/usb_desc.h"
#include "usb/usb_dev.h"

#define TX_QUEUE_SIZE 4096u

static iap_link_packet_cb_t packet_cb;

static uint8_t rx_frame[IAP_MAX_PACKET + 8];
static uint16_t rx_len;
static bool rx_in_frame;

// TX: queue of encoded packets, each stored as [u16 len][bytes]
static uint8_t tx_queue[TX_QUEUE_SIZE];
static uint32_t tx_head, tx_tail;    // byte offsets, linear buffer compacted on drain
static uint16_t tx_cur_off;         // offset inside the current packet being sent
static uint8_t report_buf[1024];

uint8_t iap_checksum(const uint8_t *data, uint32_t len) {
    uint8_t sum = 0;
    while (len--) sum = (uint8_t)(sum + *data++);
    return (uint8_t)(-sum);
}

uint16_t iap_build_packet(uint8_t *out, uint16_t out_size, const uint8_t *payload, uint16_t len) {
    uint16_t hdr = (len > 255) ? 4 : 2;
    if (len == 0 || (uint32_t)hdr + len + 1 > out_size) return 0;
    out[0] = 0x55;
    if (len > 255) {
        out[1] = 0x00;
        out[2] = (uint8_t)(len >> 8);
        out[3] = (uint8_t)len;
    } else {
        out[1] = (uint8_t)len;
    }
    memcpy(out + hdr, payload, len);
    out[hdr + len] = iap_checksum(out + 1, (uint32_t)(hdr - 1 + len));
    return (uint16_t)(hdr + len + 1);
}

void iap_link_init(iap_link_packet_cb_t cb) {
    packet_cb = cb;
    iap_link_reset();
}

void iap_link_reset(void) {
    rx_len = 0;
    rx_in_frame = false;
    tx_head = tx_tail = 0;
    tx_cur_off = 0;
}

// Splits a complete frame into packets (packet.go PacketReader: search 0x55, parse, verify).
static void parse_frame(const uint8_t *f, uint16_t len) {
    uint16_t i = 0;
    while (i < len) {
        if (f[i] != 0x55) { i++; continue; }
        uint16_t p = (uint16_t)(i + 1);
        if (p + 2 > len) break;
        uint16_t pay_off, pay_len;
        if (f[p] == 0x00) {
            if (p + 3 > len) break;
            pay_off = 3;
            pay_len = (uint16_t)((f[p + 1] << 8) | f[p + 2]);
        } else {
            pay_off = 1;
            pay_len = f[p];
        }
        uint32_t pkt_len = (uint32_t)pay_off + pay_len + 1;
        if (p + pkt_len > len) {
            uint8_t code = IAP_ERR_FRAMING;
            flashlog_write2(PLOG_IAP_ERR, &code, 1, f + i, len - i);
            return;
        }
        if (iap_checksum(f + p, pkt_len - 1) != f[p + pkt_len - 1]) {
            uint8_t code = IAP_ERR_CHECKSUM;
            flashlog_write2(PLOG_IAP_ERR, &code, 1, f + i, (uint32_t)pkt_len + 1);
            i = (uint16_t)(p + pkt_len);
            continue;
        }
        if (packet_cb && pay_len > 0) packet_cb(f + p + pay_off, pay_len);
        i = (uint16_t)(p + pkt_len);
    }
}

void iap_link_on_report(const uint8_t *data, uint16_t len) {
    if (len < 2) {
        uint8_t code = IAP_ERR_SHORT;
        flashlog_write2(PLOG_IAP_ERR, &code, 1, data, len);
        return;
    }
    const hid_report_def_t *def = usb_desc_find_report(data[0]);
    if (!def) {
        uint8_t code = IAP_ERR_REPORT_ID;
        flashlog_write2(PLOG_IAP_ERR, &code, 1, data, len);
        return;
    }
    uint8_t lc = data[1];
    uint16_t n = (uint16_t)(len - 2);
    if (def->len >= 1 && n > def->len - 1) n = (uint16_t)(def->len - 1);
    const uint8_t *payload = data + 2;

    if (lc == 0x00 || lc == 0x02) { rx_len = 0; rx_in_frame = true; }   // new frame
    if (!rx_in_frame) {
        uint8_t code = IAP_ERR_FRAMING;
        flashlog_write2(PLOG_IAP_ERR, &code, 1, data, len);
        return;
    }
    if (rx_len + n > sizeof rx_frame) {
        uint8_t code = IAP_ERR_FRAMING;
        flashlog_write2(PLOG_IAP_ERR, &code, 1, data, len);
        rx_in_frame = false;
        return;
    }
    memcpy(rx_frame + rx_len, payload, n);
    rx_len = (uint16_t)(rx_len + n);

    if (lc == 0x00 || lc == 0x01) {        // frame complete
        rx_in_frame = false;
        parse_frame(rx_frame, rx_len);
        rx_len = 0;
    }
}

bool iap_link_send(const uint8_t *payload, uint16_t len) {
    // static: core 1 stack budget, see send_cmd() in iap.c. Core 1 only, not called from an IRQ.
    static uint8_t pkt[IAP_MAX_PACKET + 8];
    uint16_t n = iap_build_packet(pkt, sizeof pkt, payload, len);
    if (tx_tail > 0 && tx_head + 2u + n > TX_QUEUE_SIZE) {   // compact (keeps partial packet offset)
        memmove(tx_queue, tx_queue + tx_tail, tx_head - tx_tail);
        tx_head -= tx_tail;
        tx_tail = 0;
    }
    if (n == 0 || tx_head + 2u + n > TX_QUEUE_SIZE) {
        uint8_t code = IAP_ERR_TX_OVERFLOW;
        flashlog_write2(PLOG_IAP_ERR, &code, 1, payload, len);
        return false;
    }
    tx_queue[tx_head] = (uint8_t)n;
    tx_queue[tx_head + 1] = (uint8_t)(n >> 8);
    memcpy(&tx_queue[tx_head + 2], pkt, n);
    tx_head += 2u + n;
    iap_link_pump();
    return true;
}

uint32_t iap_link_tx_queued(void) { return tx_head - tx_tail; }

void iap_link_pump(void) {
    while (tx_tail < tx_head && usb_dev_hid_ready()) {
        uint16_t pkt_len = (uint16_t)(tx_queue[tx_tail] | (tx_queue[tx_tail + 1] << 8));
        const uint8_t *pkt = &tx_queue[tx_tail + 2];
        uint16_t left = (uint16_t)(pkt_len - tx_cur_off);

        const hid_report_def_t *def = usb_desc_pick_in_report(left);
        if (!def || def->len < 2) return;
        uint16_t max_payload = (uint16_t)(def->len - 1);
        uint16_t chunk = left > max_payload ? max_payload : left;
        uint8_t lc;
        if (left > max_payload) lc = (tx_cur_off == 0) ? 0x02 : 0x03;
        else lc = (tx_cur_off == 0) ? 0x00 : 0x01;

        uint16_t report_len = (uint16_t)(1 + def->len);
        if (report_len > sizeof report_buf) return;
        memset(report_buf, 0, report_len);
        report_buf[0] = def->id;
        report_buf[1] = lc;
        memcpy(&report_buf[2], pkt + tx_cur_off, chunk);
        if (!usb_dev_hid_send(report_buf, report_len)) return;

        struct __attribute__((packed)) { uint8_t id, lc; uint16_t len; } h = { def->id, lc, chunk };
        flashlog_write(PLOG_HID_IN, &h, sizeof h);

        tx_cur_off = (uint16_t)(tx_cur_off + chunk);
        if (tx_cur_off >= pkt_len) {
            tx_tail += 2u + pkt_len;
            tx_cur_off = 0;
            if (tx_tail == tx_head) tx_tail = tx_head = 0;
        }
    }
}
