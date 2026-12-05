// USB descriptors of the emulated iPod.
//
// Sources:
//  - Interface/endpoint layout and class descriptors: lsusb dump of a real Apple device
//    (ipod-gadget/doc/ipod-usb-interface-real.txt, config "iPod USB Interface", wTotalLength 149).
//  - Full-speed values (bInterval 1, HID report descriptor with 64 byte max report):
//    ipod-gadget/gadget/ipod.h (current upstream, "support USB_SPEED_FULL only").
//  - Apple HID report descriptor: ipod-gadget/doc/hid_descriptor.bin.
//  - Two configurations (#1 mass storage, #2 iPod): ipod-gadget default (swap_configs=0).

#include "usb_desc.h"

#include <string.h>

#include "pico/unique_id.h"
#include "tusb.h"
#include "class/hid/hid.h"

// ipod-gadget/gadget/ipod.h: full speed report descriptor (ids 1-4 IN, 5-9 OUT)
static const uint8_t hid_report_fullspeed[] = {
    0x06, 0x00, 0xff, 0x09, 0x01, 0xa1, 0x01, 0x75, 0x08, 0x26, 0x80, 0x00,
    0x15, 0x00, 0x09, 0x01, 0x85, 0x01, 0x95, 0x0c, 0x82, 0x02, 0x01, 0x09,
    0x01, 0x85, 0x02, 0x95, 0x0e, 0x82, 0x02, 0x01, 0x09, 0x01, 0x85, 0x03,
    0x95, 0x14, 0x82, 0x02, 0x01, 0x09, 0x01, 0x85, 0x04, 0x95, 0x3f, 0x82,
    0x02, 0x01, 0x09, 0x01, 0x85, 0x05, 0x95, 0x08, 0x92, 0x02, 0x01, 0x09,
    0x01, 0x85, 0x06, 0x95, 0x0a, 0x92, 0x02, 0x01, 0x09, 0x01, 0x85, 0x07,
    0x95, 0x0e, 0x92, 0x02, 0x01, 0x09, 0x01, 0x85, 0x08, 0x95, 0x14, 0x92,
    0x02, 0x01, 0x09, 0x01, 0x85, 0x09, 0x95, 0x3f, 0x92, 0x02, 0x01, 0xc0
};

// ipod-gadget/doc/hid_descriptor.bin: Apple device report descriptor (ids 1-12 IN, 13-21 OUT)
static const uint8_t hid_report_apple[] = {
    0x06, 0x00, 0xff, 0x09, 0x01, 0xa1, 0x01, 0x75, 0x08, 0x26, 0x80, 0x00,
    0x15, 0x00, 0x09, 0x01, 0x85, 0x01, 0x95, 0x05, 0x82, 0x02, 0x01, 0x09,
    0x01, 0x85, 0x02, 0x95, 0x09, 0x82, 0x02, 0x01, 0x09, 0x01, 0x85, 0x03,
    0x95, 0x0d, 0x82, 0x02, 0x01, 0x09, 0x01, 0x85, 0x04, 0x95, 0x11, 0x82,
    0x02, 0x01, 0x09, 0x01, 0x85, 0x05, 0x95, 0x19, 0x82, 0x02, 0x01, 0x09,
    0x01, 0x85, 0x06, 0x95, 0x31, 0x82, 0x02, 0x01, 0x09, 0x01, 0x85, 0x07,
    0x95, 0x5f, 0x82, 0x02, 0x01, 0x09, 0x01, 0x85, 0x08, 0x95, 0xc1, 0x82,
    0x02, 0x01, 0x09, 0x01, 0x85, 0x09, 0x96, 0x01, 0x01, 0x82, 0x02, 0x01,
    0x09, 0x01, 0x85, 0x0a, 0x96, 0x81, 0x01, 0x82, 0x02, 0x01, 0x09, 0x01,
    0x85, 0x0b, 0x96, 0x01, 0x02, 0x82, 0x02, 0x01, 0x09, 0x01, 0x85, 0x0c,
    0x96, 0xff, 0x02, 0x82, 0x02, 0x01, 0x09, 0x01, 0x85, 0x0d, 0x95, 0x05,
    0x92, 0x02, 0x01, 0x09, 0x01, 0x85, 0x0e, 0x95, 0x09, 0x92, 0x02, 0x01,
    0x09, 0x01, 0x85, 0x0f, 0x95, 0x0d, 0x92, 0x02, 0x01, 0x09, 0x01, 0x85,
    0x10, 0x95, 0x11, 0x92, 0x02, 0x01, 0x09, 0x01, 0x85, 0x11, 0x95, 0x19,
    0x92, 0x02, 0x01, 0x09, 0x01, 0x85, 0x12, 0x95, 0x31, 0x92, 0x02, 0x01,
    0x09, 0x01, 0x85, 0x13, 0x95, 0x5f, 0x92, 0x02, 0x01, 0x09, 0x01, 0x85,
    0x14, 0x95, 0xc1, 0x92, 0x02, 0x01, 0x09, 0x01, 0x85, 0x15, 0x95, 0xff,
    0x92, 0x02, 0x01, 0xc0
};

enum { STR_LANG = 0, STR_MANUFACTURER, STR_PRODUCT, STR_SERIAL, STR_IPOD_CONFIG, STR_COUNT };

static tusb_desc_device_t device_desc;
static uint8_t cfg_ipod[160];
static uint8_t cfg_msc[32];
static const uint8_t *configs[2];
static uint8_t config_count;
static usb_desc_info_t info;
static char serial[41];
static const char *product;

static uint8_t *put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); return p + 2; }

static uint8_t *put_bytes(uint8_t *p, const uint8_t *src, uint32_t n) { memcpy(p, src, n); return p + n; }

// Builds the "iPod USB Interface" configuration. Returns total length.
static uint16_t build_ipod_config(uint8_t *buf, uint8_t config_value, bool audio) {
    uint8_t *p = buf + 9;

    if (audio) {
        // Audio control interface + class descriptors (header, input terminal, output terminal)
        static const uint8_t ac[] = {
            9, TUSB_DESC_INTERFACE, ITF_AUDIO_CTRL, 0, 0, 0x01, 0x01, 0x00, 0,
            9, 0x24, 0x01, 0x00, 0x01, 30, 0, 1, ITF_AUDIO_STREAM,
            12, 0x24, 0x02, 1, 0x01, 0x02, 2, 2, 0x03, 0x00, 0, 0,
            9, 0x24, 0x03, 2, 0x01, 0x01, 1, 1, 0,
        };
        p = put_bytes(p, ac, sizeof ac);
        // Audio streaming interface: alt 0 (zero bandwidth), alt 1 (16 bit stereo PCM)
        static const uint8_t as[] = {
            9, TUSB_DESC_INTERFACE, ITF_AUDIO_STREAM, 0, 0, 0x01, 0x02, 0x00, 0,
            9, TUSB_DESC_INTERFACE, ITF_AUDIO_STREAM, 1, 1, 0x01, 0x02, 0x00, 0,
            7, 0x24, 0x01, 2, 1, 0x01, 0x00,
            35, 0x24, 0x02, 1, 2, 2, 16, 9,
            0x40, 0x1F, 0x00,  0x11, 0x2B, 0x00,  0xE0, 0x2E, 0x00,  0x80, 0x3E, 0x00,  0x22, 0x56, 0x00,
            0xC0, 0x5D, 0x00,  0x00, 0x7D, 0x00,  0x44, 0xAC, 0x00,  0x80, 0xBB, 0x00,
            9, TUSB_DESC_ENDPOINT, EP_AUDIO_IN, 0x01, (uint8_t)AUDIO_EP_SIZE, (uint8_t)(AUDIO_EP_SIZE >> 8), 1, 0, 0,
            7, 0x25, 0x01, 0x01, 0, 0x00, 0x00,
        };
        p = put_bytes(p, as, sizeof as);
    }

    // HID interface (iAP transport), single interrupt IN endpoint; host->device via SET_REPORT
    uint8_t hid_itf[] = {
        9, TUSB_DESC_INTERFACE, ITF_HID, 0, 1, TUSB_CLASS_HID, 0, 0, 0,
        9, HID_DESC_TYPE_HID, 0x11, 0x01, 0, 1, HID_DESC_TYPE_REPORT,
        (uint8_t)info.report_desc_len, (uint8_t)(info.report_desc_len >> 8),
        7, TUSB_DESC_ENDPOINT, EP_HID_IN, TUSB_XFER_INTERRUPT, HID_EP_SIZE, 0, 1,
    };
    if (!audio) hid_itf[2] = 0;   // interface numbers must be contiguous
    p = put_bytes(p, hid_itf, sizeof hid_itf);

    uint16_t total = (uint16_t)(p - buf);
    uint8_t hdr[9] = { 9, TUSB_DESC_CONFIGURATION, 0, 0, audio ? 3 : 1, config_value,
                       STR_IPOD_CONFIG, 0xC0, 250 };   // self powered, 500 mA (real device)
    put16(&hdr[2], total);
    memcpy(buf, hdr, sizeof hdr);
    return total;
}

static uint16_t build_msc_config(uint8_t *buf, uint8_t config_value) {
    const uint8_t d[] = {
        9, TUSB_DESC_CONFIGURATION, 32, 0, 1, config_value, 0, 0xC0, 250,
        9, TUSB_DESC_INTERFACE, MSC_ITF, 0, 2, TUSB_CLASS_MSC, MSC_SUBCLASS_SCSI, MSC_PROTOCOL_BOT, 0,
        7, TUSB_DESC_ENDPOINT, MSC_EP_OUT, TUSB_XFER_BULK, 64, 0, 0,
        7, TUSB_DESC_ENDPOINT, MSC_EP_IN, TUSB_XFER_BULK, 64, 0, 0,
    };
    memcpy(buf, d, sizeof d);
    return sizeof d;
}

// Minimal parser: collects (report id, report count, IN/OUT) from main items.
static void parse_reports(const uint8_t *d, uint16_t len) {
    uint8_t id = 0;
    uint32_t count = 0;
    info.report_count = 0;
    for (uint16_t i = 0; i < len;) {
        uint8_t b = d[i];
        uint8_t sz = (uint8_t)((b & 3) == 3 ? 4 : (b & 3));
        uint32_t v = 0;
        for (uint8_t k = 0; k < sz && i + 1 + k < len; k++) v |= (uint32_t)d[i + 1 + k] << (8 * k);
        uint8_t tag = b & 0xFC;
        if (tag == 0x84) id = (uint8_t)v;
        else if (tag == 0x94) count = v;
        else if ((tag == 0x80 || tag == 0x90) && info.report_count < MAX_REPORTS) {
            info.reports[info.report_count++] = (hid_report_def_t){ .id = id, .len = (uint16_t)count, .in = tag == 0x80 };
        }
        i = (uint16_t)(i + 1 + sz);
    }
}

void usb_desc_init(const config_t *cfg) {
    if (cfg->hid_desc == CFG_HID_APPLE) {
        info.report_desc = hid_report_apple;
        info.report_desc_len = sizeof hid_report_apple;
    } else {
        info.report_desc = hid_report_fullspeed;
        info.report_desc_len = sizeof hid_report_fullspeed;
    }
    parse_reports(info.report_desc, info.report_desc_len);

    device_desc = (tusb_desc_device_t){
        .bLength = sizeof(tusb_desc_device_t),
        .bDescriptorType = TUSB_DESC_DEVICE,
        .bcdUSB = 0x0200,
        .bDeviceClass = 0, .bDeviceSubClass = 0, .bDeviceProtocol = 0,
        .bMaxPacketSize0 = CFG_TUD_ENDPOINT0_SIZE,
        .idVendor = 0x05AC,
        .idProduct = cfg->usb_pid,
        .bcdDevice = 0x0310,                      // ipod-gadget
        .iManufacturer = STR_MANUFACTURER,
        .iProduct = STR_PRODUCT,
        .iSerialNumber = STR_SERIAL,
        .bNumConfigurations = 1,
    };

    bool audio = cfg->audio != 0;
    if (cfg->layout == CFG_LAYOUT_MSC_IPOD) {
        build_msc_config(cfg_msc, 1);
        build_ipod_config(cfg_ipod, 2, audio);
        configs[0] = cfg_msc;
        configs[1] = cfg_ipod;
        config_count = 2;
        info.ipod_config_value = 2;
    } else {
        build_ipod_config(cfg_ipod, 1, audio);
        configs[0] = cfg_ipod;
        config_count = 1;
        info.ipod_config_value = 1;
    }
    device_desc.bNumConfigurations = config_count;

    // iPhone PIDs (0x1290..0x12AF range in apple-usb.ids) report "iPhone", others "iPod".
    product = (cfg->usb_pid >= 0x1290 && cfg->usb_pid <= 0x12AF) ? "iPhone" : "iPod";

    // 40 hex digits like a real device serial (UDID length), derived from the flash unique id.
    pico_unique_board_id_t uid;
    pico_get_unique_board_id(&uid);
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 40; i++) {
        uint8_t b = (uint8_t)(uid.id[(i / 2) % PICO_UNIQUE_BOARD_ID_SIZE_BYTES] ^ (uint8_t)(i / 16 * 0x5A));
        serial[i] = hex[(i & 1) ? (b & 0xF) : (b >> 4)];
    }
    serial[40] = 0;
}

const usb_desc_info_t *usb_desc_info(void) { return &info; }

const hid_report_def_t *usb_desc_find_report(uint8_t id) {
    for (uint8_t i = 0; i < info.report_count; i++) if (info.reports[i].id == id) return &info.reports[i];
    return NULL;
}

const hid_report_def_t *usb_desc_pick_in_report(uint32_t payload_len) {
    const hid_report_def_t *best = NULL, *largest = NULL;
    for (uint8_t i = 0; i < info.report_count; i++) {
        const hid_report_def_t *r = &info.reports[i];
        if (!r->in) continue;
        if (!largest || r->len > largest->len) largest = r;
        if (r->len >= payload_len + 1 && (!best || r->len < best->len)) best = r;
    }
    return best ? best : largest;
}

// ---------------------------------------------------------------------------------------
// TinyUSB descriptor callbacks

uint8_t const *tud_descriptor_device_cb(void) { return (uint8_t const *)&device_desc; }

uint8_t const *tud_descriptor_configuration_cb(uint8_t index) {
    return index < config_count ? configs[index] : NULL;
}

uint16_t const *tud_descriptor_string_cb(uint8_t index, uint16_t langid) {
    (void)langid;
    static uint16_t buf[48];
    const char *s;
    switch (index) {
        case STR_LANG: buf[1] = 0x0409; buf[0] = (TUSB_DESC_STRING << 8) | 4; return buf;
        case STR_MANUFACTURER: s = "Apple Inc."; break;
        case STR_PRODUCT: s = product; break;
        case STR_SERIAL: s = serial; break;
        case STR_IPOD_CONFIG: s = "iPod USB Interface"; break;
        default: return NULL;
    }
    uint8_t n = 0;
    while (s[n] && n < 47) { buf[1 + n] = (uint8_t)s[n]; n++; }
    buf[0] = (uint16_t)((TUSB_DESC_STRING << 8) | (2 * n + 2));
    return buf;
}
