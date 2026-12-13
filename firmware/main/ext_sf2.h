#pragma once

/* ------------------------------------------------------------------ v0.8
 * External SoundFont support.
 *
 * The flash "soundfile" partition holds exactly one SoundFont and the
 * built-in bank.c maps it zero-copy, so its samples are plain pointers into
 * flash. A soundfont living on the TF card cannot be mapped: it has to be
 * read through FATFS, which means the mixer can no longer point straight at
 * the file bytes.
 *
 * The scheme here keeps the same zero-copy property where it is possible:
 *
 *   - the SF2 *index* (presets / zones / instruments / sample headers) is
 *     parsed once into RAM, the same compact structures bank.c uses;
 *   - the *sample data* is read from the card into a small shared arena on
 *     demand, and every voice that plays the same sample shares one copy;
 *   - the arena entry carries a refcount. A voice holds a reference for as
 *     long as it is sounding, so the mixer can never end up with a dangling
 *     pointer when the arena is recycled.
 *
 * Because the arena is small (a few tens of KB on this PSRAM-less board),
 * the mixer's voice pointer must stay valid even if the sample is recycled.
 * To guarantee that we never evict an entry that still has live voices: an
 * entry with refcount > 0 is simply not eligible for eviction, and the
 * allocation falls back to the largest sample that fits.
 * ------------------------------------------------------------------------ */

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#define EXT_SF2_MAX_BANKS 8

/* One discovered .sf2 on the card. */
typedef struct {
    char     path[192];
    char     name[28];       /* INAM from the file, falls back to the stem */
    uint32_t file_size;
    uint16_t presets;
    uint16_t samples;
    bool     valid;          /* index parsed successfully */
} ext_sf2_bank_t;

/* Root of the card as seen by the loader. The firmware leaves it at
 * "/sdcard"; the host simulation points it at a staging directory so the
 * same code can be exercised off-device. */
void        ext_sf2_set_root(const char *root);
const char *ext_sf2_root(void);

/* Scan the card for .sf2 files.
 * Fills out[] with at most EXT_SF2_MAX_BANKS entries; returns the count.
 *
 * NOTE: call this ONCE at boot, after the SD card is mounted. Do not call it
 * from a UI refresh path while a track is playing - the FATFS walk races the
 * MIDI reader on the same SD SPI bus and can panic the core. */
int ext_sf2_scan(ext_sf2_bank_t *out, int max);

/* Return the list cached by the last ext_sf2_scan() call. */
int ext_sf2_cached(ext_sf2_bank_t *out, int max);

/* Switch to the bank at index idx (as returned by ext_sf2_scan).
 * Stops nothing by itself - the caller must stop playback first.
 * Parses the index and leaves the arena empty. */
esp_err_t ext_sf2_select(int idx);

/* Go back to the built-in flash bank: drop the external index and the
 * cached samples. The caller is expected to bank_resume() the built-in
 * index afterwards. */
void ext_sf2_deselect(void);

/* Index of the currently selected external bank, or -1 if the built-in
 * flash bank is in use. */
int  ext_sf2_current(void);
bool ext_sf2_active(void);
const char *ext_sf2_name(void);
uint16_t ext_sf2_preset_count(void);
uint16_t ext_sf2_sample_count(void);

/* Resolve a note against the external bank and hand the mixer a pointer to
 * the sample data. The returned pointer stays valid until the voice that
 * uses it is finished; use ext_sf2_release() to drop the reference.
 *
 * When no external bank is active this returns ESP_ERR_NOT_FOUND so the
 * caller falls back to the built-in bank. */
esp_err_t ext_sf2_lookup(uint8_t bank, uint8_t program, uint8_t key,
                         uint8_t velocity, bool drums,
                         const int16_t **pcm, uint32_t *frames,
                         uint32_t *loop_start, uint32_t *loop_end,
                         bool *loop, uint8_t *root, int16_t *tune,
                         uint8_t *pan, uint32_t *rate);

/* Drop the reference taken by ext_sf2_lookup(). */
void ext_sf2_release(const int16_t *pcm);
