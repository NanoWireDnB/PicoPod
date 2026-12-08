// Event record types of the persistent log. Keep in sync with tools/plog.py.
#pragma once

#define PLOG_RECORD_MAGIC     0xA7u
#define PLOG_FORMAT_VERSION   1u
#define PLOG_MAX_PAYLOAD      600u

enum plog_type {
    // session / system
    PLOG_SESSION_START  = 0x01, // plog_session_t
    PLOG_HEARTBEAT      = 0x02, // plog_heartbeat_t
    PLOG_MARKER         = 0x03, // u16 number, text
    PLOG_TEXT           = 0x04, // free text (info / error)
    PLOG_BUTTON         = 0x05, // u8 action (0 = short, 1 = long)
    PLOG_CONFIG         = 0x06, // config snapshot written

    // USB device stack (from dcd event hook and class driver)
    PLOG_USB_BUS_RESET  = 0x10, // u8 speed
    PLOG_USB_SETUP      = 0x11, // 8 byte setup packet
    PLOG_USB_SUSPEND    = 0x12,
    PLOG_USB_RESUME     = 0x13,
    PLOG_USB_UNPLUGGED  = 0x14,
    PLOG_USB_XFER       = 0x15, // u8 ep, u8 result, u16 len
    PLOG_USB_CTRL_OUT   = 0x16, // setup(8) + OUT data stage
    PLOG_USB_STALL      = 0x17, // setup(8) of a request the firmware rejected
    PLOG_USB_SET_CONFIG = 0x18, // u8 configuration value
    PLOG_USB_SET_ALT    = 0x19, // u8 itf, u8 alt
    PLOG_USB_AUDIO_REQ  = 0x1A, // setup(8) + data
    PLOG_USB_ISO_STATS  = 0x1B, // u32 packets, u32 bytes, u32 missed[, u32 restarts]
    PLOG_USB_DESC       = 0x1C, // u8 type, u8 index, u16 langid, u16 len returned
    PLOG_USB_EP_DATA    = 0x1D, // u8 ep + data (non-iAP endpoints, e.g. PTP bulk)

    // HID transport
    PLOG_HID_OUT        = 0x20, // raw SET_REPORT data (report id first)
    PLOG_HID_IN         = 0x21, // u8 report id, u8 link ctrl, u16 payload len, payload

    // iAP
    PLOG_IAP_RX         = 0x30, // u8 flags, packet payload (lingo, cmd, [trx], data)
    PLOG_IAP_TX         = 0x31, // u8 flags, packet payload
    PLOG_IAP_ERR        = 0x32, // u8 code, raw bytes
    PLOG_IAP_STATE      = 0x33, // u8 state id, u32 value

    // simulator / player
    PLOG_PLAYER         = 0x40, // u8 event (0 track, 1 state, 2 seek), u32 track, u8 state | i8 seek dir
    PLOG_WIFI           = 0x50, // u8 event, i32 value

    // Bluetooth (picopod)
    PLOG_BT_EVENT       = 0x60, // u8 event (enum plog_bt_event), u32 value, [6 byte address]
    PLOG_BT_AUDIO       = 0x61, // plog_bt_audio_t, every 10 s while connected
};

// PLOG_BT_EVENT events
enum plog_bt_event {
    BT_EV_POWER_ON      = 1,  // value = 0
    BT_EV_CONNECTED     = 2,  // A2DP signaling established, address
    BT_EV_DISCONNECTED  = 3,
    BT_EV_CODEC         = 4,  // value = SBC sampling rate
    BT_EV_STREAM_START  = 5,
    BT_EV_STREAM_PAUSE  = 6,
    BT_EV_STREAM_CLOSE  = 7,
    BT_EV_PAIRED        = 8,  // SSP confirmation accepted (BOOTSEL), address
    BT_EV_PLAYOUT       = 9,  // value = 1 playout started (buffer filled), 0 stopped
    BT_EV_HCI_DISCONNECT = 10, // value = HCI disconnect reason
    BT_EV_LINK_MODE     = 11, // value = HCI mode (0 active, 1 hold, 2 sniff)
    BT_EV_AVRCP         = 12, // value = 1 connected, 0 released
    BT_EV_PHONE         = 13, // value = type << 24 | Device ID vendor source << 16 | vendor id
    BT_EV_PLAY_STATUS   = 14, // value = AVRCP play status (0 stopped, 1 playing, 2 paused, 3/4 seek)
    BT_EV_AVRCP_CMD     = 15, // value = command (bt_player.c cmd_t); | status << 8 if not accepted
    BT_EV_RECONNECT     = 16, // outgoing A2DP connection attempt to the last phone, value = status, address
    BT_EV_PAIR_REQUEST  = 17, // new pairing waits for BOOTSEL, address
    BT_EV_PAIR_REJECTED = 18, // value = 0 no BOOTSEL in time, 1 other request pending; address
    BT_EV_PAIR_COMPLETE = 19, // HCI simple pairing complete, value = HCI status, address
    BT_EV_AVRCP_RESULT  = 20, // phone's answer to a key, value = AVRCP response type << 8 | operation id
};

// PLOG_BT_AUDIO payload (little endian)
typedef struct __attribute__((packed)) {
    uint32_t frames_in;       // PCM frames written to the ring (after resampling), cumulative
    uint32_t frames_out;      // PCM frames read by USB, cumulative
    uint32_t underruns;       // frames of silence inserted while playing, cumulative
    uint32_t overruns;        // frames dropped because the ring was full, cumulative
    uint16_t fill_min;        // ring fill in frames since last record
    uint16_t fill_max;
    uint32_t factor;          // resampling factor Q16 (0x10000 = 1.0) at record time
    uint32_t sbc_bad;         // SBC frames the decoder reported as bad, cumulative
    uint32_t media_packets;   // AVDTP media packets received, cumulative
    uint32_t media_age_ms;    // time since the last media packet (UINT32_MAX: none yet)
} plog_bt_audio_t;
_Static_assert(sizeof(plog_bt_audio_t) == 36, "plog_bt_audio_t layout is decoded by tools/plog.py");

// PLOG_IAP_ERR codes
enum plog_iap_err {
    IAP_ERR_CHECKSUM    = 1,
    IAP_ERR_FRAMING     = 2,
    IAP_ERR_REPORT_ID   = 3,
    IAP_ERR_TX_OVERFLOW = 4,
    IAP_ERR_SHORT       = 5,
    IAP_ERR_UNHANDLED   = 6,  // lingo, cmd(2)
};

// PLOG_IAP_STATE ids
enum plog_iap_state {
    IAP_ST_TRX_ENABLED  = 1,
    IAP_ST_IDENTIFIED   = 2,  // value = lingo mask
    IAP_ST_AUTH         = 3,  // value = auth state
    IAP_ST_UI_MODE      = 4,
    IAP_ST_NOTIFY_MASK  = 5,
    IAP_ST_SAMPLE_RATE  = 6,
};

// RX/TX flags
#define PLOG_IAP_FLAG_TRX     0x01u  // packet carries a transaction id
#define PLOG_IAP_FLAG_LARGE   0x02u  // large packet format (3 byte length)
