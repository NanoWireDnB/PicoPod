// player.h backed by the phone via AVRCP (see bt_player.h).
// AVRCP controller usage follows BTstack example/a2dp_sink_demo.c (BlueKitchen GmbH, BTstack license).
//
// Track index: the head unit skips with SetCurrentPlayingTrack(index +/- 1) (docs/protocol.md). The index
// is a virtual position in a playlist of FALLBACK_TRACKS entries that follows next/prev/track changes
// (concept: vp-pod prev/current/next); the phone's own track number is not used.
#include "sim/player.h"
#include "bt_player.h"

#include <string.h>

#include "btstack.h"
#include "hardware/sync.h"
#include "log/flashlog.h"
#include "pico/time.h"
#include "pico/util/queue.h"

#include "bt_audio.h"
#include "bt_log.h"

#define STR_LEN          64
#define FALLBACK_TRACKS  100u
#define STATUS_POLL_MS   2000u
#define CMD_RETRY_MS     2000u     // drop a command the AVRCP channel did not accept within this time
// Connect AVRCP ourselves if the phone did not within this time after A2DP. An iPhone that opens it does so within
// 0.1 s (all logs until 2026-12-08), Android never does.
#define AVRCP_CONNECT_MS 1000u
#define INFO_TIMEOUT_MS  2000u     // now playing info (possibly fragmented) must complete within this time
// BTstack emits INFO_DONE only when the announced attribute list is fully parsed; with an Android
// phone (Google, 2026-12-03) all 7 attributes arrived but INFO_DONE never did. Commit when quiet.
#define INFO_QUIET_MS    200u
// iPhone without an active media app answers with empty metadata (logs/20261206-214059). Asking again at once
// kept the play status request, and with it the automatic PLAY, from ever being sent.
#define INFO_EMPTY_RETRY_MS 1000u
// Spotify on iOS (2026-12-04) sends two infos per track change ~0.5 s apart, the first with the new
// length but the old title. Without a new next/prev, a further new track within this time keeps vindex.
#define TRACK_SETTLE_MS  1500u
// Android may accept PLAY but not (re)start a media app that was closed (car, 2026-12-05: Audible started
// only after several Play presses; 2026-12-07: Spotify on the 2nd or 3rd PLAY). Repeat the automatic PLAY while
// the phone does not play, for 30 s.
#define AUTOPLAY_RETRY_MS 2000u
#define AUTOPLAY_RETRIES  15u
#define TEXT_NO_DEVICE   "No Device"
#define TEXT_NO_TITLE    "No Title"

typedef enum { CMD_NONE = 0, CMD_PLAY, CMD_PAUSE, CMD_NEXT, CMD_PREV, CMD_FF, CMD_REW, CMD_SEEK_END } cmd_t;

typedef struct {
    uint32_t track_seq;            // increments when the metadata of a (new) track is complete
    player_state_t state;
    uint32_t index, count;
    uint32_t length_ms;
    uint32_t pos_ms;               // position at pos_us (time_us_64)
    uint64_t pos_us;
    char title[STR_LEN], artist[STR_LEN], album[STR_LEN], genre[STR_LEN];
} snapshot_t;

// core 0 -> core 1 (seqlock: version is odd while being written)
static snapshot_t shared;
static volatile uint32_t shared_version;
static queue_t cmd_queue;          // core 1 -> core 0, cmd_t as uint8_t

// ---------------------------------------------------------------------------------------
// Core 0 state

static snapshot_t c0;
static snapshot_t c0_next;         // metadata being collected (now playing info)
// AVRCP belongs to the phone with the active A2DP connection (bt_audio_active_phone). BTstack has room for one
// AVRCP connection only (MAX_NR_AVRCP_CONNECTIONS: controller + target), so AVRCP of another phone is
// disconnected, otherwise the fallback connect for the audio phone would fail.
static uint16_t avrcp_cid;         // published connection
static bd_addr_t avrcp_addr;
// iPhone opens AVRCP up to ~130 ms before A2DP (logs/20261205-142344): held unpublished until A2DP decides.
static uint16_t candidate_cid;
static bd_addr_t candidate_addr;
static uint16_t phone_a2dp_cid;    // last A2DP connection seen by phone_task
static uint64_t phone_since_us;
static bool avrcp_fallback_due;    // fallback connect pending for this A2DP connection (once, like a timer)
static bt_phone_type_t phone_type;
static uint16_t did_vendor, did_source;
static uint8_t did_buf[8];
static bool need_info, need_status;
// A fragmented element attribute response is continued by BTstack itself; another request in
// between would break it. While info_busy, no other AVRCP request is started.
static bool info_busy;
static uint64_t info_since_us;
static uint32_t info_attrs;        // attribute events of the current response
static uint64_t info_last_attr_us;
static uint64_t info_retry_us;     // no info request before this time (after empty metadata)
static uint32_t vindex;            // virtual index (fallback)
static int pending_skip;           // +1/-1: direction of our last next/prev until a new track arrives
static uint64_t vindex_step_us;    // last change of vindex (or first track)
static bool first_info;            // next committed track is the one playing at connection time
static bool radio_wants_play;      // last play/pause wish of the head unit
static bool autoplay_check;        // evaluate radio_wants_play at the first play status after connecting
static uint32_t autoplay_retries;  // remaining PLAY repeats while the phone does not play
static uint64_t autoplay_next_us;
static cmd_t pending_cmd;
static uint64_t pending_since_us;
static uint64_t last_poll_us;
static btstack_context_callback_registration_t sdp_query_request;
static bool sdp_query_registered;
static uint8_t sdp_avrcp_controller_buf[200];

static void clear_next(void);
static void commit_now_playing(void);
static void avrcp_adopt(uint16_t cid, const bd_addr_t addr);

static void publish(void) {
    shared_version++;
    __dmb();
    memcpy(&shared, &c0, sizeof shared);
    __dmb();
    shared_version++;
}

// Steps the virtual index. The PA68L0 re-reads track info only when the index differs from the last
// one it saw (and is below the track count it read), so every new track and the placeholder get a
// new index (car test 3).
static void step_vindex(int dir) {
    vindex = (vindex + (dir < 0 ? FALLBACK_TRACKS - 1 : 1)) % FALLBACK_TRACKS;
    vindex_step_us = time_us_64();
}

static void set_placeholder(void) {
    uint32_t seq = c0.track_seq + 1;
    memset(&c0, 0, sizeof c0);
    c0.track_seq = seq;
    c0.state = PLAYER_PAUSED;
    c0.index = vindex;
    c0.count = FALLBACK_TRACKS;        // constant: the head unit caches the count read at start
    strcpy(c0.title, "PicoPod");
    strcpy(c0.artist, TEXT_NO_DEVICE);
}

// Copies an AVRCP string (not terminated) without cutting a UTF-8 sequence.
static void copy_str(char *dst, const uint8_t *src, uint32_t len) {
    if (len > STR_LEN - 1) {
        len = STR_LEN - 1;
        while (len && (src[len] & 0xC0) == 0x80) len--;
    }
    memcpy(dst, src, len);
    dst[len] = 0;
}

// ---------------------------------------------------------------------------------------
// Core 0: commands

static uint8_t issue(cmd_t c) {
    switch (c) {
        case CMD_PLAY:     return avrcp_controller_play(avrcp_cid);
        case CMD_PAUSE:    return avrcp_controller_pause(avrcp_cid);
        case CMD_NEXT:     return avrcp_controller_forward(avrcp_cid);
        case CMD_PREV:     return avrcp_controller_backward(avrcp_cid);
        case CMD_FF:       return avrcp_controller_press_and_hold_fast_forward(avrcp_cid);
        case CMD_REW:      return avrcp_controller_press_and_hold_rewind(avrcp_cid);
        case CMD_SEEK_END: return avrcp_controller_release_press_and_hold_cmd(avrcp_cid);
        default:           return ERROR_CODE_SUCCESS;
    }
}

// Remembers the head unit's play/pause wish (also while no phone is connected).
static void track_play_wish(cmd_t c) {
    if (c == CMD_PLAY) radio_wants_play = true;
    else if (c == CMD_PAUSE) radio_wants_play = false;
}

// Repeats PLAY until the phone plays or the head unit pauses (bt_player_task).
static void arm_play_retries(uint64_t now) {
    autoplay_retries = AUTOPLAY_RETRIES;
    autoplay_next_us = now + AUTOPLAY_RETRY_MS * 1000u;
}

static void on_command_issued(cmd_t c) {
    bt_log_event(BT_EV_AVRCP_CMD, c, NULL);
    track_play_wish(c);
    if (c == CMD_NEXT) pending_skip = 1;
    else if (c == CMD_PREV) pending_skip = -1;       // phone may restart the track instead
    need_status = true;
}

// Follows the active A2DP phone: drops AVRCP of another phone, adopts or drops a held candidate and connects
// AVRCP once per A2DP connection if the phone did not open it (Android never does, iPhone opens and closes it
// itself: repeating would fight the phone).
static void phone_task(uint64_t now) {
    bd_addr_t addr;
    uint16_t cid = bt_audio_active_phone(addr);
    if (cid != phone_a2dp_cid) {
        phone_a2dp_cid = cid;
        phone_since_us = now;
        avrcp_fallback_due = cid != 0;
        if (cid && avrcp_cid && bd_addr_cmp(avrcp_addr, addr) != 0) {
            flashlog_printf(PLOG_TEXT, "bt: AVRCP of %s is not the audio phone, disconnecting", bd_addr_to_str(avrcp_addr));
            avrcp_disconnect(avrcp_cid);
        }
    }
    if (!cid) return;
    if (candidate_cid) {
        uint16_t c = candidate_cid;
        candidate_cid = 0;
        if (bd_addr_cmp(candidate_addr, addr) == 0) {
            avrcp_adopt(c, candidate_addr);
        } else {
            flashlog_printf(PLOG_TEXT, "bt: AVRCP of %s is not the audio phone, disconnecting", bd_addr_to_str(candidate_addr));
            avrcp_disconnect(c);
        }
    }
    if (avrcp_fallback_due && now - phone_since_us >= AVRCP_CONNECT_MS * 1000u) {
        avrcp_fallback_due = false;
        if (!avrcp_cid) {
            uint16_t c;
            uint8_t st = avrcp_connect(addr, &c);
            flashlog_printf(PLOG_TEXT, "bt: phone did not open AVRCP, connecting (status %u)", st);
        }
    }
}

void bt_player_task(void) {
    uint64_t now = time_us_64();
    phone_task(now);
    if (!avrcp_cid) {
        // The head unit sends Play ~2 s before the phone is connected after power on: keep the wish.
        uint8_t c;
        while (queue_try_remove(&cmd_queue, &c)) track_play_wish((cmd_t)c);
        pending_cmd = CMD_NONE;
        info_busy = false;
        return;
    }
    if (info_busy && info_attrs && now - info_last_attr_us >= INFO_QUIET_MS * 1000u) {
        info_busy = false;
        commit_now_playing();
    }
    if (info_busy) {
        if (now - info_since_us < INFO_TIMEOUT_MS * 1000u) return;
        flashlog_printf(PLOG_TEXT, "bt: now playing info timeout (%lu attributes)", (unsigned long)info_attrs);
        info_busy = false;
        last_poll_us = now;                           // retry info with the next status poll
        need_info = true;
    }
    if (pending_cmd == CMD_NONE) {
        uint8_t c;
        if (queue_try_remove(&cmd_queue, &c)) {
            pending_cmd = (cmd_t)c;
            pending_since_us = now;
            // Also when the phone is connected before the head unit sends its Play (~4.4 s after power on).
            if (pending_cmd == CMD_PLAY) arm_play_retries(now);
        }
    }
    if (pending_cmd == CMD_NONE && autoplay_retries && now >= autoplay_next_us) {
        if (!radio_wants_play || c0.state == PLAYER_PLAYING) {
            autoplay_retries = 0;                     // playing, or the head unit paused meanwhile
        } else {
            autoplay_retries--;
            autoplay_next_us = now + AUTOPLAY_RETRY_MS * 1000u;
            flashlog_printf(PLOG_TEXT, "bt: phone not playing, repeating play (%lu left)",
                            (unsigned long)autoplay_retries);
            pending_cmd = CMD_PLAY;                   // PLAY is not a toggle: repeating is harmless
            pending_since_us = now;
        }
    }
    if (pending_cmd != CMD_NONE) {
        uint8_t st = issue(pending_cmd);
        if (st == ERROR_CODE_SUCCESS) {
            on_command_issued(pending_cmd);
            pending_cmd = CMD_NONE;
        } else if (now - pending_since_us > CMD_RETRY_MS * 1000u) {
            bt_log_event(BT_EV_AVRCP_CMD, (uint32_t)pending_cmd | (uint32_t)st << 8, NULL);
            pending_cmd = CMD_NONE;
        }
        return;                                       // one AVRCP request per pass
    }
    if (need_info && now >= info_retry_us && now - last_poll_us >= 100000u) {
        if (avrcp_controller_get_now_playing_info(avrcp_cid) == ERROR_CODE_SUCCESS) {
            clear_next();                             // no leftovers of an earlier response or phone
            need_info = false;
            info_busy = true;
            info_since_us = now;
            info_attrs = 0;
        }
        return;
    }
    if (need_status || now - last_poll_us >= STATUS_POLL_MS * 1000u) {
        if (avrcp_controller_get_play_status(avrcp_cid) == ERROR_CODE_SUCCESS) {
            need_status = false;
            last_poll_us = now;
        }
    }
}

// ---------------------------------------------------------------------------------------
// Core 0: phone identification (Device ID / PnP Information record of the phone)

static void sdp_did_handler(uint8_t packet_type, uint16_t channel, uint8_t *packet, uint16_t size) {
    (void)channel;
    (void)size;
    if (packet_type != HCI_EVENT_PACKET) return;
    switch (hci_event_packet_get_type(packet)) {
        case SDP_EVENT_QUERY_ATTRIBUTE_VALUE: {
            uint16_t id = sdp_event_query_attribute_byte_get_attribute_id(packet);
            uint16_t len = sdp_event_query_attribute_byte_get_attribute_length(packet);
            uint16_t off = sdp_event_query_attribute_byte_get_data_offset(packet);
            if (len > sizeof did_buf || off >= sizeof did_buf) break;
            did_buf[off] = sdp_event_query_attribute_byte_get_data(packet);
            if (off + 1u != len) break;
            uint16_t v;
            if (!de_element_get_uint16(did_buf, &v)) break;
            if (id == BLUETOOTH_ATTRIBUTE_VENDOR_ID) did_vendor = v;
            else if (id == BLUETOOTH_ATTRIBUTE_VENDOR_ID_SOURCE) did_source = v;
            break;
        }
        case SDP_EVENT_QUERY_COMPLETE:
            phone_type = ((did_source == 1 && did_vendor == BLUETOOTH_COMPANY_ID_APPLE_INC) ||
                          (did_source == 2 && did_vendor == 0x05AC)) ? BT_PHONE_APPLE
                       : did_source ? BT_PHONE_OTHER : BT_PHONE_UNKNOWN;
            bt_log_event(BT_EV_PHONE, (uint32_t)phone_type << 24 | (uint32_t)did_source << 16 | did_vendor, NULL);
            break;
        default:
            break;
    }
}

static void sdp_did_query(void *context) {
    (void)context;
    sdp_query_registered = false;
    if (!avrcp_cid) return;
    did_vendor = did_source = 0;
    sdp_client_query_uuid16(sdp_did_handler, avrcp_addr, BLUETOOTH_SERVICE_CLASS_PNP_INFORMATION);
}

// ---------------------------------------------------------------------------------------
// Core 0: AVRCP events

// Same track as currently published (phones send several change events per track change).
static bool same_track(void) {
    return c0.length_ms == c0_next.length_ms && !strcmp(c0.title, c0_next.title) &&
           !strcmp(c0.artist, c0_next.artist) && !strcmp(c0.album, c0_next.album);
}

static void clear_next(void) { memset(&c0_next, 0, sizeof c0_next); }

static void commit_now_playing(void) {
    if (!c0_next.title[0] && !c0_next.artist[0] && !c0_next.length_ms) {
        need_info = true;                             // player not ready yet: ask again later
        info_retry_us = time_us_64() + INFO_EMPTY_RETRY_MS * 1000u;
        clear_next();
        return;
    }
    // Android without an active media app reports the title "Not Provided" (car, 2026-12-04/05).
    if (!c0_next.artist[0] && !c0_next.length_ms && !strcmp(c0_next.title, "Not Provided")) {
        strcpy(c0_next.title, "PicoPod");
        strcpy(c0_next.artist, TEXT_NO_TITLE);
    }
    uint64_t now = time_us_64();
    if (first_info) {
        first_info = false;
        step_vindex(1);                               // differs from the placeholder's index
    } else if (same_track()) {
        if (pending_skip < 0) pending_skip = 0;       // "previous" restarted the track
        clear_next();
        return;
    } else if (pending_skip || now - vindex_step_us >= TRACK_SETTLE_MS * 1000u) {
        step_vindex(pending_skip);
        pending_skip = 0;
    }
    uint32_t seq = c0.track_seq + 1;
    player_state_t state = c0.state;
    uint32_t pos = 0;
    c0 = c0_next;
    c0.track_seq = seq;
    c0.state = state;
    c0.pos_ms = pos;
    c0.pos_us = time_us_64();
    // Always the virtual index: the phone's track number may repeat the previous index or change
    // the count, both of which the head unit ignores (see step_vindex).
    c0.index = vindex;
    c0.count = FALLBACK_TRACKS;
    publish();
    need_status = true;
    flashlog_printf(PLOG_TEXT, "track %lu/%lu %lums: %s / %s / %s", (unsigned long)c0.index + 1,
                    (unsigned long)c0.count, (unsigned long)c0.length_ms, c0.title, c0.artist, c0.album);
    clear_next();
}

// STOPPED is reported as paused: after "stopped" the PA68L0 stays silent and does not read new tracks, even when
// the phone plays again, until a key is pressed (car, 2026-12-07). From paused it resumes by itself.
static player_state_t map_status(uint8_t s) {
    switch (s) {
        case AVRCP_PLAYBACK_STATUS_PLAYING:
        case AVRCP_PLAYBACK_STATUS_FWD_SEEK:
        case AVRCP_PLAYBACK_STATUS_REV_SEEK: return PLAYER_PLAYING;
        default:                             return PLAYER_PAUSED;
    }
}

// Publishes an AVRCP connection of the audio phone: metadata, status and commands from now on.
static void avrcp_adopt(uint16_t cid, const bd_addr_t addr) {
    avrcp_cid = cid;
    memcpy(avrcp_addr, addr, sizeof avrcp_addr);
    phone_type = BT_PHONE_UNKNOWN;
    bt_log_event(BT_EV_AVRCP, 1, NULL);
    first_info = true;
    pending_skip = 0;
    autoplay_check = true;
    avrcp_controller_enable_notification(avrcp_cid, AVRCP_NOTIFICATION_EVENT_PLAYBACK_STATUS_CHANGED);
    avrcp_controller_enable_notification(avrcp_cid, AVRCP_NOTIFICATION_EVENT_TRACK_CHANGED);
    need_info = need_status = true;
    info_retry_us = 0;
    if (!sdp_query_registered) {
        sdp_query_registered = true;
        sdp_query_request.callback = sdp_did_query;
        sdp_client_register_query_callback(&sdp_query_request);
    }
}

static void avrcp_handler(uint8_t packet_type, uint16_t channel, uint8_t *packet, uint16_t size) {
    (void)channel;
    (void)size;
    if (packet_type != HCI_EVENT_PACKET || hci_event_packet_get_type(packet) != HCI_EVENT_AVRCP_META) return;
    switch (packet[2]) {
        case AVRCP_SUBEVENT_CONNECTION_ESTABLISHED: {
            if (avrcp_subevent_connection_established_get_status(packet) != ERROR_CODE_SUCCESS) break;
            uint16_t cid = avrcp_subevent_connection_established_get_avrcp_cid(packet);
            bd_addr_t addr, phone;
            avrcp_subevent_connection_established_get_bd_addr(packet, addr);
            if (!bt_audio_active_phone(phone)) {
                candidate_cid = cid;                  // decided by phone_task once A2DP is up
                memcpy(candidate_addr, addr, sizeof candidate_addr);
                flashlog_printf(PLOG_TEXT, "bt: AVRCP of %s before A2DP, held", bd_addr_to_str(addr));
            } else if (bd_addr_cmp(addr, phone) != 0) {
                flashlog_printf(PLOG_TEXT, "bt: AVRCP of %s is not the audio phone, disconnecting", bd_addr_to_str(addr));
                avrcp_disconnect(cid);
            } else {
                avrcp_adopt(cid, addr);
            }
            break;
        }
        case AVRCP_SUBEVENT_CONNECTION_RELEASED: {
            uint16_t cid = avrcp_subevent_connection_released_get_avrcp_cid(packet);
            if (cid == candidate_cid) candidate_cid = 0;
            if (cid != avrcp_cid) break;              // candidate or disconnected foreign connection
            avrcp_cid = 0;
            autoplay_check = false;
            autoplay_retries = 0;
            bt_log_event(BT_EV_AVRCP, 0, NULL);
            step_vindex(1);                           // head unit re-reads and shows the placeholder
            set_placeholder();
            publish();
            break;
        }
        default:
            break;
    }
}

static void avrcp_controller_handler(uint8_t packet_type, uint16_t channel, uint8_t *packet, uint16_t size) {
    (void)channel;
    (void)size;
    if (packet_type != HCI_EVENT_PACKET || hci_event_packet_get_type(packet) != HCI_EVENT_AVRCP_META) return;
    if (!avrcp_cid) return;
    switch (packet[2]) {
        case AVRCP_SUBEVENT_NOTIFICATION_PLAYBACK_STATUS_CHANGED: {
            uint8_t s = avrcp_subevent_notification_playback_status_changed_get_play_status(packet);
            bt_log_event(BT_EV_PLAY_STATUS, s, NULL);
            player_state_t st = map_status(s);
            if (st != c0.state) {
                // freeze the interpolated position at the state change
                if (c0.state == PLAYER_PLAYING) c0.pos_ms += (uint32_t)((time_us_64() - c0.pos_us) / 1000);
                c0.pos_us = time_us_64();
                c0.state = st;
                publish();
            }
            need_status = true;
            break;
        }
        case AVRCP_SUBEVENT_OPERATION_COMPLETE:       // phone's answer to a key (play, next, ...)
            if (avrcp_subevent_operation_complete_get_command_opcode(packet) != AVRCP_CMD_OPCODE_PASS_THROUGH) break;
            bt_log_event(BT_EV_AVRCP_RESULT, (uint32_t)avrcp_subevent_operation_complete_get_command_type(packet) << 8 |
                         avrcp_subevent_operation_complete_get_operation_id(packet), NULL);
            break;
        case AVRCP_SUBEVENT_NOTIFICATION_TRACK_CHANGED:
            // Index changes are derived from the committed metadata (commit_now_playing).
            clear_next();
            need_info = true;
            info_retry_us = 0;
            break;
        case AVRCP_SUBEVENT_NOW_PLAYING_TRACK_INFO:          // track number/total: not used (virtual
        case AVRCP_SUBEVENT_NOW_PLAYING_TOTAL_TRACKS_INFO:   // index), but part of the response
            info_attrs++;
            info_last_attr_us = time_us_64();
            break;
        case AVRCP_SUBEVENT_NOW_PLAYING_SONG_LENGTH_MS_INFO:
            info_attrs++;
            info_last_attr_us = time_us_64();
            c0_next.length_ms = avrcp_subevent_now_playing_song_length_ms_info_get_song_length(packet);
            break;
        case AVRCP_SUBEVENT_NOW_PLAYING_TITLE_INFO:
            info_attrs++;
            info_last_attr_us = time_us_64();
            copy_str(c0_next.title, avrcp_subevent_now_playing_title_info_get_value(packet),
                     avrcp_subevent_now_playing_title_info_get_value_len(packet));
            break;
        case AVRCP_SUBEVENT_NOW_PLAYING_ARTIST_INFO:
            info_attrs++;
            info_last_attr_us = time_us_64();
            copy_str(c0_next.artist, avrcp_subevent_now_playing_artist_info_get_value(packet),
                     avrcp_subevent_now_playing_artist_info_get_value_len(packet));
            break;
        case AVRCP_SUBEVENT_NOW_PLAYING_ALBUM_INFO:
            info_attrs++;
            info_last_attr_us = time_us_64();
            copy_str(c0_next.album, avrcp_subevent_now_playing_album_info_get_value(packet),
                     avrcp_subevent_now_playing_album_info_get_value_len(packet));
            break;
        case AVRCP_SUBEVENT_NOW_PLAYING_GENRE_INFO:
            info_attrs++;
            info_last_attr_us = time_us_64();
            copy_str(c0_next.genre, avrcp_subevent_now_playing_genre_info_get_value(packet),
                     avrcp_subevent_now_playing_genre_info_get_value_len(packet));
            break;
        case AVRCP_SUBEVENT_NOW_PLAYING_INFO_DONE:
            if (!info_busy) break;                    // already committed by the quiet time
            info_busy = false;
            commit_now_playing();
            break;
        case AVRCP_SUBEVENT_PLAY_STATUS: {
            uint32_t len = avrcp_subevent_play_status_get_song_length(packet);
            uint32_t pos = avrcp_subevent_play_status_get_song_position(packet);
            if (len != 0xFFFFFFFFu && len) c0.length_ms = len;
            if (pos != 0xFFFFFFFFu) { c0.pos_ms = pos; c0.pos_us = time_us_64(); }
            c0.state = map_status(avrcp_subevent_play_status_get_play_status(packet));
            publish();
            // First status after connecting: start the phone if the head unit wants playback (iPod
            // behaviour after power on). Not if the head unit paused since.
            if (autoplay_check) {
                autoplay_check = false;
                if (radio_wants_play && c0.state != PLAYER_PLAYING && pending_cmd == CMD_NONE) {
                    flashlog_printf(PLOG_TEXT, "bt: head unit wants playback, sending play");
                    pending_cmd = CMD_PLAY;
                    pending_since_us = time_us_64();
                    arm_play_retries(pending_since_us);
                }
            }
            break;
        }
        default:
            break;
    }
}

bool bt_player_init(void) {
    avrcp_init();
    avrcp_controller_init();
    avrcp_register_packet_handler(avrcp_handler);
    avrcp_controller_register_packet_handler(avrcp_controller_handler);

    memset(sdp_avrcp_controller_buf, 0, sizeof sdp_avrcp_controller_buf);
    avrcp_controller_create_sdp_record(sdp_avrcp_controller_buf, sdp_create_service_record_handle(),
                                       AVRCP_FEATURE_MASK_CATEGORY_PLAYER_OR_RECORDER, NULL, NULL);
    if (de_get_len(sdp_avrcp_controller_buf) > sizeof sdp_avrcp_controller_buf) {
        flashlog_printf(PLOG_TEXT, "bt: AVRCP SDP record too large");
        return false;
    }
    sdp_register_service(sdp_avrcp_controller_buf);
    return true;
}

bt_phone_type_t bt_player_phone_type(void) { return phone_type; }

// ---------------------------------------------------------------------------------------
// player.h, core 1 side (player_init runs on core 0 before core 1 starts)

static snapshot_t c1;
static uint32_t c1_version = UINT32_MAX;
static uint32_t c1_track_seq;
static uint32_t c1_track_changes;
static int c1_seek;
static bool c1_seek_end_pending;   // seek release not yet queued (queue was full)

void player_init(void) {
    queue_init(&cmd_queue, 1, 16);
    set_placeholder();
    publish();
}

static bool queue_cmd(cmd_t c) {
    uint8_t v = (uint8_t)c;
    return queue_try_add(&cmd_queue, &v);
}

// Queues a pending seek release first, so it can neither be lost nor end a later seek out of order.
// Returns false while it is still pending (queue full).
static bool flush_seek_end(void) {
    if (c1_seek_end_pending && queue_cmd(CMD_SEEK_END)) c1_seek_end_pending = false;
    return !c1_seek_end_pending;
}

static void post(cmd_t c) {
    if (!flush_seek_end() || !queue_cmd(c)) flashlog_printf(PLOG_TEXT, "bt player: command queue full");
}

// A lost release would leave the phone seeking: kept pending and retried by player_task until queued.
static void end_seek(void) {
    if (!c1_seek) return;
    c1_seek = 0;
    c1_seek_end_pending = true;
    if (!flush_seek_end()) flashlog_printf(PLOG_TEXT, "bt player: command queue full, seek release pending");
}

// Takes over a new consistent snapshot from core 0.
void player_task(void) {
    flush_seek_end();
    uint32_t v = shared_version;
    if ((v & 1u) || v == c1_version) return;
    __dmb();
    snapshot_t tmp;
    memcpy(&tmp, &shared, sizeof tmp);
    __dmb();
    if (shared_version != v) return;              // written meanwhile: retry next loop
    if (tmp.track_seq != c1_track_seq) { c1_track_seq = tmp.track_seq; c1_track_changes++; }
    c1 = tmp;
    c1_version = v;
    if (c1.state != PLAYER_PLAYING) end_seek();   // playback stopped: release the held button
}

uint32_t player_track_count(void) { return c1.count ? c1.count : 1; }
uint32_t player_current(void) { return c1.index; }
player_state_t player_state(void) { return c1.state; }
uint32_t player_track_change_count(void) { return c1_track_changes; }

uint32_t player_position_ms(void) {
    uint64_t pos = c1.pos_ms;
    if (c1.state == PLAYER_PLAYING) pos += (time_us_64() - c1.pos_us) / 1000;
    if (c1.length_ms && pos > c1.length_ms) pos = c1.length_ms;
    return (uint32_t)pos;
}

// Only the current track is known; its data is returned for any index.
uint32_t player_track_length_ms(uint32_t index) { (void)index; return c1.length_ms; }
const char *player_title(uint32_t index) { (void)index; return c1.title; }
const char *player_artist(uint32_t index) { (void)index; return c1.artist; }
const char *player_album(uint32_t index) { (void)index; return c1.album; }
const char *player_genre(uint32_t index) { (void)index; return c1.genre; }

void player_play(void) { end_seek(); post(CMD_PLAY); }
void player_pause(void) { end_seek(); post(CMD_PAUSE); }
void player_stop(void) { end_seek(); post(CMD_PAUSE); }   // AVRCP stop may close the phone's player
void player_toggle(void) { end_seek(); post(c1.state == PLAYER_PLAYING ? CMD_PAUSE : CMD_PLAY); }
void player_next(void) { end_seek(); post(CMD_NEXT); }
void player_prev(void) { end_seek(); post(CMD_PREV); }

// SetCurrentPlayingTrack: one step towards the requested index; the current index is a no-op
// (the head unit re-selects the current track after its own "previous" sequence).
void player_select(uint32_t index) {
    uint32_t n = player_track_count();
    if (index >= n || index == c1.index) return;
    uint32_t fwd = (index + n - c1.index) % n;
    end_seek();
    post(fwd <= n / 2 ? CMD_NEXT : CMD_PREV);
}

bool player_seek_start(bool forward) {
    if (c1.state != PLAYER_PLAYING) return false;
    end_seek();
    c1_seek = forward ? 1 : -1;
    post(forward ? CMD_FF : CMD_REW);
    return true;
}

void player_seek_stop(void) { end_seek(); }
int player_seek_dir(void) { return c1_seek; }
