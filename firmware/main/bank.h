#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

esp_err_t bank_init(void);

/* v0.8 WiFi transfer: the ~38 KB SF2 index is the single largest heap user on
 * this PSRAM-less board. While the WiFi AP is up we free the index (and unmap
 * the partition) so lwIP + WiFi driver + httpd have enough RAM. Playback MUST
 * be stopped before suspend; bank_resume() rebuilds the index from the cached
 * chunk table. Both are safe to call repeatedly. */
void    bank_suspend(void);
esp_err_t bank_resume(void);
bool    bank_ready(void);

const char *bank_name(void);
uint16_t bank_preset_count(void);
uint16_t bank_sample_count(void);
uint16_t bank_izone_count(void);
uint16_t bank_inst_count(void);
uint32_t bank_file_size(void);
uint32_t bank_rom_bytes(void);

/* One playable sample region resolved from bank/program/note/velocity. */
typedef struct {
    const int16_t *pcm;        /* first sample of the region, 16 bit mono */
    uint32_t       frames;     /* samples in the region */
    uint32_t       loop_start; /* sample index, relative to pcm */
    uint32_t       loop_end;   /* sample index, relative to pcm */
    bool           loop;
    uint8_t        root;       /* MIDI note the sample was recorded at */
    int16_t        tune;       /* cents */
    uint8_t        pan;        /* 0..127, 64 = centre (SF2 instrument pan) */
    uint32_t       rate;       /* sample rate of the recording */
} bank_voice_t;

esp_err_t bank_lookup(uint8_t bank, uint8_t program, uint8_t key, uint8_t velocity,
                      bool drums, bank_voice_t *out);

/* runtime info for the UI */
typedef struct {
    int      channels_active;
    uint16_t last_program[16];
    uint8_t  last_note[16];
} bank_live_t;

void bank_get_live(bank_live_t *out);

