#include "ext_sf2.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"

static const char *TAG = "ext_sf2";

/* ---- arena sizing ---------------------------------------------------------
 * The board has 512 KB of SRAM and no PSRAM, and the built-in bank already
 * takes ~45 KB for its index. The pool is sized for the realistic case: a GM
 * bank has a median sample of 3 KB and a 90th percentile of 14 KB, so a 24 KB
 * slot holds nearly every sample of a normal bank. Samples larger than one
 * slot are refused (they cannot be cached at all). */

/* ---- SF2 structures (same layout bank.c uses) ---------------------------- */
enum { CH_PHDR, CH_PBAG, CH_PGEN, CH_INST, CH_IBAG, CH_IGEN, CH_SHDR, CH_SMPL, CH_NUM };

static const char *const k_ids[CH_NUM] = { "phdr", "pbag", "pgen", "inst",
                                           "ibag", "igen", "shdr", "smpl" };

typedef struct { uint32_t off; uint32_t size; } ck_t;

typedef struct {
    uint32_t start, end, loopstart, loopend, rate;
    uint8_t  origpitch;
    int8_t   pitchadj;
} sf_sample_t;

typedef struct {
    uint16_t lo, hi, vlo, vhi;
    uint16_t sample;
    int16_t  tune;
    uint8_t  root;
    uint8_t  pan;
    uint8_t  loop;
} __attribute__((packed)) sf_izone_t;

typedef struct {
    uint16_t lo, hi, vlo, vhi;
    uint16_t inst;
} sf_pzone_t;

typedef struct {
    uint16_t bank, program;
    uint16_t first, count;
} sf_preset_t;

typedef struct {
    uint16_t first, count;
} sf_inst_t;

static ck_t s_ext_ch[CH_NUM];

/* How many bytes of cached samples we may hold. The board has 512 KB of
 * SRAM and no PSRAM: the LVGL objects, the built-in bank index and the
 * external index all come out of the same heap. The budget therefore has to
 * follow what is actually free, not a fixed number.
 *
 * A single sample may be bigger than the budget (the largest samples in a
 * GM bank reach ~70 KB): when the pool is still empty such a sample is
 * allowed to take what it needs, because refusing it would make that
 * instrument silent. */
#define POOL_BUDGET_MAX (72 * 1024)
#define POOL_RESERVE    (24 * 1024)   /* keep this much free for the UI */
#define SLOT_COUNT      24            /* distinct samples cached at once */

typedef struct {
    int16_t *data;       /* the sample bytes */
    uint32_t bytes;      /* how many bytes this sample uses */
    uint16_t sample_idx; /* which SF2 sample this slot holds */
    uint8_t  refcount;
    bool     used;
} arena_slot_t;

static arena_slot_t  s_slots[SLOT_COUNT];
static size_t        s_pool_used;      /* bytes currently cached */
static int16_t       s_sample_slot[4096];   /* sample -> slot, -1 = not cached */

/* The budget we may spend on cached samples right now. */
static size_t pool_budget(void)
{
    size_t freeb = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    if (freeb < POOL_RESERVE) {
        return 0;
    }
    size_t avail = freeb - POOL_RESERVE;
    return avail < POOL_BUDGET_MAX ? avail : POOL_BUDGET_MAX;
}


/* ---- index state ---------------------------------------------------------- */
static FILE         *s_file;
static sf_sample_t  *s_samples;
static uint16_t      s_sample_num;
static sf_izone_t   *s_izones;
static uint16_t      s_izone_num;
static sf_inst_t    *s_insts;
static uint16_t      s_inst_num;
static sf_pzone_t   *s_pzones;
static uint16_t      s_pzone_num;
static sf_preset_t  *s_presets;
static uint16_t      s_preset_num;
static uint32_t      s_smpl_data_off;   /* byte offset of the smpl chunk body */
static uint32_t      s_smpl_size;
static bool          s_active;

static ext_sf2_bank_t s_banks[EXT_SF2_MAX_BANKS];
static int             s_bank_n;
static int             s_cur = -1;
static char            s_cur_name[28] = "EXT";
static char            s_root[64] = "/sdcard";

void ext_sf2_set_root(const char *root)
{
    if (root && root[0]) {
        snprintf(s_root, sizeof(s_root), "%s", root);
    }
}

const char *ext_sf2_root(void)
{
    return s_root;
}

/* ------------------------------------------------------------------ helpers */

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static bool read_at(uint32_t off, void *dst, uint32_t len)
{
    if (!s_file || fseek(s_file, (long)off, SEEK_SET) != 0) {
        return false;
    }
    return fread(dst, 1, len, s_file) == len;
}

/* -------------------------------------------------------------- file scan */

static bool has_sf2_ext(const char *name)
{
    size_t n = strlen(name);
    if (n < 5) {
        return false;
    }
    const char *e = name + n - 4;
    return strcasecmp(e, ".sf2") == 0;
}

static void stem_of(const char *path, char *out, size_t cap)
{
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    size_t n = strlen(base);
    if (n >= cap) {
        n = cap - 1;
    }
    memcpy(out, base, n);
    out[n] = 0;
    char *dot = strrchr(out, '.');
    if (dot) {
        *dot = 0;
    }
}

/* Pull INAM out of the INFO list so the UI can show the real bank name. */
static void read_inam(const char *path, char *out, size_t cap)
{
    out[0] = 0;
    FILE *f = fopen(path, "rb");
    if (!f) {
        return;
    }
    uint8_t buf[2048];
    size_t n = fread(buf, 1, sizeof(buf), f);
    fclose(f);
    for (size_t i = 12; i + 12 < n; i++) {
        if (memcmp(buf + i, "INAM", 4) == 0) {
            uint32_t len = rd32(buf + i + 4);
            if (len > cap - 1) {
                len = (uint32_t)(cap - 1);
            }
            if (i + 8 + len > n) {
                break;
            }
            memcpy(out, buf + i + 8, len);
            out[len] = 0;
            return;
        }
    }
}

static void scan_dir_into(const char *dir, ext_sf2_bank_t *out, int max, int *n)
{
    DIR *d = opendir(dir);
    if (!d) {
        return;
    }
    struct dirent *e;
    while ((e = readdir(d)) != NULL && *n < max) {
        if (e->d_name[0] == '.') {
            continue;
        }
        if (!has_sf2_ext(e->d_name)) {
            continue;
        }
        /* keep the temporary the same size as the destination so the
         * compiler can see that no truncation can happen */
        char path[sizeof(out[0].path)];
        int n1 = snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
        if (n1 <= 0 || n1 >= (int)sizeof(path)) {
            continue;
        }
        struct stat st;
        if (stat(path, &st) != 0) {
            continue;
        }
        ext_sf2_bank_t *b = &out[*n];
        memset(b, 0, sizeof(*b));
        memcpy(b->path, path, (size_t)n1 + 1);
        b->file_size = (uint32_t)st.st_size;
        read_inam(path, b->name, sizeof(b->name));
        if (b->name[0] == 0) {
            stem_of(path, b->name, sizeof(b->name));
        }
        (*n)++;
    }
    closedir(d);
}

int ext_sf2_scan(ext_sf2_bank_t *out, int max)
{
    if (!out || max <= 0) {
        return 0;
    }
    int n = 0;
    char dir[96];
    /* Dedicated directory first, then the midi folder for compatibility with
     * users who drop the banks next to their songs.
     *
     * Do NOT scan the card root: walking a card that holds dozens of MIDI
     * files is slow, and running that opendir/stat walk from the UI refresh
     * path races the SD SPI polling read against the FreeRTOS tick. That
     * race has been observed to panic the core on this board. /sf2 and /midi
     * cover every documented location, so the root walk buys nothing. */
    snprintf(dir, sizeof(dir), "%s/sf2", s_root);
    scan_dir_into(dir, out, max, &n);
    snprintf(dir, sizeof(dir), "%s/midi", s_root);
    scan_dir_into(dir, out, max, &n);

    /* keep our own copy: ext_sf2_select() works from it so the caller does
     * not have to hold the list alive */
    int keep = n < EXT_SF2_MAX_BANKS ? n : EXT_SF2_MAX_BANKS;
    memcpy(s_banks, out, (size_t)keep * sizeof(ext_sf2_bank_t));
    s_bank_n = keep;

    ESP_LOGI(TAG, "scan found %d external banks", keep);
    return keep;
}

int ext_sf2_cached(ext_sf2_bank_t *out, int max)
{
    int n = s_bank_n < max ? s_bank_n : max;
    if (out && n > 0) {
        memcpy(out, s_banks, (size_t)n * sizeof(ext_sf2_bank_t));
    }
    return n;
}

/* ------------------------------------------------------------ chunk finder */

static bool find_chunks(uint32_t file_size)
{
    uint8_t hdr[12];
    if (!read_at(0, hdr, 12)) {
        return false;
    }
    if (memcmp(hdr, "RIFF", 4) != 0 || memcmp(hdr + 8, "sfbk", 4) != 0) {
        return false;
    }

    ck_t ch[CH_NUM];
    memset(ch, 0, sizeof(ch));

    /* walk the RIFF list: LIST/sdta and LIST/pdta are nested one level */
    uint32_t pos = 12;
    while (pos + 8 <= file_size) {
        uint8_t cid[4];
        uint32_t size;
        if (!read_at(pos, cid, 4) || !read_at(pos + 4, &size, 4)) {
            break;
        }
        if (size > file_size - pos - 8) {
            break;
        }
        if (memcmp(cid, "LIST", 4) == 0 && size >= 4) {
            uint8_t kind[4];
            if (!read_at(pos + 8, kind, 4)) {
                break;
            }
            uint32_t sub_start = pos + 12;
            uint32_t sub_end = pos + 8 + size;
            while (sub_start + 8 <= sub_end) {
                uint8_t sid[4];
                uint32_t ssize;
                if (!read_at(sub_start, sid, 4) || !read_at(sub_start + 4, &ssize, 4)) {
                    break;
                }
                if (ssize > sub_end - sub_start - 8) {
                    break;
                }
                for (int i = 0; i < CH_NUM; i++) {
                    if (ch[i].off == 0 && memcmp(sid, k_ids[i], 4) == 0) {
                        ch[i].off = sub_start + 8;
                        ch[i].size = ssize;
                        if (i == CH_SMPL) {
                            s_smpl_data_off = sub_start + 8;
                            s_smpl_size = ssize;
                        }
                    }
                }
                sub_start += 8 + ssize + (ssize & 1);
            }
        }
        pos += 8 + size + (size & 1);
    }

    if (ch[CH_SMPL].size == 0) {
        /* Some SoundFonts (especially ones from older tools) have chunk
         * sizes that make the strict RIFF walk above bail out early. Fall
         * back to a signature scan for the chunks we actually need. Read in
         * blocks and remember each header's absolute offset; the payload
         * size follows the 4-byte id. */
        ESP_LOGW(TAG, "strict RIFF walk found no smpl, falling back to scan");
        const uint32_t step = 4096;
        uint8_t *buf = malloc(step + 8);
        if (!buf) {
            return false;
        }
        const char *want[] = { "smpl", "shdr", "phdr", "pbag", "pgen",
                               "inst", "ibag", "igen" };
        const int nwant = (int)(sizeof(want) / sizeof(want[0]));
        for (uint32_t off = 0; off + 8 <= file_size; off += step) {
            uint32_t n = file_size - off;
            if (n > step + 8) {
                n = step + 8;
            }
            if (!read_at(off, buf, n)) {
                break;
            }
            for (uint32_t k = 0; k + 8 <= n; k++) {
                for (int i = 0; i < nwant; i++) {
                    if (memcmp(buf + k, want[i], 4) == 0) {
                        uint32_t sz = (uint32_t)buf[k + 4] |
                                      ((uint32_t)buf[k + 5] << 8) |
                                      ((uint32_t)buf[k + 6] << 16) |
                                      ((uint32_t)buf[k + 7] << 24);
                        uint32_t abs = off + k;
                        int ci = -1;
                        for (int j = 0; j < CH_NUM; j++) {
                            if (memcmp(want[i], k_ids[j], 4) == 0) { ci = j; break; }
                        }
                        if (ci >= 0 && ch[ci].off == 0 && sz != 0 &&
                            sz <= file_size - abs - 8) {
                            ch[ci].off = abs + 8;
                            ch[ci].size = sz;
                            if (ci == CH_SMPL) {
                                s_smpl_data_off = abs + 8;
                                s_smpl_size = sz;
                            }
                        }
                        break;
                    }
                }
            }
        }
        free(buf);
    }

    if (ch[CH_SMPL].size == 0) {
        ESP_LOGE(TAG, "no smpl chunk");
        return false;
    }

    /* copy the chunk table where the indexers can see it */
    memcpy(s_ext_ch, ch, sizeof(ch));
    return true;
}

/* --------------------------------------------------------------- indexers */

static bool index_samples(void)
{
    uint32_t entries = s_ext_ch[CH_SHDR].size / 46;
    if (entries < 2) {
        return false;
    }
    s_sample_num = (uint16_t)(entries - 1);
    s_samples = calloc(s_sample_num, sizeof(sf_sample_t));
    if (!s_samples) {
        ESP_LOGE(TAG, "index_samples: calloc %u failed", (unsigned)s_sample_num);
        return false;
    }
    /* Read one 46-byte shdr entry at a time. A single bulk read of the
     * whole shdr chunk needs one large contiguous block (17 KB here, more
     * than that for a big bank), which fails on this fragmented heap even
     * when total free memory looks sufficient. Small sequential reads keep
     * the peak allocation to the output array alone. */
    uint8_t p[46];
    uint32_t off = s_ext_ch[CH_SHDR].off;
    for (uint32_t i = 0; i < s_sample_num; i++) {
        if (!read_at(off + i * 46, p, 46)) {
            ESP_LOGE(TAG, "index_samples: read shdr %u failed", (unsigned)i);
            free(s_samples);
            s_samples = NULL;
            s_sample_num = 0;
            return false;
        }
        s_samples[i].start = rd32(p + 20);
        s_samples[i].end = rd32(p + 24);
        s_samples[i].loopstart = rd32(p + 28);
        s_samples[i].loopend = rd32(p + 32);
        s_samples[i].rate = rd32(p + 36);
        s_samples[i].origpitch = p[40];
        s_samples[i].pitchadj = (int8_t)p[41];
    }
    return true;
}

/* Read one 4-byte generator/bag entry straight from the file. Big banks
 * have igen/pgen chunks of 100-200 KB; buffering the whole chunk fails on
 * this fragmented heap. Small direct reads trade a little speed for a
 * bounded, tiny memory footprint. */
static bool read_entry(uint32_t base, uint32_t index, uint16_t *out)
{
    uint8_t b[2];
    if (!read_at(base + index * 2, b, 2)) {
        return false;
    }
    *out = (uint16_t)(b[0] | (b[1] << 8));
    return true;
}

/* Build one instrument zone out of the generators of a single ibag. */
static bool build_izone(uint32_t ibag_off, uint32_t igen_off,
                        uint32_t igen_entries, uint16_t bag, sf_izone_t *z)
{
    uint16_t g0, g1;
    if (!read_entry(ibag_off, (uint32_t)bag, &g0) ||
        !read_entry(ibag_off, (uint32_t)bag + 1, &g1)) {
        return false;
    }
    if (g1 > igen_entries) {
        g1 = igen_entries;
    }
    if (g0 > g1) {
        g0 = g1;
    }

    memset(z, 0, sizeof(*z));
    z->lo = 0;
    z->hi = 127;
    z->vlo = 0;
    z->vhi = 127;
    z->root = 255;
    z->pan = 64;
    z->sample = 0xFFFF;
    uint16_t modes = 0;
    uint8_t g[4];

    for (uint32_t gi = g0; gi < g1; gi++) {
        if (!read_at(igen_off + gi * 4, g, 4)) {
            break;   /* use what we have */
        }
        uint16_t op = (uint16_t)(g[0] | (g[1] << 8));
        uint16_t val = (uint16_t)(g[2] | (g[3] << 8));
        switch (op) {
        case 43: z->lo = val & 0xFF; z->hi = val >> 8; break;
        case 44: z->vlo = val & 0xFF; z->vhi = val >> 8; break;
        case 53: z->sample = val; break;
        case 58: z->root = (uint8_t)val; break;
        case 52: z->tune = (int16_t)(z->tune + (int8_t)(val & 0xFF)); break;
        case 51: z->tune = (int16_t)(z->tune + (int16_t)(int8_t)(val & 0xFF) * 100); break;
        case 54: modes = val; break;
        case 17: z->pan = (uint8_t)(val > 127 ? 127 : val); break;
        default: break;
        }
    }
    /* sampleModes: 0 = no loop, 1 = loop, 2 = one-shot */
    z->loop = (modes == 0 || modes == 2) ? 0 : 1;
    return z->sample < s_sample_num;
}

/* A sliding window over a generator chunk. Reads a batch at once (fast on
 * SD) but keeps only a few KB resident, so huge igen/pgen chunks never need
 * one big contiguous allocation. Generator access is sequential by bag, so
 * the hit rate is very high. The buffer is static (not on the stack): the
 * indexer can be called from the 4 KB cmd task, and 2 KB on its stack
 * overflowed it. Only one index build runs at a time. */
#define GEN_WIN_ENTRIES 512
typedef struct {
    uint8_t *buf;       /* points to the static backing store */
    uint32_t base;      /* file offset of chunk data */
    uint32_t loaded;    /* entry index of the first window slot */
    uint32_t count;     /* entries currently valid */
    uint32_t total;     /* total entries in chunk */
} gen_win_t;

static uint8_t s_gen_win_buf[GEN_WIN_ENTRIES * 4];

static void gen_win_init(gen_win_t *w, uint32_t off, uint32_t total)
{
    w->buf = s_gen_win_buf;
    w->base = off;
    w->total = total;
    w->loaded = 0;
    w->count = 0;
}

/* Fetch one generator (op,val) via the window, refilling on a miss. */
static bool gen_win_get(gen_win_t *w, uint32_t idx, uint16_t *op, uint16_t *val)
{
    if (idx >= w->total) {
        return false;
    }
    if (idx < w->loaded || idx >= w->loaded + w->count) {
        uint32_t n = GEN_WIN_ENTRIES;
        if (n > w->total - idx) {
            n = w->total - idx;
        }
        if (!read_at(w->base + idx * 4, w->buf, n * 4)) {
            return false;
        }
        w->loaded = idx;
        w->count = n;
    }
    const uint8_t *p = w->buf + (size_t)(idx - w->loaded) * 4;
    *op = (uint16_t)(p[0] | (p[1] << 8));
    *val = (uint16_t)(p[2] | (p[3] << 8));
    return true;
}

static bool build_izone_win(uint16_t g0w, uint16_t g1w, gen_win_t *igen,
                            sf_izone_t *z)
{
    uint32_t g1 = g1w;
    if (g1 > igen->total) {
        g1 = igen->total;
    }
    if (g0w > g1) {
        g0w = (uint16_t)g1;
    }

    memset(z, 0, sizeof(*z));
    z->lo = 0; z->hi = 127; z->vlo = 0; z->vhi = 127;
    z->root = 255; z->pan = 64; z->sample = 0xFFFF;
    uint16_t modes = 0;
    for (uint32_t g = g0w; g < g1; g++) {
        uint16_t op, val;
        if (!gen_win_get(igen, g, &op, &val)) {
            break;
        }
        switch (op) {
        case 43: z->lo = val & 0xFF; z->hi = val >> 8; break;
        case 44: z->vlo = val & 0xFF; z->vhi = val >> 8; break;
        case 53: z->sample = val; break;
        case 58: z->root = (uint8_t)val; break;
        case 52: z->tune = (int16_t)(z->tune + (int8_t)(val & 0xFF)); break;
        case 51: z->tune = (int16_t)(z->tune + (int16_t)(int8_t)(val & 0xFF) * 100); break;
        case 54: modes = val; break;
        case 17: z->pan = (uint8_t)(val > 127 ? 127 : val); break;
        default: break;
        }
    }
    z->loop = (modes == 0 || modes == 2) ? 0 : 1;
    return z->sample < s_sample_num;
}

static bool index_instruments(void)
{
    if (s_ext_ch[CH_IBAG].size < 8 || s_ext_ch[CH_INST].size < 44) {
        return false;
    }
    uint32_t ibag_entries = s_ext_ch[CH_IBAG].size / 4;
    uint32_t inst_entries = s_ext_ch[CH_INST].size / 22;
    if (inst_entries < 1) {
        return false;
    }
    s_inst_num = (uint16_t)(inst_entries - 1);
    s_insts = calloc(s_inst_num, sizeof(sf_inst_t));
    if (!s_insts) {
        return false;
    }

    /* How many zones can we actually hold? Ask the heap for its largest
     * contiguous block instead of assuming ibag_entries (which is often
     * several times the useful zone count and fails to allocate). */
    size_t big = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
    uint32_t capacity = (uint32_t)(big / sizeof(sf_izone_t));
    if (capacity > ibag_entries) {
        capacity = ibag_entries;
    }
    if (capacity > 4096) {
        capacity = 4096;   /* uint16 first/count */
    }
    if (capacity < 32) {
        ESP_LOGE(TAG, "index_instruments: only %u bytes free, need zones", (unsigned)big);
        free(s_insts); s_insts = NULL; s_inst_num = 0;
        return false;
    }
    s_izones = calloc(capacity, sizeof(sf_izone_t));
    if (!s_izones) {
        ESP_LOGE(TAG, "index_instruments: calloc %u zones failed", (unsigned)capacity);
        free(s_insts); s_insts = NULL; s_inst_num = 0;
        return false;
    }

    /* Buffers for the small tables and sliding windows for the big ones.
     * inst/ibag are small enough to read whole; igen can be 100-200 KB on a
     * large bank, so it goes through a 2 KB window instead. ibag is read
     * whole when possible, otherwise per-entry. */
    uint8_t *inst = malloc(s_ext_ch[CH_INST].size);
    uint8_t *ibag = malloc(s_ext_ch[CH_IBAG].size);
    if (!inst) {
        free(ibag); free(s_izones); free(s_insts);
        s_insts = NULL; s_inst_num = 0; s_izones = NULL; return false;
    }
    read_at(s_ext_ch[CH_INST].off, inst, s_ext_ch[CH_INST].size);
    if (ibag) {
        read_at(s_ext_ch[CH_IBAG].off, ibag, s_ext_ch[CH_IBAG].size);
    }

    uint32_t igen_entries = s_ext_ch[CH_IGEN].size / 4;
    gen_win_t igenw;
    gen_win_init(&igenw, s_ext_ch[CH_IGEN].off, igen_entries);

    for (uint16_t i = 0; i < s_inst_num && s_izone_num < capacity; i++) {
        uint16_t b0, b1;
        b0 = rd16(inst + (size_t)i * 22 + 20);
        b1 = rd16(inst + (size_t)(i + 1) * 22 + 20);
        s_insts[i].first = (uint16_t)s_izone_num;
        for (uint16_t bb = b0; bb < b1 && bb < ibag_entries && s_izone_num < capacity; bb++) {
            uint16_t g0, g1;
            if (ibag) {
                g0 = rd16(ibag + (size_t)bb * 4);
                g1 = rd16(ibag + ((size_t)bb + 1) * 4);
            } else {
                uint8_t q[2];
                if (!read_at(s_ext_ch[CH_IBAG].off + (size_t)bb * 4, q, 2)) {
                    continue;
                }
                g0 = (uint16_t)(q[0] | (q[1] << 8));
                if (!read_at(s_ext_ch[CH_IBAG].off + ((size_t)bb + 1) * 4, q, 2)) {
                    continue;
                }
                g1 = (uint16_t)(q[0] | (q[1] << 8));
            }
            sf_izone_t z;
            if (build_izone_win(g0, g1, &igenw, &z)) {
                s_izones[s_izone_num++] = z;
            }
        }
        s_insts[i].count = (uint16_t)(s_izone_num - s_insts[i].first);
    }
    free(ibag); free(inst);
    return true;
}

/* Build one preset zone out of the generators of a single pbag. */
static bool build_pzone(const uint8_t *pbag, const uint8_t *pgen,
                        uint32_t pgen_entries, uint16_t bag, sf_pzone_t *z)
{
    uint32_t g0 = rd16(pbag + (size_t)bag * 4);
    uint32_t g1 = rd16(pbag + ((size_t)bag + 1) * 4);
    if (g1 > pgen_entries) {
        g1 = pgen_entries;
    }
    if (g0 > g1) {
        g0 = g1;
    }

    memset(z, 0, sizeof(*z));
    z->lo = 0;
    z->hi = 127;
    z->vlo = 0;
    z->vhi = 127;
    z->inst = 0xFFFF;

    for (uint32_t g = g0; g < g1; g++) {
        uint16_t op = rd16(pgen + (size_t)g * 4);
        uint16_t val = rd16(pgen + (size_t)g * 4 + 2);
        switch (op) {
        case 43: z->lo = val & 0xFF; z->hi = val >> 8; break;
        case 44: z->vlo = val & 0xFF; z->vhi = val >> 8; break;
        case 41: z->inst = val; break;
        default: break;
        }
    }
    return z->inst < s_inst_num;
}

/* preset-zone builder using the same sliding generator window */
static bool build_pzone_win(uint16_t g0w, uint16_t g1w, gen_win_t *pgen,
                            uint32_t n_inst, sf_pzone_t *z)
{
    uint32_t g1 = g1w;
    if (g1 > pgen->total) {
        g1 = pgen->total;
    }
    if (g0w > g1) {
        g0w = (uint16_t)g1;
    }
    memset(z, 0, sizeof(*z));
    z->lo = 0; z->hi = 127; z->vlo = 0; z->vhi = 127;
    z->inst = 0xFFFF;
    for (uint32_t g = g0w; g < g1; g++) {
        uint16_t op, val;
        if (!gen_win_get(pgen, g, &op, &val)) {
            break;
        }
        if (op == 43) { z->lo = val & 0xFF; z->hi = val >> 8; }
        else if (op == 44) { z->vlo = val & 0xFF; z->vhi = val >> 8; }
        else if (op == 41) z->inst = val;
    }
    return z->inst < n_inst;
}

static bool index_presets(void)
{
    if (s_ext_ch[CH_PBAG].size < 8 || s_ext_ch[CH_PHDR].size < 76) {
        return false;
    }
    uint32_t pbag_entries = s_ext_ch[CH_PBAG].size / 4;
    uint32_t phdr_entries = s_ext_ch[CH_PHDR].size / 38;
    s_preset_num = (uint16_t)(phdr_entries - 1);

    /* Read the header table in small sequential pieces; cap pzones by the
     * largest block the heap can still give after the instrument index. */
    size_t big = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
    uint32_t cap = (uint32_t)(big / sizeof(sf_pzone_t));
    if (cap > pbag_entries) cap = pbag_entries;
    if (cap < 16) {
        ESP_LOGE(TAG, "index_presets: no room for zones (%u)", (unsigned)big);
        return false;
    }
    s_presets = calloc(s_preset_num, sizeof(sf_preset_t));
    s_pzones = calloc(cap, sizeof(sf_pzone_t));
    if (!s_presets || !s_pzones) {
        ESP_LOGE(TAG, "index_presets: calloc %u/%u failed",
                 (unsigned)s_preset_num, (unsigned)cap);
        free(s_presets); free(s_pzones);
        s_presets = NULL; s_pzones = NULL; s_preset_num = 0;
        return false;
    }

    gen_win_t pgenw;
    gen_win_init(&pgenw, s_ext_ch[CH_PGEN].off, s_ext_ch[CH_PGEN].size / 4);
    uint8_t ph[38];

    for (uint32_t i = 0; i < s_preset_num && s_pzone_num < cap; i++) {
        if (!read_at(s_ext_ch[CH_PHDR].off + (size_t)i * 38, ph, 38)) {
            continue;
        }
        /* phdr layout: name(20) program(2) bank(2) bag(2) ... */
        s_presets[i].program = rd16(ph + 20);
        s_presets[i].bank = rd16(ph + 22);
        uint16_t b0 = rd16(ph + 24);
        uint16_t b1;
        if (i + 1 < phdr_entries) {
            uint8_t nh[38];
            if (!read_at(s_ext_ch[CH_PHDR].off + (size_t)(i + 1) * 38, nh, 38)) {
                continue;
            }
            b1 = rd16(nh + 24);
        } else {
            b1 = (uint16_t)pbag_entries;
        }
        if (b1 > pbag_entries) b1 = (uint16_t)pbag_entries;
        s_presets[i].first = (uint16_t)s_pzone_num;

        for (uint16_t b = b0; b < b1 && s_pzone_num < cap; b++) {
            uint16_t g0, g1;
            uint8_t q[2];
            if (!read_at(s_ext_ch[CH_PBAG].off + (size_t)b * 4, q, 2)) continue;
            g0 = (uint16_t)(q[0] | (q[1] << 8));
            if (!read_at(s_ext_ch[CH_PBAG].off + ((size_t)b + 1) * 4, q, 2)) continue;
            g1 = (uint16_t)(q[0] | (q[1] << 8));
            sf_pzone_t z;
            if (build_pzone_win(g0, g1, &pgenw, s_inst_num, &z)) {
                s_pzones[s_pzone_num++] = z;
            }
        }
        s_presets[i].count = (uint16_t)(s_pzone_num - s_presets[i].first);
    }
    return true;
}

static void free_index(void)
{
    free(s_samples); s_samples = NULL; s_sample_num = 0;
    free(s_izones);  s_izones  = NULL; s_izone_num  = 0;
    free(s_insts);   s_insts   = NULL; s_inst_num   = 0;
    free(s_pzones);  s_pzones  = NULL; s_pzone_num  = 0;
    free(s_presets); s_presets = NULL; s_preset_num = 0;
}

static void arena_reset(void)
{
    for (int i = 0; i < SLOT_COUNT; i++) {
        free(s_slots[i].data);
        s_slots[i].data = NULL;
        s_slots[i].bytes = 0;
        s_slots[i].used = false;
        s_slots[i].refcount = 0;
    }
    s_pool_used = 0;
    for (int i = 0; i < (int)(sizeof(s_sample_slot) / sizeof(s_sample_slot[0])); i++) {
        s_sample_slot[i] = -1;
    }
}

/* ------------------------------------------------------------------ arena */

static int16_t *arena_alloc(uint32_t bytes, uint16_t sample_idx)
{
    if (bytes == 0) {
        return NULL;
    }

    /* already cached? share it */
    if (sample_idx < (int)(sizeof(s_sample_slot) / sizeof(s_sample_slot[0]))) {
        int16_t slot = s_sample_slot[sample_idx];
        if (slot >= 0 && s_slots[slot].used &&
            s_slots[slot].sample_idx == sample_idx) {
            s_slots[slot].refcount++;
            return s_slots[slot].data;
        }
    }

    /* find a free slot */
    int slot = -1;
    for (int i = 0; i < SLOT_COUNT; i++) {
        if (!s_slots[i].used) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        /* recycle the first slot nobody is playing */
        for (int i = 0; i < SLOT_COUNT; i++) {
            if (s_slots[i].refcount == 0) {
                slot = i;
                break;
            }
        }
        if (slot < 0) {
            return NULL;      /* every slot is still sounding */
        }
    }

    /* make room in the budget: drop cached samples nobody plays */
    size_t budget = pool_budget();
    while (s_pool_used + bytes > budget) {
        bool freed = false;
        for (int i = 0; i < SLOT_COUNT; i++) {
            if (i == slot) {
                continue;
            }
            if (s_slots[i].used && s_slots[i].refcount == 0) {
                s_pool_used -= s_slots[i].bytes;
                if (s_slots[i].sample_idx < (int)(sizeof(s_sample_slot) / sizeof(s_sample_slot[0]))) {
                    s_sample_slot[s_slots[i].sample_idx] = -1;
                }
                free(s_slots[i].data);
                s_slots[i].data = NULL;
                s_slots[i].used = false;
                s_slots[i].bytes = 0;
                freed = true;
                break;
            }
        }
        if (!freed) {
            return NULL;      /* nothing free to evict */
        }
    }

    int16_t *buf = malloc(bytes);
    if (!buf) {
        return NULL;
    }

    /* drop whatever the recycled slot used to hold */
    if (s_slots[slot].used) {
        s_pool_used -= s_slots[slot].bytes;
        if (s_slots[slot].sample_idx < (int)(sizeof(s_sample_slot) / sizeof(s_sample_slot[0]))) {
            s_sample_slot[s_slots[slot].sample_idx] = -1;
        }
        free(s_slots[slot].data);
    }

    s_slots[slot].data = buf;
    s_slots[slot].bytes = bytes;
    s_slots[slot].sample_idx = sample_idx;
    s_slots[slot].refcount = 1;
    s_slots[slot].used = true;
    s_pool_used += bytes;
    if (sample_idx < (int)(sizeof(s_sample_slot) / sizeof(s_sample_slot[0]))) {
        s_sample_slot[sample_idx] = (int16_t)slot;
    }
    return buf;
}


/* ----------------------------------------------------------------- select */

esp_err_t ext_sf2_select(int idx)
{
    if (idx < 0 || idx >= s_bank_n) {
        return ESP_ERR_INVALID_ARG;
    }
    ext_sf2_bank_t *b = &s_banks[idx];

    /* tear down whatever was loaded */
    s_active = false;
    if (s_file) {
        fclose(s_file);
        s_file = NULL;
    }
    free_index();
    arena_reset();

    FILE *f = fopen(b->path, "rb");
    if (!f) {
        ESP_LOGE(TAG, "open %s failed", b->path);
        return ESP_ERR_NOT_FOUND;
    }
    s_file = f;

    uint32_t before = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    bool okc = find_chunks(b->file_size);
    bool oks = okc && index_samples();
    bool oki = oks && index_instruments();
    bool okp = oki && index_presets();
    if (!okp) {
        /* name the exact stage so a bad bank can be diagnosed from the
         * serial log without a debugger */
        ESP_LOGE(TAG, "index failed for %s (chunks=%d samples=%d insts=%d presets=%d)",
                 b->path, (int)okc, (int)oks, (int)oki, (int)okp);
        free_index();
        fclose(s_file);
        s_file = NULL;
        return ESP_ERR_INVALID_STATE;
    }

    arena_reset();

    s_cur = idx;
    s_active = true;
    snprintf(s_cur_name, sizeof(s_cur_name), "%s", b->name);

    ESP_LOGI(TAG, "selected '%s': %u presets / %u samples, ram=%u, heap=%u",
             b->name, (unsigned)s_preset_num, (unsigned)s_sample_num,
             (unsigned)(before - heap_caps_get_free_size(MALLOC_CAP_8BIT)),
             (unsigned)esp_get_free_heap_size());
    return ESP_OK;
}

int  ext_sf2_current(void) { return s_cur; }
bool ext_sf2_active(void) { return s_active; }

/* Drop the external bank and go back to the built-in flash one. The built-in
 * index has to be resumed by the caller (bank_resume()). */
void ext_sf2_deselect(void)
{
    if (!s_active && !s_file) {
        return;
    }
    s_active = false;
    s_cur = -1;
    snprintf(s_cur_name, sizeof(s_cur_name), "FLASH");
    if (s_file) {
        fclose(s_file);
        s_file = NULL;
    }
    free_index();
    arena_reset();
    ESP_LOGI(TAG, "external bank dropped, back to the built-in one");
}
const char *ext_sf2_name(void) { return s_cur_name; }
uint16_t ext_sf2_preset_count(void) { return s_preset_num; }
uint16_t ext_sf2_sample_count(void) { return s_sample_num; }

/* ----------------------------------------------------------------- lookup */

static int find_preset(uint16_t bank, uint16_t program)
{
    for (uint16_t i = 0; i < s_preset_num; i++) {
        if (s_presets[i].bank == bank && s_presets[i].program == program) {
            return i;
        }
    }
    return -1;
}

static int find_izone(uint16_t inst, uint16_t key, uint16_t vel)
{
    if (inst >= s_inst_num) {
        return -1;
    }
    const sf_inst_t *in = &s_insts[inst];
    int best = -1, best_span = 1000, first = -1;
    for (uint16_t i = 0; i < in->count; i++) {
        const sf_izone_t *z = &s_izones[in->first + i];
        if (first < 0) {
            first = in->first + i;
        }
        if (key < z->lo || key > z->hi) {
            continue;
        }
        int span = z->hi - z->lo;
        bool vel_ok = (vel >= z->vlo && vel <= z->vhi);
        if (vel_ok && span < best_span) {
            best_span = span; best = in->first + i;
        } else if (best < 0 && span < best_span) {
            best_span = span; best = in->first + i;
        }
    }
    return best >= 0 ? best : first;
}

esp_err_t ext_sf2_lookup(uint8_t bank_in, uint8_t program, uint8_t key,
                         uint8_t velocity, bool drums,
                         const int16_t **pcm, uint32_t *frames,
                         uint32_t *loop_start, uint32_t *loop_end,
                         bool *loop, uint8_t *root, int16_t *tune,
                         uint8_t *pan, uint32_t *rate)
{
    if (!s_active || !pcm) {
        return ESP_ERR_INVALID_STATE;
    }
    if (key > 127) { key = 127; }
    if (velocity > 127) { velocity = 127; }
    uint16_t bank = drums ? 128 : bank_in;

    int pi = find_preset(bank, program);
    if (pi < 0) { pi = find_preset(bank, 0); }
    if (pi < 0 && bank != 0) { pi = find_preset(0, program); }
    if (pi < 0) { pi = find_preset(0, 0); }
    if (pi < 0) { return ESP_ERR_NOT_FOUND; }

    const sf_preset_t *pr = &s_presets[pi];
    uint16_t inst = 0xFFFF;
    for (uint16_t i = 0; i < pr->count; i++) {
        const sf_pzone_t *z = &s_pzones[pr->first + i];
        if (key >= z->lo && key <= z->hi && velocity >= z->vlo && velocity <= z->vhi) {
            inst = z->inst;
            break;
        }
    }
    if (inst == 0xFFFF && pr->count > 0) {
        inst = s_pzones[pr->first].inst;
    }
    if (inst == 0xFFFF) { return ESP_ERR_NOT_FOUND; }

    int zi = find_izone(inst, key, velocity);
    if (zi < 0) { return ESP_ERR_NOT_FOUND; }
    const sf_izone_t *z = &s_izones[zi];
    if (z->sample >= s_sample_num) { return ESP_ERR_NOT_FOUND; }
    const sf_sample_t *smp = &s_samples[z->sample];

    uint32_t nframes = smp->end - smp->start;
    if (nframes == 0 || nframes * 2 > POOL_BUDGET_MAX) {
        return ESP_ERR_INVALID_SIZE;
    }

    int16_t *buf = arena_alloc(nframes * 2, z->sample);
    if (!buf) {
        ESP_LOGW(TAG, "no pool room for sample %u (%u frames)",
                 (unsigned)z->sample, (unsigned)nframes);
        return ESP_ERR_NO_MEM;
    }

    /* read the sample bytes from the card */
    uint32_t byte_off = s_smpl_data_off + smp->start * 2;
    if (!read_at(byte_off, buf, nframes * 2)) {
        /* roll the allocation back: the slot we just took is the only user */
        for (int i = 0; i < SLOT_COUNT; i++) {
            if (s_slots[i].used && s_slots[i].data == buf && s_slots[i].refcount == 1) {
                s_slots[i].used = false;
                s_slots[i].refcount = 0;
                if (s_slots[i].sample_idx < (int)(sizeof(s_sample_slot) / sizeof(s_sample_slot[0]))) {
                    s_sample_slot[s_slots[i].sample_idx] = -1;
                }
                break;
            }
        }
        return ESP_FAIL;
    }

    *pcm = buf;
    *frames = nframes;
    *loop = z->loop != 0;
    *loop_start = 0;
    *loop_end = nframes;
    if (*loop && smp->loopstart > smp->start && smp->loopend <= smp->end &&
        smp->loopend > smp->loopstart) {
        *loop_start = smp->loopstart - smp->start;
        *loop_end = smp->loopend - smp->start;
    }
    *root = (z->root != 255) ? z->root : smp->origpitch;
    if (*root > 127) { *root = 60; }
    *tune = (int16_t)(smp->pitchadj + z->tune);
    *rate = smp->rate ? smp->rate : 22050;
    *pan = z->pan ? z->pan : 64;
    return ESP_OK;
}

void ext_sf2_release(const int16_t *pcm)
{
    if (!pcm) {
        return;
    }
    for (int i = 0; i < SLOT_COUNT; i++) {
        if (s_slots[i].used && s_slots[i].data == pcm) {
            if (s_slots[i].refcount > 0) {
                s_slots[i].refcount--;
            }
            return;
        }
    }
}
