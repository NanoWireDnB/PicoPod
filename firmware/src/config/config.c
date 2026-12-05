// Persistent config: 64-byte slots appended in one flash sector, newest valid slot wins.
#include "config.h"

#include <string.h>

#include "common/flash_io.h"
#include "common/flash_layout.h"
#include "hardware/flash.h"
#include "log/flashlog.h"

#define SLOT_SIZE   64u
#define SLOT_COUNT  (FLASH_CFG_SIZE / SLOT_SIZE)
#define SLOT_MAGIC  0x47464350u   // "PCFG"

typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint32_t seq;
    config_t cfg;
    uint8_t  pad[SLOT_SIZE - 8 - sizeof(config_t) - 2];
    uint16_t crc;
} slot_t;

_Static_assert(sizeof(slot_t) == SLOT_SIZE, "slot size");

// Presets. Values are taken from the reference implementations, see docs/protocol.md.
const config_preset_t config_presets[] = {
    { "gadget", "ipod-gadget defaults: MSC #1 + iPod #2, PID 0x1297, FS HID, IDPS",
      { CONFIG_VERSION, 0, CFG_LAYOUT_MSC_IPOD, CFG_HID_FULLSPEED, 0x1297, 1, 0, 1, 1, 10, 1, {0} } },
    { "classic", "iPod Classic PID 0x1261, MSC #1 + iPod #2, no IDPS (Rockbox-like)",
      { CONFIG_VERSION, 1, CFG_LAYOUT_MSC_IPOD, CFG_HID_FULLSPEED, 0x1261, 0, 0, 1, 1, 10, 1, {0} } },
    { "single", "iPod config only (#1), PID 0x1297, FS HID, IDPS (also for PC tests)",
      { CONFIG_VERSION, 2, CFG_LAYOUT_IPOD_ONLY, CFG_HID_FULLSPEED, 0x1297, 1, 0, 1, 1, 10, 1, {0} } },
    { "applehid", "like gadget, but Apple report descriptor (large reports)",
      { CONFIG_VERSION, 3, CFG_LAYOUT_MSC_IPOD, CFG_HID_APPLE, 0x1297, 1, 0, 1, 1, 10, 1, {0} } },
    { "ipodauth", "like gadget, but answers iPod authentication with oandrew/ipod dummy data",
      { CONFIG_VERSION, 4, CFG_LAYOUT_MSC_IPOD, CFG_HID_FULLSPEED, 0x1297, 1, 1, 1, 1, 10, 1, {0} } },
    // Windows binds a third-party "Apple Mobile Device Ethernet" driver (oem10.inf in the dev VM)
    // to interface 2 of iPhone/iPad PIDs 0x1292-0x12AB, hiding the HID interface. 0x1261 is free.
    { "pctest", "PC tests: iPod config only (#1), PID 0x1261 (iPod Classic), IDPS",
      { CONFIG_VERSION, 5, CFG_LAYOUT_IPOD_ONLY, CFG_HID_FULLSPEED, 0x1261, 1, 0, 1, 1, 10, 1, {0} } },
};
const uint32_t config_preset_count = sizeof config_presets / sizeof config_presets[0];

static const slot_t *const slots = (const slot_t *)(XIP_BASE + FLASH_CFG_OFFSET);

static uint16_t slot_crc(const slot_t *s) {
    return flashlog_crc16(0xFFFF, (const uint8_t *)s, offsetof(slot_t, crc));
}

static bool slot_valid(const slot_t *s) {
    return s->magic == SLOT_MAGIC && s->cfg.version == CONFIG_VERSION && slot_crc(s) == s->crc;
}

static bool slot_erased(const slot_t *s) {
    const uint8_t *p = (const uint8_t *)s;
    for (uint32_t i = 0; i < SLOT_SIZE; i++) if (p[i] != 0xFF) return false;
    return true;
}

// Returns index of newest valid slot or -1.
static int newest_slot(void) {
    int best = -1;
    for (uint32_t i = 0; i < SLOT_COUNT; i++) {
        if (slot_valid(&slots[i]) && (best < 0 || slots[i].seq > slots[best].seq)) best = (int)i;
    }
    return best;
}

config_t config_from_preset(uint32_t index) {
    if (index >= config_preset_count) index = 0;
    return config_presets[index].cfg;
}

void config_load(config_t *out) {
    int i = newest_slot();
    *out = (i >= 0) ? slots[i].cfg : config_from_preset(0);
}

bool config_save(const config_t *cfg) {
    if (cfg == NULL || cfg->version != CONFIG_VERSION) return false;

    int newest = newest_slot();
    uint32_t seq = newest >= 0 ? slots[newest].seq + 1 : 1;

    // First erased slot after the newest one; erase the sector if none is left.
    int target = -1;
    for (uint32_t i = (newest >= 0 ? (uint32_t)newest + 1 : 0); i < SLOT_COUNT; i++) {
        if (slot_erased(&slots[i])) { target = (int)i; break; }
    }
    bool erase = target < 0;
    if (erase) target = 0;

    static uint8_t page[FLASH_PAGE_SIZE];
    memset(page, 0xFF, sizeof page);
    slot_t s;
    memset(&s, 0, sizeof s);
    s.magic = SLOT_MAGIC;
    s.seq = seq;
    s.cfg = *cfg;
    s.crc = slot_crc(&s);
    uint32_t off = (uint32_t)target * SLOT_SIZE;
    memcpy(page + (off % FLASH_PAGE_SIZE), &s, sizeof s);

    if (erase && !flash_io_erase(FLASH_CFG_OFFSET, FLASH_CFG_SIZE)) return false;
    if (!flash_io_program(FLASH_CFG_OFFSET + off - (off % FLASH_PAGE_SIZE), page, FLASH_PAGE_SIZE)) return false;
    flashlog_write(PLOG_CONFIG, cfg, sizeof *cfg);
    return slot_valid(&slots[target]);
}
