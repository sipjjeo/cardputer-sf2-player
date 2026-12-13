#include "player.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "audio.h"
#include "bank.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "smf.h"
#include "smf_stream.h"
#include "synth.h"

static const char *TAG = "player";

static SemaphoreHandle_t s_lock;
static volatile player_state_t s_state;
static volatile bool s_paused;
static volatile uint32_t s_gen;   /* bumped on every stop/start, kills stale players */
static volatile uint32_t s_active_tasks;  /* sequencer tasks still running */
static volatile uint32_t s_dur_ms;
static volatile uint32_t s_pos_ms;
static volatile uint32_t s_note_count;
static volatile uint16_t s_speed = 100;   /* playback speed, percent (50..200) */
static char s_path[256];
static player_end_cb_t s_end_cb = NULL;   /* v0.8: fired on natural end of track */

void player_set_end_callback(player_end_cb_t cb)
{
    s_end_cb = cb;
}

esp_err_t player_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) {
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = synth_init();
    if (err != ESP_OK) {
        return err;
    }
    err = synth_start();
    if (err != ESP_OK) {
        return err;
    }
    s_state = PLAYER_IDLE;
    return ESP_OK;
}

/* ---- byte source: merged SMF stream from SD, or an in-memory blob ---- */

typedef struct {
    smf_stream_t  *st;
    const uint8_t *mem;
    uint32_t       mem_len;
    uint32_t       mem_pos;
    uint8_t        buf[512];
    int            bpos;
    int            blen;
    bool           eof;
} bsrc_t;

static int src_getc(bsrc_t *s)
{
    if (s->mem) {
        if (s->mem_pos >= s->mem_len) {
            return -1;
        }
        return s->mem[s->mem_pos++];
    }
    if (s->bpos >= s->blen) {
        if (s->eof) {
            return -1;
        }
        int n = smf_stream_read(s->st, s->buf, sizeof(s->buf));
        if (n <= 0) {
            s->eof = true;
            return -1;
        }
        s->bpos = 0;
        s->blen = n;
    }
    return s->buf[s->bpos++];
}

typedef struct {
    uint32_t tick;
    uint8_t  status;
    uint8_t  d1;
    uint8_t  d2;
} seq_ev_t;

typedef struct {
    bsrc_t  src;
    uint32_t tick;
    uint8_t  run;
    uint16_t div;
    uint16_t bpm;
    bool     done;
    uint8_t  bank_msb, bank_lsb;
} seq_t;

static int seq_vlq(seq_t *q)
{
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) {
        int b = src_getc(&q->src);
        if (b < 0) {
            return -1;
        }
        v = (v << 7) | (uint32_t)(b & 0x7F);
        if (!(b & 0x80)) {
            return (int)v;
        }
    }
    return (int)v;
}

/* returns 1 when a channel event was produced, 0 at end of stream */
static int seq_next(seq_t *q, seq_ev_t *ev)
{
    for (;;) {
        if (q->done) {
            return 0;
        }
        int delta = seq_vlq(q);
        if (delta < 0) {
            q->done = true;
            return 0;
        }
        q->tick += (uint32_t)delta;

        int b = src_getc(&q->src);
        if (b < 0) {
            q->done = true;
            return 0;
        }
        uint8_t st;
        int pending = -1;
        if (b & 0x80) {
            st = (uint8_t)b;
            if (st < 0xF0) {
                q->run = st;
            }
        } else {
            st = q->run;
            if (st == 0) {
                q->done = true;
                return 0;
            }
            pending = b;
        }

        int need = 0;
        if (st < 0xF0) {
            uint8_t hi = st & 0xF0;
            need = (hi == 0xC0 || hi == 0xD0) ? 1 : 2;
        } else if (st == 0xFF) {
            int mt = src_getc(&q->src);
            if (mt < 0) {
                q->done = true;
                return 0;
            }
            int len = seq_vlq(q);
            if (len < 0) {
                q->done = true;
                return 0;
            }
            uint8_t tp[3] = {0};
            for (int i = 0; i < len; i++) {
                int c = src_getc(&q->src);
                if (c < 0) {
                    q->done = true;
                    return 0;
                }
                if (i < 3) {
                    tp[i] = (uint8_t)c;
                }
            }
            if (mt == 0x51 && len >= 3) {
                uint32_t us = ((uint32_t)tp[0] << 16) | ((uint32_t)tp[1] << 8) | tp[2];
                if (us) {
                    uint32_t bpm = 60000000u / us;
                    if (bpm >= 20 && bpm <= 400) {
                        q->bpm = (uint16_t)bpm;
                    }
                }
            }
            if (mt == 0x2F) {
                q->done = true;
                return 0;
            }
            continue;
        } else if (st == 0xF0) {
            /* sysex: keep up to 32 bytes (GS/GM/XG resets and master volume are
               short) and hand it to the synth, then drop the remaining payload */
            uint8_t sx[32];
            uint32_t sxlen = 0;
            sx[sxlen++] = 0xF0;
            int len = seq_vlq(q);
            if (len < 0) {
                q->done = true;
                return 0;
            }
            for (int i = 0; i < len; i++) {
                int c = src_getc(&q->src);
                if (c < 0) {
                    q->done = true;
                    return 0;
                }
                if (sxlen < sizeof(sx)) {
                    sx[sxlen++] = (uint8_t)c;
                }
            }
            if (sxlen >= 5 && sx[sxlen - 1] == 0xF7) {
                synth_sysex(sx, sxlen);
            }
            continue;
        } else if (st < 0xF8) {
            /* system common: fixed payload sizes, NOT a VLQ length */
            int need_c = (st == 0xF1 || st == 0xF3) ? 1 : (st == 0xF2) ? 2 : 0;
            for (int i = 0; i < need_c; i++) {
                if (src_getc(&q->src) < 0) {
                    q->done = true;
                    return 0;
                }
            }
            continue;
        } else {
            /* real-time bytes carry no payload */
            continue;
        }

        uint8_t d[2] = {0, 0};
        for (int i = 0; i < need; i++) {
            int c = (i == 0 && pending >= 0) ? pending : src_getc(&q->src);
            if (c < 0) {
                q->done = true;
                return 0;
            }
            d[i] = (uint8_t)c;
        }

        /* track bank select so GS/XG banks land on the right preset */
        if ((st & 0xF0) == 0xB0) {
            if (d[0] == 0) {
                q->bank_msb = d[1];
                synth_bank_select(st & 0x0F, d[1]);
            } else if (d[0] == 32) {
                q->bank_lsb = d[1];
            }
        }

        ev->tick = q->tick;
        ev->status = st;
        ev->d1 = d[0];
        ev->d2 = d[1];
        return 1;
    }
}

static void seq_init(seq_t *q, smf_stream_t *st, const uint8_t *mem, uint32_t mem_len)
{
    memset(q, 0, sizeof(*q));
    q->src.st = st;
    q->src.mem = mem;
    q->src.mem_len = mem_len;
    q->div = 96;
    q->bpm = 120;
    if (st) {
        q->div = smf_stream_division(st) ? smf_stream_division(st) : 96;
        if (smf_stream_bpm(st) >= 20) {
            q->bpm = smf_stream_bpm(st);
        }
    }
    /* skip the 14 byte header plus the 8 byte MTrk header */
    for (int i = 0; i < 22; i++) {
        if (src_getc(&q->src) < 0) {
            q->done = true;
            return;
        }
    }
}

static void dispatch(const seq_ev_t *ev)
{
    uint8_t ch = ev->status & 0x0F;
    switch (ev->status & 0xF0) {
    case 0x80:
        synth_note_off(ch, ev->d1);
        break;
    case 0x90:
        if (ev->d2 == 0) {
            synth_note_off(ch, ev->d1);
        } else {
            synth_note_on(ch, ev->d1, ev->d2);
        }
        break;
    case 0xB0:
        synth_control_change(ch, ev->d1, ev->d2);
        break;
    case 0xC0:
        synth_program_change(ch, ev->d1);
        break;
    case 0xE0:
        synth_pitch_bend(ch, (uint16_t)(ev->d1 | ((uint16_t)ev->d2 << 7)));
        break;
    default:
        break;
    }
}

/* GS/GM/XG setup usually sits at tick 0 of track 1 as a sysex block. Format 1
 * files are merged before they reach the sequencer and the merge drops sysex,
 * so the opening messages are applied straight from the file here. */
static void apply_intro_sysex(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        return;
    }
    static uint8_t buf[1024];
    size_t n = fread(buf, 1, sizeof(buf), f);
    fclose(f);

    int applied = 0;
    for (size_t i = 0; i + 5 < n && applied < 4; i++) {
        if (buf[i] != 0xF0) {
            continue;
        }
        uint8_t msg[40];
        uint32_t len = 0;
        msg[len++] = 0xF0;
        for (size_t k = i + 1; k < n && len < sizeof(msg); k++) {
            msg[len++] = buf[k];
            if (buf[k] == 0xF7) {
                break;
            }
        }
        if (len >= 5 && msg[len - 1] == 0xF7) {
            synth_sysex(msg, len);
            applied++;
            i += len - 1;
        }
    }
    if (applied) {
        ESP_LOGI(TAG, "intro sysex: %d message(s) applied", applied);
    }
}

static void player_task(void *arg)
{
    char *path = (char *)arg;
    uint32_t gen;
    bool natural_end = false;   /* v0.8: true when the whole track streamed out */
    xSemaphoreTake(s_lock, portMAX_DELAY);
    gen = s_gen;
    s_active_tasks++;
    xSemaphoreGive(s_lock);

    smf_stream_t *st = NULL;
    seq_t *q = calloc(1, sizeof(seq_t));
    if (!q) {
        ESP_LOGE(TAG, "no memory for sequencer");
        goto cleanup;
    }

    if (path == NULL) {
        seq_init(q, NULL, NULL, 0);
        s_dur_ms = 0;
    } else {
        apply_intro_sysex(path);
        if (smf_stream_open(path, &st) != ESP_OK) {
            ESP_LOGE(TAG, "open %s failed", path);
            goto cleanup;
        }
        s_dur_ms = smf_stream_duration_ms(st);
        seq_init(q, st, NULL, 0);
    }
    ESP_LOGI(TAG, "seq ready: div=%u bpm=%u dur=%u ms heap=%u", (unsigned)q->div,
             (unsigned)q->bpm, (unsigned)s_dur_ms, (unsigned)esp_get_free_heap_size());

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_paused = false;
    s_state = PLAYER_PLAYING;
    s_pos_ms = 0;
    s_note_count = 0;
    xSemaphoreGive(s_lock);

    audio_clock_reset();
    synth_set_freeze(false);
    synth_all_notes_off();

    uint32_t tps = (uint32_t)q->div * q->bpm / 60;
    if (tps == 0) {
        tps = 240;
    }

    seq_ev_t ev = {0};
    bool has_ev = seq_next(q, &ev) == 1;
    uint32_t emitted = 0;
    int64_t t0 = esp_timer_get_time();
    int64_t pause_start = 0;
    uint32_t log_div = 0;

    while (s_gen == gen) {
        if (s_paused) {
            if (pause_start == 0) {
                pause_start = esp_timer_get_time();
            }
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        if (pause_start) {
            t0 += esp_timer_get_time() - pause_start;
            pause_start = 0;
        }

        int64_t el = esp_timer_get_time() - t0;
        /* speed scales the tick clock only: notes keep their pitch and the file
           is still read at its own tempo, so slow-down / speed-up is musical */
        uint32_t now_tick = (uint32_t)(el * (int64_t)tps * s_speed / (100LL * 1000000LL));

        bool fired = false;
        while (has_ev && (int32_t)(ev.tick - now_tick) <= 0) {
            dispatch(&ev);
            s_note_count++;
            emitted = ev.tick;
            has_ev = seq_next(q, &ev) == 1;
            fired = true;
            if (!has_ev) {
                break;
            }
        }
        if (!has_ev && q->done) {
            break;
        }
        if (fired) {
            continue;
        }

        s_pos_ms = (uint32_t)((uint64_t)emitted * 60000ull / ((uint64_t)q->div * q->bpm));

        if ((++log_div % 512) == 0) {
            ESP_LOGI(TAG, "pos=%u ms ev=%u voices=%d peak=%u heap=%u", (unsigned)s_pos_ms,
                     (unsigned)s_note_count, synth_active_voices(), (unsigned)audio_get_peak(),
                     (unsigned)esp_get_free_heap_size());
        }
        vTaskDelay(1);
    }

    ESP_LOGI(TAG, "playback end: events=%u pos=%u ms", (unsigned)s_note_count, (unsigned)s_pos_ms);
    natural_end = (s_gen == gen);   /* still ours => not interrupted by stop/next */

    /* let the release tails ring out */
    synth_all_notes_off();
    for (int i = 0; i < 150 && s_gen == gen; i++) {
        if (synth_active_voices() == 0) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }

cleanup:
    synth_set_freeze(false);
    if (s_gen == gen) {
        synth_all_notes_off();
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_gen == gen) {   /* a newer player may already own the state */
        s_state = PLAYER_IDLE;
        s_paused = false;
        s_pos_ms = 0;
    }
    xSemaphoreGive(s_lock);

    if (st) {
        smf_stream_close(st);
    }
    free(q);
    free(path);

    /* v0.8 auto-next: fire AFTER our resources are freed and state is IDLE.
     * The callback (ui layer) decides the next track by mode/favorites and
     * calls player_play(), which spawns a fresh task. Do not hold s_lock here. */
    if (natural_end && s_end_cb) {
        s_end_cb();
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_active_tasks > 0) {
        s_active_tasks--;
    }
    xSemaphoreGive(s_lock);
    vTaskDelete(NULL);
}

esp_err_t player_play_blob(void)
{
    player_stop();
    for (int i = 0; i < 50 && s_state != PLAYER_IDLE; i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    strncpy(s_path, "<blob>", sizeof(s_path) - 1);
    BaseType_t ok = xTaskCreatePinnedToCore(player_task, "midi", 8192, NULL, 6, NULL, 1);
    return ok == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}

esp_err_t player_play(const char *path)
{
    if (!path || path[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    player_stop();
    for (int i = 0; i < 50 && s_state != PLAYER_IDLE; i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    char *copy = strdup(path);
    if (!copy) {
        return ESP_ERR_NO_MEM;
    }
    s_dur_ms = 0;
    s_pos_ms = 0;
    strncpy(s_path, path, sizeof(s_path) - 1);
    s_path[sizeof(s_path) - 1] = 0;

    BaseType_t ok = xTaskCreatePinnedToCore(player_task, "midi", 8192, copy, 6, NULL, 1);
    if (ok != pdPASS) {
        free(copy);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void player_toggle_pause(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_state == PLAYER_PLAYING) {
        s_state = PLAYER_PAUSED;
        s_paused = true;
        xSemaphoreGive(s_lock);
        synth_set_freeze(true);      /* silence it, keep the note state */
        return;
    } else if (s_state == PLAYER_PAUSED) {
        s_state = PLAYER_PLAYING;
        s_paused = false;
        xSemaphoreGive(s_lock);
        synth_set_freeze(false);
        return;
    }
    xSemaphoreGive(s_lock);
}

void player_stop(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_gen++;   /* invalidate the running sequencer */
    xSemaphoreGive(s_lock);
    synth_set_freeze(false);
    synth_all_notes_off();
}

void player_stop_sync(void)
{
    player_stop();
    /* The sequencer notices the bumped generation at the top of its loop,
     * then spends up to ~1.5 s letting release tails ring out. Wait for it
     * to actually leave before the caller starts another SD-heavy job. */
    for (int i = 0; i < 200; i++) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        uint32_t n = s_active_tasks;
        xSemaphoreGive(s_lock);
        if (n == 0) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

player_state_t player_state(void)
{
    return s_state;
}

bool player_is_paused(void)
{
    return s_paused;
}

void player_position(uint32_t *pos_ms, uint32_t *dur_ms)
{
    if (pos_ms) {
        *pos_ms = s_pos_ms;
    }
    if (dur_ms) {
        *dur_ms = s_dur_ms;
    }
}

void player_set_speed(uint16_t pct)
{
    if (pct < 50) {
        pct = 50;
    }
    if (pct > 200) {
        pct = 200;
    }
    s_speed = pct;
    ESP_LOGI(TAG, "speed %u%%", (unsigned)pct);
}

uint16_t player_get_speed(void)
{
    return s_speed;
}

void player_set_duration(uint32_t dur_ms)
{
    if (dur_ms && s_dur_ms == 0) {
        s_dur_ms = dur_ms;
    }
}


