/* Host simulation of the Cardputer SF2 player audio chain.
 *
 * It #includes the firmware's real synth.c (so render_block, fx_process and
 * the limiter are byte-for-byte the shipping code), stubs the handful of
 * ESP-IDF / FreeRTOS calls those files use, and drives them with a real .sf2
 * and a real .mid. Output is a WAV plus objective statistics.
 *
 * build: see build.sh   (two variants: -DSIM_OLD_CHAIN for the pre-fix chain)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>

#include "esp_partition.h"
#include "smf_stream.h"

#ifdef SIM_OLD_CHAIN
#include "synth_old.c"  /* generated: the pre-fix chain, for A/B comparison */
#else
#include "synth.c"      /* the firmware's real DSP, statics and render_block() */
#endif

int sim_verbose = 0;
const uint8_t *sim_sf2_data = NULL;
uint32_t sim_sf2_size = 0;

/* ---- shim implementations ------------------------------------------------ */
const esp_partition_t *esp_partition_find_first(int type, int subtype, const char *label)
{
    static esp_partition_t p;
    (void)type; (void)subtype;
    p.address = 0x210000;
    p.size = sim_sf2_size;
    p.label = label;
    return &p;
}

esp_err_t esp_partition_mmap(const esp_partition_t *part, uint32_t offset, uint32_t size,
                             int memory_type, const void **out_ptr,
                             esp_partition_mmap_handle_t *out_handle)
{
    (void)memory_type;
    if (offset + size > sim_sf2_size) {
        return ESP_ERR_INVALID_SIZE;
    }
    *out_ptr = sim_sf2_data + offset;
    *out_handle = 1;
    return ESP_OK;
}

/* audio.c is not part of the simulation; the mixer task is never started */
esp_err_t audio_init(void) { return ESP_OK; }
esp_err_t audio_write(const void *d, size_t n) { (void)d; (void)n; return ESP_OK; }
void audio_set_volume(uint8_t p) { (void)p; }
uint8_t audio_get_volume(void) { return 100; }
uint32_t audio_frames_played(void) { return 0; }
void audio_clock_reset(void) {}
void audio_get_scope(int8_t *o, int n) { (void)o; (void)n; }
uint8_t audio_get_peak(void) { return 0; }
void audio_analyze_block(const uint8_t *b, uint32_t n) { (void)b; (void)n; }

/* ---- minimal SMF reader -------------------------------------------------- */
typedef struct {
    uint32_t tick;
    uint8_t  kind;      /* 0 off, 1 on, 2 cc, 3 prog, 4 bend, 5 sysex, 6 tempo */
    uint8_t  ch, d1, d2;
    uint32_t len;
    uint8_t *data;
    uint32_t tempo;
} ev_t;

static uint8_t *g_buf;
static uint32_t g_len, g_pos;

static uint32_t rd32be(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | p[3];
}
static uint32_t rd16be(const uint8_t *p)
{
    return ((uint32_t)p[0] << 8) | p[1];
}

static int32_t vlq(void)
{
    int32_t v = 0;
    for (int i = 0; i < 4 && g_pos < g_len; i++) {
        uint8_t b = g_buf[g_pos++];
        v = (v << 7) | (b & 0x7F);
        if (!(b & 0x80)) {
            return v;
        }
    }
    return -1;
}

static ev_t *g_ev;
static int g_evn, g_evcap;

static void ev_push(uint32_t tick, uint8_t kind, uint8_t ch, uint8_t d1, uint8_t d2,
                    uint8_t *data, uint32_t len, uint32_t tempo)
{
    if (g_evn >= g_evcap) {
        g_evcap = g_evcap ? g_evcap * 2 : 4096;
        g_ev = realloc(g_ev, (size_t)g_evcap * sizeof(ev_t));
    }
    g_ev[g_evn].tick = tick;
    g_ev[g_evn].kind = kind;
    g_ev[g_evn].ch = ch;
    g_ev[g_evn].d1 = d1;
    g_ev[g_evn].d2 = d2;
    g_ev[g_evn].data = data;
    g_ev[g_evn].len = len;
    g_ev[g_evn].tempo = tempo;
    g_evn++;
}

static uint16_t g_division = 480;

static int parse_smf(void)
{
    if (g_len < 14 || memcmp(g_buf, "MThd", 4) != 0) {
        fprintf(stderr, "not a MIDI file\n");
        return -1;
    }
    g_pos = 8;
    g_division = (uint16_t)rd16be(g_buf + 12);
    g_pos = 8 + rd32be(g_buf + 4);

    uint32_t tick = 0;
    uint8_t running = 0;

    while (g_pos + 8 <= g_len) {
        if (memcmp(g_buf + g_pos, "MTrk", 4) != 0) {
            if (getenv("SIM_DUMP")) {
                printf("  stop: no MTrk at %u\n", g_pos);
            }
            break;
        }
        uint32_t tlen = rd32be(g_buf + g_pos + 4);
        uint32_t end = g_pos + 8 + tlen;
        g_pos += 8;
        running = 0;
        tick = 0;
        if (getenv("SIM_DUMP")) {
            printf("  track: pos=%u len=%u end=%u\n", g_pos, tlen, end);
        }

        while (g_pos < end && g_pos < g_len) {
            int32_t d = vlq();
            if (d < 0) {
                break;
            }
            tick += (uint32_t)d;
            uint8_t b = g_buf[g_pos];
            uint8_t st;
            if (b & 0x80) {
                st = b;
                g_pos++;
                running = (b < 0xF0) ? b : 0;
            } else {
                st = running;
                if (!st) {
                    break;
                }
            }
            if (st == 0xFF) {
                uint8_t type = g_buf[g_pos++];
                int32_t l = vlq();
                if (l < 0) {
                    break;
                }
                if (type == 0x51 && l == 3 && g_pos + 3 <= g_len) {
                    uint32_t t = ((uint32_t)g_buf[g_pos] << 16) |
                                 ((uint32_t)g_buf[g_pos + 1] << 8) | g_buf[g_pos + 2];
                    ev_push(tick, 6, 0, 0, 0, NULL, 0, t);
                }
                g_pos += (uint32_t)l;
                if (type == 0x2F) {
                    break;
                }
            } else if (st == 0xF0 || st == 0xF7) {
                int32_t l = vlq();
                if (l < 0) {
                    break;
                }
                uint8_t *data = g_buf + g_pos;
                /* synth_sysex wants the full F0 .. F7 frame */
                static uint8_t frame[512];
                uint32_t n = 0;
                if (st == 0xF0 && (uint32_t)l + 2 <= sizeof(frame)) {
                    frame[n++] = 0xF0;
                    memcpy(frame + n, data, (size_t)l);
                    n += (uint32_t)l;
                    frame[n++] = 0xF7;
                    ev_push(tick, 5, 0, 0, 0, frame, n, 0);
                }
                g_pos += (uint32_t)l;
            } else {
                uint8_t hi = st & 0xF0, ch = st & 0x0F;
                if (hi == 0xC0 || hi == 0xD0) {
                    uint8_t d1 = g_buf[g_pos++];
                    if (hi == 0xC0) {
                        ev_push(tick, 3, ch, d1, 0, NULL, 0, 0);
                    }
                } else {
                    uint8_t d1 = g_buf[g_pos++];
                    uint8_t d2 = (g_pos < g_len) ? g_buf[g_pos++] : 0;
                    if (hi == 0x90) {
                        ev_push(tick, d2 ? 1 : 0, ch, d1, d2, NULL, 0, 0);
                    } else if (hi == 0x80) {
                        ev_push(tick, 0, ch, d1, 0, NULL, 0, 0);
                    } else if (hi == 0xB0) {
                        ev_push(tick, 2, ch, d1, d2, NULL, 0, 0);
                    } else if (hi == 0xE0) {
                        ev_push(tick, 4, ch, d1, d2, NULL, 0, 0);
                    }
                }
            }
        }
        g_pos = end;
    }
    return 0;
}

/* ---- wav ---------------------------------------------------------------- */
static void wav_header(FILE *f, uint32_t frames)
{
    uint8_t h[44];
    uint32_t data = frames * 4u;
    uint32_t riff = data + 36;
    memcpy(h, "RIFF", 4);
    memcpy(h + 4, &riff, 4);
    memcpy(h + 8, "WAVEfmt ", 8);
    uint32_t fmt = 16, rate = 44100, br = 44100 * 4;
    uint16_t one = 1, ch = 2, bits = 16, align = 4;
    memcpy(h + 16, &fmt, 4);
    memcpy(h + 20, &one, 2);
    memcpy(h + 22, &ch, 2);
    memcpy(h + 24, &rate, 4);
    memcpy(h + 28, &br, 4);
    memcpy(h + 32, &align, 2);
    memcpy(h + 34, &bits, 2);
    memcpy(h + 36, "data", 4);
    memcpy(h + 40, &data, 4);
    fwrite(h, 1, 44, f);
}

int main(int argc, char **argv)
{
    if (argc < 4) {
        fprintf(stderr,
                "usage: %s <sf2> <mid> <out.wav> [fx=0..63] [wet=0..100] [maxsec] [verbose]\n"
                "  fx bit0 REVERB bit1 ECHO bit2 CHORUS bit3 FLANGER bit4 DELAY bit5 TREMOLO\n",
                argv[0]);
        return 2;
    }
    const char *sf2p = argv[1], *midp = argv[2], *wavp = argv[3];
    int fxmask = argc > 4 ? atoi(argv[4]) : 0;
    int wetpct = argc > 5 ? atoi(argv[5]) : -1;
    double maxsec = argc > 6 ? atof(argv[6]) : 0.0;
    if (argc > 7) {
        sim_verbose = 1;
    }

    /* load sf2 */
    FILE *f = fopen(sf2p, "rb");
    if (!f) { perror(sf2p); return 2; }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *raw = malloc((size_t)sz);
    if (fread(raw, 1, (size_t)sz, f) != (size_t)sz) { perror("read sf2"); return 2; }
    fclose(f);
    sim_sf2_data = raw;
    sim_sf2_size = (uint32_t)sz;

    if (bank_init() != ESP_OK) {
        fprintf(stderr, "bank_init failed\n");
        return 3;
    }
    printf("bank       : %s\n", bank_name());
    printf("presets=%u samples=%u instruments=%u izones=%u\n",
           bank_preset_count(), bank_sample_count(), bank_inst_count(), bank_izone_count());

    if (synth_init() != ESP_OK) {
        fprintf(stderr, "synth_init failed\n");
        return 3;
    }

    for (int id = 0; id < 6; id++) {
        if (fxmask & (1 << id)) {
            if (!synth_fx_set((uint8_t)id, true)) {
                fprintf(stderr, "fx %d alloc failed\n", id);
                return 3;
            }
            if (wetpct >= 0) {
                synth_fx_wet_set((uint8_t)id, (uint8_t)wetpct);
            }
        }
    }
    printf("fx mask    : 0x%02X %s\n", fxmask,
           fxmask ? "(on)" : "(all effects off)");

    /* load the merged format-0 stream, same as player.c does */
    smf_stream_t *st = NULL;
    if (smf_stream_open(midp, &st) != ESP_OK) {
        fprintf(stderr, "smf_stream_open failed\n");
        return 4;
    }
    uint32_t duration_ms = 0;
    {
        static uint8_t chunk[4096];
        uint32_t cap = 1 << 20, len = 0;
        g_buf = malloc(cap);
        for (;;) {
            int n = smf_stream_read(st, chunk, sizeof(chunk));
            if (n <= 0) {
                break;
            }
            if (len + (uint32_t)n > cap) {
                cap *= 2;
                g_buf = realloc(g_buf, cap);
            }
            memcpy(g_buf + len, chunk, (size_t)n);
            len += (uint32_t)n;
        }
        g_len = len;
        duration_ms = smf_stream_duration_ms(st);
    }
    smf_stream_close(st);

    if (parse_smf() != 0) {
        return 4;
    }
    if (getenv("SIM_DUMP")) {
        printf("stream     : %u bytes, first 64:\n  ", g_len);
        for (uint32_t i = 0; i < g_len && i < 64; i++) {
            printf("%02X ", g_buf[i]);
            if ((i % 16) == 15) {
                printf("\n  ");
            }
        }
        printf("\n");
    }
    printf("midi       : %d events, division=%u, duration=%ums\n",
           g_evn, g_division, duration_ms);

    /* note availability probe: replay bank/program state and ask bank_lookup
       for every note-on, exactly like synth_note_on() does */
    {
        uint8_t prog[16] = {0}, bank[16] = {0};
        int notes = 0, missing = 0;
        for (int i = 0; i < g_evn; i++) {
            ev_t *e = &g_ev[i];
            if (e->kind == 3) { prog[e->ch] = e->d1; }
            else if (e->kind == 2 && e->d1 == 0) { bank[e->ch] = e->d2; }
            else if (e->kind == 1) {
                bank_voice_t bv;
                notes++;
                if (bank_lookup(bank[e->ch], prog[e->ch], e->d1, e->d2,
                                e->ch == 9, &bv) != ESP_OK) {
                    missing++;
                }
            }
        }
        printf("note-ons   : %d, with NO sample in this bank: %d (%.1f%%)\n",
               notes, missing, notes ? 100.0 * missing / notes : 0.0);
    }

    FILE *wav = fopen(wavp, "wb");
    if (!wav) { perror(wavp); return 5; }
    wav_header(wav, 0);      /* patched at the end */

    static int16_t buf[MIX_FRAMES * 2];
    uint32_t frames = 0;
    int32_t peak = 0;
    uint64_t clipped = 0;
    double sumsq = 0.0;
    float gmin = 1.0f, gsum = 0.0f;
    uint32_t gblocks = 0, glimited = 0;
    int maxvoices = 0;
    uint32_t tempo = 500000;
    double tick = 0.0;
    int ei = 0;
    uint32_t maxframes = maxsec > 0 ? (uint32_t)(maxsec * 44100.0) : 0xFFFFFFFFu;

    while (frames < maxframes) {
        double fpt = (double)tempo / (double)g_division * 44.1 / 1000.0;
        double block_ticks = (double)MIX_FRAMES / fpt;

        while (ei < g_evn && (double)g_ev[ei].tick <= tick + block_ticks) {
            ev_t *e = &g_ev[ei++];
            switch (e->kind) {
            case 0: synth_note_off(e->ch, e->d1); break;
            case 1: synth_note_on(e->ch, e->d1, e->d2); break;
            case 2: synth_control_change(e->ch, e->d1, e->d2); break;
            case 3: synth_program_change(e->ch, e->d1); break;
            case 4: synth_pitch_bend(e->ch, (uint16_t)(e->d1 | ((uint16_t)e->d2 << 7))); break;
            case 5: synth_sysex(e->data, e->len); break;
            case 6: tempo = e->tempo; break;
            default: break;
            }
        }
        tick += block_ticks;

        render_block(buf, MIX_FRAMES);

        for (int i = 0; i < MIX_FRAMES * 2; i++) {
            int32_t v = buf[i];
            int32_t a = v < 0 ? -v : v;
            if (a > peak) {
                peak = a;
            }
            if (v == 32767 || v == -32768) {
                clipped++;
            }
            sumsq += (double)v * (double)v;
        }
        gblocks++;
        gsum += s_gain;
        if (s_gain < gmin) {
            gmin = s_gain;
        }
        if (s_gain < 0.999f) {
            glimited++;
        }
        int av = synth_active_voices();
        if (av > maxvoices) {
            maxvoices = av;
        }

        fwrite(buf, 1, sizeof(buf), wav);
        frames += MIX_FRAMES;

        if (ei >= g_evn && av == 0 && frames > 44100) {
            break;
        }
    }

    /* patch the wav sizes */
    fseek(wav, 0, SEEK_SET);
    wav_header(wav, frames);
    fclose(wav);

    double secs = (double)frames / 44100.0;
    double rms = sqrt(sumsq / (double)(frames * 2));
    printf("\n---- rendered %.2f s, max voices %d ----\n", secs, maxvoices);
    printf("peak       : %d / 32767  (%.2f dBFS)\n", peak,
           peak > 0 ? 20.0 * log10((double)peak / 32767.0) : -999.0);
    printf("rms        : %.1f  (%.2f dBFS)\n", rms,
           rms > 0 ? 20.0 * log10(rms / 32767.0) : -999.0);
    printf("crest      : %.1f dB\n", (peak > 0 && rms > 0) ? 20.0 * log10((double)peak / rms) : 0.0);
    printf("clipped    : %llu samples (%.4f%%)\n",
           (unsigned long long)clipped, 100.0 * (double)clipped / (double)(frames * 2));
    printf("limiter    : min gain %.4f (%.1f dB GR), mean %.4f, engaged on %.1f%% of blocks\n",
           gmin, gmin > 0 ? 20.0 * log10((double)gmin) : -999.0,
           gblocks ? (double)gsum / (double)gblocks : 0.0,
           gblocks ? 100.0 * (double)glimited / (double)gblocks : 0.0);
    printf("wav        : %s\n", wavp);
    return 0;
}
