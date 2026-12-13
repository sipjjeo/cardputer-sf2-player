#include "smf_stream.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"

static const char *TAG = "smfst";

#define SMPF_MAX_TRACKS 64
#define SMPF_TBUF 192
#define SMPF_OBUF 1024

typedef struct {
    long     off;      /* file offset of the track body */
    uint32_t len;      /* declared body length */
    uint32_t read;     /* bytes pulled from the file so far */
    uint32_t bpos;     /* cursor inside buf */
    uint32_t blen;     /* valid bytes inside buf */
    uint32_t tick;     /* absolute tick of the pending event */
    uint8_t  run;      /* running status */
    uint8_t  done;     /* end-of-track reached */
    uint8_t  has_ev;
    uint8_t  ev_len;
    uint8_t  ev[16];
    int      pending;  /* pushed back data byte, -1 when empty */
    uint8_t  buf[SMPF_TBUF];
} mtrk_t;

struct smf_stream {
    FILE     *f;
    uint16_t  division;
    uint16_t  ntrks;
    uint8_t   passthrough;
    uint8_t   header_sent;
    uint8_t   finished;
    uint8_t   counting;
    uint32_t  merged_len;
    uint32_t  dur_ms;
    mtrk_t   *trk;
    uint32_t  last_tick;
    uint32_t  max_tick;
    uint16_t  bpm;
    uint8_t   obuf[SMPF_OBUF];
    uint32_t  opos;
    uint32_t  olen;
};

static int trk_getc(smf_stream_t *s, mtrk_t *t)
{
    if (t->bpos >= t->blen) {
        if (t->read >= t->len) {
            return -1;
        }
        uint32_t n = t->len - t->read;
        if (n > SMPF_TBUF) {
            n = SMPF_TBUF;
        }
        if (fseek(s->f, t->off + (long)t->read, SEEK_SET) != 0) {
            return -1;
        }
        size_t got = fread(t->buf, 1, n, s->f);
        if (got == 0) {
            return -1;
        }
        t->read += got;
        t->bpos = 0;
        t->blen = got;
    }
    return t->buf[t->bpos++];
}

static int trk_byte(smf_stream_t *s, mtrk_t *t)
{
    if (t->pending >= 0) {
        int b = t->pending;
        t->pending = -1;
        return b;
    }
    return trk_getc(s, t);
}

static esp_err_t put(smf_stream_t *s, uint8_t b)
{
    if (s->olen >= SMPF_OBUF) {
        return ESP_ERR_NO_MEM;  /* caller flushes before this can happen */
    }
    s->obuf[s->olen++] = b;
    return ESP_OK;
}

static esp_err_t put_vlq(smf_stream_t *s, uint32_t v)
{
    uint8_t tmp[5];
    int n = 0;
    tmp[n++] = v & 0x7F;
    v >>= 7;
    while (v) {
        tmp[n++] = (v & 0x7F) | 0x80;
        v >>= 7;
    }
    while (n--) {
        esp_err_t err = put(s, tmp[n]);
        if (err != ESP_OK) {
            return err;
        }
    }
    return ESP_OK;
}

/* reads one event from the track, stores it in t->ev (explicit status, no
   delta) and leaves its absolute tick in t->tick; sets t->done at end of track */
static void trk_next(smf_stream_t *s, mtrk_t *t)
{
    t->has_ev = 0;
    t->ev_len = 0;
    if (t->done) {
        return;
    }

    for (;;) {
        uint32_t delta = 0;
        for (int i = 0; i < 4; i++) {
        int b = trk_getc(s, t);
        if (b < 0) {
            t->done = 1;
            return;
        }
        delta = (delta << 7) | (uint32_t)(b & 0x7F);
        if (!(b & 0x80)) {
            break;
        }
    }
    t->tick += delta;

    int b = trk_getc(s, t);
    if (b < 0) {
        t->done = 1;
        return;
    }
    uint8_t st;
    if (b & 0x80) {
        st = (uint8_t)b;
        if (st < 0xF0) {
            t->run = st;
        }
    } else {
        st = t->run;
        if (st == 0) {
            t->done = 1;
            return;
        }
        t->pending = b;
    }

    if (st < 0xF0) {
        uint8_t hi = st & 0xF0;
        int nd = (hi == 0xC0 || hi == 0xD0) ? 1 : 2;
        t->ev[0] = st;
        for (int i = 0; i < nd; i++) {
            int d = trk_byte(s, t);
            if (d < 0) {
                t->done = 1;
                return;
            }
            t->ev[1 + i] = (uint8_t)d;
        }
        t->ev_len = (uint8_t)(1 + nd);
        t->has_ev = 1;
        return;
    }

    if (st == 0xFF) {
        int mt = trk_getc(s, t);
        if (mt < 0) {
            t->done = 1;
            return;
        }
        uint32_t len = 0;
        for (int i = 0; i < 4; i++) {
            int lb = trk_getc(s, t);
            if (lb < 0) {
                t->done = 1;
                return;
            }
            len = (len << 7) | (uint32_t)(lb & 0x7F);
            if (!(lb & 0x80)) {
                break;
            }
        }
        /* keep only what the synth actually needs, drop names/text/markers */
        int keep = (mt == 0x51 || mt == 0x58 || mt == 0x59);
        if (mt == 0x51 && len >= 3) {
            uint8_t tp[3];
            for (int i = 0; i < 3; i++) {
                int d = trk_getc(s, t);
                if (d < 0) {
                    t->done = 1;
                    return;
                }
                tp[i] = (uint8_t)d;
            }
            uint32_t us = ((uint32_t)tp[0] << 16) | ((uint32_t)tp[1] << 8) | tp[2];
            if (us > 0) {
                t->ev[0] = 0xFF;
                t->ev[1] = 0x51;
                t->ev[2] = 0x03;
                t->ev[3] = tp[0];
                t->ev[4] = tp[1];
                t->ev[5] = tp[2];
                t->ev_len = 6;
                t->has_ev = 1;
                if (s->bpm == 0) {
                    uint32_t bpm = 60000000u / us;
                    s->bpm = (uint16_t)(bpm ? bpm : 120);
                }
            }
            continue;
        }
        for (uint32_t i = 0; i < len; i++) {
            if (trk_getc(s, t) < 0) {
                t->done = 1;
                return;
            }
        }
        if (mt == 0x2F) {
            t->done = 1;
            return;
        }
        (void)keep;
        continue;
    }

    /* sysex: not needed by the synth, skip the payload */
    {
        uint32_t len = 0;
        for (int i = 0; i < 4; i++) {
            int lb = trk_getc(s, t);
            if (lb < 0) {
                t->done = 1;
                return;
            }
            len = (len << 7) | (uint32_t)(lb & 0x7F);
            if (!(lb & 0x80)) {
                break;
            }
        }
        for (uint32_t i = 0; i < len; i++) {
            if (trk_getc(s, t) < 0) {
                t->done = 1;
                return;
            }
        }
        continue;
    }
    }
}

static void emit_header(smf_stream_t *s)
{
    static const uint8_t hdr[14] = {'M', 'T', 'h', 'd', 0, 0, 0, 6, 0, 0, 0, 1, 0, 0};
    memcpy(s->obuf, hdr, 14);
    s->obuf[12] = (uint8_t)(s->division >> 8);
    s->obuf[13] = (uint8_t)(s->division & 0xFF);
    uint32_t len = s->merged_len;
    s->obuf[14] = 'M';
    s->obuf[15] = 'T';
    s->obuf[16] = 'r';
    s->obuf[17] = 'k';
    s->obuf[18] = (uint8_t)(len >> 24);
    s->obuf[19] = (uint8_t)(len >> 16);
    s->obuf[20] = (uint8_t)(len >> 8);
    s->obuf[21] = (uint8_t)(len & 0xFF);
    s->olen = 22;
    s->header_sent = 1;
}

static esp_err_t refill(smf_stream_t *s)
{
    s->opos = 0;
    s->olen = 0;

    if (s->passthrough) {
        size_t n = fread(s->obuf, 1, SMPF_OBUF, s->f);
        s->olen = (uint32_t)n;
        if (n == 0) {
            s->finished = 1;
        }
        return ESP_OK;
    }

    if (!s->header_sent) {
        emit_header(s);
    }

    while (s->olen < SMPF_OBUF - 32) {
        int best = -1;
        uint32_t best_tick = 0;
        for (int i = 0; i < s->ntrks; i++) {
            mtrk_t *t = &s->trk[i];
            if (!t->has_ev) {
                continue;
            }
            if (best < 0 || t->tick < best_tick) {
                best = i;
                best_tick = t->tick;
            }
        }
        if (best < 0) {
            if (!s->finished) {
                put(s, 0x00);
                put(s, 0xFF);
                put(s, 0x2F);
                put(s, 0x00);
                s->finished = 1;
            }
            break;
        }
        mtrk_t *t = &s->trk[best];
        put_vlq(s, best_tick - s->last_tick);
        for (int i = 0; i < t->ev_len; i++) {
            put(s, t->ev[i]);
        }
        s->last_tick = best_tick;
        if (best_tick > s->max_tick) {
            s->max_tick = best_tick;
        }
        trk_next(s, t);
    }

    if (s->finished && s->olen == 0) {
        return ESP_OK;
    }
    return ESP_OK;
}

/* One-shot walk over a track body: total ticks, first tempo, and a tempo-aware
 * duration in ms. Used for format 0 files, which are streamed through verbatim
 * and never go through the merge pass that normally measures them. */
static void scan_track(FILE *f, long off, uint32_t len, uint16_t div, uint32_t *dur_ms,
                       uint16_t *bpm_out)
{
    *dur_ms = 0;
    *bpm_out = 0;
    if (fseek(f, off, SEEK_SET) != 0) {
        return;
    }
    long end = off + (long)len;
    uint32_t tick = 0;
    uint32_t us = 500000;
    uint64_t ms = 0;
    uint8_t run = 0;
    int pend = -1;

    while (ftell(f) < end) {
        uint32_t delta = 0;
        for (int i = 0; i < 4; i++) {
            int c = fgetc(f);
            if (c < 0) {
                return;
            }
            delta = (delta << 7) | (uint32_t)(c & 0x7F);
            if (!(c & 0x80)) {
                break;
            }
        }
        tick += delta;

        int b = fgetc(f);
        if (b < 0) {
            return;
        }
        uint8_t st;
        if (b & 0x80) {
            st = (uint8_t)b;
            if (st < 0xF0) {
                run = st;
            }
        } else {
            st = run;
            pend = b;
        }

        int need;
        if (st < 0xF0) {
            uint8_t hi = st & 0xF0;
            need = (hi == 0xC0 || hi == 0xD0) ? 1 : 2;
            for (int i = 0; i < need; i++) {
                if (fgetc(f) < 0) {
                    return;
                }
            }
            (void)pend;
            pend = -1;
            continue;
        }

        if (st == 0xFF) {
            int mt = fgetc(f);
            uint32_t mlen = 0;
            for (int i = 0; i < 4; i++) {
                int c = fgetc(f);
                if (c < 0) {
                    return;
                }
                mlen = (mlen << 7) | (uint32_t)(c & 0x7F);
                if (!(c & 0x80)) {
                    break;
                }
            }
            if (mt == 0x51 && mlen == 3) {
                uint32_t v = 0;
                for (uint32_t i = 0; i < 3; i++) {
                    int c = fgetc(f);
                    if (c < 0) {
                        return;
                    }
                    v = (v << 8) | (uint32_t)c;
                }
                if (v) {
                    ms += (uint64_t)tick * us / 1000 / div;
                    tick = 0;
                    us = v;
                    if (!*bpm_out) {
                        *bpm_out = (uint16_t)(60000000u / v);
                    }
                }
                continue;
            }
            for (uint32_t i = 0; i < mlen; i++) {
                if (fgetc(f) < 0) {
                    return;
                }
            }
            if (mt == 0x2F) {
                break;
            }
            continue;
        }

        /* sysex / system common: skip a VLQ length plus payload */
        uint32_t slen = 0;
        for (int i = 0; i < 4; i++) {
            int c = fgetc(f);
            if (c < 0) {
                return;
            }
            slen = (slen << 7) | (uint32_t)(c & 0x7F);
            if (!(c & 0x80)) {
                break;
            }
        }
        for (uint32_t i = 0; i < slen; i++) {
            if (fgetc(f) < 0) {
                return;
            }
        }
    }
    ms += (uint64_t)tick * us / 1000 / div;
    *dur_ms = (uint32_t)ms;
}

esp_err_t smf_stream_open(const char *path, smf_stream_t **out)
{
    *out = NULL;
    FILE *f = fopen(path, "rb");
    if (!f) {
        ESP_LOGE(TAG, "open %s failed", path);
        return ESP_ERR_NOT_FOUND;
    }

    uint8_t hdr[14];
    if (fread(hdr, 1, 14, f) != 14 || memcmp(hdr, "MThd", 4) != 0) {
        fclose(f);
        return ESP_ERR_INVALID_STATE;
    }
    uint16_t fmt = (uint16_t)((hdr[8] << 8) | hdr[9]);
    uint16_t ntrks = (uint16_t)((hdr[10] << 8) | hdr[11]);
    uint16_t div = (uint16_t)((hdr[12] << 8) | hdr[13]);

    smf_stream_t *s = calloc(1, sizeof(smf_stream_t));
    if (!s) {
        fclose(f);
        return ESP_ERR_NO_MEM;
    }
    s->f = f;
    s->division = div ? div : 96;
    s->bpm = 0;

    if (fmt == 0 || ntrks <= 1) {
        s->passthrough = 1;
        s->ntrks = 1;
        /* measure it once so the progress bar has something to show */
        if (fseek(f, 14, SEEK_SET) == 0) {
            uint8_t ch[8];
            if (fread(ch, 1, 8, f) == 8 && memcmp(ch, "MTrk", 4) == 0) {
                uint32_t len = ((uint32_t)ch[4] << 24) | ((uint32_t)ch[5] << 16) |
                               ((uint32_t)ch[6] << 8) | ch[7];
                uint16_t bpm = 0;
                scan_track(f, 22, len, s->division, &s->dur_ms, &bpm);
                if (bpm) {
                    s->bpm = bpm;
                }
            }
        }
        fseek(f, 0, SEEK_SET);
        *out = s;
        ESP_LOGI(TAG, "%s: format 0, direct stream, dur=%u ms bpm=%u", path,
                 (unsigned)s->dur_ms, (unsigned)s->bpm);
        return ESP_OK;
    }

    if (ntrks > SMPF_MAX_TRACKS) {
        ntrks = SMPF_MAX_TRACKS;
    }
    s->ntrks = ntrks;
    s->trk = calloc(ntrks, sizeof(mtrk_t));
    if (!s->trk) {
        fclose(f);
        free(s);
        return ESP_ERR_NO_MEM;
    }

    /* index the MTrk chunks */
    int found = 0;
    long pos = 14;
    while (found < ntrks) {
        uint8_t ch[8];
        if (fseek(f, pos, SEEK_SET) != 0 || fread(ch, 1, 8, f) != 8) {
            break;
        }
        uint32_t len = ((uint32_t)ch[4] << 24) | ((uint32_t)ch[5] << 16) |
                       ((uint32_t)ch[6] << 8) | ch[7];
        if (memcmp(ch, "MTrk", 4) == 0) {
            mtrk_t *t = &s->trk[found++];
            t->off = pos + 8;
            t->len = len;
            t->pending = -1;
        }
        pos += 8 + (long)len;
    }
    if (found == 0) {
        fclose(f);
        free(s->trk);
        free(s);
        return ESP_ERR_INVALID_STATE;
    }
    s->ntrks = (uint16_t)found;
    for (int i = 0; i < s->ntrks; i++) {
        trk_next(s, &s->trk[i]);
    }

    /* pass 1: count the merged body so the MTrk chunk length is exact */
    s->counting = 1;
    s->header_sent = 1;
    uint32_t total = 0;
    int guard = 0;
    while (!s->finished && guard++ < 20000) {
        refill(s);
        if (s->olen == 0) {
            break;
        }
        total += s->olen;
        s->olen = 0;
        s->opos = 0;
    }
    s->merged_len = total;
    {
        uint32_t bpm = s->bpm ? s->bpm : 120;
        s->dur_ms = (uint32_t)(((uint64_t)s->max_tick * 60000ull) /
                               ((uint64_t)(s->division ? s->division : 96) * bpm));
    }

    /* rewind every track cursor for pass 2 */
    for (int i = 0; i < s->ntrks; i++) {
        mtrk_t *t = &s->trk[i];
        t->read = 0;
        t->bpos = 0;
        t->blen = 0;
        t->tick = 0;
        t->run = 0;
        t->done = 0;
        t->has_ev = 0;
        t->ev_len = 0;
        t->pending = -1;
        trk_next(s, t);
    }
    s->counting = 0;
    s->header_sent = 0;
    s->finished = 0;
    s->last_tick = 0;
    s->max_tick = 0;
    s->opos = 0;
    s->olen = 0;

    ESP_LOGI(TAG, "%s: format %u, merged %d/%u tracks, div=%u, body=%u B", path, (unsigned)fmt,
             found, (unsigned)ntrks, (unsigned)div, (unsigned)total);
    *out = s;
    return ESP_OK;
}

int smf_stream_read(smf_stream_t *s, uint8_t *buf, size_t cap)
{
    if (!s || !buf || cap == 0) {
        return -1;
    }
    if (s->opos >= s->olen) {
        if (s->finished) {
            return 0;
        }
        refill(s);
        if (s->opos >= s->olen) {
            return 0;
        }
    }
    size_t n = s->olen - s->opos;
    if (n > cap) {
        n = cap;
    }
    memcpy(buf, s->obuf + s->opos, n);
    s->opos += (uint32_t)n;
    return (int)n;
}

uint32_t smf_stream_duration_ms(const smf_stream_t *s)
{
    return s ? s->dur_ms : 0;
}

uint16_t smf_stream_division(const smf_stream_t *s)
{
    return s ? s->division : 0;
}

uint16_t smf_stream_bpm(const smf_stream_t *s)
{
    return s ? s->bpm : 0;
}

void smf_stream_close(smf_stream_t *s)
{
    if (!s) {
        return;
    }
    if (s->f) {
        fclose(s->f);
    }
    free(s->trk);
    free(s);
}
