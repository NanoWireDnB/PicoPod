// A2DP sink setup, SBC media handling and resampling: adapted from BTstack example/a2dp_sink_demo.c
// (BlueKitchen GmbH, BTstack license; used under the Raspberry Pi BTstack license, see
// pico-sdk/src/rp2_common/pico_btstack/LICENSE.RP).
//
// Differences to the demo: SBC is decoded immediately on reception (core 0) into a lock-free
// PCM ring that the USB iso endpoint drains on core 1; no btstack_audio sink; AVRCP in bt_player.c.
#include "bt_audio.h"

#include <string.h>

#include "btstack.h"
#include "btstack_resample.h"
#include "btstack_tlv_flash_bank.h"
#include "classic/btstack_link_key_db_tlv.h"
#include "hardware/sync.h"
#include "pico/time.h"
#include "log/flashlog.h"

#include "bt_flash_bank.h"
#include "bt_log.h"

#define NUM_CHANNELS            2
#define SBC_MAX_FRAMES_PER_CB   128     // PCM frames per decoder callback (16 blocks x 8 subbands)
#define RESAMPLE_OUT_FRAMES     (SBC_MAX_FRAMES_PER_CB + 16)

// PCM ring: one stereo frame (2 x int16) per entry. Single producer (core 0), single consumer (core 1).
#define RING_FRAMES     8192u           // power of two, ~186 ms at 44.1 kHz
#define FILL_START      3072u           // start playout at ~70 ms
#define FILL_LOW        2560u           // below: stretch (produce more output frames)
#define FILL_HIGH       3584u           // above: compress
// Q16 offset while outside the band: 0.05 %, several times the expected clock drift (~0.01 %)
// and far below audibility. The demo uses 0x100 (0.4 %) with a much smaller buffer.
#define COMPENSATION    0x20u
// USB counts as streaming if the iso endpoint requested data within this time (1 packet per ms).
#define USB_IDLE_US     20000u
// Reconnect to the last phone (like headphones): first attempt shortly after power on, then
// periodically while no A2DP connection exists.
#define RECONNECT_FIRST_MS  1000u
#define RECONNECT_EVERY_MS  15000u
#define TLV_TAG_LAST_PHONE  0x50484F4Eu       // 'PHON': address of the last connected phone
// Phones abort an unanswered pairing after ~30 s; reject a bit earlier so the log shows our timeout.
#define PAIRING_CONFIRM_MS  25000u
enum { PAIR_REJECT_TIMEOUT = 0, PAIR_REJECT_BUSY = 1 };   // BT_EV_PAIR_REJECTED value

static uint32_t ring[RING_FRAMES];
static volatile uint32_t ring_wr;           // frames written (core 0 only)
static volatile uint32_t ring_rd;           // frames read (core 1 only)
static volatile bool playing;               // core 0 only: core 1 drains the ring while set
static volatile uint32_t flush_req;         // core 0 only: core 1 discards the ring when != flush_ack
static volatile uint32_t flush_ack;         // core 1 only
static volatile uint32_t starve_events;     // core 1 only: ring ran empty while playing
static volatile uint32_t usb_rate;          // core 1 only: last rate requested by the USB host
static volatile uint32_t usb_seen_us;       // core 1 only: time of the last request

// statistics (owner core in brackets)
static volatile uint32_t frames_out, underruns;     // [1]
static uint32_t frames_in, overruns;                // [0]
static uint32_t fill_min = UINT32_MAX, fill_max;    // [0], at write time
static uint32_t seen_starve_events;                 // [0]

static btstack_resample_t resampler;
static uint32_t resample_min_factor;
static uint32_t current_factor = 0x10000;
static uint32_t sbc_rate;                           // negotiated SBC sampling rate
static const btstack_sbc_decoder_t *sbc_decoder;
static btstack_sbc_decoder_bluedroid_t sbc_ctx;
static bool decoder_ready;
static uint32_t media_packets;
static uint64_t last_media_us;
static uint16_t a2dp_cid;                   // active phone; events of other A2DP connections are ignored
static bd_addr_t phone_addr;                // address of the active phone (valid while a2dp_cid != 0)

static btstack_tlv_flash_bank_t tlv_ctx;
static const btstack_tlv_t *tlv;
static btstack_timer_source_t reconnect_timer;
static bool connecting;                      // outgoing A2DP connection attempt in progress
static bool reconnect_suspended;             // phone user pressed "disconnect": until restart or next connect
static hci_con_handle_t a2dp_con_handle = HCI_CON_HANDLE_INVALID;
static bool pairing_pending;                 // SSP confirmation waits for BOOTSEL
static bd_addr_t pairing_addr;
static btstack_timer_source_t pairing_timer;
static btstack_packet_callback_registration_t hci_cb_reg;
static uint8_t sdp_a2dp_sink_buf[150];

// 44.1 and 48 kHz, all stereo modes (no mono); any block length / subbands / allocation; bitpool 2..53.
static uint8_t sbc_capabilities[] = {
    ((AVDTP_SBC_44100 | AVDTP_SBC_48000) << 4) | AVDTP_SBC_JOINT_STEREO | AVDTP_SBC_STEREO | AVDTP_SBC_DUAL_CHANNEL,
    0xFF, 2, 53
};
static uint8_t sbc_configuration[4];

// ---------------------------------------------------------------------------------------
// Logging

void bt_audio_log_stats(void) {
    if (!a2dp_cid) return;
    plog_bt_audio_t s = {
        .frames_in = frames_in,
        .frames_out = frames_out,
        .underruns = underruns,
        .overruns = overruns,
        .fill_min = (uint16_t)(fill_min == UINT32_MAX ? 0 : fill_min),
        .fill_max = (uint16_t)fill_max,
        .factor = current_factor,
        .sbc_bad = (uint32_t)sbc_ctx.bad_frames_nr,
        .media_packets = media_packets,
        .media_age_ms = last_media_us ? (uint32_t)((time_us_64() - last_media_us) / 1000) : UINT32_MAX,
    };
    fill_min = UINT32_MAX;
    fill_max = 0;
    flashlog_write(PLOG_BT_AUDIO, &s, sizeof s);
}

// ---------------------------------------------------------------------------------------
// PCM ring, core 1 side

// Frames are copied with memcpy (one stereo frame = 4 bytes): avoids accessing the int16_t buffers through
// uint32_t pointers (strict aliasing); compiles to single loads/stores.
void bt_audio_fill_pcm(int16_t *dst, uint32_t frames, uint32_t rate) {
    usb_rate = rate;
    usb_seen_us = time_us_32();
    uint32_t rd = ring_rd;
    if (flush_ack != flush_req) {
        rd = ring_wr;
        flush_ack = flush_req;
    }
    uint32_t n = 0;
    if (playing) {
        uint32_t avail = ring_wr - rd;
        __dmb();                                    // read ring content after the write index
        n = avail < frames ? avail : frames;
        for (uint32_t i = 0; i < n; i++) memcpy(&dst[2 * i], &ring[(rd + i) & (RING_FRAMES - 1)], sizeof ring[0]);
        if (n < frames) {
            underruns += frames - n;
            starve_events++;
        }
        frames_out += n;
    }
    __dmb();                                        // finish reading before releasing the space
    ring_rd = rd + n;
    memset(&dst[2 * n], 0, (frames - n) * sizeof ring[0]);
}

// ---------------------------------------------------------------------------------------
// PCM ring, core 0 side

static void ring_write(const int16_t *pcm, uint32_t frames) {
    uint32_t wr = ring_wr;
    uint32_t used = wr - ring_rd;
    uint32_t space = RING_FRAMES - used;
    if (frames > space) {
        if (playing) overruns += frames - space;    // otherwise USB is idle and the ring is being trimmed
        frames = space;
    }
    for (uint32_t i = 0; i < frames; i++) memcpy(&ring[(wr + i) & (RING_FRAMES - 1)], &pcm[2 * i], sizeof ring[0]);
    __dmb();                                        // content before index
    ring_wr = wr + frames;
    frames_in += frames;
}

static void playout_stop(void) {
    if (!playing) return;
    playing = false;
    bt_log_event(BT_EV_PLAYOUT, 0, NULL);
}

// Ring ran empty (stream paused or data late): stop playout and rebuffer up to FILL_START.
static void check_starved(void) {
    if (starve_events == seen_starve_events) return;
    seen_starve_events = starve_events;
    playout_stop();
}

void bt_audio_task(void) { check_starved(); }

// Ring level control: start/stop playout and pick the resampling factor for the next block.
// Playout only starts while USB streams; otherwise the ring is discarded once it exceeds
// FILL_START, so streaming (e.g. head unit switching to USB) starts with the nominal latency.
static void update_playout(void) {
    check_starved();
    bool usb_active = time_us_32() - usb_seen_us < USB_IDLE_US;
    if (!usb_active) playout_stop();
    uint32_t fill = ring_wr - ring_rd;
    if (fill < fill_min) fill_min = fill;
    if (fill > fill_max) fill_max = fill;
    if (!playing && fill >= FILL_START) {
        if (usb_active) {
            playing = true;
            bt_log_event(BT_EV_PLAYOUT, 1, NULL);
        } else {
            flush_req++;                            // applied by core 1 on its next request
        }
    }

    uint32_t out_rate = usb_rate ? usb_rate : sbc_rate;
    uint32_t factor = out_rate ? (uint32_t)(((uint64_t)sbc_rate << 16) / out_rate) : 0x10000;
    if (playing) {
        if (fill < FILL_LOW) factor -= COMPENSATION;
        else if (fill > FILL_HIGH) factor += COMPENSATION;
    }
    if (factor < resample_min_factor) factor = resample_min_factor;   // output buffer limit
    if (factor != current_factor) {
        current_factor = factor;
        btstack_resample_set_factor(&resampler, factor);
    }
}

static void handle_pcm_data(int16_t *data, int num_frames, int num_channels, int sample_rate, void *context) {
    (void)sample_rate;
    (void)context;
    if (num_channels != NUM_CHANNELS || num_frames <= 0 || num_frames > SBC_MAX_FRAMES_PER_CB) return;
    static int16_t out[RESAMPLE_OUT_FRAMES * NUM_CHANNELS] __attribute__((aligned(4)));
    update_playout();
    uint32_t n = btstack_resample_block(&resampler, data, (uint32_t)num_frames, out);
    ring_write(out, n);
}

static void decoder_start(void) {
    sbc_decoder = btstack_sbc_decoder_bluedroid_init_instance(&sbc_ctx);
    sbc_decoder->configure(&sbc_ctx, SBC_MODE_STANDARD, handle_pcm_data, NULL);
    btstack_resample_init(&resampler, NUM_CHANNELS);
    resample_min_factor = btstack_resample_get_min_factor_for_output_capacity(SBC_MAX_FRAMES_PER_CB, RESAMPLE_OUT_FRAMES);
    current_factor = 0;                             // forces set_factor on the first block
    playout_stop();
    flush_req++;
    decoder_ready = true;
}

static void decoder_stop(void) {
    decoder_ready = false;
    // Remaining samples play out; the ring then runs empty and playout stops (starve event).
}

// AVDTP media packet: RTP header (12 bytes + CSRC list), 1 byte SBC header, SBC frames.
static void handle_media_packet(uint8_t seid, uint8_t *packet, uint16_t size) {
    (void)seid;
    media_packets++;
    last_media_us = time_us_64();
    if (!decoder_ready || size < 13) return;
    uint32_t pos = 12u + 4u * (packet[0] & 0x0Fu);          // RTP byte 0: V(2) P(1) X(1) CC(4); skip CSRC list
    if (pos + 1 >= size) return;
    pos++;                                                  // SBC header (frame count)
    sbc_decoder->decode_signed_16(&sbc_ctx, 0, packet + pos, (uint16_t)(size - pos));
}

// ---------------------------------------------------------------------------------------
// Last phone / reconnect

static bool load_last_phone(bd_addr_t addr) {
    return tlv && tlv->get_tag(&tlv_ctx, TLV_TAG_LAST_PHONE, addr, sizeof(bd_addr_t)) == (int)sizeof(bd_addr_t);
}

// Stores the address only if it changed (each store programs flash).
static void store_last_phone(const bd_addr_t addr) {
    bd_addr_t old;
    if (!tlv || (load_last_phone(old) && memcmp(old, addr, sizeof old) == 0)) return;
    tlv->store_tag(&tlv_ctx, TLV_TAG_LAST_PHONE, addr, sizeof(bd_addr_t));
}

static void reconnect_handler(btstack_timer_source_t *ts) {
    bd_addr_t addr;
    if (!a2dp_cid && !connecting && !reconnect_suspended && load_last_phone(addr)) {
        uint16_t cid;
        uint8_t st = a2dp_sink_establish_stream(addr, &cid);
        connecting = st == ERROR_CODE_SUCCESS;
        bt_log_event(BT_EV_RECONNECT, st, addr);
    }
    btstack_run_loop_set_timer(ts, RECONNECT_EVERY_MS);
    btstack_run_loop_add_timer(ts);
}

static void reconnect_start(void) {
    btstack_run_loop_remove_timer(&reconnect_timer);
    btstack_run_loop_set_timer_handler(&reconnect_timer, reconnect_handler);
    btstack_run_loop_set_timer(&reconnect_timer, RECONNECT_FIRST_MS);
    btstack_run_loop_add_timer(&reconnect_timer);
}

// ---------------------------------------------------------------------------------------
// Pairing: a new pairing (SSP user confirmation) is answered only after a BOOTSEL press.

static void pairing_end(void) {
    pairing_pending = false;
    btstack_run_loop_remove_timer(&pairing_timer);
}

static void pairing_timeout_handler(btstack_timer_source_t *ts) {
    (void)ts;
    if (!pairing_pending) return;
    gap_ssp_confirmation_negative(pairing_addr);
    bt_log_event(BT_EV_PAIR_REJECTED, PAIR_REJECT_TIMEOUT, pairing_addr);
    pairing_end();
}

static void pairing_request(const bd_addr_t addr) {
    if (pairing_pending && memcmp(addr, pairing_addr, sizeof pairing_addr) != 0) {
        gap_ssp_confirmation_negative(addr);        // one request at a time
        bt_log_event(BT_EV_PAIR_REJECTED, PAIR_REJECT_BUSY, addr);
        return;
    }
    memcpy(pairing_addr, addr, sizeof pairing_addr);
    pairing_pending = true;
    btstack_run_loop_remove_timer(&pairing_timer);
    btstack_run_loop_set_timer_handler(&pairing_timer, pairing_timeout_handler);
    btstack_run_loop_set_timer(&pairing_timer, PAIRING_CONFIRM_MS);
    btstack_run_loop_add_timer(&pairing_timer);
    bt_log_event(BT_EV_PAIR_REQUEST, 0, addr);
}

bool bt_audio_pairing_pending(void) { return pairing_pending; }

bool bt_audio_pairing_confirm(void) {
    if (!pairing_pending) return false;
    gap_ssp_confirmation_response(pairing_addr);
    bt_log_event(BT_EV_PAIRED, 0, pairing_addr);
    pairing_end();
    return true;
}

// ---------------------------------------------------------------------------------------
// BTstack events

static void a2dp_handler(uint8_t packet_type, uint16_t channel, uint8_t *packet, uint16_t size) {
    (void)channel;
    (void)size;
    if (packet_type != HCI_EVENT_PACKET || hci_event_packet_get_type(packet) != HCI_EVENT_A2DP_META) return;
    bd_addr_t addr;
    switch (packet[2]) {
        case A2DP_SUBEVENT_SIGNALING_CONNECTION_ESTABLISHED: {
            connecting = false;                         // also for failed outgoing attempts
            if (a2dp_subevent_signaling_connection_established_get_status(packet) != ERROR_CODE_SUCCESS) break;
            uint16_t cid = a2dp_subevent_signaling_connection_established_get_a2dp_cid(packet);
            a2dp_subevent_signaling_connection_established_get_bd_addr(packet, addr);
            // One phone at a time, the first one wins. A second phone overwrote the active connection and its
            // disconnect then stopped the decoder of the first one (two phones, 2026-12-06).
            if (a2dp_cid && cid != a2dp_cid) {
                flashlog_printf(PLOG_TEXT, "bt: second phone %s, A2DP disconnected", bd_addr_to_str(addr));
                a2dp_sink_disconnect(cid);
                break;
            }
            a2dp_cid = cid;
            a2dp_con_handle = a2dp_subevent_signaling_connection_established_get_con_handle(packet);
            memcpy(phone_addr, addr, sizeof phone_addr);
            reconnect_suspended = false;
            bt_log_event(BT_EV_CONNECTED, a2dp_cid, addr);
            store_last_phone(addr);
            break;
        }
        case A2DP_SUBEVENT_SIGNALING_MEDIA_CODEC_SBC_CONFIGURATION:
            if (a2dp_subevent_signaling_media_codec_sbc_configuration_get_a2dp_cid(packet) != a2dp_cid) break;
            sbc_rate = a2dp_subevent_signaling_media_codec_sbc_configuration_get_sampling_frequency(packet);
            bt_log_event(BT_EV_CODEC, sbc_rate, NULL);
            break;
        case A2DP_SUBEVENT_SIGNALING_MEDIA_CODEC_OTHER_CONFIGURATION:
            if (a2dp_subevent_signaling_media_codec_other_configuration_get_a2dp_cid(packet) != a2dp_cid) break;
            flashlog_printf(PLOG_TEXT, "bt: non-SBC codec configuration ignored");
            break;
        case A2DP_SUBEVENT_STREAM_STARTED:
            if (a2dp_subevent_stream_started_get_a2dp_cid(packet) != a2dp_cid) break;
            decoder_start();
            bt_log_event(BT_EV_STREAM_START, sbc_rate, NULL);
            break;
        case A2DP_SUBEVENT_STREAM_SUSPENDED:
            if (a2dp_subevent_stream_suspended_get_a2dp_cid(packet) != a2dp_cid) break;
            decoder_stop();
            bt_log_event(BT_EV_STREAM_PAUSE, 0, NULL);
            break;
        case A2DP_SUBEVENT_STREAM_RELEASED:
            if (a2dp_subevent_stream_released_get_a2dp_cid(packet) != a2dp_cid) break;
            decoder_stop();
            bt_log_event(BT_EV_STREAM_CLOSE, 0, NULL);
            break;
        case A2DP_SUBEVENT_SIGNALING_CONNECTION_RELEASED:
            if (a2dp_subevent_signaling_connection_released_get_a2dp_cid(packet) != a2dp_cid) break;
            decoder_stop();
            bt_log_event(BT_EV_DISCONNECTED, a2dp_cid, NULL);
            a2dp_cid = 0;
            break;
        default:
            break;
    }
}

static void hci_handler(uint8_t packet_type, uint16_t channel, uint8_t *packet, uint16_t size) {
    (void)channel;
    (void)size;
    if (packet_type != HCI_EVENT_PACKET) return;
    bd_addr_t addr;
    switch (hci_event_packet_get_type(packet)) {
        case BTSTACK_EVENT_STATE:
            if (btstack_event_state_get_state(packet) == HCI_STATE_WORKING) {
                bt_log_event(BT_EV_POWER_ON, 0, NULL);
                reconnect_start();
            }
            break;
        case HCI_EVENT_DISCONNECTION_COMPLETE: {
            uint8_t reason = hci_event_disconnection_complete_get_reason(packet);
            bt_log_event(BT_EV_HCI_DISCONNECT, reason, NULL);
            // "Disconnect" on the phone (0x13) must stick while the ignition stays on; power off (0x15)
            // and out of range (0x08) keep reconnecting. Only the audio phone counts, not e.g. a
            // rejected pairing attempt.
            if (hci_event_disconnection_complete_get_connection_handle(packet) == a2dp_con_handle) {
                a2dp_con_handle = HCI_CON_HANDLE_INVALID;
                if (reason == ERROR_CODE_REMOTE_USER_TERMINATED_CONNECTION) {
                    reconnect_suspended = true;
                    flashlog_printf(PLOG_TEXT, "bt: disconnected by the phone, no auto reconnect until restart");
                }
            }
            break;
        }
        case HCI_EVENT_MODE_CHANGE:
            bt_log_event(BT_EV_LINK_MODE, hci_event_mode_change_get_mode(packet), NULL);
            break;
        case HCI_EVENT_PIN_CODE_REQUEST:             // legacy pairing (pre 2.1 devices): not supported
            hci_event_pin_code_request_get_bd_addr(packet, addr);
            gap_pin_code_negative(addr);
            break;
        case HCI_EVENT_USER_CONFIRMATION_REQUEST:    // SSP "just works": confirmed with BOOTSEL
            hci_event_user_confirmation_request_get_bd_addr(packet, addr);
            pairing_request(addr);
            break;
        case HCI_EVENT_SIMPLE_PAIRING_COMPLETE:      // also when the phone cancels while we wait
            hci_event_simple_pairing_complete_get_bd_addr(packet, addr);
            bt_log_event(BT_EV_PAIR_COMPLETE, hci_event_simple_pairing_complete_get_status(packet), addr);
            if (pairing_pending && memcmp(addr, pairing_addr, sizeof pairing_addr) == 0) pairing_end();
            break;
        default:
            break;
    }
}

// ---------------------------------------------------------------------------------------

bool bt_audio_init(const char *local_name) {
    if (!local_name) return false;

    // Pairing storage via flash_io; replaces the TLV set up by btstack_cyw43_init() (see bt_flash_bank.h).
    tlv = btstack_tlv_flash_bank_init_instance(&tlv_ctx, bt_flash_bank_instance(), NULL);
    btstack_tlv_set_instance(tlv, &tlv_ctx);
    hci_set_link_key_db(btstack_link_key_db_tlv_get_instance(tlv, &tlv_ctx));

    l2cap_init();
    sdp_init();
    a2dp_sink_init();
    a2dp_sink_register_packet_handler(a2dp_handler);
    a2dp_sink_register_media_handler(handle_media_packet);
    avdtp_stream_endpoint_t *ep = a2dp_sink_create_stream_endpoint(AVDTP_AUDIO, AVDTP_CODEC_SBC,
            sbc_capabilities, sizeof sbc_capabilities, sbc_configuration, sizeof sbc_configuration);
    if (!ep) {
        flashlog_printf(PLOG_TEXT, "bt: creating A2DP stream endpoint failed");
        return false;
    }

    memset(sdp_a2dp_sink_buf, 0, sizeof sdp_a2dp_sink_buf);
    a2dp_sink_create_sdp_record(sdp_a2dp_sink_buf, sdp_create_service_record_handle(),
                                AVDTP_SINK_FEATURE_MASK_SPEAKER, NULL, NULL);
    if (de_get_len(sdp_a2dp_sink_buf) > sizeof sdp_a2dp_sink_buf) {
        flashlog_printf(PLOG_TEXT, "bt: SDP record too large");
        return false;
    }
    sdp_register_service(sdp_a2dp_sink_buf);

    gap_set_local_name(local_name);
    gap_discoverable_control(1);
    // Service class Audio + Rendering, major class Audio/Video, minor class Car audio.
    gap_set_class_of_device(0x240420);
    gap_ssp_set_io_capability(SSP_IO_CAPABILITY_NO_INPUT_NO_OUTPUT);
    // No sniff mode: the phone then answers later than BTstack's 250 ms AVRCP response timeout and the answer is
    // lost (all logs until 2026-12-07: 397 of 400 unanswered info requests in sniff, no track read there).
    gap_set_default_link_policy_settings(LM_LINK_POLICY_ENABLE_ROLE_SWITCH);
    gap_set_allow_role_switch(true);

    hci_cb_reg.callback = hci_handler;
    hci_add_event_handler(&hci_cb_reg);
    return true;
}

void bt_audio_power_on(void) { hci_power_control(HCI_POWER_ON); }

uint16_t bt_audio_active_phone(bd_addr_t addr) {
    if (addr && a2dp_cid) memcpy(addr, phone_addr, sizeof(bd_addr_t));
    return a2dp_cid;
}
