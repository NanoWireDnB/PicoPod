// Compact text rendering of log records (subset of tools/plog.py decoding).
#include "eventfmt.h"

#include <stdio.h>
#include <string.h>

const char *eventfmt_type_name(uint8_t type) {
    switch (type) {
        case PLOG_SESSION_START: return "SESSION";
        case PLOG_HEARTBEAT: return "HEARTBEAT";
        case PLOG_MARKER: return "MARKER";
        case PLOG_TEXT: return "TEXT";
        case PLOG_BUTTON: return "BUTTON";
        case PLOG_CONFIG: return "CONFIG";
        case PLOG_USB_BUS_RESET: return "USB_RESET";
        case PLOG_USB_SETUP: return "USB_SETUP";
        case PLOG_USB_SUSPEND: return "USB_SUSPEND";
        case PLOG_USB_RESUME: return "USB_RESUME";
        case PLOG_USB_UNPLUGGED: return "USB_UNPLUG";
        case PLOG_USB_XFER: return "USB_XFER";
        case PLOG_USB_CTRL_OUT: return "USB_CTRL_OUT";
        case PLOG_USB_STALL: return "USB_STALL";
        case PLOG_USB_SET_CONFIG: return "USB_SET_CFG";
        case PLOG_USB_SET_ALT: return "USB_SET_ALT";
        case PLOG_USB_AUDIO_REQ: return "USB_AUDIO_REQ";
        case PLOG_USB_ISO_STATS: return "USB_ISO";
        case PLOG_USB_DESC: return "USB_DESC";
        case PLOG_USB_EP_DATA: return "USB_EP";
        case PLOG_HID_OUT: return "HID_OUT";
        case PLOG_HID_IN: return "HID_IN";
        case PLOG_IAP_RX: return "IAP_RX";
        case PLOG_IAP_TX: return "IAP_TX";
        case PLOG_IAP_ERR: return "IAP_ERR";
        case PLOG_IAP_STATE: return "IAP_STATE";
        case PLOG_PLAYER: return "PLAYER";
        case PLOG_WIFI: return "WIFI";
        default: return "?";
    }
}

static int hex(char *out, int size, const uint8_t *d, uint32_t n, uint32_t max) {
    int w = 0;
    for (uint32_t i = 0; i < n && i < max && w + 3 < size; i++) w += snprintf(out + w, (size_t)(size - w), "%02X ", d[i]);
    if (n > max && w + 4 < size) w += snprintf(out + w, (size_t)(size - w), "...");
    return w;
}

int eventfmt_record(char *out, int size, const plog_hdr_t *h, const uint8_t *p) {
    int w = snprintf(out, (size_t)size, "%5u %10.3f %-13s ", h->seq, h->t_us / 1e6, eventfmt_type_name(h->type));
    if (w < 0 || w >= size) return size - 1;
    char *o = out + w;
    int rem = size - w;
    switch (h->type) {
        case PLOG_TEXT:
        case PLOG_MARKER: {
            uint32_t off = h->type == PLOG_MARKER ? 2 : 0;
            int n = h->len > off ? (int)(h->len - off) : 0;
            if (h->type == PLOG_MARKER && h->len >= 2) w += snprintf(o, (size_t)rem, "#%u ", p[0] | (p[1] << 8));
            if (w >= size) return size - 1;           // truncated: rem would turn negative (huge as size_t)
            o = out + w; rem = size - w;
            w += snprintf(o, (size_t)rem, "%.*s", n, (const char *)p + off);
            break;
        }
        case PLOG_USB_SETUP:
        case PLOG_USB_STALL:
            if (h->len >= 8) {
                w += snprintf(o, (size_t)rem, "bmRT=%02X bReq=%02X wValue=%04X wIndex=%04X wLength=%u",
                              p[0], p[1], p[2] | (p[3] << 8), p[4] | (p[5] << 8), p[6] | (p[7] << 8));
            }
            break;
        case PLOG_IAP_RX:
        case PLOG_IAP_TX:
            if (h->len >= 3) {
                uint8_t lingo = p[1];
                uint16_t cmd = lingo == 4 && h->len >= 4 ? (uint16_t)((p[2] << 8) | p[3]) : p[2];
                uint32_t off = lingo == 4 ? 4 : 3;
                if (p[0] & PLOG_IAP_FLAG_TRX) off += 2;
                w += snprintf(o, (size_t)rem, "L%02X C%04X %s| ", lingo, cmd, (p[0] & PLOG_IAP_FLAG_TRX) ? "trx " : "");
                if (w < size && off < h->len) w += hex(out + w, size - w, p + off, h->len - off, 40);
            }
            break;
        case PLOG_SESSION_START:
            if (h->len >= sizeof(plog_session_t)) {
                const plog_session_t *s = (const plog_session_t *)p;
                w += snprintf(o, (size_t)rem, "id=%lu fw=%.32s reset=%08lX", (unsigned long)s->session_id,
                              s->fw_version, (unsigned long)s->chip_reset);
            }
            break;
        default:
            w += hex(o, rem, p, h->len, 32);
            break;
    }
    return w < size ? w : size - 1;
}
