#include "synth.h"

#include <math.h>
#include <string.h>

#include "audio.h"
#include "bank.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "ext_sf2.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "synth";

#define MAX_VOICES   32
#define MIX_FRAMES   128
#define CH_NUM       16

#define AMP_ONE      65536 /* envelope, Q16 fixed point: 1.0 */
#define ATTACK_US    6000
#define DECAY_RATIO  72    /* sustain level, percent of peak */
#define DECAY_US     350000
#define RELEASE_US   90000

typedef enum { ENV_ATTACK = 0, ENV_DECAY, ENV_SUSTAIN, ENV_RELEASE } env_t;

typedef struct {
    const int16_t *pcm;
    uint32_t pos;      /* Q16.16 index into pcm */
    uint32_t end;      /* frames in pcm */
    uint32_t loop_s;   /* frames */
    uint32_t loop_e;   /* frames */
    uint32_t step;     /* Q16.16 */
    float    base;     /* unpitched increment (Q16.16 fraction of 1.0) */
    int32_t  env;      /* Q16, 0..peak */
    int32_t  peak;     /* Q16 target for this voice */
    int32_t  inc_a;    /* per sample */
    int32_t  inc_d;
    int32_t  inc_r;
    uint8_t  state;
    uint8_t  ch, note;
    bool     looped;
    bool     held;     /* key still down (or sustained) */
    bool     active;
    float    aa;       /* anti-alias one-pole coefficient (1.0 = bypass) */
    float    va;       /* velocity brightness one-pole coefficient */
    float    lp;       /* filter state shared by aa/va */
    int32_t  gl, gr;   /* equal-power pan gains, Q15 */
    uint8_t  pan;      /* zone pan, 0..127, combined with CC10 */
    uint32_t serial;
    bool     ext;      /* sample came from the external (TF card) bank and
                        * holds a reference in its shared slot pool */
} voice_t;

typedef struct {
    uint8_t program;
    uint8_t bank;
    uint8_t volume;    /* CC7 */
    uint8_t expression;/* CC11 */
    uint8_t pan;
    int16_t bend;      /* -8192..8191 */
    bool    sustain;
} chan_t;

static voice_t          s_voices[MAX_VOICES];
static chan_t           s_ch[CH_NUM];
static SemaphoreHandle_t s_lock;
static uint32_t         s_serial;
static volatile uint32_t s_frames_rendered;
static volatile uint32_t s_lvl_l, s_lvl_r;   /* mean |L|,|R| of the last block */
static volatile int16_t  s_ch_peak[CH_NUM];
static int              s_next_voice;
static volatile int32_t s_master = 127;   /* sysex master volume, 0..127 */
static float            s_gain = 1.0f;    /* limiter gain, held across blocks */
static uint32_t         s_rnd = 0x2545F491u; /* dither LCG state */

/* pause freeze: keep the voices exactly where they are, fade the output to
 * silence, and stop advancing envelopes while frozen. Without this a pause
 * left every held note sitting at its sustain level forever (the sequencer
 * simply stopped dispatching, so nothing ever sent note-off). */
static volatile bool    s_freeze;
static volatile float   s_fade = 1.0f;

/* sysex activity log, read by the SysEx page */
#define SX_LOG_N 6
typedef struct {
    char    tag[18];
    uint8_t len;
    uint8_t bytes[8];
} sx_entry_t;
static sx_entry_t s_sx_log[SX_LOG_N];
static uint32_t   s_sx_count;
static int        s_sx_next;
static uint8_t    s_sx_mode = 0;      /* bit0 GM, bit1 GS, bit2 XG */

/* ------------------------------------------------------------------- fx
 * No PSRAM on this board, so both effects are small mono blocks that are
 * allocated only when switched on, and freed again when switched off. The
 * send is (L+R)/2 and the wet signal is folded back into both channels, just
 * before the limiter so feedback can never drive the output past full scale.
 *   reverb : 4 parallel combs + 2 allpass (Schroeder), ~6 KB
 *   echo   : one 4096 sample line (~93 ms at 44.1 kHz), ~8 KB
 * ------------------------------------------------------------------------ */
#define FX_ECHO_N   4096
#define FX_REV_COMB 4
#define FX_REV_AP   2

/* Level plan for the whole FX section. The delay lines are int16 and the
 * reverb combs have a 1/(1-0.82) = 5.5x resonance gain, so feeding them the
 * mix at full level meant they hit fx_sat() constantly: the tails were
 * clipped, which is exactly the grit that shows up once the music gets
 * loud. The send is therefore scaled down by 2^FX_SEND_SHIFT, soft limited
 * to FX_SEND_MAX, and the wet return is scaled back up by FX_WET_INV. Wet
 * level relative to the dry signal is unchanged by the scaling, so the wet%
 * values keep their meaning. */
#define FX_SEND_SHIFT  5
#define FX_WET_INV     32
#define FX_SEND_KNEE   2048
#define FX_SEND_MAX    5120

/* output limiter: -1.7 dBFS ceiling leaves room for inter-sample peaks and
 * the DAC reconstruction filter, ~1 ms attack ramp, ~120 ms release so the
 * gain rides smoothly instead of chattering on dense GM files */
#define LIM_CEIL       27000
#define LIM_LOOKAHEAD  48
#define LIM_RELEASE    0.025f

static const uint16_t s_comb_len[FX_REV_COMB] = {557, 593, 641, 677};
static const uint16_t s_ap_len[FX_REV_AP] = {227, 293};

static int16_t        *s_echo_buf;
static int             s_echo_pos;
static volatile bool   s_echo_on;

static int16_t        *s_rev_buf;
static int             s_rev_len;
static int             s_rev_pos[FX_REV_COMB + FX_REV_AP];
static int             s_rev_off[FX_REV_COMB + FX_REV_AP];
static int32_t         s_rev_lp[FX_REV_COMB];
static volatile bool   s_rev_on;

/* v0.10: additional effects. All buffers are lazy-allocated and freed on
 * disable — this board has no PSRAM. Chorus/Flanger use short modulated
 * delay lines; Tremolo is pure amplitude modulation (no buffer at all). */
#define FX_CHORUS_N   1024
#define FX_FLANGER_N  256
#define FX_DELAY_N    4096
static int16_t        *s_chorus_buf;
static int             s_chorus_pos;
static int16_t        *s_flanger_buf;
static int             s_flanger_pos;
static int16_t        *s_delay_buf;
static int             s_delay_pos;
static volatile bool   s_chorus_on;
static volatile bool   s_flanger_on;
static volatile bool   s_delay_on;
static volatile bool   s_trem_on;
static uint16_t        s_lfo_ch;   /* chorus LFO phase 0..65535 */
static uint16_t        s_lfo_fl;   /* flanger LFO phase */
static uint16_t        s_lfo_tr;   /* tremolo LFO phase */

/* wet mix (0..100) per effect; index matches synth_fx_id_t in synth.h */
static volatile uint8_t s_fx_wet[6] = {26, 32, 30, 25, 35, 30};

static inline int16_t fx_lfo_tri(uint16_t ph)
{
    uint16_t x = ph >> 6;                 /* 0..1023 */
    return (x < 512) ? (int16_t)(x - 256) : (int16_t)(768 - x);  /* ~-256..256 */
}

static inline int16_t fx_sat(int32_t v)
{
    if (v > 32767) {
        return 32767;
    }
    if (v < -32768) {
        return -32768;
    }
    return (int16_t)v;
}

static uint32_t fx_heap(void)
{
    return (uint32_t)esp_get_free_heap_size();
}

bool synth_fx_echo(bool on)
{
    if (on && !s_echo_buf) {
        s_echo_buf = heap_caps_malloc(FX_ECHO_N * sizeof(int16_t),
                                      MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (!s_echo_buf) {
            ESP_LOGW(TAG, "echo: no memory (heap=%u)", (unsigned)fx_heap());
            return false;
        }
        memset(s_echo_buf, 0, FX_ECHO_N * sizeof(int16_t));
        s_echo_pos = 0;
    }
    s_echo_on = on;
    if (!on && s_echo_buf) {
        heap_caps_free(s_echo_buf);
        s_echo_buf = NULL;
    }
    ESP_LOGI(TAG, "echo %s heap=%u", on ? "on" : "off", (unsigned)fx_heap());
    return s_echo_on;
}

bool synth_fx_echo_get(void)
{
    return s_echo_on;
}

bool synth_fx_reverb(bool on)
{
    if (on && !s_rev_buf) {
        int total = 0;
        for (int i = 0; i < FX_REV_COMB; i++) {
            total += s_comb_len[i];
        }
        for (int i = 0; i < FX_REV_AP; i++) {
            total += s_ap_len[i];
        }
        s_rev_buf = heap_caps_malloc(total * sizeof(int16_t),
                                     MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (!s_rev_buf) {
            ESP_LOGW(TAG, "reverb: no memory (heap=%u)", (unsigned)fx_heap());
            return false;
        }
        memset(s_rev_buf, 0, total * sizeof(int16_t));
        s_rev_len = total;
        int off = 0;
        for (int i = 0; i < FX_REV_COMB; i++) {
            s_rev_off[i] = off;
            s_rev_pos[i] = 0;
            s_rev_lp[i] = 0;
            off += s_comb_len[i];
        }
        for (int i = 0; i < FX_REV_AP; i++) {
            s_rev_off[FX_REV_COMB + i] = off;
            s_rev_pos[FX_REV_COMB + i] = 0;
            off += s_ap_len[i];
        }
    }
    s_rev_on = on;
    if (!on && s_rev_buf) {
        heap_caps_free(s_rev_buf);
        s_rev_buf = NULL;
        s_rev_len = 0;
    }
    ESP_LOGI(TAG, "reverb %s heap=%u", on ? "on" : "off", (unsigned)fx_heap());
    return s_rev_on;
}

bool synth_fx_reverb_get(void)
{
    return s_rev_on;
}

void synth_fx_mix(uint8_t reverb_pct, uint8_t echo_pct)
{
    s_fx_wet[0] = reverb_pct > 100 ? 100 : reverb_pct;
    s_fx_wet[1] = echo_pct    > 100 ? 100 : echo_pct;
}

void synth_fx_wet_set(uint8_t id, uint8_t pct)
{
    if (id < 6) {
        s_fx_wet[id] = pct > 100 ? 100 : pct;
    }
}

uint8_t synth_fx_wet_get(uint8_t id)
{
    return id < 6 ? s_fx_wet[id] : 0;
}

/* generic on/off with lazy buffer allocation; returns false only on OOM */
bool synth_fx_set(uint8_t id, bool on)
{
    if (id > 5) {
        return false;
    }
    if (!on) {
        switch (id) {
            case 0: s_rev_on = false; if (s_rev_buf) { heap_caps_free(s_rev_buf); s_rev_buf = NULL; s_rev_len = 0; } break;
            case 1: s_echo_on = false; if (s_echo_buf) { heap_caps_free(s_echo_buf); s_echo_buf = NULL; } break;
            case 2: s_chorus_on = false; if (s_chorus_buf) { heap_caps_free(s_chorus_buf); s_chorus_buf = NULL; } break;
            case 3: s_flanger_on = false; if (s_flanger_buf) { heap_caps_free(s_flanger_buf); s_flanger_buf = NULL; } break;
            case 4: s_delay_on = false; if (s_delay_buf) { heap_caps_free(s_delay_buf); s_delay_buf = NULL; } break;
            case 5: s_trem_on = false; break;
        }
        ESP_LOGI(TAG, "fx %u off heap=%u", (unsigned)id, (unsigned)fx_heap());
        return true;
    }

    switch (id) {
        case 0: {
            if (!s_rev_buf) {
                int total = 0;
                for (int i = 0; i < FX_REV_COMB; i++) total += s_comb_len[i];
                for (int i = 0; i < FX_REV_AP; i++) total += s_ap_len[i];
                s_rev_buf = heap_caps_malloc(total * sizeof(int16_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
                if (!s_rev_buf) { ESP_LOGW(TAG, "reverb: no memory (heap=%u)", (unsigned)fx_heap()); return false; }
                memset(s_rev_buf, 0, total * sizeof(int16_t));
                s_rev_len = total;
                int off = 0;
                for (int i = 0; i < FX_REV_COMB; i++) { s_rev_off[i]=off; s_rev_pos[i]=0; s_rev_lp[i]=0; off+=s_comb_len[i]; }
                for (int i = 0; i < FX_REV_AP; i++) { s_rev_off[FX_REV_COMB+i]=off; s_rev_pos[FX_REV_COMB+i]=0; off+=s_ap_len[i]; }
            }
            s_rev_on = true;
            break;
        }
        case 1:
            if (!s_echo_buf) {
                s_echo_buf = heap_caps_malloc(FX_ECHO_N * sizeof(int16_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
                if (!s_echo_buf) { ESP_LOGW(TAG, "echo: no memory (heap=%u)", (unsigned)fx_heap()); return false; }
                memset(s_echo_buf, 0, FX_ECHO_N * sizeof(int16_t));
                s_echo_pos = 0;
            }
            s_echo_on = true;
            break;
        case 2:
            if (!s_chorus_buf) {
                s_chorus_buf = heap_caps_malloc(FX_CHORUS_N * sizeof(int16_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
                if (!s_chorus_buf) { ESP_LOGW(TAG, "chorus: no memory (heap=%u)", (unsigned)fx_heap()); return false; }
                memset(s_chorus_buf, 0, FX_CHORUS_N * sizeof(int16_t));
                s_chorus_pos = 0; s_lfo_ch = 0;
            }
            s_chorus_on = true;
            break;
        case 3:
            if (!s_flanger_buf) {
                s_flanger_buf = heap_caps_malloc(FX_FLANGER_N * sizeof(int16_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
                if (!s_flanger_buf) { ESP_LOGW(TAG, "flanger: no memory (heap=%u)", (unsigned)fx_heap()); return false; }
                memset(s_flanger_buf, 0, FX_FLANGER_N * sizeof(int16_t));
                s_flanger_pos = 0; s_lfo_fl = 0;
            }
            s_flanger_on = true;
            break;
        case 4:
            if (!s_delay_buf) {
                s_delay_buf = heap_caps_malloc(FX_DELAY_N * sizeof(int16_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
                if (!s_delay_buf) { ESP_LOGW(TAG, "delay: no memory (heap=%u)", (unsigned)fx_heap()); return false; }
                memset(s_delay_buf, 0, FX_DELAY_N * sizeof(int16_t));
                s_delay_pos = 0;
            }
            s_delay_on = true;
            break;
        case 5:
            s_trem_on = true; s_lfo_tr = 0;
            break;
    }
    ESP_LOGI(TAG, "fx %u on heap=%u", (unsigned)id, (unsigned)fx_heap());
    return true;
}

bool synth_fx_get(uint8_t id)
{
    switch (id) {
        case 0: return s_rev_on;
        case 1: return s_echo_on;
        case 2: return s_chorus_on;
        case 3: return s_flanger_on;
        case 4: return s_delay_on;
        case 5: return s_trem_on;
        default: return false;
    }
}

/* Runs on the post-mix accumulator, before the limiter, so the limiter also
 * guards the wet path. `send` is the (L+R)/2 send already scaled into the FX
 * domain (see FX_SEND_SHIFT); wet is accumulated in that same domain and
 * scaled back up by FX_WET_INV when it is folded into the channels. */
static inline void fx_process(int32_t *l, int32_t *r, int32_t send)
{
    int32_t wet = 0;

    /* --- echo: long delay with feedback. The divisor cancels the
       1/(1-0.34) feedback gain AND the send/return scaling, so wet% is the
       real wet/dry ratio (100% = wet as loud as the dry signal) --- */
    if (s_echo_on && s_echo_buf) {
        int32_t d = s_echo_buf[s_echo_pos];
        s_echo_buf[s_echo_pos] = fx_sat(send + (d * 34) / 100);
        if (++s_echo_pos >= FX_ECHO_N) s_echo_pos = 0;
        wet += (d * (int32_t)s_fx_wet[1]) / 300;
    }

    /* --- delay: long delay, almost no feedback --- */
    if (s_delay_on && s_delay_buf) {
        int32_t d = s_delay_buf[s_delay_pos];
        s_delay_buf[s_delay_pos] = fx_sat(send + (d * 8) / 100);
        if (++s_delay_pos >= FX_DELAY_N) s_delay_pos = 0;
        wet += (d * (int32_t)s_fx_wet[4]) / 220;
    }

    /* --- chorus: modulated medium delay, no feedback --- */
    if (s_chorus_on && s_chorus_buf) {
        s_chorus_buf[s_chorus_pos] = fx_sat(send);
        s_lfo_ch += 1;                       /* ~0.67 Hz */
        int16_t mod = fx_lfo_tri(s_lfo_ch);
        int rp = s_chorus_pos - 384 - (mod >> 1);
        if (rp < 0) rp += FX_CHORUS_N;
        if (rp >= FX_CHORUS_N) rp -= FX_CHORUS_N;
        wet += ((int32_t)s_chorus_buf[rp] * (int32_t)s_fx_wet[2]) / 200;
        if (++s_chorus_pos >= FX_CHORUS_N) s_chorus_pos = 0;
    }

    /* --- flanger: short modulated delay with comb feedback --- */
    if (s_flanger_on && s_flanger_buf) {
        s_lfo_fl += 6;                       /* ~4 Hz */
        int16_t mod = fx_lfo_tri(s_lfo_fl);
        int rp = s_flanger_pos - 96 - (mod >> 2);
        if (rp < 0) rp += FX_FLANGER_N;
        if (rp >= FX_FLANGER_N) rp -= FX_FLANGER_N;
        int32_t d = s_flanger_buf[rp];
        s_flanger_buf[s_flanger_pos] = fx_sat(send + (d * 30) / 100);
        if (++s_flanger_pos >= FX_FLANGER_N) s_flanger_pos = 0;
        wet += (d * (int32_t)s_fx_wet[3]) / 290;
    }

    /* --- reverb: 4 combs + 2 allpass (Schroeder) --- */
    if (s_rev_on && s_rev_buf) {
        int32_t acc = 0;
        for (int i = 0; i < FX_REV_COMB; i++) {
            int16_t *line = s_rev_buf + s_rev_off[i];
            int p = s_rev_pos[i];
            int32_t d = line[p];
            line[p] = fx_sat(send + (s_rev_lp[i] * 82) / 100);
            s_rev_lp[i] = (s_rev_lp[i] * 3 + d * 5) / 8;
            acc += d;
            if (++p >= s_comb_len[i]) p = 0;
            s_rev_pos[i] = p;
        }
        /* 4 combs, each with a 1/(1-0.82) = 5.5x resonance gain, plus the
           send/return scaling: normalise so the tail lands at wet% of the
           dry level instead of riding the saturator */
        acc /= 44;
        for (int i = 0; i < FX_REV_AP; i++) {
            int k = FX_REV_COMB + i;
            int16_t *line = s_rev_buf + s_rev_off[k];
            int p = s_rev_pos[k];
            int32_t d = line[p];
            line[p] = fx_sat(acc + d / 2);
            acc = d - acc / 2;
            if (++p >= s_ap_len[i]) p = 0;
            s_rev_pos[k] = p;
        }
        wet += (acc * (int32_t)s_fx_wet[0]) / 100;
    }

    wet *= FX_WET_INV;
    *l += wet;
    *r += wet;

    /* --- tremolo: amplitude modulation of the dry signal, wet% = depth --- */
    if (s_trem_on) {
        s_lfo_tr += 8;                       /* ~5 Hz */
        int16_t t = fx_lfo_tri(s_lfo_tr);
        int32_t n = (int32_t)t + 256;        /* 0..512 */
        int32_t depth = (int32_t)s_fx_wet[5];
        int32_t factor = 100 - depth + (depth * n) / 512;
        *l = *l * factor / 100;
        *r = *r * factor / 100;
    }
}

static void sysex_log(const char *tag, const uint8_t *m, uint32_t n)
{
    sx_entry_t *e = &s_sx_log[s_sx_next];
    s_sx_next = (s_sx_next + 1) % SX_LOG_N;
    s_sx_count++;
    memset(e, 0, sizeof(*e));
    strncpy(e->tag, tag, sizeof(e->tag) - 1);
    e->len = (uint8_t)(n > sizeof(e->bytes) ? sizeof(e->bytes) : n);
    memcpy(e->bytes, m, e->len);
}

void synth_sysex_info(synth_sysex_t *out)
{
    if (!out) {
        return;
    }
    memset(out, 0, sizeof(*out));
    out->count = s_sx_count;
    out->mode = s_sx_mode;
    out->master = (uint8_t)s_master;
    out->n = s_sx_count < SX_LOG_N ? (int)s_sx_count : SX_LOG_N;
    for (int i = 0; i < out->n; i++) {
        /* newest first */
        int k = (s_sx_next - 1 - i + SX_LOG_N * 4) % SX_LOG_N;
        memcpy(out->tag[i], s_sx_log[k].tag, sizeof(out->tag[i]));
        out->len[i] = s_sx_log[k].len;
        memcpy(out->bytes[i], s_sx_log[k].bytes, 8);
    }
}

void synth_set_freeze(bool on)
{
    s_freeze = on;
}

bool synth_get_freeze(void)
{
    return s_freeze;
}

static inline int32_t gain_from(uint8_t velocity, uint8_t volume, uint8_t expression)
{
    /* velocity ~ v^1.3, channel volume linear, expression linear */
    float v = (float)velocity / 127.0f;
    v = powf(v, 1.3f);
    float vol = (float)volume / 127.0f;
    float expr = (float)expression / 127.0f;
    float g = v * vol * expr;
    if (g > 1.0f) {
        g = 1.0f;
    }
    return (int32_t)(g * (float)AMP_ONE);
}

/* equal-power pan table, Q15; recomputed once at init (no libm in the mixer) */
static int32_t pan_l[128];
static int32_t pan_r[128];

static void set_voice_pan(voice_t *v)
{
    int p = (int)s_ch[v->ch].pan + ((int)v->pan - 64);
    if (p < 0) {
        p = 0;
    } else if (p > 127) {
        p = 127;
    }
    v->gl = pan_l[p];
    v->gr = pan_r[p];
}

static void recalc_step(voice_t *v)
{
    float semis = (float)s_ch[v->ch].bend / 8192.0f * 2.0f;
    float mult = powf(2.0f, semis / 12.0f);
    uint32_t s = (uint32_t)(v->base * mult);
    if (s < 1) {
        s = 1;
    }
    v->step = s;
}

esp_err_t synth_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) {
        return ESP_ERR_NO_MEM;
    }
    for (int i = 0; i < 128; i++) {
        float th = (float)i * (1.57079633f / 127.0f);
        pan_l[i] = (int32_t)(cosf(th) * 32768.0f);
        pan_r[i] = (int32_t)(sinf(th) * 32768.0f);
    }
    for (int i = 0; i < CH_NUM; i++) {
        s_ch[i].program = 0;
        s_ch[i].bank = 0;
        s_ch[i].volume = 100;
        s_ch[i].expression = 127;
        s_ch[i].pan = 64;
        s_ch[i].bend = 0;
        s_ch[i].sustain = false;
    }
    return ESP_OK;
}

/* Find a free voice, or steal the oldest one. Caller holds s_lock. */
static voice_t *alloc_voice(uint8_t ch)
{
    for (int i = 0; i < MAX_VOICES; i++) {
        int idx = (s_next_voice + i) % MAX_VOICES;
        if (!s_voices[idx].active) {
            s_next_voice = (idx + 1) % MAX_VOICES;
            return &s_voices[idx];
        }
    }
    /* steal the oldest voice of the same channel, else the oldest overall */
    uint32_t best = UINT32_MAX;
    voice_t *v = NULL;
    for (int i = 0; i < MAX_VOICES; i++) {
        if (s_voices[i].ch == ch && s_voices[i].serial < best) {
            best = s_voices[i].serial;
            v = &s_voices[i];
        }
    }
    if (!v) {
        best = UINT32_MAX;
        for (int i = 0; i < MAX_VOICES; i++) {
            if (s_voices[i].serial < best) {
                best = s_voices[i].serial;
                v = &s_voices[i];
            }
        }
    }
    return v;
}

/* Set up a freshly allocated voice. Caller holds s_lock. */
static void start_voice(voice_t *v, uint8_t ch, uint8_t note, uint8_t velocity,
                        const int16_t *pcm, uint32_t frames,
                        uint32_t loop_s, uint32_t loop_e, bool loop,
                        uint8_t root, int16_t tune, uint8_t pan, uint32_t rate)
{
    /* a stolen voice may still hold a reference in the external sample pool */
    if (v->active && v->ext && v->pcm) {
        ext_sf2_release(v->pcm);
    }

    memset(v, 0, sizeof(*v));
    v->pcm = pcm;
    v->end = frames;
    v->looped = loop;
    v->loop_s = loop_s;
    v->loop_e = loop_e;
    v->ch = ch;
    v->note = note;
    v->pan = pan;
    set_voice_pan(v);
    v->held = true;
    v->active = true;
    v->serial = ++s_serial;

    int semis = (int)note - (int)root;
    float cents = (float)semis * 100.0f + (float)tune;
    float ratio = ((float)rate / (float)AUDIO_SAMPLE_RATE) * powf(2.0f, cents / 1200.0f);
    if (ratio < 0.01f) {
        ratio = 0.01f;
    }
    if (ratio > 32.0f) {
        ratio = 32.0f;
    }
    v->base = ratio * 65536.0f;
    v->step = (uint32_t)v->base;
    recalc_step(v);

    /* anti-alias: when a sample is pitched down (ratio < 1) linear
       interpolation alone aliases badly. One pole at ratio*fs/2 is the
       classic sampler decimation filter and costs one MAC per sample. */
    v->aa = ratio < 1.0f ? ratio : 1.0f;
    /* velocity drives brightness the way a real sampler does: soft notes lose
       their top end, hard notes open up. one MAC per sample, same state as aa */
    float fc = 1200.0f + (float)velocity * 110.0f;
    float va = 1.0f - expf(-6.2831853f * fc / (float)AUDIO_SAMPLE_RATE);
    v->va = va > 0.99f ? 0.99f : va;
    v->lp = 0.0f;

    int32_t vel_gain = gain_from(velocity, s_ch[ch].volume, s_ch[ch].expression);
    v->peak = vel_gain;
    v->state = ENV_ATTACK;
    v->env = 0;

    uint32_t a_frames = (uint32_t)((uint64_t)ATTACK_US * AUDIO_SAMPLE_RATE / 1000000);
    uint32_t d_frames = (uint32_t)((uint64_t)DECAY_US * AUDIO_SAMPLE_RATE / 1000000);
    uint32_t r_frames = (uint32_t)((uint64_t)RELEASE_US * AUDIO_SAMPLE_RATE / 1000000);
    v->inc_a = (int32_t)(v->peak / (int32_t)(a_frames ? a_frames : 1)) + 1;
    v->inc_d = (int32_t)((int64_t)v->peak * (100 - DECAY_RATIO) / 100 / (int32_t)(d_frames ? d_frames : 1)) + 1;
    v->inc_r = (int32_t)(v->peak / (int32_t)(r_frames ? r_frames : 1)) + 1;
}

void synth_note_on(uint8_t ch, uint8_t note, uint8_t velocity)
{
    if (ch >= CH_NUM || velocity == 0) {
        return;
    }
    bool drums = (ch == 9);

    /* An external SoundFont selected on the TF card takes precedence over the
     * built-in flash bank. Its samples are read from the card into a shared
     * slot pool, so the lookup touches the filesystem - it happens here, in
     * the midi task, never in the mixer, so a slow card cannot underrun the
     * I2S stream. */
    if (ext_sf2_active()) {
        const int16_t *pcm = NULL;
        uint32_t frames = 0, ls = 0, le = 0, rate = 0;
        bool loop = false;
        uint8_t root = 60, pan = 64;
        int16_t tune = 0;

        esp_err_t eerr = ext_sf2_lookup(s_ch[ch].bank, s_ch[ch].program, note,
                                        velocity, drums, &pcm, &frames, &ls, &le,
                                        &loop, &root, &tune, &pan, &rate);
        if (eerr == ESP_OK) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            voice_t *v = alloc_voice(ch);
            if (v) {
                start_voice(v, ch, note, velocity, pcm, frames, ls, le, loop,
                            root, tune, pan, rate);
                v->ext = true;
            } else {
                ext_sf2_release(pcm);
            }
            xSemaphoreGive(s_lock);
            return;
        }
        /* fall through to the built-in bank when the external one has no
         * usable sample for this note */
    }

    bank_voice_t bv;
    esp_err_t err = bank_lookup(s_ch[ch].bank, s_ch[ch].program, note, velocity, drums, &bv);
    if (err != ESP_OK) {
        return;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);

    voice_t *v = alloc_voice(ch);
    if (!v) {
        xSemaphoreGive(s_lock);
        return;
    }

    start_voice(v, ch, note, velocity, bv.pcm, bv.frames,
                bv.loop_start, bv.loop_end, bv.loop,
                bv.root, bv.tune, bv.pan, bv.rate);

    xSemaphoreGive(s_lock);
}

static void release_voice(voice_t *v)
{
    if (!v->active) {
        return;
    }
    v->state = ENV_RELEASE;
    v->held = false;
    v->inc_r = (int32_t)(v->env / (int32_t)((uint64_t)RELEASE_US * AUDIO_SAMPLE_RATE / 1000000)) + 1;
}

void synth_note_off(uint8_t ch, uint8_t note)
{
    if (ch >= CH_NUM) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < MAX_VOICES; i++) {
        voice_t *v = &s_voices[i];
        if (v->active && v->ch == ch && v->note == note && v->held) {
            if (s_ch[ch].sustain) {
                continue; /* released later when the pedal lifts */
            }
            release_voice(v);
        }
    }
    xSemaphoreGive(s_lock);
}

void synth_all_notes_off(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < MAX_VOICES; i++) {
        release_voice(&s_voices[i]);
    }
    for (int i = 0; i < CH_NUM; i++) {
        s_ch[i].sustain = false;
    }
    xSemaphoreGive(s_lock);
}

/* Kill every voice right now. Unlike synth_all_notes_off() there is no
 * release tail: the voices are gone this instant. This is what the external
 * soundfont swap needs - a voice that is still ringing holds a pointer into
 * the sample pool, and the pool is about to be thrown away. */
void synth_kill_all_voices(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < MAX_VOICES; i++) {
        voice_t *v = &s_voices[i];
        if (v->ext && v->pcm) {
            ext_sf2_release(v->pcm);
        }
        memset(v, 0, sizeof(*v));
    }
    s_next_voice = 0;
    xSemaphoreGive(s_lock);
}

void synth_program_change(uint8_t ch, uint8_t program)
{
    if (ch >= CH_NUM) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_ch[ch].program = program;
    xSemaphoreGive(s_lock);
}

void synth_bank_select(uint8_t ch, uint8_t bank)
{
    if (ch >= CH_NUM) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_ch[ch].bank = bank;
    xSemaphoreGive(s_lock);
}

void synth_control_change(uint8_t ch, uint8_t cc, uint8_t value)
{
    if (ch >= CH_NUM) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    chan_t *c = &s_ch[ch];
    switch (cc) {
    case 7:
        c->volume = value;
        for (int i = 0; i < MAX_VOICES; i++) {
            if (s_voices[i].active && s_voices[i].ch == ch) {
                int32_t peak = gain_from(127, c->volume, c->expression);
                peak = (int32_t)((int64_t)peak * s_voices[i].peak / AMP_ONE);
                s_voices[i].peak = peak;
            }
        }
        break;
    case 11:
        c->expression = value;
        break;
    case 10:
        c->pan = value;
        for (int i = 0; i < MAX_VOICES; i++) {
            if (s_voices[i].active && s_voices[i].ch == ch) {
                set_voice_pan(&s_voices[i]);
            }
        }
        break;
    case 64:
        c->sustain = value >= 64;
        if (!c->sustain) {
            for (int i = 0; i < MAX_VOICES; i++) {
                if (s_voices[i].active && s_voices[i].ch == ch && s_voices[i].held) {
                    release_voice(&s_voices[i]);
                }
            }
        }
        break;
    case 120:
    case 123:
        for (int i = 0; i < MAX_VOICES; i++) {
            if (s_voices[i].active && s_voices[i].ch == ch) {
                release_voice(&s_voices[i]);
            }
        }
        break;
    default:
        break;
    }
    xSemaphoreGive(s_lock);
}

void synth_pitch_bend(uint8_t ch, uint16_t bend14)
{
    if (ch >= CH_NUM) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_ch[ch].bend = (int16_t)((int32_t)bend14 - 8192);
    for (int i = 0; i < MAX_VOICES; i++) {
        if (s_voices[i].active && s_voices[i].ch == ch) {
            recalc_step(&s_voices[i]);
        }
    }
    xSemaphoreGive(s_lock);
}

/* ---------------------------------------------------------------- sysex */
/* Everything below runs on the sequencer task; the mixer only reads s_master */

static void sysex_reset(bool gs)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < 128; i++) {
        float th = (float)i * (1.57079633f / 127.0f);
        pan_l[i] = (int32_t)(cosf(th) * 32768.0f);
        pan_r[i] = (int32_t)(sinf(th) * 32768.0f);
    }
    for (int i = 0; i < CH_NUM; i++) {
        s_ch[i].program = 0;
        s_ch[i].bank = 0;
        s_ch[i].volume = 100;
        s_ch[i].expression = 127;
        s_ch[i].pan = 64;
        s_ch[i].bend = 0;
        s_ch[i].sustain = false;
    }
    for (int i = 0; i < MAX_VOICES; i++) {
        if (s_voices[i].active) {
            release_voice(&s_voices[i]);
        }
    }
    s_master = 127;
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "sysex: %s reset", gs ? "GS" : "GM/XG");
}

/* Roland checksum covers address + data only, i.e. m[start] .. m[n-3] */
static uint8_t roland_sum(const uint8_t *m, uint32_t n, uint32_t start)
{
    uint32_t sum = 0;
    for (uint32_t i = start; i + 2 < n; i++) {
        sum += m[i] & 0x7F;
    }
    return (uint8_t)((128 - (sum & 0x7F)) & 0x7F);
}

void synth_sysex(const uint8_t *m, uint32_t n)
{
    if (!m || n < 5 || m[0] != 0xF0) {
        return;
    }
    uint8_t id = m[1];

    /* GM System On: F0 7E <dev> 09 01 F7 */
    if (id == 0x7E && n >= 6 && m[3] == 0x09 && m[4] == 0x01) {
        sysex_reset(false);
        s_sx_mode |= 0x01;
        sysex_log("GM SYSTEM ON", m, n);
        return;
    }
    /* GM master volume: F0 7F <dev> 04 01 <lsb> <msb> F7 */
    if (id == 0x7F && n >= 7 && m[3] == 0x04 && m[4] == 0x01) {
        int v = (m[5] & 0x7F) | ((m[6] & 0x7F) << 7);
        if (v > 16383) {
            v = 16383;
        }
        s_master = (int32_t)((v * 127 + 8191) / 16383);
        sysex_log("GM VOL", m, n);
        ESP_LOGI(TAG, "sysex: GM master volume %d", (int)s_master);
        return;
    }
    if (id == 0x41) {
        /* Roland: F0 41 <dev> 42 12 <addr3> <data> <sum> F7
           the 22-bit address is built from the three 7-bit bytes, so the GS
           reset address 40 00 7F becomes 0x10007F (it used to be compared as
           0x40007F, which never matched, so GS Reset in files was ignored) */
        if (n >= 10 && m[3] == 0x42 && m[4] == 0x12 && roland_sum(m, n, 5) == m[n - 2]) {
            uint32_t addr = ((uint32_t)(m[5] & 0x7F) << 14) |
                            ((uint32_t)(m[6] & 0x7F) << 7) | (m[7] & 0x7F);
            if (addr == 0x10007F && (m[8] & 0x7F) == 0x00) {
                sysex_reset(true);                     /* GS Reset */
                s_sx_mode |= 0x02;
                sysex_log("GS RESET", m, n);
            } else if (addr == 0x100004) {
                s_master = m[8] & 0x7F;                /* GS master volume */
                sysex_log("GS VOL", m, n);
                ESP_LOGI(TAG, "sysex: GS master volume %d", (int)s_master);
            }
        }
        return;
    }
    if (id == 0x43) {
        /* Yamaha XG: F0 43 <dev> 4C <addr3> <data> F7, address 00 00 7E xx */
        if (n >= 9 && m[3] == 0x4C && m[4] == 0x00 && m[5] == 0x00) {
            if (m[6] == 0x7E) {
                sysex_reset(false);                    /* XG System On */
                s_sx_mode |= 0x04;
                sysex_log("XG ON", m, n);
            } else if (m[6] == 0x04) {
                s_master = m[7] & 0x7F;                /* XG master volume */
                sysex_log("XG VOL", m, n);
            }
        }
        return;
    }
}

/* ------------------------------------------------------- reset shortcuts
 * Messages the RESET page sends, byte for byte what a Roland/Yamaha synth
 * expects, so the UI path and the file path behave identically.
 * --------------------------------------------------------------------- */
void synth_send_reset(uint8_t kind)
{
    static const uint8_t gm[] = {0xF0, 0x7E, 0x7F, 0x09, 0x01, 0xF7};
    static const uint8_t gs[] = {0xF0, 0x41, 0x10, 0x42, 0x12, 0x40, 0x00, 0x7F, 0x00, 0x41, 0xF7};
    static const uint8_t xg[] = {0xF0, 0x43, 0x10, 0x4C, 0x00, 0x00, 0x7E, 0x00, 0xF7};

    if (kind == 0) {
        synth_sysex(gm, sizeof(gm));
    } else if (kind == 1) {
        synth_sysex(gs, sizeof(gs));
    } else if (kind == 2) {
        synth_sysex(xg, sizeof(xg));
    }
}

/* v0.10: turn a mode OFF. Sends the real "all notes off / reset controllers"
 * message for that system, then clears the corresponding mode bit. Standard
 * messages:
 *   GM off : F0 7E 7F 09 02 F7           (GM System Off)
 *   GS off : F0 41 10 42 12 40 00 7F 00 <sum> F7  (GS Reset also clears)
 *   XG off : F0 43 10 4C 00 00 7F 00 F7  (XG System Off / param 7F)
 * We always also do a local channel reset so the sound genuinely returns to
 * a neutral state even if the remote module ignores the off message. */
void synth_send_reset_off(uint8_t kind)
{
    static const uint8_t gm_off[] = {0xF0, 0x7E, 0x7F, 0x09, 0x02, 0xF7};
    static const uint8_t gs_off[] = {0xF0, 0x41, 0x10, 0x42, 0x12, 0x40, 0x00, 0x7F, 0x01, 0x40, 0xF7};
    static const uint8_t xg_off[] = {0xF0, 0x43, 0x10, 0x4C, 0x00, 0x00, 0x7F, 0x00, 0xF7};

    /* local neutral state first */
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < CH_NUM; i++) {
        s_ch[i].program = 0;
        s_ch[i].bank = 0;
        s_ch[i].volume = 100;
        s_ch[i].expression = 127;
        s_ch[i].pan = 64;
        s_ch[i].bend = 0;
        s_ch[i].sustain = false;
    }
    for (int i = 0; i < MAX_VOICES; i++) {
        if (s_voices[i].active) {
            release_voice(&s_voices[i]);
        }
    }
    s_master = 127;
    xSemaphoreGive(s_lock);

    uint8_t bit = (kind == 0) ? 0x01 : (kind == 1) ? 0x02 : 0x04;
    s_sx_mode &= (uint8_t)~bit;

    if (kind == 0) {
        sysex_log("GM OFF", gm_off, sizeof(gm_off));
    } else if (kind == 1) {
        sysex_log("GS OFF", gs_off, sizeof(gs_off));
    } else if (kind == 2) {
        sysex_log("XG OFF", xg_off, sizeof(xg_off));
    }
    ESP_LOGI(TAG, "sysex: %u turned OFF", (unsigned)kind);
}

uint8_t synth_mode_bits(void)
{
    return s_sx_mode;
}

int synth_active_voices(void)
{
    int n = 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < MAX_VOICES; i++) {
        if (s_voices[i].active) {
            n++;
        }
    }
    xSemaphoreGive(s_lock);
    return n;
}

void synth_lr_level(uint32_t *l, uint32_t *r)
{
    if (l) {
        *l = s_lvl_l;
    }
    if (r) {
        *r = s_lvl_r;
    }
}

uint32_t synth_rendered_frames(void)
{
    return s_frames_rendered;
}

int synth_channel_level(uint8_t ch)
{
    if (ch >= CH_NUM) {
        return 0;
    }
    return s_ch_peak[ch];
}

uint8_t synth_channel_program(uint8_t ch)
{
    return ch < CH_NUM ? s_ch[ch].program : 0;
}

uint8_t synth_channel_bank(uint8_t ch)
{
    return ch < CH_NUM ? s_ch[ch].bank : 0;
}

static void render_block(int16_t *out, int frames)
{
    static int32_t acc_l[MIX_FRAMES];
    static int32_t acc_r[MIX_FRAMES];
    int32_t chpk[CH_NUM];
    memset(chpk, 0, sizeof(chpk));
    memset(acc_l, 0, sizeof(int32_t) * frames);
    memset(acc_r, 0, sizeof(int32_t) * frames);

    /* frozen and already faded out: emit silence and leave every envelope,
     * sample position and filter state exactly as they were */
    if (s_freeze && s_fade <= 0.0015f) {
        memset(out, 0, sizeof(int16_t) * 2 * (size_t)frames);
        for (int i = 0; i < CH_NUM; i++) {
            s_ch_peak[i] = 0;
        }
        s_lvl_l = 0;   /* otherwise the last audible block kept showing up in
                          the info line and made pause look like it leaked */
        s_lvl_r = 0;
        return;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int vi = 0; vi < MAX_VOICES; vi++) {
        voice_t *v = &s_voices[vi];
        if (!v->active) {
            continue;
        }
        const int16_t *pcm = v->pcm;
        uint32_t pos = v->pos;
        uint32_t step = v->step;
        uint32_t end = v->end;
        uint32_t ls = v->loop_s, le = v->loop_e;
        bool looped = v->looped;
        int32_t env = v->env;
        int32_t peakq = v->peak;
        int32_t gl = v->gl, gr = v->gr;
        /* one filter serves both the anti-alias (down-pitched) and the
           velocity brightness role: whichever is darker wins */
        float k = v->aa < v->va ? v->aa : v->va;
        bool filt = k < 0.995f;

        for (int i = 0; i < frames; i++) {
            uint32_t idx = pos >> 16;
            if (looped && le > ls) {
                /* wrap exactly at the loop end (was: only at sample end, which
                   played the tail and then jumped back -> click every loop) */
                while (idx >= le) {
                    pos -= (le - ls) << 16;
                    idx = pos >> 16;
                }
            } else if (idx >= end) {
                v->active = false;
                break;
            }
            uint32_t frac = pos & 0xFFFF;

            /* 4 point Catmull-Rom. Linear interpolation put audible imaging
               right in the 11-22 kHz band once a 22.05 kHz sample was played
               back at 44.1 kHz. Two extra taps, no state, no latency. */
            uint32_t i0, i2, i3;
            if (looped && le > ls) {
                i0 = (idx > ls) ? idx - 1 : le - 1;
                i2 = (idx + 1 < le) ? idx + 1 : ls;
                i3 = (i2 + 1 < le) ? i2 + 1 : ls;
            } else {
                i0 = idx > 0 ? idx - 1 : 0;
                i2 = (idx + 1 < end) ? idx + 1 : idx;
                i3 = (idx + 2 < end) ? idx + 2 : i2;
            }
            float t = (float)frac * (1.0f / 65536.0f);
            float p0 = (float)pcm[i0];
            float p1 = (float)pcm[idx];
            float p2 = (float)pcm[i2];
            float p3 = (float)pcm[i3];
            float ca = -0.5f * p0 + 1.5f * p1 - 1.5f * p2 + 0.5f * p3;
            float cb = p0 - 2.5f * p1 + 2.0f * p2 - 0.5f * p3;
            float cc = -0.5f * p0 + 0.5f * p2;
            float smpf = ((ca * t + cb) * t + cc) * t + p1;

            if (filt) {
                v->lp += (smpf - v->lp) * k;
                smpf = v->lp;
            }
            int32_t smp = (int32_t)smpf;
            int32_t c = (smp * (env >> 8)) >> 8;

            acc_l[i] += (c * gl) >> 15;
            acc_r[i] += (c * gr) >> 15;

            int32_t am = c < 0 ? -c : c;
            if (am > chpk[v->ch]) {
                chpk[v->ch] = am;
            }

            pos += step;

            switch (v->state) {
            case ENV_ATTACK:
                env += v->inc_a;
                if (env >= peakq) {
                    env = peakq;
                    v->state = ENV_DECAY;
                }
                break;
            case ENV_DECAY:
                env -= v->inc_d;
                if (env <= peakq * DECAY_RATIO / 100) {
                    env = peakq * DECAY_RATIO / 100;
                    v->state = ENV_SUSTAIN;
                }
                break;
            case ENV_SUSTAIN:
                break;
            case ENV_RELEASE:
                env -= v->inc_r;
                if (env <= 0) {
                    env = 0;
                    v->active = false;
                    break;
                }
                break;
            }
            if (!v->active) {
                break;
            }
        }

        if (v->active) {
            v->pos = pos;
            v->env = env;
        } else {
            v->env = 0;
            /* the voice is done: give the external sample slot back so it
             * can be recycled instead of leaking pool entries */
            if (v->ext && v->pcm) {
                ext_sf2_release(v->pcm);
                v->ext = false;
                v->pcm = NULL;
            }
        }
    }
    xSemaphoreGive(s_lock);

    int32_t master = s_master;

    /* ---- fx, fed from the mix and folded back BEFORE the limiter.
     * It used to run after the limiter, so every wet% on top of an already
     * limited signal went straight into the int16 clamp: with two or three
     * effects on, the output was clipped no matter what the limiter did. */
    if (s_echo_on || s_rev_on || s_chorus_on || s_flanger_on ||
        s_delay_on || s_trem_on) {
        for (int i = 0; i < frames; i++) {
            int32_t send = (acc_l[i] + acc_r[i]) >> FX_SEND_SHIFT;
            /* soft knee: a loud chord compresses the send instead of
               slamming the delay lines into fx_sat() */
            if (send > FX_SEND_KNEE) {
                send = FX_SEND_KNEE + ((send - FX_SEND_KNEE) >> 1);
            } else if (send < -FX_SEND_KNEE) {
                send = -FX_SEND_KNEE + ((send + FX_SEND_KNEE) >> 1);
            }
            if (send > FX_SEND_MAX) {
                send = FX_SEND_MAX;
            } else if (send < -FX_SEND_MAX) {
                send = -FX_SEND_MAX;
            }
            fx_process(&acc_l[i], &acc_r[i], send);
        }
    }

    if (master < 127) {
        for (int i = 0; i < frames; i++) {
            acc_l[i] = acc_l[i] * master / 127;
            acc_r[i] = acc_r[i] * master / 127;
        }
    }

    /* ---- lookahead peak limiter over the final signal.
     * Three passes, and the third one is a hard guarantee: no output sample
     * can ever exceed LIM_CEIL.
     *   req : the gain this exact sample needs
     *   env : sliding minimum of req over the next LIM_LOOKAHEAD samples, so
     *         the gain is already down before the peak arrives
     *   avg : moving average of env over the same window, which turns the
     *         step into a ~1 ms ramp that still satisfies req at every sample
     * The old limiter measured this block but applied the PREVIOUS block's
     * gain, so the one block that actually overshot was the one that got hard
     * clipped - which is why loud passages sounded broken up. */
    static float req[MIX_FRAMES];
    static float env[MIX_FRAMES];
    for (int i = 0; i < frames; i++) {
        int32_t a = acc_l[i] < 0 ? -acc_l[i] : acc_l[i];
        int32_t b = acc_r[i] < 0 ? -acc_r[i] : acc_r[i];
        if (b > a) {
            a = b;
        }
        req[i] = a > LIM_CEIL ? (float)LIM_CEIL / (float)a : 1.0f;
    }
    for (int i = frames - 1; i >= 0; i--) {
        float mn = req[i];
        for (int j = 1; j <= LIM_LOOKAHEAD && i + j < frames; j++) {
            if (req[i + j] < mn) {
                mn = req[i + j];
            }
        }
        env[i] = mn;
    }

    /* pause / resume fade, ~4 ms, so freezing never clicks */
    float ftarget = s_freeze ? 0.0f : 1.0f;
    float fstep = 1.0f / 176.0f;
    float fd = s_fade;
    float g = s_gain;
    float acc_env = 0.0f;

    for (int i = 0; i < frames; i++) {
        /* moving average over the window ending here (window <= lookahead,
           so the average can never exceed this sample's own requirement) */
        acc_env += env[i];
        if (i >= LIM_LOOKAHEAD) {
            acc_env -= env[i - LIM_LOOKAHEAD];
        }
        int wn = i < LIM_LOOKAHEAD ? i + 1 : LIM_LOOKAHEAD;
        float target = acc_env / (float)wn;
        if (target < g) {
            g = target;                                  /* instant attack */
        } else {
            g += (target - g) * LIM_RELEASE;             /* ~120 ms release */
        }
        if (g > req[i]) {
            g = req[i];                                  /* hard guarantee */
        }

        if (fd < ftarget) {
            fd += fstep;
            if (fd > ftarget) {
                fd = ftarget;
            }
        } else if (fd > ftarget) {
            fd -= fstep;
            if (fd < ftarget) {
                fd = ftarget;
            }
        }
        float fg = g * fd;
        float fl = (float)acc_l[i] * fg;
        float fr = (float)acc_r[i] * fg;
        /* round instead of truncate: truncating a decaying tail leaves a
           1 LSB sawtooth that reads as grit in a quiet passage */
        int32_t l = (int32_t)(fl + (fl >= 0.0f ? 0.5f : -0.5f));
        int32_t r = (int32_t)(fr + (fr >= 0.0f ? 0.5f : -0.5f));
        /* TPDF dither, +-1 LSB, on real signal only (digital silence stays
           silent so pause is not a noise floor) */
        if (l > 2 || l < -2 || r > 2 || r < -2) {
            s_rnd = s_rnd * 1664525u + 1013904223u;
            int32_t d = (int32_t)((s_rnd >> 16) & 1) - (int32_t)((s_rnd >> 17) & 1);
            l += d;
            r += d;
        }
        if (l > 32767) {
            l = 32767;
        } else if (l < -32768) {
            l = -32768;
        }
        if (r > 32767) {
            r = 32767;
        } else if (r < -32768) {
            r = -32768;
        }
        out[i * 2] = (int16_t)l;
        out[i * 2 + 1] = (int16_t)r;
    }
    s_gain = g;

    /* 0..100 per channel, straight off the mixer so the bars follow real audio
       even when no whole-file MIDI scan was possible */
    s_fade = fd;
    {
        uint64_t al = 0, ar = 0;
        for (int i = 0; i < frames; i++) {
            al += (uint32_t)(out[i * 2] < 0 ? -out[i * 2] : out[i * 2]);
            ar += (uint32_t)(out[i * 2 + 1] < 0 ? -out[i * 2 + 1] : out[i * 2 + 1]);
        }
        s_lvl_l = (uint32_t)(al / (uint64_t)frames);
        s_lvl_r = (uint32_t)(ar / (uint64_t)frames);
    }
    for (int i = 0; i < CH_NUM; i++) {
        int32_t pct = (chpk[i] * 100) >> 15;
        if (pct > 100) {
            pct = 100;
        }
        s_ch_peak[i] = (int16_t)pct;
    }
    s_frames_rendered += (uint32_t)frames;
}
static void mixer_task(void *arg)
{
    (void)arg;
    static int16_t buf[MIX_FRAMES * 2];
    uint32_t worst = 0;
    uint32_t n = 0;
    for (;;) {
        int64_t t0 = esp_timer_get_time();
        render_block(buf, MIX_FRAMES);
        uint32_t dt = (uint32_t)(esp_timer_get_time() - t0);
        if (dt > worst) {
            worst = dt;
        }
        audio_analyze_block((const uint8_t *)buf, (uint32_t)sizeof(buf));
        audio_write(buf, sizeof(buf));
        /* one block is 128/44100 = 2900 us; log the worst case every ~3 s so a
           CPU overrun shows up instead of turning into an I2S underrun */
        if ((++n % 1000) == 0) {
            ESP_LOGI(TAG, "mix %lu us, worst %lu us (budget 2900)", (unsigned long)dt,
                     (unsigned long)worst);
            worst = 0;
        }
    }
}

esp_err_t synth_start(void)
{
    BaseType_t ok = xTaskCreatePinnedToCore(mixer_task, "mixer", 4096, NULL, 5, NULL, 1);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "mixer task failed");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}


