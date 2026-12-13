#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

typedef enum {
    PLAYER_IDLE = 0,
    PLAYER_PLAYING,
    PLAYER_PAUSED,
} player_state_t;

esp_err_t player_init(void);

esp_err_t player_play(const char *path);
void player_toggle_pause(void);
void player_stop(void);
/* Like player_stop(), but waits until the sequencer task has really exited.
 * Needed before operations that do heavy SD I/O of their own (loading an
 * external SoundFont), because the sequencer reads MIDI data from the same
 * SD SPI bus and the two reads can race. */
void player_stop_sync(void);

player_state_t player_state(void);
bool player_is_paused(void);

void player_position(uint32_t *pos_ms, uint32_t *dur_ms);
void player_set_duration(uint32_t dur_ms);

/* tempo-only speed change, 50..200 percent (pitch is untouched) */
void player_set_speed(uint16_t pct);
uint16_t player_get_speed(void);

esp_err_t player_play_blob(void);

/* v0.8: optional callback fired when a track finishes naturally (not on stop).
 * Runs from the player task context; the callback should not block. */
typedef void (*player_end_cb_t)(void);
void player_set_end_callback(player_end_cb_t cb);
