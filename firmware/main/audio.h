#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include "esp_err.h"

#define AUDIO_SAMPLE_RATE   44100
#define AUDIO_CHANNELS      2
#define AUDIO_BYTES_PER_FRAME (2 * AUDIO_CHANNELS)

#define AUDIO_SCOPE_POINTS  96

esp_err_t audio_init(void);
esp_err_t audio_write(const void *data, size_t bytes);
void audio_set_volume(uint8_t percent);
uint8_t audio_get_volume(void);

/* playback clock derived from bytes pushed into I2S */
uint32_t audio_frames_played(void);
void audio_clock_reset(void);

/* last block analysis for the UI */
void audio_get_scope(int8_t *out, int points);
uint8_t audio_get_peak(void);
void audio_analyze_block(const uint8_t *buf, uint32_t size);
