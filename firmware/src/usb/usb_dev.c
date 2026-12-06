// TinyUSB application class driver for the iPod configuration and USB event logging.
//
// Behaviour references:
//  - HID class requests (GET_REPORT -> zeros, SET_REPORT -> iAP data, SET_IDLE -> ack) and
//    Apple vendor request 0x40 (ack): ipod-gadget/gadget/ipod_hid.c ipod_hid_setup().
//  - Audio: UAC1, sampling frequency set via SET_CUR to the endpoint (USB Audio 1.0 spec 5.2.3.2).

#include "usb_dev.h"

#include <string.h>

#include "device/dcd.h"
#include "device/usbd_pvt.h"
#include "class/hid/hid.h"
#include "hardware/structs/usb.h"
#include "hardware/address_mapped.h"
#include "usb_desc.h"
#include "log/flashlog.h"
#include "pico/time.h"
#include "tusb.h"

#define CTRL_BUF_SIZE 512

static usb_dev_status_t status;
static usb_dev_hid_cb_t hid_cb;
static usb_dev_pcm_source_t pcm_source;

static uint8_t hid_itf = 0xFF;
static uint8_t audio_ctrl_itf = 0xFF;
static uint8_t audio_stream_itf = 0xFF;
static tusb_desc_endpoint_t const *iso_ep_desc;
static bool hid_busy;
static bool iso_running;
static bool iso_pending;            // a packet is armed in the hardware buffer

static uint8_t ctrl_buf[CTRL_BUF_SIZE] __attribute__((aligned(4)));
static uint8_t hid_tx_buf[1024] __attribute__((aligned(4)));
static int16_t iso_buf[2][AUDIO_EP_SIZE / 2] __attribute__((aligned(4)));
static uint8_t iso_buf_idx;
static uint32_t iso_acc;
static uint16_t iso_last_frame;

// ---------------------------------------------------------------------------------------
// DCD event hook (linker --wrap): sees every bus event before TinyUSB processes it.

void __real_dcd_event_handler(dcd_event_t const *event, bool in_isr);

void __not_in_flash_func(__wrap_dcd_event_handler)(dcd_event_t const *event, bool in_isr) {
    switch (event->event_id) {
        case DCD_EVENT_BUS_RESET: {
            status.bus_resets++;
            status.suspended = false;
            uint8_t speed = (uint8_t)event->bus_reset.speed;
            flashlog_write(PLOG_USB_BUS_RESET, &speed, 1);
            break;
        }
        case DCD_EVENT_SETUP_RECEIVED: {
            const tusb_control_request_t *r = &event->setup_received;
            status.setups++;
            if (r->bmRequestType == 0x00 && r->bRequest == TUSB_REQ_SET_CONFIGURATION) {
                status.config_value = (uint8_t)r->wValue;
            }
            flashlog_write(PLOG_USB_SETUP, r, sizeof *r);
            break;
        }
        case DCD_EVENT_SUSPEND:
            status.suspends++;
            status.suspended = true;
            flashlog_write(PLOG_USB_SUSPEND, NULL, 0);
            break;
        case DCD_EVENT_RESUME:
            status.resumes++;
            status.suspended = false;
            flashlog_write(PLOG_USB_RESUME, NULL, 0);
            break;
        case DCD_EVENT_UNPLUGGED:
            flashlog_write(PLOG_USB_UNPLUGGED, NULL, 0);
            break;
        case DCD_EVENT_XFER_COMPLETE: {
            uint8_t ep = event->xfer_complete.ep_addr;
            // EP0 is covered by SETUP/CTRL logging, iso and HID by their own statistics/logs.
            static uint8_t xfer_logged[16][2];   // per endpoint/direction, bounded (bulk polling)
            uint8_t *cnt = &xfer_logged[ep & 0x0F][ep >> 7];
            if ((ep & 0x7F) != 0 && ep != EP_AUDIO_IN && ep != EP_HID_IN && *cnt < 64) {
                (*cnt)++;
                struct __attribute__((packed)) { uint8_t ep, result; uint16_t len; } x = {
                    ep, event->xfer_complete.result, (uint16_t)event->xfer_complete.len };
                flashlog_write(PLOG_USB_XFER, &x, sizeof x);
            }
            break;
        }
        default:
            break;
    }
    __real_dcd_event_handler(event, in_isr);
}

// ---------------------------------------------------------------------------------------
// Helpers

static void log_stall(tusb_control_request_t const *r) {
    status.stalls++;
    flashlog_write(PLOG_USB_STALL, r, sizeof *r);
}

// Length of the descriptor block starting at `itf` until the next interface descriptor
// whose interface number differs (alternate settings of the same interface are included).
static uint16_t itf_block_len(tusb_desc_interface_t const *itf, uint16_t max_len, bool include_alts) {
    uint8_t const *p = (uint8_t const *)itf;
    uint8_t const *end = p + max_len;
    uint8_t const *q = tu_desc_next(p);
    while (q < end) {
        if (tu_desc_type(q) == TUSB_DESC_INTERFACE) {
            tusb_desc_interface_t const *n = (tusb_desc_interface_t const *)q;
            if (!include_alts || n->bInterfaceNumber != itf->bInterfaceNumber) break;
        }
        if (tu_desc_type(q) == TUSB_DESC_INTERFACE_ASSOCIATION) break;
        q = tu_desc_next(q);
    }
    return (uint16_t)(q - p);
}

static uint32_t iso_packet_frames(void) {
    iso_acc += status.sample_rate;
    uint32_t frames = iso_acc / 1000;
    iso_acc %= 1000;
    return frames;
}

static void iso_queue_next(uint8_t rhport) {
    uint32_t frames = iso_packet_frames();
    if (frames * 4 > AUDIO_EP_SIZE) frames = AUDIO_EP_SIZE / 4;
    int16_t *buf = iso_buf[iso_buf_idx];
    iso_buf_idx ^= 1;
    if (pcm_source) pcm_source(buf, frames, status.sample_rate);
    else memset(buf, 0, frames * 4);
    if (usbd_edpt_xfer(rhport, EP_AUDIO_IN, (uint8_t *)buf, (uint16_t)(frames * 4))) {
        iso_pending = true;
        status.iso_packets++;
        status.iso_bytes += frames * 4;
    }
}

// After SET_INTERFACE alt 0 the host stops polling the iso endpoint, so the last armed packet
// stays "available" in the RP2350 buffer. The TinyUSB rp2040 port does not close iso endpoints
// (TUP_DCD_EDPT_ISO_ALLOC) and panics ("ep was already available") when the next stream starts.
// Abort the buffer in hardware (procedure from the port's disabled short-packet code) and let
// TinyUSB clear its busy flag through a regular (failed) transfer completion event.
static void iso_abort_pending(uint8_t rhport) {
    if (!iso_pending) return;
    uint32_t bit = 1u << (2u * (EP_AUDIO_IN & 0x0F));       // IN endpoints use even bits
    hw_set_bits(&usb_hw->abort, bit);
    for (int i = 0; i < 10000 && !(usb_hw->abort_done & bit); i++) tight_loop_contents();
    usb_dpram->ep_buf_ctrl[EP_AUDIO_IN & 0x0F].in = 0;
    hw_clear_bits(&usb_hw->abort_done, bit);                // else the next abort would not wait (dcd_rp2040.c)
    hw_clear_bits(&usb_hw->abort, bit);
    iso_pending = false;
    dcd_event_xfer_complete(rhport, EP_AUDIO_IN, 0, XFER_RESULT_FAILED, false);
}

static void set_audio_alt(uint8_t rhport, uint8_t alt) {
    status.audio_alt = alt;
    uint8_t d[2] = { audio_stream_itf, alt };
    flashlog_write(PLOG_USB_SET_ALT, d, 2);
    if (alt == 1 && iso_ep_desc) {
        iso_abort_pending(rhport);     // alt 1 -> alt 1 without alt 0 in between
        usbd_edpt_iso_activate(rhport, iso_ep_desc);
        iso_running = true;
        iso_acc = 0;
        iso_last_frame = (uint16_t)(usb_hw->sof_rd & 0x7FF);
        iso_queue_next(rhport);
    } else {
        iso_running = false;
        iso_abort_pending(rhport);
    }
}

// ---------------------------------------------------------------------------------------
// Class driver

static void drv_init(void) {}

static bool drv_deinit(void) { return true; }

static void drv_reset(uint8_t rhport) {
    (void)rhport;
    if (hid_itf != 0xFF && hid_cb.on_active) hid_cb.on_active(false);
    hid_itf = audio_ctrl_itf = audio_stream_itf = 0xFF;
    iso_ep_desc = NULL;
    hid_busy = false;
    iso_running = false;
    iso_pending = false;               // TinyUSB resets all non-control endpoints itself
    status.hid_active = false;
    status.audio_alt = 0;
}

static uint16_t drv_open(uint8_t rhport, tusb_desc_interface_t const *itf, uint16_t max_len) {
    if (itf->bInterfaceClass == TUSB_CLASS_AUDIO && itf->bInterfaceSubClass == 0x01) {
        audio_ctrl_itf = itf->bInterfaceNumber;
        return itf_block_len(itf, max_len, false);
    }

    if (itf->bInterfaceClass == TUSB_CLASS_AUDIO && itf->bInterfaceSubClass == 0x02) {
        audio_stream_itf = itf->bInterfaceNumber;
        uint16_t len = itf_block_len(itf, max_len, true);
        uint8_t const *p = (uint8_t const *)itf;
        for (uint16_t off = 0; off < len; off = (uint16_t)(off + p[off])) {
            if (p[off + 1] == TUSB_DESC_ENDPOINT) {
                iso_ep_desc = (tusb_desc_endpoint_t const *)&p[off];
                usbd_edpt_iso_alloc(rhport, iso_ep_desc->bEndpointAddress, AUDIO_EP_SIZE);
            }
        }
        return len;
    }

    if (itf->bInterfaceClass == TUSB_CLASS_HID) {
        uint16_t len = itf_block_len(itf, max_len, false);
        uint8_t const *p = (uint8_t const *)itf;
        for (uint16_t off = 0; off < len; off = (uint16_t)(off + p[off])) {
            if (p[off + 1] == TUSB_DESC_ENDPOINT) {
                if (!usbd_edpt_open(rhport, (tusb_desc_endpoint_t const *)&p[off])) return 0;
            }
        }
        hid_itf = itf->bInterfaceNumber;
        hid_busy = false;
        status.hid_active = true;
        if (hid_cb.on_active) hid_cb.on_active(true);
        return len;
    }

    return 0;   // e.g. mass storage: handled by TinyUSB's MSC driver
}

static bool hid_control(uint8_t rhport, uint8_t stage, tusb_control_request_t const *r) {
    if (r->bmRequestType_bit.type == TUSB_REQ_TYPE_STANDARD) {
        if (r->bRequest != TUSB_REQ_GET_DESCRIPTOR || stage != CONTROL_STAGE_SETUP) return stage != CONTROL_STAGE_SETUP;
        uint8_t type = tu_u16_high(r->wValue);
        const usb_desc_info_t *info = usb_desc_info();
        if (type == HID_DESC_TYPE_REPORT) {
            return tud_control_xfer(rhport, r, (void *)(uintptr_t)info->report_desc, info->report_desc_len);
        }
        if (type == HID_DESC_TYPE_HID) {
            uint8_t const *cfg = tud_descriptor_configuration_cb((uint8_t)(info->ipod_config_value - 1));
            uint16_t total = tu_le16toh(((tusb_desc_configuration_t const *)cfg)->wTotalLength);
            for (uint16_t off = 0; off < total; off = (uint16_t)(off + cfg[off])) {
                if (cfg[off + 1] == HID_DESC_TYPE_HID) return tud_control_xfer(rhport, r, (void *)(uintptr_t)&cfg[off], 9);
            }
        }
        return false;
    }

    if (r->bmRequestType_bit.type != TUSB_REQ_TYPE_CLASS) return false;

    switch (r->bRequest) {
        case HID_REQ_CONTROL_SET_REPORT:
            if (stage == CONTROL_STAGE_SETUP) {
                if (r->wLength > CTRL_BUF_SIZE) return false;
                return tud_control_xfer(rhport, r, ctrl_buf, r->wLength);
            }
            if (stage == CONTROL_STAGE_DATA) {
                status.hid_out_reports++;
                flashlog_write(PLOG_HID_OUT, ctrl_buf, r->wLength);
                if (hid_cb.on_report) hid_cb.on_report(ctrl_buf, r->wLength);
            }
            return true;
        case HID_REQ_CONTROL_GET_REPORT:
            if (stage == CONTROL_STAGE_SETUP) {
                uint16_t n = r->wLength > CTRL_BUF_SIZE ? CTRL_BUF_SIZE : r->wLength;
                memset(ctrl_buf, 0, n);
                return tud_control_xfer(rhport, r, ctrl_buf, n);
            }
            return true;
        case HID_REQ_CONTROL_SET_IDLE:
        case HID_REQ_CONTROL_SET_PROTOCOL:
            if (stage == CONTROL_STAGE_SETUP) return tud_control_status(rhport, r);
            return true;
        case HID_REQ_CONTROL_GET_IDLE:
        case HID_REQ_CONTROL_GET_PROTOCOL:
            if (stage == CONTROL_STAGE_SETUP) { ctrl_buf[0] = 0; return tud_control_xfer(rhport, r, ctrl_buf, 1); }
            return true;
        default:
            return false;
    }
}

// Debug hook for the development PC: the sampling rate sequence 8000, 11025, 8000 Hz within
// 10 s requests BOOTSEL. Windows sets rates via WASAPI exclusive mode without admin rights;
// head units select one fixed rate. Works in every profile with the audio interface.
static void check_rate_sequence(uint32_t rate) {
    static const uint32_t magic[] = { 8000, 11025, 8000 };
    static uint8_t pos;
    static uint64_t start_us;
    uint64_t now = time_us_64();
    if (pos > 0 && now - start_us > 10000000u) pos = 0;
    if (rate == magic[pos]) {
        if (pos == 0) start_us = now;
        if (++pos == sizeof magic / sizeof magic[0]) {
            pos = 0;
            flashlog_printf(PLOG_TEXT, "debug: sample rate sequence -> BOOTSEL");
            if (hid_cb.on_debug_bootsel) hid_cb.on_debug_bootsel();
        }
    } else if (rate != magic[pos > 0 ? pos - 1 : 0]) {   // repeated SET_CUR of the same rate is ignored
        pos = (rate == magic[0]) ? 1 : 0;
        if (pos) start_us = now;
    }
}

static bool audio_endpoint_control(uint8_t rhport, uint8_t stage, tusb_control_request_t const *r) {
    if (r->bmRequestType_bit.type == TUSB_REQ_TYPE_STANDARD) return true;  // CLEAR_FEATURE etc.
    if (r->bmRequestType_bit.type != TUSB_REQ_TYPE_CLASS) return false;
    uint8_t selector = tu_u16_high(r->wValue);
    if (selector != 0x01 || r->wLength != 3) return false;   // only SAMPLING_FREQ_CONTROL
    if (r->bRequest == 0x01) {                                 // SET_CUR
        if (stage == CONTROL_STAGE_SETUP) return tud_control_xfer(rhport, r, ctrl_buf, 3);
        if (stage == CONTROL_STAGE_DATA) {
            uint32_t rate = ctrl_buf[0] | (ctrl_buf[1] << 8) | ((uint32_t)ctrl_buf[2] << 16);
            flashlog_write2(PLOG_USB_AUDIO_REQ, r, sizeof *r, ctrl_buf, 3);
            if (rate >= 8000 && rate <= 48000) status.sample_rate = rate;
            check_rate_sequence(rate);
        }
        return true;
    }
    if (r->bRequest == 0x81) {                                 // GET_CUR
        if (stage == CONTROL_STAGE_SETUP) {
            ctrl_buf[0] = (uint8_t)status.sample_rate;
            ctrl_buf[1] = (uint8_t)(status.sample_rate >> 8);
            ctrl_buf[2] = (uint8_t)(status.sample_rate >> 16);
            return tud_control_xfer(rhport, r, ctrl_buf, 3);
        }
        return true;
    }
    return false;
}

static bool drv_control_xfer_cb(uint8_t rhport, uint8_t stage, tusb_control_request_t const *r) {
    bool ok = false;

    if (r->bmRequestType_bit.recipient == TUSB_REQ_RCPT_ENDPOINT) {
        ok = audio_endpoint_control(rhport, stage, r);
    } else if (r->bmRequestType_bit.recipient == TUSB_REQ_RCPT_INTERFACE) {
        uint8_t itf = tu_u16_low(r->wIndex);
        if (itf == hid_itf) {
            ok = hid_control(rhport, stage, r);
        } else if (itf == audio_stream_itf && r->bmRequestType_bit.type == TUSB_REQ_TYPE_STANDARD) {
            if (r->bRequest == TUSB_REQ_SET_INTERFACE) {
                if (stage == CONTROL_STAGE_SETUP) {
                    set_audio_alt(rhport, (uint8_t)r->wValue);
                    ok = tud_control_status(rhport, r);
                } else {
                    ok = true;
                }
            } else if (r->bRequest == TUSB_REQ_GET_INTERFACE) {
                ctrl_buf[0] = status.audio_alt;
                ok = stage != CONTROL_STAGE_SETUP || tud_control_xfer(rhport, r, ctrl_buf, 1);
            }
        } else if (itf == audio_ctrl_itf || itf == audio_stream_itf) {
            // AC class requests: the topology has no feature unit, nothing to control. Stalled in the setup
            // stage (logged below), so no data stage follows.
            ok = false;
        }
    }

    if (!ok && stage == CONTROL_STAGE_SETUP) log_stall(r);
    return ok;
}

static bool drv_xfer_cb(uint8_t rhport, uint8_t ep_addr, xfer_result_t result, uint32_t xferred_bytes) {
    (void)result;
    (void)xferred_bytes;
    if (ep_addr == EP_HID_IN) {
        hid_busy = false;
        status.hid_in_reports++;
        if (hid_cb.on_tx_done) hid_cb.on_tx_done();
        return true;
    }
    if (ep_addr == EP_AUDIO_IN) {
        if (result != XFER_RESULT_SUCCESS) return true;     // aborted packet (iso_abort_pending)
        iso_pending = false;
        uint16_t frame = (uint16_t)(usb_hw->sof_rd & 0x7FF);
        uint16_t delta = (uint16_t)((frame - iso_last_frame) & 0x7FF);
        if (delta > 1) status.iso_missed += delta - 1u;
        iso_last_frame = frame;
        if (iso_running) iso_queue_next(rhport);
        return true;
    }
    return false;
}

static const usbd_class_driver_t ipod_driver = {
    .name = "IPOD",
    .init = drv_init,
    .deinit = drv_deinit,
    .reset = drv_reset,
    .open = drv_open,
    .control_xfer_cb = drv_control_xfer_cb,
    .xfer_cb = drv_xfer_cb,
    .sof = NULL,
};

usbd_class_driver_t const *usbd_app_driver_get_cb(uint8_t *driver_count) {
    *driver_count = 1;
    return &ipod_driver;
}

// ---------------------------------------------------------------------------------------
// Vendor requests (device recipient). Apple 0x40: charging current request.

bool tud_vendor_control_xfer_cb(uint8_t rhport, uint8_t stage, tusb_control_request_t const *r) {
    if (stage == CONTROL_STAGE_SETUP) status.vendor_reqs++;
    if (r->bRequest == 0x40 && r->bmRequestType_bit.direction == TUSB_DIR_OUT) {
        if (stage == CONTROL_STAGE_SETUP) {
            if (r->wLength == 0) return tud_control_status(rhport, r);
            if (r->wLength > CTRL_BUF_SIZE) { log_stall(r); return false; }
            return tud_control_xfer(rhport, r, ctrl_buf, r->wLength);
        }
        if (stage == CONTROL_STAGE_DATA) flashlog_write2(PLOG_USB_CTRL_OUT, r, sizeof *r, ctrl_buf, r->wLength);
        return true;
    }
    if (stage == CONTROL_STAGE_SETUP) log_stall(r);
    return false;
}

// ---------------------------------------------------------------------------------------
// Mass storage stub (configuration #1 of layout MSC_IPOD): no medium present.

// Hosts poll mass storage periodically (Windows: TEST UNIT READY every second), so each
// command kind is logged only for its first MSC_LOG_LIMIT occurrences; msc_cmds counts all.
#define MSC_LOG_LIMIT 20

static void log_msc(uint16_t *count, const char *what, const void *cmd, uint32_t len) {
    status.msc_cmds++;
    if (++*count > MSC_LOG_LIMIT) return;
    flashlog_write2(PLOG_USB_EP_DATA, what, (uint32_t)strlen(what) + 1, cmd, len);
}

static uint16_t n_inquiry, n_tur, n_capacity, n_read, n_write, n_scsi, n_startstop;

void tud_msc_inquiry_cb(uint8_t lun, uint8_t vendor_id[8], uint8_t product_id[16], uint8_t product_rev[4]) {
    (void)lun;
    log_msc(&n_inquiry, "inquiry", NULL, 0);
    memcpy(vendor_id, "Apple   ", 8);
    memcpy(product_id, "iPod            ", 16);
    memcpy(product_rev, "1.0 ", 4);
}

bool tud_msc_test_unit_ready_cb(uint8_t lun) {
    log_msc(&n_tur, "test_unit_ready", NULL, 0);
    tud_msc_set_sense(lun, SCSI_SENSE_NOT_READY, 0x3A, 0x00);   // medium not present
    return false;
}

void tud_msc_capacity_cb(uint8_t lun, uint32_t *block_count, uint16_t *block_size) {
    (void)lun;
    log_msc(&n_capacity, "capacity", NULL, 0);
    *block_count = 0;
    *block_size = 512;
}

int32_t tud_msc_read10_cb(uint8_t lun, uint32_t lba, uint32_t offset, void *buffer, uint32_t bufsize) {
    (void)lun; (void)offset; (void)buffer; (void)bufsize;
    log_msc(&n_read, "read10", &lba, 4);
    return -1;
}

int32_t tud_msc_write10_cb(uint8_t lun, uint32_t lba, uint32_t offset, uint8_t *buffer, uint32_t bufsize) {
    (void)lun; (void)offset; (void)buffer; (void)bufsize;
    log_msc(&n_write, "write10", &lba, 4);
    return -1;
}

int32_t tud_msc_scsi_cb(uint8_t lun, uint8_t const scsi_cmd[16], void *buffer, uint16_t bufsize) {
    (void)buffer; (void)bufsize;
    log_msc(&n_scsi, "scsi", scsi_cmd, 16);
    tud_msc_set_sense(lun, SCSI_SENSE_ILLEGAL_REQUEST, 0x20, 0x00);
    return -1;
}

// Debug hook for the development PC: three "eject" requests (START STOP UNIT, LoEj=1,
// Start=0) within 10 s request a reboot into BOOTSEL. Windows sends this for "Eject" on the
// empty drive without admin rights. A head unit is not expected to repeat ejects this way.
bool tud_msc_start_stop_cb(uint8_t lun, uint8_t power_condition, bool start, bool load_eject) {
    (void)lun;
    static uint64_t first_eject_us;
    static uint8_t ejects;
    uint8_t d[3] = { power_condition, start, load_eject };
    log_msc(&n_startstop, "start_stop", d, sizeof d);
    if (load_eject && !start) {
        uint64_t now = time_us_64();
        if (ejects == 0 || now - first_eject_us > 10000000u) { first_eject_us = now; ejects = 0; }
        if (++ejects >= 3) {
            ejects = 0;
            flashlog_printf(PLOG_TEXT, "debug: 3x MSC eject -> BOOTSEL");
            if (hid_cb.on_debug_bootsel) hid_cb.on_debug_bootsel();
        }
    }
    return true;
}

// ---------------------------------------------------------------------------------------
// TinyUSB device callbacks

void tud_suspend_cb(bool remote_wakeup_en) { (void)remote_wakeup_en; }
void tud_resume_cb(void) {}

// ---------------------------------------------------------------------------------------
// Public API

void usb_dev_init(const config_t *cfg, const usb_dev_hid_cb_t *cb, usb_dev_pcm_source_t pcm) {
    memset(&status, 0, sizeof status);
    status.sample_rate = 44100;
    if (cb) hid_cb = *cb;
    pcm_source = pcm;
    usb_desc_init(cfg);
    tud_init(0);
}

// A failed usbd_edpt_xfer() in iso_queue_next() leaves no packet armed: no xfer_cb follows and the stream
// would stay silent until the next SET_INTERFACE. xfer_cb also runs inside tud_task(), so this state only
// exists after such a failure. At most one attempt per USB frame, so a persistent failure does not drain
// the PCM ring at loop speed.
static void iso_restart_if_stalled(void) {
    static uint16_t last_frame = 0xFFFF;
    if (!iso_running || iso_pending) return;
    uint16_t frame = (uint16_t)(usb_hw->sof_rd & 0x7FF);
    if (frame == last_frame) return;
    last_frame = frame;
    status.iso_restarts++;
    iso_queue_next(0);
}

void usb_dev_task(void) {
    static uint64_t last_stats_us;
    tud_task();
    iso_restart_if_stalled();

    uint64_t now = time_us_64();
    if (iso_running && now - last_stats_us > 10000000u) {
        last_stats_us = now;
        // iso_restarts appended: decoders read the first three words only (tools/plog.py).
        uint32_t s[4] = { status.iso_packets, status.iso_bytes, status.iso_missed, status.iso_restarts };
        flashlog_write(PLOG_USB_ISO_STATS, s, sizeof s);
    }
}

const usb_dev_status_t *usb_dev_status(void) { return &status; }

bool usb_dev_hid_ready(void) {
    return status.hid_active && !hid_busy && tud_ready();
}

bool usb_dev_hid_send(const uint8_t *report, uint16_t len) {
    if (!usb_dev_hid_ready() || len > sizeof hid_tx_buf) return false;
    memcpy(hid_tx_buf, report, len);
    hid_busy = true;
    if (!usbd_edpt_xfer(0, EP_HID_IN, hid_tx_buf, len)) {
        hid_busy = false;
        return false;
    }
    return true;
}

void usb_dev_reconnect(void) {
    tud_disconnect();
    sleep_ms(300);
    tud_connect();
}
