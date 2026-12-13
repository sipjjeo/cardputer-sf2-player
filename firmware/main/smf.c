#include "smf.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"

static const char *TAG = "smf";

typedef struct {
    const uint8_t *d;
    size_t len;
    size_t pos;
} rd_t;

typedef struct {
    uint32_t tick;
    uint32_t us_qn;
} tempo_t;

static smf_info_t s_info;
static smf_note_ev_t *s_ev;
static int s_ev_n;
static uint8_t s_prog[16];
static tempo_t s_tempo[64];
static int s_tempo_n;

static bool rd_u8(rd_t *r, uint8_t *v)
{
    if (r->pos >= r->len) {
        return false;
    }
    *v = r->d[r->pos++];
    return true;
}

static bool rd_vlq(rd_t *r, uint32_t *v)
{
    uint32_t x = 0;
    for (int i = 0; i < 4; i++) {
        uint8_t b;
        if (!rd_u8(r, &b)) {
            return false;
        }
        x = (x << 7) | (b & 0x7F);
        if (!(b & 0x80)) {
            *v = x;
            return true;
        }
    }
    return false;
}

static int tempo_cmp(const void *a, const void *b)
{
    const tempo_t *x = a, *y = b;
    return (x->tick > y->tick) - (x->tick < y->tick);
}

static int ev_cmp(const void *a, const void *b)
{
    const smf_note_ev_t *x = a, *y = b;
    return (x->t_ms > y->t_ms) - (x->t_ms < y->t_ms);
}

static void add_tempo(uint32_t tick, uint32_t us_qn)
{
    if (s_tempo_n < (int)(sizeof(s_tempo) / sizeof(s_tempo[0]))) {
        s_tempo[s_tempo_n].tick = tick;
        s_tempo[s_tempo_n].us_qn = us_qn;
        s_tempo_n++;
    }
}

static void add_note(uint32_t tick, uint8_t type, uint8_t ch, uint8_t note, uint8_t vel)
{
    if (s_ev_n >= SMF_MAX_EVENTS) {
        s_info.truncated = true;
        return;
    }
    if (s_ev == NULL) {
        s_ev = malloc(sizeof(smf_note_ev_t) * SMF_MAX_EVENTS);
        if (s_ev == NULL) {
            s_info.truncated = true;
            return;
        }
    }
    s_ev[s_ev_n].t_ms = tick;  /* still ticks here, converted later */
    s_ev[s_ev_n].type = type;
    s_ev[s_ev_n].ch = ch & 0x0F;
    s_ev[s_ev_n].note = note & 0x7F;
    s_ev[s_ev_n].vel = vel & 0x7F;
    s_ev_n++;
}

static void parse_track(const uint8_t *d, size_t len)
{
    rd_t r = {.d = d, .len = len, .pos = 0};
    uint32_t tick = 0;
    uint8_t running = 0;

    while (r.pos < r.len) {
        uint32_t delta = 0;
        if (!rd_vlq(&r, &delta)) {
            break;
        }
        tick += delta;

        uint8_t status = 0;
        if (!rd_u8(&r, &status)) {
            break;
        }
        if (status & 0x80) {
            if (status < 0xF0) {
                running = status;
            }
        } else {
            r.pos--;
            if (running == 0) {
                break;
            }
            status = running;
        }

        if (status == 0xFF) {
            uint8_t type = 0;
            uint32_t mlen = 0;
            if (!rd_u8(&r, &type) || !rd_vlq(&r, &mlen)) {
                break;
            }
            if (type == 0x51 && mlen >= 3 && r.pos + 3 <= r.len) {
                uint32_t us = ((uint32_t)r.d[r.pos] << 16) | ((uint32_t)r.d[r.pos + 1] << 8) | r.d[r.pos + 2];
                add_tempo(tick, us);
            } else if (type == 0x58 && mlen >= 2) {
                s_info.ts_num = r.d[r.pos];
                s_info.ts_den = (uint8_t)(1u << (r.d[r.pos + 1] & 0x0F));
            } else if (type == 0x03 && s_info.title[0] == '\0' && mlen > 0) {
                uint32_t n = mlen < sizeof(s_info.title) - 1 ? mlen : sizeof(s_info.title) - 1;
                memcpy(s_info.title, d + r.pos, n);
                s_info.title[n] = '\0';
            }
            r.pos += mlen;
            if (type == 0x2F) {
                break;
            }
            continue;
        }

        if (status == 0xF0 || status == 0xF7) {
            uint32_t slen = 0;
            if (!rd_vlq(&r, &slen)) {
                break;
            }
            r.pos += slen;
            continue;
        }

        uint8_t type = status & 0xF0;
        uint8_t ch = status & 0x0F;
        switch (type) {
            case 0x80:
            case 0x90: {
                uint8_t note = 0, vel = 0;
                if (!rd_u8(&r, &note) || !rd_u8(&r, &vel)) {
                    return;
                }
                bool on = (type == 0x90) && vel > 0;
                add_note(tick, on ? 1 : 0, ch, note, vel);
                break;
            }
            case 0xA0:
            case 0xB0:
            case 0xE0: {
                uint8_t a, b;
                if (!rd_u8(&r, &a) || !rd_u8(&r, &b)) {
                    return;
                }
                break;
            }
            case 0xC0: {
                uint8_t p;
                if (!rd_u8(&r, &p)) {
                    return;
                }
                if (s_prog[ch] == 0xFF) {
                    s_prog[ch] = p;
                }
                break;
            }
            case 0xD0: {
                uint8_t p;
                if (!rd_u8(&r, &p)) {
                    return;
                }
                break;
            }
            default:
                return;
        }
    }
}

static uint32_t tick_to_ms(uint32_t tick)
{
    if (s_info.division == 0) {
        return 0;
    }
    if (s_info.division & 0x8000) {
        int8_t fps = (int8_t)(s_info.division >> 8);
        uint8_t tpf = s_info.division & 0xFF;
        if (fps == 0 || tpf == 0) {
            return 0;
        }
        return (uint32_t)(((uint64_t)tick * 1000) / ((int)fps * tpf));
    }

    uint32_t ms = 0;
    uint32_t cur_tick = 0;
    uint32_t us_qn = 500000;
    for (int i = 0; i < s_tempo_n; i++) {
        if (s_tempo[i].tick > tick) {
            break;
        }
        ms += (uint32_t)(((uint64_t)(s_tempo[i].tick - cur_tick) * us_qn) / s_info.division / 1000);
        cur_tick = s_tempo[i].tick;
        us_qn = s_tempo[i].us_qn;
    }
    ms += (uint32_t)(((uint64_t)(tick - cur_tick) * us_qn) / s_info.division / 1000);
    return ms;
}

esp_err_t smf_load(const char *path)
{
    smf_free();
    memset(&s_info, 0, sizeof(s_info));
    memset(s_prog, 0xFF, sizeof(s_prog));
    s_tempo_n = 0;

    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        ESP_LOGE(TAG, "open %s failed", path);
        return ESP_ERR_NOT_FOUND;
    }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size <= 0 || size > 512 * 1024) {
        fclose(f);
        return ESP_ERR_INVALID_SIZE;
    }
    uint8_t *buf = malloc(size);
    if (buf == NULL) {
        fclose(f);
        return ESP_ERR_NO_MEM;
    }
    if (fread(buf, 1, size, f) != (size_t)size) {
        free(buf);
        fclose(f);
        return ESP_FAIL;
    }
    fclose(f);

    const uint8_t *p = buf;
    size_t len = size;

    /* RIFF wrapped MIDI */
    if (len > 20 && memcmp(p, "RIFF", 4) == 0 && memcmp(p + 8, "RMID", 4) == 0) {
        size_t i = 12;
        while (i + 8 <= len) {
            uint32_t clen = p[i + 4] | (p[i + 5] << 8) | (p[i + 6] << 16) | ((uint32_t)p[i + 7] << 24);
            if (memcmp(p + i, "data", 4) == 0) {
                p = p + i + 8;
                len = clen;
                break;
            }
            i += 8 + clen + (clen & 1);
        }
    }

    if (len < 14 || memcmp(p, "MThd", 4) != 0) {
        free(buf);
        ESP_LOGE(TAG, "not a MIDI file");
        return ESP_ERR_INVALID_ARG;
    }
    uint32_t hlen = (p[4] << 24) | (p[5] << 16) | (p[6] << 8) | p[7];
    s_info.ntrks = (p[10] << 8) | p[11];
    s_info.division = (p[12] << 8) | p[13];

    size_t pos = 8 + hlen;
    for (int t = 0; t < s_info.ntrks && pos + 8 <= len; t++) {
        if (memcmp(p + pos, "MTrk", 4) != 0) {
            break;
        }
        uint32_t tlen = (p[pos + 4] << 24) | (p[pos + 5] << 16) | (p[pos + 6] << 8) | p[pos + 7];
        pos += 8;
        if (pos + tlen > len) {
            tlen = (uint32_t)(len - pos);
        }
        parse_track(p + pos, tlen);
        pos += tlen;
    }
    free(buf);

    if (s_tempo_n > 1) {
        qsort(s_tempo, s_tempo_n, sizeof(tempo_t), tempo_cmp);
    }

    /* ticks -> ms */
    for (int i = 0; i < s_ev_n; i++) {
        s_ev[i].t_ms = tick_to_ms(s_ev[i].t_ms);
    }
    if (s_ev_n > 1) {
        qsort(s_ev, s_ev_n, sizeof(smf_note_ev_t), ev_cmp);
    }

    s_info.event_count = (uint16_t)s_ev_n;
    s_info.duration_ms = s_ev_n ? s_ev[s_ev_n - 1].t_ms : 0;
    s_info.bpm = s_tempo_n ? (60000000u / s_tempo[0].us_qn) : 120;

    ESP_LOGI(TAG, "%s: %d ev, %ums, %u bpm, %d trk%s", path, s_ev_n,
             (unsigned)s_info.duration_ms, (unsigned)s_info.bpm, s_info.ntrks,
             s_info.truncated ? " (truncated)" : "");
    return ESP_OK;
}

void smf_free(void)
{
    if (s_ev) {
        free(s_ev);
        s_ev = NULL;
    }
    s_ev_n = 0;
}

const smf_info_t *smf_info(void)
{
    return &s_info;
}

int smf_event_count(void)
{
    return s_ev_n;
}

const smf_note_ev_t *smf_events(void)
{
    return s_ev;
}

uint8_t smf_channel_program(int ch)
{
    if (ch < 0 || ch > 15) {
        return 0;
    }
    return s_prog[ch] == 0xFF ? 0 : s_prog[ch];
}
