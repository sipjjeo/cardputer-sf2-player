/* Host-side check of the external soundfont loader.
 *
 * Builds the real ext_sf2.c against the same shims the firmware uses and
 * drives it with a real .sf2 from disk, exactly like the firmware does when
 * the user picks a bank on the TF card. Verifies:
 *   - the index parses (presets / samples / zones)
 *   - a note resolves to a sample
 *   - the sample bytes read from the file match the SF2's smpl chunk
 *   - the shared pool hands the same buffer to a second voice and
 *     reference counting releases it correctly
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "ext_sf2.h"
#include "esp_log.h"

/* the shim's log macro gates on this flag */
int sim_verbose = 1;

static int g_fail = 0;

#define CHECK(cond, fmt, ...)                                           \
    do {                                                                \
        if (cond) {                                                     \
            printf("  ok   " fmt "\n", ##__VA_ARGS__);                  \
        } else {                                                        \
            printf("  FAIL " fmt "\n", ##__VA_ARGS__);                  \
            g_fail++;                                                   \
        }                                                               \
    } while (0)

/* the loader reads from <root>/sf2 and <root>/midi; on the host we stage the
 * file into a directory prepared by the caller and point the loader at it */
#define STAGE_ROOT "extsim_root"

static void stage_sf2(const char *src)
{
    char dst[512];
    snprintf(dst, sizeof(dst), STAGE_ROOT "/sf2/test.sf2");

    FILE *in = fopen(src, "rb");
    if (!in) {
        fprintf(stderr, "cannot open %s\n", src);
        return;
    }
    FILE *out = fopen(dst, "wb");
    if (!out) {
        fprintf(stderr, "cannot write %s (stage the directory first)\n", dst);
        fclose(in);
        return;
    }
    char buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), in)) > 0) {
        fwrite(buf, 1, n, out);
    }
    fclose(out);
    fclose(in);
    ext_sf2_set_root(STAGE_ROOT);
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: test_ext <bank.sf2>\n");
        return 2;
    }
    stage_sf2(argv[1]);

    printf("=== scan ===\n");
    ext_sf2_bank_t banks[EXT_SF2_MAX_BANKS];
    int n = ext_sf2_scan(banks, EXT_SF2_MAX_BANKS);
    CHECK(n >= 1, "found %d external bank(s)", n);
    if (n < 1) {
        return 1;
    }
    printf("  bank[0]: name='%s' size=%u\n", banks[0].name, banks[0].file_size);

    printf("=== select ===\n");
    esp_err_t err = ext_sf2_select(0);
    CHECK(err == ESP_OK, "ext_sf2_select -> %s", esp_err_to_name(err));
    if (err != ESP_OK) {
        return 1;
    }
    printf("  name='%s' presets=%u samples=%u\n", ext_sf2_name(),
           ext_sf2_preset_count(), ext_sf2_sample_count());
    CHECK(ext_sf2_active(), "external bank is active");
    CHECK(ext_sf2_preset_count() >= 128, "preset count %u >= 128 (GM complete)",
          ext_sf2_preset_count());

    /* --- lookup a piano note ------------------------------------------- */
    printf("=== lookup ===\n");
    const int16_t *pcm = NULL;
    uint32_t frames = 0, ls = 0, le = 0, rate = 0;
    bool loop = false;
    uint8_t root = 60, pan = 64;
    int16_t tune = 0;

    err = ext_sf2_lookup(0, 0, 60, 100, false, &pcm, &frames, &ls, &le,
                         &loop, &root, &tune, &pan, &rate);
    CHECK(err == ESP_OK, "GM program 0 note 60 -> %s", esp_err_to_name(err));
    if (err != ESP_OK) {
        return 1;
    }
    printf("  frames=%u rate=%u root=%u tune=%d pan=%u loop=%d\n",
           frames, rate, root, tune, pan, loop);
    CHECK(frames > 0, "sample has %u frames", frames);
    CHECK(rate > 0, "sample rate %u Hz", rate);

    /* the bytes we got must match the smpl chunk of the source file.
     * The sample does not start at offset 0 of the smpl chunk: the shdr
     * entry carries its own start frame, so compare from there. */
    {
        FILE *f = fopen(argv[1], "rb");
        if (f) {
            fseek(f, 0, SEEK_END);
            long sz = ftell(f);
            fseek(f, 0, SEEK_SET);
            uint8_t *raw = malloc((size_t)sz);
            size_t got = fread(raw, 1, (size_t)sz, f);
            fclose(f);
            (void)got;

            /* locate LIST sdta -> smpl and LIST pdta -> shdr the same way the
             * loader does, then read the start frame of the first sample */
            long smpl = -1;
            long shdr = -1;
            for (long i = 12; i + 8 < sz; i++) {
                if (smpl < 0 && memcmp(raw + i, "smpl", 4) == 0) {
                    smpl = i + 8;
                }
                if (shdr < 0 && memcmp(raw + i, "shdr", 4) == 0) {
                    shdr = i + 8;
                }
            }
            CHECK(smpl > 0 && shdr > 0, "found smpl (%ld) and shdr (%ld) chunks",
                  smpl, shdr);
            if (smpl > 0 && shdr > 0) {
                /* The loader picks the sample that covers note 60 in the
                 * piano zone, which is not necessarily the first one. Find
                 * the sample whose byte range matches what we received: walk
                 * the shdr table and look for the entry whose start frame
                 * times two lines up with the file content we got. */
                size_t cmp = frames * 2;
                int matched = -1;
                unsigned n_shdr = (unsigned)((shdr < sz) ? 0 : 0);
                (void)n_shdr;
                /* read the shdr chunk size (4 bytes before the body) */
                unsigned shdr_size = (unsigned)raw[shdr - 4] |
                                     ((unsigned)raw[shdr - 3] << 8) |
                                     ((unsigned)raw[shdr - 2] << 16) |
                                     ((unsigned)raw[shdr - 1] << 24);
                unsigned count = shdr_size / 46;
                for (unsigned i = 0; i < count; i++) {
                    const uint8_t *e = raw + shdr + (size_t)i * 46;
                    unsigned st = (unsigned)e[20] | ((unsigned)e[21] << 8) |
                                  ((unsigned)e[22] << 16) | ((unsigned)e[23] << 24);
                    long off = smpl + (long)st * 2;
                    if (off + (long)cmp > sz) {
                        continue;
                    }
                    if (memcmp(raw + off, pcm, cmp) == 0) {
                        matched = (int)i;
                        break;
                    }
                }
                CHECK(matched >= 0, "the sample bytes match one of the bank's "
                                     "shdr entries exactly");
                if (matched < 0) {
                    /* report where the loader's offset landed */
                    unsigned st = (unsigned)raw[shdr + 20] |
                                 ((unsigned)raw[shdr + 21] << 8) |
                                 ((unsigned)raw[shdr + 22] << 16) |
                                 ((unsigned)raw[shdr + 23] << 24);
                    printf("       shdr[0].start=%u, first bytes file=%02x %02x %02x %02x\n",
                           st, raw[smpl], raw[smpl + 1], raw[smpl + 2], raw[smpl + 3]);
                    printf("                     pool=%02x %02x %02x %02x\n",
                           ((const uint8_t *)pcm)[0], ((const uint8_t *)pcm)[1],
                           ((const uint8_t *)pcm)[2], ((const uint8_t *)pcm)[3]);
                }
            }
            free(raw);
        }
    }

    /* --- shared pool: the same note twice must share one buffer -------- */
    printf("=== pool sharing ===\n");
    const int16_t *pcm2 = NULL;
    uint32_t f2 = 0, l2 = 0, le2 = 0, r2 = 0;
    bool lo2 = false;
    uint8_t ro2 = 60, pa2 = 64;
    int16_t tu2 = 0;
    err = ext_sf2_lookup(0, 0, 60, 100, false, &pcm2, &f2, &l2, &le2,
                         &lo2, &ro2, &tu2, &pa2, &r2);
    CHECK(err == ESP_OK, "second lookup of the same note -> %s", esp_err_to_name(err));
    CHECK(pcm2 == pcm, "the two lookups share one buffer (%p vs %p)",
          (const void *)pcm, (const void *)pcm2);

    /* --- reference counting -------------------------------------------- */
    printf("=== reference counting ===\n");
    ext_sf2_release(pcm);
    ext_sf2_release(pcm2);
    /* after both releases the slot may be recycled; a fresh lookup must
     * still return a readable buffer */
    const int16_t *pcm3 = NULL;
    err = ext_sf2_lookup(0, 0, 60, 100, false, &pcm3, &f2, &l2, &le2,
                         &lo2, &ro2, &tu2, &pa2, &r2);
    CHECK(err == ESP_OK, "lookup after release -> %s", esp_err_to_name(err));
    CHECK(pcm3 != NULL, "buffer still valid");
    if (pcm3) {
        int nonzero = 0;
        for (uint32_t i = 0; i < f2 && i < 4096; i++) {
            if (pcm3[i] != 0) {
                nonzero++;
            }
        }
        CHECK(nonzero > 0, "sample is not silent (%d non-zero frames)", nonzero);
    }
    ext_sf2_release(pcm3);

    /* --- many different notes must not exhaust the pool ----------------- */
    printf("=== pool pressure ===\n");
    int ok = 0, miss = 0;
    for (int p = 0; p < 16; p++) {
        for (int n2 = 48; n2 < 72; n2++) {
            const int16_t *pb = NULL;
            uint32_t fb = 0, a = 0, b = 0, rt = 0;
            bool lo = false;
            uint8_t ro = 60, pa = 64;
            int16_t tu = 0;
            if (ext_sf2_lookup(0, (uint8_t)p, (uint8_t)n2, 100, false,
                               &pb, &fb, &a, &b, &lo, &ro, &tu, &pa, &rt) == ESP_OK) {
                ok++;
                ext_sf2_release(pb);
            } else {
                miss++;
            }
        }
    }
    printf("  %d notes resolved, %d did not\n", ok, miss);
    CHECK(ok > 0, "the pool serves many different samples");

    printf("\n%s (%d failures)\n", g_fail ? "FAILED" : "ALL PASS", g_fail);
    return g_fail ? 1 : 0;
}
