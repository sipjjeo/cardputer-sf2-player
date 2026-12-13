#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

/* Small wavetable mixer running on its own task. Samples stay in the mmap'd
 * flash partition and are read in place by the bank index. */

esp_err_t synth_init(void);
esp_err_t synth_start(void);

void synth_note_on(uint8_t ch, uint8_t note, uint8_t velocity);
void synth_note_off(uint8_t ch, uint8_t note);
void synth_all_notes_off(void);
/* v0.10: kill every voice immediately (no release tail) and hand back the
 * references they hold in the external sample pool. Needed before the
 * external soundfont is swapped, because a sounding voice would point into
 * a buffer that is about to be freed. */
void synth_kill_all_voices(void);
void synth_program_change(uint8_t ch, uint8_t program);
void synth_bank_select(uint8_t ch, uint8_t bank);
void synth_control_change(uint8_t ch, uint8_t cc, uint8_t value);
void synth_pitch_bend(uint8_t ch, uint16_t bend14);

/* System exclusive: pass the whole message including F0 .. F7.
 * Handles GM/GS/XG reset and GM/GS/XG master volume; other payloads are
 * ignored (there is no effects or patch-edit engine here). */
void synth_sysex(const uint8_t *msg, uint32_t len);

/* Pause freezes the mixer: output fades to silence in ~4 ms, then envelopes and
 * sample positions stop advancing, so resuming continues exactly where it was.
 * (Before this, pausing only stopped dispatching events, so every held note
 * stayed at its sustain level and kept sounding forever.) */
void synth_set_freeze(bool on);
bool synth_get_freeze(void);

/* live SysEx view for the third UI page */
typedef struct {
    uint32_t count;      /* messages seen since boot */
    uint8_t  mode;       /* bit0 GM, bit1 GS, bit2 XG */
    uint8_t  master;     /* current master volume, 0..127 */
    int      n;          /* valid log entries, newest first */
    char     tag[6][18];
    uint8_t  len[6];
    uint8_t  bytes[6][8];
} synth_sysex_t;

void synth_sysex_info(synth_sysex_t *out);

/* Reset page: 0 = GM System On, 1 = GS Reset, 2 = XG System On. The bytes are
 * identical to what a hardware module would receive, and reuse synth_sysex so
 * they also show up in the SysEx log. */
void synth_send_reset(uint8_t kind);
void synth_send_reset_off(uint8_t kind);   /* v0.10: turn the mode OFF + clear bit */
uint8_t synth_mode_bits(void);

/* Playing effects (v0.10: 6 slots, all lazily allocated — no PSRAM here).
 * ids: 0 REVERB, 1 ECHO, 2 CHORUS, 3 FLANGER, 4 DELAY, 5 TREMOLO.
 * synth_fx_set returns false only when a buffer cannot be allocated. */
#define SYNTH_FX_COUNT 6
bool synth_fx_set(uint8_t id, bool on);
bool synth_fx_get(uint8_t id);
void synth_fx_wet_set(uint8_t id, uint8_t pct);   /* 0..100 */
uint8_t synth_fx_wet_get(uint8_t id);

/* legacy wrappers (map to ids 1 / 0) */
bool synth_fx_echo(bool on);
bool synth_fx_echo_get(void);
bool synth_fx_reverb(bool on);
bool synth_fx_reverb_get(void);
void synth_fx_mix(uint8_t reverb_pct, uint8_t echo_pct);

int synth_active_voices(void);
void synth_lr_level(uint32_t *l, uint32_t *r);
uint32_t synth_rendered_frames(void);
int synth_channel_level(uint8_t ch);          /* 0..100, from the mixer */
uint8_t synth_channel_program(uint8_t ch);
uint8_t synth_channel_bank(uint8_t ch);
