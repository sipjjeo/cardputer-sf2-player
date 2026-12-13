#include "bank.h"

#include <stdbool.h>
#include <string.h>

#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "esp_system.h"

static const char *TAG = "bank";

#define SF2_PARTITION_NAME "soundfile"

/* ---- own SF2 indexer -----------------------------------------------------
 * esp_midi's bundled parser needs a per-generator allocation and dies with
 * MEM_LACK on a GS-sized bank (19k generators) on a PSRAM-less S3. We build a
 * compact index ourselves and keep samples zero-copy: the partition is mmap'd
 * and the mixer is handed pointers straight into flash.
 * ------------------------------------------------------------------------ */

enum { CH_PHDR, CH_PBAG, CH_PGEN, CH_INST, CH_IBAG, CH_IGEN, CH_SHDR, CH_SMPL, CH_NUM };

static const char *const k_ids[CH_NUM] = { "phdr", "pbag", "pgen", "inst",
                                           "ibag", "igen", "shdr", "smpl" };

typedef struct {
    uint32_t off;
    uint32_t size;
} ck_t;

typedef struct {
    uint32_t start, end, loopstart, loopend, rate;
    uint8_t  origpitch;
    int8_t   pitchadj;
} sf_sample_t;

typedef struct {
    uint16_t lo, hi;    /* key range */
    uint16_t vlo, vhi;  /* velocity range */
    uint16_t sample;    /* index into s_samples */
    uint8_t  root;      /* overridingRootKey, 255 = use the sample's own */
    int16_t  tune;      /* coarse + fine tuning, in cents */
    uint8_t  loop;      /* sampleModes says this zone loops */
    uint8_t  pan;       /* gen 17, 0..127, 64 = centre */
} sf_izone_t;

typedef struct {
    uint16_t lo, hi;
    uint16_t vlo, vhi;
    uint16_t inst;
} sf_pzone_t;

typedef struct {
    uint16_t bank, program;
    uint16_t first, count;  /* slice of s_pzones */
} sf_preset_t;

typedef struct {
    uint16_t first, count;  /* slice of s_izones */
} sf_inst_t;

static const uint8_t *s_map;
static size_t          s_map_size;
static uint32_t        s_file_size;
static char            s_name[28] = "SF2";
static uint32_t        s_smpl_pos, s_smpl_size;

static sf_sample_t *s_samples;
static uint16_t     s_sample_num;
static sf_izone_t  *s_izones;
static uint16_t     s_izone_num;
static sf_inst_t   *s_insts;
static uint16_t     s_inst_num;
static sf_pzone_t  *s_pzones;
static uint16_t     s_pzone_num;
static sf_preset_t *s_presets;
static uint16_t     s_preset_num;

static ck_t s_ch[CH_NUM];

static bool         s_ready;
static bank_live_t  s_live;

static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void scan_chunks(uint32_t off, uint32_t end)
{
    while (off + 8 <= end) {
        uint32_t size = rd32(s_map + off + 4);
        if (size > end - off - 8) {
            return;
        }
        for (int i = 0; i < CH_NUM; i++) {
            if (s_ch[i].off == 0 && memcmp(s_map + off, k_ids[i], 4) == 0) {
                s_ch[i].off = off + 8;
                s_ch[i].size = size;
            }
        }
        if (memcmp(s_map + off, "LIST", 4) == 0 && size >= 4) {
            scan_chunks(off + 12, off + 8 + size);
        }
        off += 8 + size + (size & 1);
    }
}

static esp_err_t index_samples(void)
{
    uint32_t entries = s_ch[CH_SHDR].size / 46;
    if (entries < 2) {
        return ESP_ERR_INVALID_SIZE;
    }
    s_sample_num = (uint16_t)(entries - 1);
    s_samples = calloc(s_sample_num, sizeof(sf_sample_t));
    if (!s_samples) {
        return ESP_ERR_NO_MEM;
    }
    const uint8_t *p = s_map + s_ch[CH_SHDR].off;
    for (uint16_t i = 0; i < s_sample_num; i++, p += 46) {
        s_samples[i].start = rd32(p + 20);
        s_samples[i].end = rd32(p + 24);
        s_samples[i].loopstart = rd32(p + 28);
        s_samples[i].loopend = rd32(p + 32);
        s_samples[i].rate = rd32(p + 36);
        s_samples[i].origpitch = p[40];
        s_samples[i].pitchadj = (int8_t)p[41];
    }
    return ESP_OK;
}

/* key/velocity range + sample for one zone of the igen/ibag tables */
static bool build_izone(uint16_t bag, sf_izone_t *z)
{
    const uint8_t *ibag = s_map + s_ch[CH_IBAG].off;
    const uint8_t *igen = s_map + s_ch[CH_IGEN].off;
    uint32_t igen_entries = s_ch[CH_IGEN].size / 4;
    uint32_t g0 = rd16(ibag + (size_t)bag * 4);
    uint32_t g1 = rd16(ibag + ((size_t)bag + 1) * 4);
    if (g1 > igen_entries) {
        g1 = igen_entries;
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

    for (uint32_t g = g0; g < g1; g++) {
        uint16_t op = rd16(igen + (size_t)g * 4);
        uint16_t val = rd16(igen + (size_t)g * 4 + 2);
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

static esp_err_t index_instruments(void)
{
    if (s_ch[CH_IBAG].size < 8 || s_ch[CH_INST].size < 44) {
        return ESP_ERR_INVALID_SIZE;
    }
    uint32_t ibag_entries = s_ch[CH_IBAG].size / 4;
    uint32_t inst_entries = s_ch[CH_INST].size / 22;
    s_inst_num = (uint16_t)(inst_entries - 1);

    s_insts = calloc(s_inst_num, sizeof(sf_inst_t));
    s_izones = calloc(ibag_entries, sizeof(sf_izone_t));
    if (!s_insts || !s_izones) {
        return ESP_ERR_NO_MEM;
    }

    const uint8_t *inst = s_map + s_ch[CH_INST].off;
    for (uint16_t i = 0; i < s_inst_num; i++) {
        uint16_t b0 = rd16(inst + (size_t)i * 22 + 20);
        uint16_t b1 = rd16(inst + (size_t)(i + 1) * 22 + 20);
        s_insts[i].first = s_izone_num;
        if (b1 > ibag_entries) {
            b1 = (uint16_t)ibag_entries;
        }
        for (uint16_t b = b0; b < b1; b++) {
            if (build_izone(b, &s_izones[s_izone_num])) {
                s_izone_num++;
            }
        }
        s_insts[i].count = (uint16_t)(s_izone_num - s_insts[i].first);
    }
    return ESP_OK;
}

static esp_err_t index_presets(void)
{
    if (s_ch[CH_PBAG].size < 8 || s_ch[CH_PHDR].size < 76) {
        return ESP_ERR_INVALID_SIZE;
    }
    uint32_t pbag_entries = s_ch[CH_PBAG].size / 4;
    uint32_t phdr_entries = s_ch[CH_PHDR].size / 38;
    s_preset_num = (uint16_t)(phdr_entries - 1);

    s_presets = calloc(s_preset_num, sizeof(sf_preset_t));
    s_pzones = calloc(pbag_entries, sizeof(sf_pzone_t));
    if (!s_presets || !s_pzones) {
        return ESP_ERR_NO_MEM;
    }

    const uint8_t *phdr = s_map + s_ch[CH_PHDR].off;
    const uint8_t *pbag = s_map + s_ch[CH_PBAG].off;
    const uint8_t *pgen = s_map + s_ch[CH_PGEN].off;
    uint32_t pgen_entries = s_ch[CH_PGEN].size / 4;

    for (uint16_t i = 0; i < s_preset_num; i++) {
        const uint8_t *ph = phdr + (size_t)i * 38;
        s_presets[i].program = rd16(ph + 20);
        s_presets[i].bank = rd16(ph + 22);
        uint16_t b0 = rd16(ph + 24);
        uint16_t b1 = rd16(phdr + (size_t)(i + 1) * 38 + 24);
        s_presets[i].first = s_pzone_num;
        if (b1 > pbag_entries) {
            b1 = (uint16_t)pbag_entries;
        }
        for (uint16_t b = b0; b < b1; b++) {
            uint32_t g0 = rd16(pbag + (size_t)b * 4);
            uint32_t g1 = rd16(pbag + ((size_t)b + 1) * 4);
            if (g1 > pgen_entries) {
                g1 = pgen_entries;
            }
            sf_pzone_t z = { 0, 127, 0, 127, 0xFFFF };
            for (uint32_t g = g0; g < g1; g++) {
                uint16_t op = rd16(pgen + (size_t)g * 4);
                uint16_t val = rd16(pgen + (size_t)g * 4 + 2);
                if (op == 43) {
                    z.lo = val & 0xFF;
                    z.hi = val >> 8;
                } else if (op == 44) {
                    z.vlo = val & 0xFF;
                    z.vhi = val >> 8;
                } else if (op == 41) {
                    z.inst = val;
                }
            }
            if (z.inst < s_inst_num) {
                s_pzones[s_pzone_num++] = z;
            }
        }
        s_presets[i].count = (uint16_t)(s_pzone_num - s_presets[i].first);
    }
    return ESP_OK;
}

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
    int best = -1;
    int best_span = 1000;
    int first = -1;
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
            best_span = span;
            best = in->first + i;
        } else if (best < 0 && span < best_span) {
            best_span = span;
            best = in->first + i;
        }
    }
    return best >= 0 ? best : first;
}

esp_err_t bank_lookup(uint8_t bank_in, uint8_t program, uint8_t key, uint8_t velocity,
                      bool drums, bank_voice_t *out)
{
    if (!s_ready || out == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (key > 127) {
        key = 127;
    }
    if (velocity > 127) {
        velocity = 127;
    }
    uint16_t bank = drums ? 128 : bank_in;

    int pi = find_preset(bank, program);
    if (pi < 0) {
        pi = find_preset(bank, 0);
    }
    if (pi < 0 && bank != 0) {
        pi = find_preset(0, program);
    }
    if (pi < 0) {
        pi = find_preset(0, 0);
    }
    if (pi < 0) {
        return ESP_ERR_NOT_FOUND;
    }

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
    if (inst == 0xFFFF) {
        return ESP_ERR_NOT_FOUND;
    }

    int zi = find_izone(inst, key, velocity);
    if (zi < 0) {
        return ESP_ERR_NOT_FOUND;
    }
    const sf_izone_t *z = &s_izones[zi];
    const sf_sample_t *smp = &s_samples[z->sample];

    uint32_t frames_total = s_smpl_size / 2;
    if (smp->end <= smp->start || smp->end > frames_total) {
        return ESP_ERR_INVALID_SIZE;
    }

    out->pcm = (const int16_t *)(s_map + s_smpl_pos + (size_t)smp->start * 2);
    out->frames = smp->end - smp->start;
    out->loop = z->loop != 0;
    out->loop_start = 0;
    out->loop_end = out->frames;
    if (out->loop && smp->loopstart > smp->start && smp->loopend <= smp->end &&
        smp->loopend > smp->loopstart) {
        out->loop_start = smp->loopstart - smp->start;
        out->loop_end = smp->loopend - smp->start;
    }
    out->root = (z->root != 255) ? z->root : smp->origpitch;
    if (out->root > 127) {
        out->root = 60;
    }
    out->tune = (int16_t)(smp->pitchadj + z->tune);
    out->rate = smp->rate ? smp->rate : 22050;
    out->pan = z->pan ? z->pan : 64;

    s_live.last_program[0] = program;
    s_live.last_note[0] = key;
    return ESP_OK;
}

esp_err_t bank_init(void)
{
    const esp_partition_t *part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                                                           ESP_PARTITION_SUBTYPE_ANY,
                                                           SF2_PARTITION_NAME);
    ESP_RETURN_ON_FALSE(part != NULL, ESP_ERR_NOT_FOUND, TAG, "partition %s missing", SF2_PARTITION_NAME);
    ESP_RETURN_ON_FALSE(part->size >= 4, ESP_ERR_INVALID_SIZE, TAG, "partition too small");

    esp_partition_mmap_handle_t handle;
    const void *ptr = NULL;
    ESP_RETURN_ON_ERROR(esp_partition_mmap(part, 0, part->size, ESP_PARTITION_MMAP_DATA, &ptr, &handle),
                        TAG, "mmap");
    s_map = (const uint8_t *)ptr;
    s_map_size = part->size;

    if (s_map_size < 12 || memcmp(s_map, "RIFF", 4) != 0) {
        ESP_LOGE(TAG, "no RIFF header in partition, was the bank flashed?");
        return ESP_ERR_INVALID_STATE;
    }
    s_file_size = rd32(s_map + 4) + 8;
    if (s_file_size > s_map_size) {
        s_file_size = s_map_size;
    }

    /* read the INAM string out of the INFO list so the UI shows the real name */
    {
        uint32_t lim = s_file_size < 2048 ? (uint32_t)s_file_size : 2048;
        for (uint32_t i = 12; i + 12 < lim; i++) {
            if (memcmp(s_map + i, "INAM", 4) == 0) {
                uint32_t len = rd32(s_map + i + 4);
                if (len > sizeof(s_name) - 1) {
                    len = sizeof(s_name) - 1;
                }
                if (i + 8 + len > lim) {
                    break;
                }
                memcpy(s_name, s_map + i + 8, len);
                s_name[len] = 0;
                break;
            }
        }
    }

    memset(s_ch, 0, sizeof(s_ch));
    scan_chunks(12, s_file_size);

    if (s_ch[CH_SMPL].size == 0) {
        ESP_LOGE(TAG, "no smpl chunk");
        return ESP_ERR_INVALID_STATE;
    }
    s_smpl_pos = s_ch[CH_SMPL].off;
    s_smpl_size = s_ch[CH_SMPL].size;

    uint32_t before = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    esp_err_t err = index_samples();
    if (err == ESP_OK) {
        err = index_instruments();
    }
    if (err == ESP_OK) {
        err = index_presets();
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "index failed: %s", esp_err_to_name(err));
        return err;
    }

    s_ready = true;

    ESP_LOGI(TAG, "index ready: %u presets / %u pzones / %u insts / %u izones / %u samples, "
                  "smpl=%u@%u, ram=%u, heap=%u",
             (unsigned)s_preset_num, (unsigned)s_pzone_num, (unsigned)s_inst_num,
             (unsigned)s_izone_num, (unsigned)s_sample_num,
             (unsigned)s_smpl_size, (unsigned)s_smpl_pos,
             (unsigned)(before - heap_caps_get_free_size(MALLOC_CAP_8BIT)),
             (unsigned)esp_get_free_heap_size());
    return ESP_OK;
}

/* ------------------------------------------------------------------ v0.8
 * WiFi transfer needs ~40-60 KB of contiguous heap for the WiFi driver,
 * lwIP pools and httpd. On this PSRAM-less S3 the SF2 index (~38 KB) is the
 * largest reclaimable block. We keep the flash mapping (no heap cost) and the
 * parsed chunk table, free only the calloc'd index arrays, and rebuild them
 * on resume. bank_lookup() refuses while !s_ready, so playback must be
 * stopped (ui.c does this before raising the AP) before suspend. */
void bank_suspend(void)
{
    if (!s_ready) {
        return;
    }
    s_ready = false;

    free(s_samples); s_samples = NULL; s_sample_num = 0;
    free(s_izones);  s_izones  = NULL; s_izone_num  = 0;
    free(s_insts);   s_insts   = NULL; s_inst_num   = 0;
    free(s_pzones);  s_pzones  = NULL; s_pzone_num  = 0;
    free(s_presets); s_presets = NULL; s_preset_num = 0;

    ESP_LOGI(TAG, "index suspended, heap=%u free_big=%u",
             (unsigned)esp_get_free_heap_size(),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
}

esp_err_t bank_resume(void)
{
    if (s_ready) {
        return ESP_OK;
    }
    if (!s_map) {
        return ESP_ERR_INVALID_STATE;   /* bank_init() never succeeded */
    }

    /* index_instruments()/index_presets() accumulate into these counters */
    s_izone_num = 0;
    s_pzone_num = 0;

    uint32_t before = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    esp_err_t err = index_samples();
    if (err == ESP_OK) {
        err = index_instruments();
    }
    if (err == ESP_OK) {
        err = index_presets();
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "index rebuild failed: %s", esp_err_to_name(err));
        return err;
    }

    s_ready = true;
    ESP_LOGI(TAG, "index restored: %u presets / %u insts / %u izones / %u samples, ram=%u",
             (unsigned)s_preset_num, (unsigned)s_inst_num,
             (unsigned)s_izone_num, (unsigned)s_sample_num,
             (unsigned)(before - heap_caps_get_free_size(MALLOC_CAP_8BIT)));
    return ESP_OK;
}

bool bank_ready(void)
{
    return s_ready;
}

const char *bank_name(void)
{
    return s_name;
}

uint16_t bank_preset_count(void) { return s_preset_num; }
uint16_t bank_sample_count(void) { return s_sample_num; }
uint16_t bank_izone_count(void)  { return s_izone_num; }
uint16_t bank_inst_count(void)   { return s_inst_num; }

uint32_t bank_file_size(void)
{
    return s_file_size;
}

uint32_t bank_rom_bytes(void)
{
    return s_map_size;
}

void bank_get_live(bank_live_t *out)
{
    if (out) {
        *out = s_live;
    }
}


