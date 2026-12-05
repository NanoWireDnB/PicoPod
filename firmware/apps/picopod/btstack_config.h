// BTstack configuration for picopod: Classic only (A2DP sink; AVRCP follows), no BLE.
// Based on pico-examples bluetooth/config/btstack_config_common.h (BSD-3-Clause).
#pragma once

#define ENABLE_LOG_ERROR                    // goes to printf; no stdio driver attached
#define ENABLE_PRINTF_HEXDUMP               // required by the SDK build (hci_dump_embedded_stdout.c)

#define HCI_OUTGOING_PRE_BUFFER_SIZE        4
#define HCI_ACL_PAYLOAD_SIZE                (1691 + 4)
#define HCI_ACL_CHUNK_SIZE_ALIGNMENT        4
// 2: an incoming phone must get A2DP while a reconnect attempt to the (absent) last phone holds one
// connection for the page timeout (~15 s). With 1, the iPhone only got AVRCP (2026-12-04).
#define MAX_NR_AVDTP_CONNECTIONS            2
#define MAX_NR_AVDTP_STREAM_ENDPOINTS       1
#define MAX_NR_AVRCP_CONNECTIONS            2   // one per role (controller, target) per connection
#define MAX_NR_BTSTACK_LINK_KEY_DB_MEMORY_ENTRIES 2
#define MAX_NR_HCI_CONNECTIONS              2
#define MAX_NR_L2CAP_CHANNELS               8   // A2DP signaling + media, AVRCP, SDP client, reconnect attempt, reserve
#define MAX_NR_L2CAP_SERVICES               3
#define MAX_NR_SERVICE_RECORD_ITEMS         4
#define MAX_NR_CONTROLLER_ACL_BUFFERS       3
#define ENABLE_HCI_CONTROLLER_TO_HOST_FLOW_CONTROL
#define HCI_HOST_ACL_PACKET_LEN             1024
#define HCI_HOST_ACL_PACKET_NUM             3
#define HCI_HOST_SCO_PACKET_LEN             120
#define HCI_HOST_SCO_PACKET_NUM             3
#define NVM_NUM_LINK_KEYS                   16
#define NVM_NUM_DEVICE_DB_ENTRIES           16

#define HAVE_EMBEDDED_TIME_MS
#define HAVE_ASSERT
#define HCI_RESET_RESEND_TIMEOUT_MS         1000
