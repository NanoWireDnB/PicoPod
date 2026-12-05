// Simulated player with three virtual tracks (see README, Phase 2).
#include "player.h"

#include <math.h>

#include "log/flashlog.h"
#include "pico/time.h"

typedef struct {
    const char *title, *artist, *album;
    uint32_t length_ms;
    uint32_t tone_hz;
} track_t;

static const track_t tracks[] = {
    { "Test Track 01", "Pico Artist A", "Debug Album", 180000, 440 },
    { "Test Track 02", "Pico Artist B", "Debug Album", 200000, 554 },
    { "Test Track 03", "Pico Artist C", "Debug Album", 220000, 659 },
};
#define TRACK_COUNT (sizeof tracks / sizeof tracks[0])

// Simulated fast forward / rewind speed (multiple of real time).
#define SEEK_SPEED 8

// Amplitude about -30 dBFS: audible but quiet.
#define TONE_AMPLITUDE 1000
#define SINE_LEN 256

static int16_t sine[SINE_LEN];
static volatile uint32_t current;
static volatile player_state_t state;
static volatile uint32_t track_changes, state_changes;
static uint64_t play_start_us;     // time when position 0 would have been (while playing)
static uint32_t paused_pos_ms;
static uint32_t phase;              // 16.16 fixed point index into sine table
static volatile int8_t seek_dir;    // 1 forward, -1 backward, 0 none
static uint64_t seek_start_us;
static uint32_t seek_start_pos_ms;

// event 0 = track, 1 = state (value = state), 2 = seek (value = seek direction as int8)
static void log_player(uint8_t event, uint8_t value) {
    struct __attribute__((packed)) { uint8_t event; uint32_t track; uint8_t value; } e = { event, current, value };
    flashlog_write(PLOG_PLAYER, &e, sizeof e);
}

void player_init(void) {
    for (int i = 0; i < SINE_LEN; i++) sine[i] = (int16_t)(TONE_AMPLITUDE * sinf(2.0f * (float)M_PI * (float)i / SINE_LEN));
    current = 0;
    state = PLAYER_PAUSED;
    paused_pos_ms = 0;
}

uint32_t player_track_count(void) { return TRACK_COUNT; }
uint32_t player_current(void) { return current; }
player_state_t player_state(void) { return state; }
uint32_t player_track_change_count(void) { return track_changes; }
uint32_t player_state_change_count(void) { return state_changes; }

static const track_t *track(uint32_t i) { return &tracks[i < TRACK_COUNT ? i : 0]; }
uint32_t player_track_length_ms(uint32_t i) { return track(i)->length_ms; }
const char *player_title(uint32_t i) { return track(i)->title; }
const char *player_artist(uint32_t i) { return track(i)->artist; }
const char *player_album(uint32_t i) { return track(i)->album; }
const char *player_genre(uint32_t i) { (void)i; return "Test"; }

uint32_t player_position_ms(void) {
    if (state != PLAYER_PLAYING) return paused_pos_ms;
    uint64_t now = time_us_64(), ms;
    if (seek_dir) {
        uint64_t moved = (now - seek_start_us) / 1000 * SEEK_SPEED;
        if (seek_dir > 0) ms = seek_start_pos_ms + moved;
        else ms = moved >= seek_start_pos_ms ? 0 : seek_start_pos_ms - moved;
    } else {
        ms = (now - play_start_us) / 1000;
    }
    uint32_t len = track(current)->length_ms;
    return ms > len ? len : (uint32_t)ms;
}

// Continues normal playback from the position reached while seeking.
static void end_seek(void) {
    if (!seek_dir) return;
    uint32_t pos = player_position_ms();
    seek_dir = 0;
    play_start_us = time_us_64() - (uint64_t)pos * 1000;
    log_player(2, 0);
}

static void set_state(player_state_t s) {
    if (s == state) return;
    end_seek();
    if (s == PLAYER_PLAYING) play_start_us = time_us_64() - (uint64_t)paused_pos_ms * 1000;
    else paused_pos_ms = (state == PLAYER_PLAYING) ? player_position_ms() : (s == PLAYER_STOPPED ? 0 : paused_pos_ms);
    state = s;
    state_changes++;
    log_player(1, (uint8_t)state);
}

void player_play(void) { set_state(PLAYER_PLAYING); }
void player_pause(void) { if (state == PLAYER_PLAYING) set_state(PLAYER_PAUSED); }
void player_toggle(void) { set_state(state == PLAYER_PLAYING ? PLAYER_PAUSED : PLAYER_PLAYING); }
void player_stop(void) { set_state(PLAYER_STOPPED); paused_pos_ms = 0; }

void player_select(uint32_t index) {
    if (index >= TRACK_COUNT) return;
    end_seek();
    current = index;
    paused_pos_ms = 0;
    play_start_us = time_us_64();
    phase = 0;
    track_changes++;
    log_player(0, (uint8_t)state);
}

bool player_seek_start(bool forward) {
    if (state != PLAYER_PLAYING) return false;
    end_seek();                                   // direction change without 0x07
    seek_start_pos_ms = player_position_ms();
    seek_start_us = time_us_64();
    seek_dir = forward ? 1 : -1;
    log_player(2, (uint8_t)seek_dir);
    return true;
}

void player_seek_stop(void) { end_seek(); }
int player_seek_dir(void) { return seek_dir; }

void player_next(void) { player_select((current + 1) % TRACK_COUNT); }

// Like an iPod: "previous" restarts the track unless it is near the beginning.
void player_prev(void) {
    if (player_position_ms() > 3000) player_select(current);
    else player_select((current + TRACK_COUNT - 1) % TRACK_COUNT);
}

void player_task(void) {
    if (state == PLAYER_PLAYING && player_position_ms() >= track(current)->length_ms) player_next();
}

void player_fill_pcm(int16_t *dst, uint32_t frames, uint32_t rate) {
    if (state != PLAYER_PLAYING || rate == 0) {
        for (uint32_t i = 0; i < frames * 2; i++) dst[i] = 0;
        return;
    }
    uint32_t step = (uint32_t)(((uint64_t)track(current)->tone_hz * SINE_LEN << 16) / rate);
    for (uint32_t i = 0; i < frames; i++) {
        int16_t s = sine[(phase >> 16) & (SINE_LEN - 1)];
        dst[2 * i] = s;
        dst[2 * i + 1] = s;
        phase += step;
    }
}
