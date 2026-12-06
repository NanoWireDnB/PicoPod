// iAP1 iPod-side command handling.
//
// References (see docs/protocol.md):
//   [O] oandrew/ipod (MIT): lingo-general/handler.go, lingo-extremote/handler.go,
//       lingo-audio/handler.go, cmd/ipod/general.go, cmd.go (transaction ids)
//   [R] Rockbox apps/iap (GPL, used as documentation only, no code copied):
//       iap-lingo0.c, iap-lingo2.c, iap-lingo3.c, iap-lingo4.c, iap-core.c
// Every response below names its source. Unknown commands are logged and answered
// with an ACK error as the references do.

#include "iap.h"

#include <string.h>

#include "iap_link.h"
#include "log/flashlog.h"
#include "pico/rand.h"
#include "pico/time.h"
#include "pico/unique_id.h"
#include "sim/player.h"

// ACK status codes [R] iap-core.h
#define ACK_OK          0x00
#define ACK_UNKNOWN_DB  0x01
#define ACK_CMD_FAILED  0x02
#define ACK_BAD_PARAM   0x04
#define ACK_UNKNOWN_ID  0x05
#define ACK_PENDING     0x06

typedef struct {
    uint8_t lingo;
    uint16_t cmd;
    bool has_trx;
    uint16_t trx;
    const uint8_t *d;
    uint16_t n;
} req_t;

typedef struct {
    uint8_t b[600];
    uint16_t n;
    bool overflow;      // a write did not fit: send_cmd() drops the command instead of sending it cut off
} buf_t;

static config_t cfg;
static iap_status_t st;
static uint16_t own_trx;
static uint8_t cert_max_section;
static uint8_t auth_version_major;
static uint64_t active_since_us;
static bool req_identify_sent;
static bool audio_started;
static uint32_t rx_since_active;

// notification bookkeeping
static uint32_t seen_track_changes;
static uint64_t last_pos_notify_us;
static uint32_t last_pos_l4, last_pos_l3;
static player_state_t last_state_l4, last_state_l3;
static int last_seek_l4;

// ---------------------------------------------------------------------------------------
// Buffer helpers (all multi-byte values big endian)

static void p8(buf_t *b, uint8_t v) { if (b->n < sizeof b->b) b->b[b->n++] = v; else b->overflow = true; }
static void p16(buf_t *b, uint16_t v) { p8(b, (uint8_t)(v >> 8)); p8(b, (uint8_t)v); }
static void p32(buf_t *b, uint32_t v) { p16(b, (uint16_t)(v >> 16)); p16(b, (uint16_t)v); }
static void p64(buf_t *b, uint64_t v) { p32(b, (uint32_t)(v >> 32)); p32(b, (uint32_t)v); }
static void pstr(buf_t *b, const char *s) { while (*s && b->n < sizeof b->b - 1) p8(b, (uint8_t)*s++); p8(b, 0); }
static void pbytes(buf_t *b, const uint8_t *d, uint16_t n) { while (n--) p8(b, *d++); }

static uint32_t g32(const uint8_t *d) { return ((uint32_t)d[0] << 24) | ((uint32_t)d[1] << 16) | ((uint32_t)d[2] << 8) | d[3]; }
static uint16_t g16(const uint8_t *d) { return (uint16_t)((d[0] << 8) | d[1]); }

static void log_state(uint8_t id, uint32_t value) {
    struct __attribute__((packed)) { uint8_t id; uint32_t v; } s = { id, value };
    flashlog_write(PLOG_IAP_STATE, &s, sizeof s);
}

// ---------------------------------------------------------------------------------------
// Transmit

// Sends a command. Responses reuse the request transaction id; iPod initiated commands
// use an own counter ([O] cmd.go Respond/Send). Lingo 4 uses 16-bit command ids.
static void send_cmd(uint8_t lingo, uint16_t cmd, const req_t *req, const buf_t *data) {
    if (data && data->overflow) {
        uint8_t code = IAP_ERR_TX_OVERFLOW;
        flashlog_write2(PLOG_IAP_ERR, &code, 1, data->b, data->n);
        return;
    }
    // static: core 1 stack budget (notification path exceeded 2 KiB, 2026-12-05). Not reentrant: called from
    // iap_task and tud_task context on core 1 only, never from an IRQ.
    static uint8_t pl[640];
    uint16_t n = 0;
    pl[n++] = lingo;
    if (lingo == 0x04) pl[n++] = (uint8_t)(cmd >> 8);
    pl[n++] = (uint8_t)cmd;

    // [O] handleCmdID: sending RequestIdentify disables transactions
    if (lingo == 0x00 && cmd == 0x00) st.trx = false;

    uint8_t flags = 0;
    if (st.trx) {
        uint16_t t = (req && req->has_trx) ? req->trx : ++own_trx;
        pl[n++] = (uint8_t)(t >> 8);
        pl[n++] = (uint8_t)t;
        flags |= PLOG_IAP_FLAG_TRX;
    }
    if (data) {
        memcpy(&pl[n], data->b, data->n);
        n = (uint16_t)(n + data->n);
    }
    flashlog_write2(PLOG_IAP_TX, &flags, 1, pl, n);
    if (iap_link_send(pl, n)) st.tx_packets++;
}

static void send_simple(uint8_t lingo, uint16_t cmd, const req_t *req) { send_cmd(lingo, cmd, req, NULL); }

// General lingo ACK 0x02: [status][cmd] ([R] cmd_ack, [O] ACK)
static void ack0(const req_t *r, uint8_t status) {
    buf_t b = {0};
    p8(&b, status);
    p8(&b, (uint8_t)r->cmd);
    send_cmd(0x00, 0x02, r, &b);
}

// [O] ackPending / [R] cmd_pending: [0x06][cmd][u32 max wait ms]
static void ack0_pending(const req_t *r, uint32_t ms) {
    buf_t b = {0};
    p8(&b, ACK_PENDING);
    p8(&b, (uint8_t)r->cmd);
    p32(&b, ms);
    send_cmd(0x00, 0x02, r, &b);
}

// Simple remote ACK 0x01, display remote ACK 0x00, digital audio iPodAck 0x01: [status][cmd]
static void ack_lingo(const req_t *r, uint8_t ack_cmd, uint8_t status) {
    buf_t b = {0};
    p8(&b, status);
    p8(&b, (uint8_t)r->cmd);
    send_cmd(r->lingo, ack_cmd, r, &b);
}

// Extended interface ACK 0x0001: [status][cmd u16] ([R] lingo4 cmd_ack, [O] extremote ACK)
static void ack4(const req_t *r, uint8_t status) {
    buf_t b = {0};
    p8(&b, status);
    p16(&b, r->cmd);
    send_cmd(0x04, 0x0001, r, &b);
}

static void unhandled(const req_t *r) {
    st.unhandled++;
    uint8_t d[4] = { IAP_ERR_UNHANDLED, r->lingo, (uint8_t)(r->cmd >> 8), (uint8_t)r->cmd };
    flashlog_write(PLOG_IAP_ERR, d, sizeof d);
}

// ---------------------------------------------------------------------------------------
// Device identity (per profile: iPhone 4 values from [O], iPod Classic values from [R])

static bool is_iphone_profile(void) { return cfg.usb_pid >= 0x1290 && cfg.usb_pid <= 0x12AF; }

static void identity_model(uint32_t *id, const char **name) {
    if (is_iphone_profile()) { *id = 0x00111349; *name = "MC676"; }      // [O] RequestiPodModelNum
    else { *id = 0x00130200; *name = "MC293"; }                          // [R] IAP_IPOD_MODEL/VARIANT
}

static void identity_sw_version(uint8_t v[3]) {
    if (is_iphone_profile()) { v[0] = 7; v[1] = 1; v[2] = 2; }           // [O] SoftwareVersion
    else { v[0] = 2; v[1] = 0; v[2] = 3; }                               // [R] IAP_IPOD_FIRMWARE_*
}

static const char *ipod_name(void) { return "PicoPod"; }

static void serial_string(char out[13]) {
    pico_unique_board_id_t uid;
    pico_get_unique_board_id(&uid);
    static const char hex[] = "0123456789ABCDEF";
    for (int i = 0; i < 6; i++) {
        out[2 * i] = hex[uid.id[2 + i] >> 4];
        out[2 * i + 1] = hex[uid.id[2 + i] & 0xF];
    }
    out[12] = 0;
}

// Lingo protocol versions: [R] lingo_versions (0,2,3,4), [O] digital audio 1.2
static bool lingo_version(uint8_t lingo, uint8_t *maj, uint8_t *min) {
    switch (lingo) {
        case 0x00: *maj = 1; *min = 9; return true;
        case 0x02: *maj = 1; *min = 2; return true;
        case 0x03: *maj = 1; *min = 5; return true;
        case 0x04: *maj = 1; *min = 12; return true;
        case 0x0A: *maj = 1; *min = 2; return true;
        default: return false;
    }
}

// ---------------------------------------------------------------------------------------
// Authentication and digital audio start

static void send_get_dev_auth_info(const req_t *r) {
    send_simple(0x00, 0x14, r);
    st.auth = IAP_AUTH_CERT_REQ;
    st.cert_len = 0;
    log_state(IAP_ST_AUTH, st.auth);
}

// [O] audio.Start: GetAccSampleRateCaps (lingo 0x0A cmd 0x02), sent with a new transaction
static void start_digital_audio(void) {
    if (audio_started) return;
    audio_started = true;
    send_simple(0x0A, 0x02, NULL);
}

// ---------------------------------------------------------------------------------------
// Lingo 0x00: General

static void handle_fid_tokens(const req_t *r) {
    // [O] SetFIDTokenValues / ackFIDTokenValue
    buf_t b = {0};
    if (r->n < 1) { ack0(r, ACK_BAD_PARAM); return; }
    uint8_t count = r->d[0];
    uint16_t off = 1;
    p8(&b, count);
    for (uint8_t i = 0; i < count && off < r->n; i++) {
        uint8_t len = r->d[off];
        const uint8_t *t = &r->d[off + 1];
        if (len < 2 || off + 1u + len > r->n) break;
        uint8_t type = t[0], sub = t[1];
        uint8_t extra_needed = (type == 0x00 && (sub == 0x02 || sub == 0x03 || sub == 0x04)) ? 1 : 0;
        p8(&b, (uint8_t)(3 + extra_needed));
        p8(&b, type);
        p8(&b, sub);
        p8(&b, 0x00);
        if (extra_needed) p8(&b, len > 2 ? t[2] : 0);   // AccInfoType / PrefClass / ProtocolIndex

        if (type == 0x00 && sub == 0x00 && len >= 3) {   // FIDIdentifyToken: n, lingoes[n], options, devid
            uint8_t nl = t[2];
            uint32_t mask = 0;
            for (uint8_t k = 0; k < nl && 3u + k < len; k++) if (t[3 + k] < 32) mask |= 1u << t[3 + k];
            st.lingoes = mask;
            if (3u + nl + 8u <= len) {
                st.options = g32(&t[3 + nl]);
                st.device_id = g32(&t[3 + nl + 4]);
            }
            st.identified = true;
            log_state(IAP_ST_IDENTIFIED, mask);
        }
        off = (uint16_t)(off + 1 + len);
    }
    send_cmd(0x00, 0x3A, r, &b);
}

static void handle_general(const req_t *r) {
    buf_t b = {0};
    switch (r->cmd) {
        case 0x01: {   // Identify (deprecated) [R]: no response
            if (r->n < 1) break;
            uint8_t lingo = r->d[0];
            st.identified = true;
            st.lingoes = 1u | (1u << 2) | (lingo < 32 ? 1u << lingo : 0) | (lingo == 4 ? 1u << 3 : 0);
            st.extended_mode = (lingo == 4);
            log_state(IAP_ST_IDENTIFIED, st.lingoes);
            break;
        }
        case 0x02:     // ACK from accessory to our command
            break;
        case 0x03:     // RequestRemoteUIMode -> ReturnRemoteUIMode [O][R]
            p8(&b, st.extended_mode ? 1 : 0);
            send_cmd(0x00, 0x04, r, &b);
            break;
        case 0x05:     // EnterRemoteUIMode [O]: pending + success when switching
        case 0x06: {   // ExitRemoteUIMode
            bool enter = r->cmd == 0x05;
            if (st.extended_mode != enter) {
                ack0_pending(r, 300);
                st.extended_mode = enter;
                log_state(IAP_ST_UI_MODE, enter);
            }
            ack0(r, ACK_OK);
            break;
        }
        case 0x07:     // RequestiPodName -> ReturniPodName
            pstr(&b, ipod_name());
            send_cmd(0x00, 0x08, r, &b);
            break;
        case 0x09: {   // RequestiPodSoftwareVersion
            uint8_t v[3];
            identity_sw_version(v);
            pbytes(&b, v, 3);
            send_cmd(0x00, 0x0A, r, &b);
            break;
        }
        case 0x0B: {   // RequestiPodSerialNum
            char s[13];
            serial_string(s);
            pstr(&b, s);
            send_cmd(0x00, 0x0C, r, &b);
            break;
        }
        case 0x0D: {   // RequestiPodModelNum: u32 model id + string
            uint32_t id;
            const char *name;
            identity_model(&id, &name);
            p32(&b, id);
            pstr(&b, name);
            send_cmd(0x00, 0x0E, r, &b);
            break;
        }
        case 0x0F: {   // RequestLingoProtocolVersion [R]
            uint8_t maj, min;
            if (r->n < 1 || !lingo_version(r->d[0], &maj, &min)) { ack0(r, ACK_BAD_PARAM); break; }
            p8(&b, r->d[0]); p8(&b, maj); p8(&b, min);
            send_cmd(0x00, 0x10, r, &b);
            break;
        }
        case 0x11:     // RequestTransportMaxPayloadSize [O] 65535
            p16(&b, 0xFFFF);
            send_cmd(0x00, 0x12, r, &b);
            break;
        case 0x13: {   // IdentifyDeviceLingoes: lingoes, options, device id [O][R]
            if (r->n < 12) { ack0(r, ACK_BAD_PARAM); break; }
            st.lingoes = g32(&r->d[0]);
            st.options = g32(&r->d[4]);
            st.device_id = g32(&r->d[8]);
            st.identified = true;
            st.extended_mode = false;          // [R] exits extended interface
            st.auth = IAP_AUTH_NONE;           // a new identification restarts authentication
            audio_started = false;
            log_state(IAP_ST_IDENTIFIED, st.lingoes);
            ack0(r, ACK_OK);
            if (st.device_id != 0) send_get_dev_auth_info(r);   // [O] Respond(GetDevAuthenticationInfo)
            break;
        }
        case 0x15: {   // RetDevAuthenticationInfo [O] (v2 sections) + [R] (v1)
            if (r->n < 2) { ack0(r, ACK_BAD_PARAM); break; }
            auth_version_major = r->d[0];
            if (auth_version_major >= 2) {
                if (r->n < 4) { ack0(r, ACK_BAD_PARAM); break; }
                uint8_t cur = r->d[2];
                cert_max_section = r->d[3];
                st.cert_len += (uint32_t)(r->n - 4);
                st.auth = IAP_AUTH_CERT_RX;
                if (cur < cert_max_section) { ack0(r, ACK_OK); break; }
            }
            // All sections received: AckDevAuthenticationInfo(0x00) then challenge.
            p8(&b, 0x00);
            send_cmd(0x00, 0x16, r, &b);
            start_digital_audio();             // [O] audio.Start after the last section
            // GetDevAuthenticationSignature: challenge (20 bytes v2, 16 bytes v1) + retry counter 1 [R]
            buf_t c = {0};
            uint8_t clen = auth_version_major >= 2 ? 20 : 16;
            for (uint8_t i = 0; i < clen; i += 4) {
                uint32_t rnd = get_rand_32();
                for (uint8_t k = 0; k < 4 && i + k < clen; k++) p8(&c, (uint8_t)(rnd >> (8 * k)));
            }
            p8(&c, 0x01);
            send_cmd(0x00, 0x17, NULL, &c);
            st.auth = IAP_AUTH_CHALLENGE;
            log_state(IAP_ST_AUTH, st.auth);
            break;
        }
        case 0x18:     // RetDevAuthenticationSignature -> AckDevAuthenticationStatus passed [O][R]
            p8(&b, 0x00);
            send_cmd(0x00, 0x19, r, &b);
            st.auth = IAP_AUTH_DONE;
            log_state(IAP_ST_AUTH, st.auth);
            break;
        case 0x1A:     // GetiPodAuthenticationInfo: [R] reject, or [O] dummy v1.1 empty cert
            if (cfg.ipod_auth) {
                p8(&b, 1); p8(&b, 1); p8(&b, 0); p8(&b, 0);
                send_cmd(0x00, 0x1B, r, &b);
            } else {
                ack0(r, ACK_CMD_FAILED);
            }
            break;
        case 0x1C:     // AckiPodAuthenticationInfo
        case 0x1F:     // AckiPodAuthenticationStatus
            break;
        case 0x1D:     // GetiPodAuthenticationSignature: [R] reject, or [O] echo challenge
            if (cfg.ipod_auth && r->n >= 20) {
                pbytes(&b, r->d, 20);
                send_cmd(0x00, 0x1E, r, &b);
            } else {
                ack0(r, ACK_CMD_FAILED);
            }
            break;
        case 0x24:     // GetiPodOptions -> 8 zero bytes [O][R]
            p64(&b, 0);
            send_cmd(0x00, 0x25, r, &b);
            break;
        case 0x28:     // RetAccessoryInfo: logged only
            break;
        case 0x29:     // GetiPodPreferences -> class, setting 0 [O]
            if (r->n < 1) { ack0(r, ACK_BAD_PARAM); break; }
            p8(&b, r->d[0]); p8(&b, 0);
            send_cmd(0x00, 0x2A, r, &b);
            break;
        case 0x2B:     // SetiPodPreferences [O]
        case 0x37:     // SetUIMode [O]
        case 0x49:     // SetEventNotification [O]
        case 0x50:     // CancelCommand [O]
            ack0(r, ACK_OK);
            break;
        case 0x35:     // GetUIMode -> RetUIMode [O]
            p8(&b, st.extended_mode ? 1 : 0);
            send_cmd(0x00, 0x36, r, &b);
            break;
        case 0x38:     // StartIDPS
            if (cfg.idps) {
                own_trx = 0;                   // [O] TrxReset
                st.idps = true;
                st.auth = IAP_AUTH_NONE;
                audio_started = false;
                ack0(r, ACK_OK);
            } else {
                ack0(r, ACK_BAD_PARAM);        // [R] default case of a pre-IDPS iPod
            }
            break;
        case 0x39:     // SetFIDTokenValues -> RetFIDTokenValueACKs [O]
            handle_fid_tokens(r);
            break;
        case 0x3B: {   // EndIDPS -> IDPSStatus [O]
            uint8_t s = r->n ? r->d[0] : 0xFF;
            if (s == 0x00) {
                p8(&b, 0x00);
                send_cmd(0x00, 0x3C, r, &b);
                send_get_dev_auth_info(NULL);  // [O] Send (new transaction)
            } else if (s == 0x01) {
                p8(&b, 0x04);
                send_cmd(0x00, 0x3C, r, &b);
            } else if (s == 0x02) {
                p8(&b, 0x06);
                send_cmd(0x00, 0x3C, r, &b);
            }
            break;
        }
        case 0x4B:     // GetiPodOptionsForLingo [O]
            if (r->n < 1) { ack0(r, ACK_BAD_PARAM); break; }
            p8(&b, r->d[0]);
            p64(&b, r->d[0] == 0x00 ? 0x000000063DEF73FFull : 0);
            send_cmd(0x00, 0x4C, r, &b);
            break;
        case 0x4D:     // GetEventNotification [O]
            p64(&b, 0);
            send_cmd(0x00, 0x4E, r, &b);
            break;
        case 0x4F:     // GetSupportedEventNotification [O]
            p64(&b, 0);
            send_cmd(0x00, 0x51, r, &b);
            break;
        case 0x54:     // SetAvailableCurrent: no response [O]
            break;
        case 0x64:     // RequestApplicationLaunch -> failed [O]
            ack0(r, ACK_CMD_FAILED);
            break;
        case 0x65:     // GetNowPlayingFocusApp -> empty string [O]
            pstr(&b, "");
            send_cmd(0x00, 0x66, r, &b);
            break;
        default:
            unhandled(r);
            ack0(r, cfg.idps ? ACK_UNKNOWN_ID : ACK_BAD_PARAM);   // [O] unknown id / [R] bad param
            break;
    }
}

// ---------------------------------------------------------------------------------------
// Lingo 0x02: Simple Remote ([R] iap-lingo2.c button bits)

static uint8_t prev_buttons[2];

static void handle_buttons(const uint8_t *d, uint16_t n) {
    uint8_t b0 = n > 0 ? d[0] : 0, b1 = n > 1 ? d[1] : 0;
    uint8_t p0 = (uint8_t)(b0 & ~prev_buttons[0]), p1 = (uint8_t)(b1 & ~prev_buttons[1]);
    prev_buttons[0] = b0;
    prev_buttons[1] = b1;
    if (p0 & 0x01) player_toggle();
    if (p0 & 0x08) player_next();
    if (p0 & 0x10) player_prev();
    if (p0 & 0x80) player_stop();
    if (p1 & 0x01) player_play();
    if (p1 & 0x02) player_pause();
}

static void handle_simple_remote(const req_t *r) {
    switch (r->cmd) {
        case 0x00:     // ContextButtonStatus: no response
            handle_buttons(r->d, r->n);
            break;
        case 0x04:     // AudioButtonStatus: same buttons in bytes 0/1, ACK [R]
            handle_buttons(r->d, r->n);
            ack_lingo(r, 0x01, ACK_OK);
            break;
        default:
            unhandled(r);
            ack_lingo(r, 0x01, ACK_BAD_PARAM);
            break;
    }
}

// ---------------------------------------------------------------------------------------
// Lingo 0x03: Display Remote ([R] iap-lingo3.c)

static uint8_t play_status_byte(void) {
    switch (player_state()) {
        case PLAYER_PLAYING: return 0x01;
        case PLAYER_PAUSED:  return 0x02;
        default:             return 0x00;
    }
}

static void handle_display_remote(const req_t *r) {
    buf_t b = {0};
    switch (r->cmd) {
        case 0x01: p32(&b, 0); send_cmd(0x03, 0x02, r, &b); break;          // GetCurrentEQProfileIndex
        case 0x03: ack_lingo(r, 0x00, ACK_OK); break;                       // SetCurrentEQProfileIndex
        case 0x04: p32(&b, 1); send_cmd(0x03, 0x05, r, &b); break;          // GetNumEQProfiles
        case 0x06: pstr(&b, "Default"); send_cmd(0x03, 0x07, r, &b); break; // GetIndexedEQProfileName
        case 0x08:                                                          // SetRemoteEventNotification
            if (r->n < 4) { ack_lingo(r, 0x00, ACK_BAD_PARAM); break; }
            st.remote_notify_mask = g32(r->d);
            last_pos_l3 = 0xFFFFFFFF;
            last_state_l3 = (player_state_t)0xFF;
            log_state(IAP_ST_NOTIFY_MASK, st.remote_notify_mask);
            ack_lingo(r, 0x00, ACK_OK);
            break;
        case 0x0A: p32(&b, 0); send_cmd(0x03, 0x0B, r, &b); break;          // GetRemoteEventStatus
        case 0x0C: {                                                        // GetiPodStateInfo
            if (r->n < 1) { ack_lingo(r, 0x00, ACK_BAD_PARAM); break; }
            uint8_t type = r->d[0];
            p8(&b, type);
            switch (type) {
                case 0x00: p32(&b, player_position_ms()); break;
                case 0x01: p32(&b, player_current()); break;
                case 0x02: p32(&b, player_current()); p16(&b, 0x0000); p16(&b, 0xFFFF); break;
                case 0x03: p8(&b, play_status_byte()); break;
                case 0x07: p8(&b, 0); break;    // shuffle off
                case 0x08: p8(&b, 0); break;    // repeat off
                default: unhandled(r); ack_lingo(r, 0x00, ACK_BAD_PARAM); return;
            }
            send_cmd(0x03, 0x0D, r, &b);
            break;
        }
        case 0x0F:                                                          // GetPlayStatus
            p8(&b, play_status_byte());
            if (player_state() == PLAYER_STOPPED) { p32(&b, 0); p32(&b, 0); p32(&b, 0); }
            else { p32(&b, player_current()); p32(&b, player_track_length_ms(player_current())); p32(&b, player_position_ms()); }
            send_cmd(0x03, 0x10, r, &b);
            break;
        case 0x11:                                                          // SetCurrentPlayingTrack
            if (r->n < 4 || g32(r->d) >= player_track_count()) { ack_lingo(r, 0x00, ACK_BAD_PARAM); break; }
            player_select(g32(r->d));
            ack_lingo(r, 0x00, ACK_OK);
            break;
        case 0x12: {                                                        // GetIndexedPlayingTrackInfo
            if (r->n < 7) { ack_lingo(r, 0x00, ACK_BAD_PARAM); break; }
            uint8_t type = r->d[0];
            uint32_t idx = g32(&r->d[1]);
            if (idx >= player_track_count()) { ack_lingo(r, 0x00, ACK_BAD_PARAM); break; }
            p8(&b, type);
            switch (type) {
                case 0x00: p32(&b, 0); p32(&b, player_track_length_ms(idx)); p16(&b, 0); break;
                case 0x01: p32(&b, 0); pstr(&b, ""); break;
                case 0x02: pstr(&b, player_artist(idx)); break;
                case 0x03: pstr(&b, player_album(idx)); break;
                case 0x04: pstr(&b, player_genre(idx)); break;
                case 0x05: pstr(&b, player_title(idx)); break;
                case 0x06: pstr(&b, ""); break;
                case 0x07: p8(&b, 0); p16(&b, 0); pstr(&b, ""); break;
                default: unhandled(r); ack_lingo(r, 0x00, ACK_BAD_PARAM); return;
            }
            send_cmd(0x03, 0x13, r, &b);
            break;
        }
        case 0x14: p32(&b, player_track_count()); send_cmd(0x03, 0x15, r, &b); break; // GetNumPlayingTracks
        default:
            unhandled(r);
            ack_lingo(r, 0x00, ACK_BAD_PARAM);
            break;
    }
}

// ---------------------------------------------------------------------------------------
// Lingo 0x04: Extended Interface ([R] iap-lingo4.c, [O] lingo-extremote/handler.go)

static uint32_t db_count(uint8_t cat, bool *known) {
    *known = true;
    switch (cat) {
        case 0x01: return 1;                       // playlists (main library)
        case 0x02: return player_track_count();    // artists (one per track)
        case 0x03: return 1;                       // albums
        case 0x04: return 1;                       // genres
        case 0x05: return player_track_count();    // tracks
        case 0x06: case 0x07: case 0x08: case 0x09: return 0;
        default: *known = false; return 0;
    }
}

static const char *db_name(uint8_t cat, uint32_t i) {
    switch (cat) {
        case 0x01: return ipod_name();
        case 0x02: return player_artist(i);
        case 0x03: return player_album(i);
        case 0x04: return player_genre(i);
        case 0x05: return player_title(i);
        default: return "";
    }
}

static void handle_track_info(const req_t *r) {   // GetIndexedPlayingTrackInfo 0x000C [R]
    buf_t b = {0};
    if (r->n < 7) { ack4(r, ACK_BAD_PARAM); return; }
    uint8_t type = r->d[0];
    uint32_t idx = g32(&r->d[1]);
    if (idx >= player_track_count()) { ack4(r, ACK_BAD_PARAM); return; }
    p8(&b, type);
    switch (type) {
        case 0x00: p32(&b, 0); p32(&b, player_track_length_ms(idx)); p16(&b, 0); break; // caps, length, chapters
        case 0x01: p8(&b, 0); break;                                                    // podcast name ""
        case 0x02: for (int i = 0; i < 8; i++) p8(&b, 0); break;                        // release date unknown
        case 0x03: case 0x04: p8(&b, 0); p16(&b, 0); p8(&b, 0); break;                  // description/lyrics ""
        case 0x05: pstr(&b, player_genre(idx)); break;
        case 0x06: pstr(&b, ""); break;                                                 // composer
        case 0x07: p16(&b, 0); p16(&b, 0); break;                                       // artwork count
        default: unhandled(r); ack4(r, ACK_BAD_PARAM); return;
    }
    send_cmd(0x04, 0x000D, r, &b);
}

static void handle_play_control(const req_t *r) {   // PlayControl 0x0029, codes [O] PlayControlCmd
    if (r->n < 1) { ack4(r, ACK_BAD_PARAM); return; }
    switch (r->d[0]) {
        case 0x01: player_toggle(); break;
        case 0x02: player_stop(); break;
        case 0x03: case 0x08: player_next(); break;
        case 0x04: case 0x09: player_prev(); break;
        case 0x05: case 0x06:                                            // start FF / REW, only while playing [R]
            if (!player_seek_start(r->d[0] == 0x05)) { ack4(r, ACK_CMD_FAILED); return; }
            break;
        case 0x07: player_seek_stop(); break;                            // end FF / REW
        case 0x0C: case 0x0D: break;                                     // chapter: no-op
        case 0x0A: player_play(); break;
        case 0x0B: player_pause(); break;
        default: ack4(r, ACK_BAD_PARAM); return;
    }
    ack4(r, ACK_OK);
}

static void handle_extended(const req_t *r) {
    buf_t b = {0};
    switch (r->cmd) {
        case 0x0001: break;                                                        // ACK from accessory
        case 0x0002: p32(&b, 0); p32(&b, 1); send_cmd(0x04, 0x0003, r, &b); break; // ChapterInfo [O]
        case 0x0004: ack4(r, ACK_OK); break;                                       // SetCurrentPlayingTrackChapter [O]
        case 0x0005: p32(&b, 0); p32(&b, 0); send_cmd(0x04, 0x0006, r, &b); break; // ChapterPlayStatus [O]
        case 0x0007: pstr(&b, "chapter"); send_cmd(0x04, 0x0008, r, &b); break;   // ChapterName [O]
        case 0x0009: p8(&b, 0); send_cmd(0x04, 0x000A, r, &b); break;             // GetAudiobookSpeed [O]
        case 0x000B: ack4(r, ACK_OK); break;                                       // SetAudiobookSpeed [O]
        case 0x000C: handle_track_info(r); break;
        case 0x000E: send_cmd(0x04, 0x000F, r, &b); break;                         // GetArtworkFormats: none [O]
        case 0x0010: ack4(r, ACK_CMD_FAILED); break;                               // GetTrackArtworkData [O]
        case 0x0012: p8(&b, 1); p8(&b, 12); send_cmd(0x04, 0x0013, r, &b); break;  // RequestProtocolVersion [R]
        case 0x0014: pstr(&b, ipod_name()); send_cmd(0x04, 0x0015, r, &b); break;  // RequestiPodName [R]
        case 0x0016:                                                               // ResetDBSelection [O]
        case 0x0017:                                                               // SelectDBRecord [O]
        case 0x0038:                                                               // SelectSortDBRecord
        case 0x0026:                                                               // SetPlayStatusChangeNotification
        case 0x0031: case 0x002E: case 0x0032:                                     // SetRepeat/Shuffle/DisplayImage [O]
            if (r->cmd == 0x0026) {
                // [R] 1 byte: 0 = off, else bits 0,2,3,5; 4 byte form: bit mask
                if (r->n >= 4) st.pb_notify_mask = g32(r->d);
                else st.pb_notify_mask = (r->n >= 1 && r->d[0]) ? 0x2Du : 0;
                last_pos_l4 = 0xFFFFFFFF;
                last_state_l4 = player_state();
                last_seek_l4 = player_seek_dir();
                seen_track_changes = player_track_change_count();
                log_state(IAP_ST_NOTIFY_MASK, st.pb_notify_mask);
            }
            ack4(r, ACK_OK);
            break;
        case 0x0018: {                                                             // GetNumberCategorizedDBRecords
            bool known;
            if (r->n < 1) { ack4(r, ACK_BAD_PARAM); break; }
            uint32_t c = db_count(r->d[0], &known);
            if (!known) { ack4(r, ACK_UNKNOWN_DB); break; }
            p32(&b, c);
            send_cmd(0x04, 0x0019, r, &b);
            break;
        }
        case 0x001A: {                                                             // RetrieveCategorizedDatabaseRecords
            bool known;
            if (r->n < 9) { ack4(r, ACK_BAD_PARAM); break; }
            uint8_t cat = r->d[0];
            uint32_t start = g32(&r->d[1]), count = g32(&r->d[5]);
            uint32_t total = db_count(cat, &known);
            if (!known) { ack4(r, ACK_UNKNOWN_DB); break; }
            if (start >= total) { ack4(r, ACK_BAD_PARAM); break; }
            // count -1 = all from start; compared by subtraction so start + count cannot wrap
            uint32_t end = (count > total - start) ? total : start + count;
            for (uint32_t i = start; i < end; i++) {
                buf_t rec = {0};
                p32(&rec, i);
                pstr(&rec, db_name(cat, i));
                send_cmd(0x04, 0x001B, r, &rec);
            }
            break;
        }
        case 0x001C:                                                               // GetPlayStatus [R][O]
            p32(&b, player_track_length_ms(player_current()));
            p32(&b, player_position_ms());
            p8(&b, play_status_byte());
            send_cmd(0x04, 0x001D, r, &b);
            break;
        case 0x001E: p32(&b, player_current()); send_cmd(0x04, 0x001F, r, &b); break;
        case 0x0020: case 0x0022: case 0x0024: {                                   // title / artist / album
            if (r->n < 4 || g32(r->d) >= player_track_count()) { ack4(r, ACK_BAD_PARAM); break; }
            uint32_t idx = g32(r->d);
            pstr(&b, r->cmd == 0x0020 ? player_title(idx) : r->cmd == 0x0022 ? player_artist(idx) : player_album(idx));
            send_cmd(0x04, (uint16_t)(r->cmd + 1), r, &b);
            break;
        }
        case 0x0028: {                                                             // PlayCurrentSelection [R]
            if (r->n < 4) { ack4(r, ACK_BAD_PARAM); break; }
            uint32_t idx = g32(r->d);
            // -1: first track of the selection on an iPod ([R]). The virtual playlist has no real first track and
            // index 0 would skip on the phone (player_select), so play the current track.
            if (idx == 0xFFFFFFFF) idx = player_current();
            if (idx >= player_track_count()) { ack4(r, ACK_BAD_PARAM); break; }
            player_select(idx);
            player_play();
            ack4(r, ACK_OK);
            break;
        }
        case 0x0029: handle_play_control(r); break;
        case 0x002A: send_cmd(0x04, 0x002B, r, &b); break;                         // GetTrackArtworkTimes: none [O]
        case 0x002C: p8(&b, 0); send_cmd(0x04, 0x002D, r, &b); break;              // GetShuffle: off
        case 0x002F: p8(&b, 0); send_cmd(0x04, 0x0030, r, &b); break;              // GetRepeat: off
        case 0x0033: case 0x0039:                                                  // display image limits [O]
            p16(&b, 640); p16(&b, 960); p8(&b, 0x01);
            send_cmd(0x04, (uint16_t)(r->cmd + 1), r, &b);
            break;
        case 0x0035: p32(&b, player_track_count()); send_cmd(0x04, 0x0036, r, &b); break;
        case 0x0037:                                                               // SetCurrentPlayingTrack
            if (r->n < 4 || g32(r->d) >= player_track_count()) { ack4(r, ACK_BAD_PARAM); break; }
            player_select(g32(r->d));
            ack4(r, ACK_OK);
            break;
        case 0x003B: ack4(r, ACK_CMD_FAILED); break;                               // ResetDBSelectionHierarchy [O]
        default:
            unhandled(r);
            ack4(r, ACK_BAD_PARAM);
            break;
    }
}

// ---------------------------------------------------------------------------------------
// Lingo 0x0A: Digital Audio ([O] lingo-audio)

static void handle_digital_audio(const req_t *r) {
    switch (r->cmd) {
        case 0x00: break;                                  // AccAck
        case 0x03: {                                       // RetAccSampleRateCaps -> TrackNewAudioAttributes
            uint32_t rate = 44100;
            bool has44 = false;
            for (uint16_t i = 0; i + 4 <= r->n; i += 4) if (g32(&r->d[i]) == 44100) has44 = true;
            if (!has44 && r->n >= 4) rate = g32(r->d);
            buf_t b = {0};
            p32(&b, rate);
            p32(&b, 0);    // sound check
            p32(&b, 0);    // volume adjustment
            send_cmd(0x0A, 0x04, r, &b);
            st.acc_sample_rate = rate;
            log_state(IAP_ST_SAMPLE_RATE, rate);
            break;
        }
        default:
            unhandled(r);
            ack_lingo(r, 0x01, ACK_BAD_PARAM);
            break;
    }
}

// ---------------------------------------------------------------------------------------
// Packet entry

void iap_on_packet(const uint8_t *p, uint16_t len) {
    req_t r = {0};
    r.lingo = p[0];
    uint16_t hdr = (r.lingo == 0x04) ? 3 : 2;
    if (len < hdr) {
        uint8_t code = IAP_ERR_SHORT;
        flashlog_write2(PLOG_IAP_ERR, &code, 1, p, len);
        return;
    }
    r.cmd = (r.lingo == 0x04) ? g16(&p[1]) : p[1];

    // Transaction id handling [O] CommandSerde.handleCmdID
    bool trx_before = st.trx;
    if (r.lingo == 0x00 && r.cmd == 0x13) st.trx = false;
    if (r.lingo == 0x00 && r.cmd == 0x38 && cfg.idps) st.trx = true;
    if (st.trx != trx_before) log_state(IAP_ST_TRX_ENABLED, st.trx);

    if (st.trx && len >= hdr + 2) {
        r.has_trx = true;
        r.trx = g16(&p[hdr]);
        hdr = (uint16_t)(hdr + 2);
    }
    r.d = p + hdr;
    r.n = (uint16_t)(len - hdr);

    uint8_t flags = r.has_trx ? PLOG_IAP_FLAG_TRX : 0;
    flashlog_write2(PLOG_IAP_RX, &flags, 1, p, len);
    st.rx_packets++;
    rx_since_active++;
    st.last_lingo = r.lingo;
    st.last_lingo_cmd = r.cmd;

    switch (r.lingo) {
        case 0x00: handle_general(&r); break;
        case 0x02: handle_simple_remote(&r); break;
        case 0x03: handle_display_remote(&r); break;
        case 0x04: handle_extended(&r); break;
        case 0x0A: handle_digital_audio(&r); break;
        default:
            unhandled(&r);
            ack0(&r, ACK_BAD_PARAM);
            break;
    }
}

// ---------------------------------------------------------------------------------------
// Periodic: RequestIdentify on silence, play status notifications

static void notify_l4(uint8_t code, bool with_value, uint32_t value) {
    buf_t b = {0};
    p8(&b, code);
    if (with_value) p32(&b, value);
    send_cmd(0x04, 0x0027, NULL, &b);
}

static void notify_l3(uint8_t type, const buf_t *data) {
    buf_t b = {0};
    p8(&b, type);
    if (data) pbytes(&b, data->b, data->n);
    send_cmd(0x03, 0x09, NULL, &b);
}

static void notifications(void) {
    uint64_t now = time_us_64();
    uint32_t tc = player_track_change_count();
    bool track_changed = tc != seen_track_changes;
    seen_track_changes = tc;
    player_state_t ps = player_state();
    bool pos_tick = now - last_pos_notify_us >= 500000;
    if (pos_tick) last_pos_notify_us = now;

    // Lingo 4 PlayStatusChangeNotification [R] iap_periodic: bit0 stopped + seek stop, bit2 track index, bit3 position
    uint32_t m4 = st.pb_notify_mask;
    int sd = player_seek_dir();
    if (m4) {
        if ((m4 & (1u << 2)) && track_changed) notify_l4(0x01, true, player_current());
        if ((m4 & (1u << 0)) && ps == PLAYER_STOPPED && last_state_l4 != PLAYER_STOPPED) notify_l4(0x00, false, 0);
        if ((m4 & (1u << 0)) && last_seek_l4 && !sd) notify_l4(last_seek_l4 > 0 ? 0x02 : 0x03, false, 0);
        last_state_l4 = ps;
        if ((m4 & (1u << 3)) && pos_tick && ps == PLAYER_PLAYING) {
            uint32_t pos = player_position_ms();
            if (pos != last_pos_l4) { notify_l4(0x04, true, pos); last_pos_l4 = pos; }
        }
    }
    last_seek_l4 = sd;

    // Lingo 3 RemoteEventNotification [R]: bit0 position ms, bit1 track index, bit3 play status
    uint32_t m3 = st.remote_notify_mask;
    if (m3) {
        buf_t d = {0};
        if ((m3 & (1u << 1)) && track_changed) { p32(&d, player_current()); notify_l3(0x01, &d); }
        if ((m3 & (1u << 3)) && ps != last_state_l3) { d.n = 0; p8(&d, play_status_byte()); notify_l3(0x03, &d); }
        last_state_l3 = ps;
        if ((m3 & (1u << 0)) && pos_tick) {
            uint32_t pos = player_position_ms();
            if (pos != last_pos_l3) { d.n = 0; p32(&d, pos); notify_l3(0x00, &d); last_pos_l3 = pos; }
        }
    }
}

void iap_task(void) {
    static uint64_t last_tick;
    uint64_t now = time_us_64();
    if (now - last_tick < 50000) return;
    last_tick = now;
    if (!active_since_us) return;

    if (cfg.req_identify_s && !req_identify_sent && rx_since_active == 0 &&
        now - active_since_us > (uint64_t)cfg.req_identify_s * 1000000u) {
        req_identify_sent = true;
        send_simple(0x00, 0x00, NULL);   // RequestIdentify ([O] general.go id 0x00)
    }
    notifications();
}

void iap_on_active(bool active) {
    uint32_t rx = st.rx_packets, tx = st.tx_packets;
    memset(&st, 0, sizeof st);
    st.rx_packets = rx;    // keep totals for diagnostics
    st.tx_packets = tx;
    own_trx = 0;
    audio_started = false;
    req_identify_sent = false;
    rx_since_active = 0;
    prev_buttons[0] = prev_buttons[1] = 0;
    if (!active) player_seek_stop();   // USB reset while a seek button is held: its release never arrives
    active_since_us = active ? time_us_64() : 0;
    iap_link_reset();
    flashlog_printf(PLOG_TEXT, "iap %s", active ? "active" : "inactive");
}

void iap_init(const config_t *c) {
    cfg = *c;
    memset(&st, 0, sizeof st);
}

const iap_status_t *iap_status(void) { return &st; }
