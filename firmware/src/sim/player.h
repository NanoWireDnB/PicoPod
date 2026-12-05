// Simulated music player: virtual tracks, play state, position and a quiet test tone.
// State changes happen on the USB core; other cores may read the getters.
#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef enum {
    PLAYER_STOPPED = 0,
    PLAYER_PLAYING = 1,
    PLAYER_PAUSED  = 2,
} player_state_t;

void player_init(void);

uint32_t player_track_count(void);
uint32_t player_current(void);
player_state_t player_state(void);
uint32_t player_position_ms(void);
uint32_t player_track_length_ms(uint32_t index);
const char *player_title(uint32_t index);
const char *player_artist(uint32_t index);
const char *player_album(uint32_t index);
const char *player_genre(uint32_t index);

// Increments whenever the current track changes (for notifications).
uint32_t player_track_change_count(void);
uint32_t player_state_change_count(void);

void player_play(void);
void player_pause(void);
void player_toggle(void);
void player_stop(void);
void player_next(void);
void player_prev(void);
void player_select(uint32_t index);

// Fast forward / rewind (PlayControl 0x05/0x06/0x07). Position moves at a multiple of normal speed
// until player_seek_stop(), pause, stop or a track change. Returns false if not playing.
bool player_seek_start(bool forward);
void player_seek_stop(void);
// 1 = forward, -1 = backward, 0 = not seeking.
int player_seek_dir(void);

// Advances to the next track when the current one ends. Call periodically.
void player_task(void);

// Audio source for the USB iso endpoint: sine test tone while playing, silence otherwise.
void player_fill_pcm(int16_t *dst, uint32_t frames, uint32_t rate);
