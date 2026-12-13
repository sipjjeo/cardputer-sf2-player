#include "ui.h"

#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include "audio.h"
#include "bank.h"
#include "imu.h"
#include "board.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_system.h"
#include "ext_sf2.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "lvgl.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "player.h"
#include "smf.h"
#include "synth.h"

static const char *TAG = "ui";

/* ---------------------------------------------------------------- palette */
#define C_BG       0x04060A
#define C_PANEL    0x0A111C
#define C_PANEL2   0x0E1826
#define C_PANEL_HI 0x122238
#define C_LINE     0x16283C
#define C_TEXT     0xE8F4FF
#define C_DIM      0x5F7A93
#define C_CYAN     0x28E6FF
#define C_MAGENTA  0xFF3C96
#define C_LIME     0xA6FF4D
#define C_AMBER    0xFFB223
#define C_RED      0xFF5145
#define C_BLUE     0x46AEFF
#define C_VIOLET   0xAE86FF

#define GRID_X     2
#define GRID_TOP   30
#define CELL_W     28
#define CELL_H     33
#define CELL_GAP   1
#define BAR_X      16
#define BAR_W      10
#define BAR_TOP    3
#define BAR_H      26

#define SCOPE_Y    98
#define SCOPE_H    14
#define SCOPE_N    96

/* one font scale for the whole UI: 8 px was unreadable on the 240x135 glass */
#define F_TINY     (&lv_font_montserrat_10)
#define F_SMALL    (&lv_font_montserrat_12)
#define F_MED      (&lv_font_montserrat_14)
#define F_BIG      (&lv_font_montserrat_20)

/* v0.8: on-demand CJK subset font (14px, bpp4, ~232KB in flash).
 * Used only for track titles so Chinese/Japanese/Korean names render.
 * Latin/digits keep Montserrat (smaller, crisper) everywhere else. */
extern const lv_font_t ui_font_cjk;
#define F_CJK      (&ui_font_cjk)

static const uint32_t s_ch_color[16] = {
    C_BLUE, C_BLUE, C_CYAN, C_CYAN, C_CYAN, C_CYAN, C_LIME, C_LIME,
    C_VIOLET, C_RED, C_AMBER, C_AMBER, C_AMBER, C_MAGENTA, C_MAGENTA, C_MAGENTA,
};

typedef struct {
    char     name[48];
    char     path[320];
    uint32_t size;
} track_t;

static track_t s_tracks[48];
static int s_track_n;
static int s_sel;
static int s_current = -1;

/* v0.8 playback state -------------------------------------------------- */
typedef enum {
    PM_SEQUENTIAL = 0,   /* play in list order */
    PM_SHUFFLE,          /* shuffled order */
} play_mode_t;

#define FAV_BITS  48                          /* one bit per track, s_tracks[48] */
static uint8_t  s_fav[FAV_BITS / 8];          /* favorite bitmap */
static bool     s_fav_only;                   /* "favorites only" filter */
static play_mode_t s_play_mode = PM_SEQUENTIAL;
static uint16_t s_shuffle_order[FAV_BITS];    /* shuffled index queue */
static bool     s_auto_next = true;           /* auto-advance at end of track */
static int      s_play_pos = -1;              /* position within current order queue */

static lv_obj_t *s_scr_player;
static lv_obj_t *s_scr_browser;
static lv_obj_t *s_scr_info;
static lv_obj_t *s_scr_sysex;
static lv_obj_t *s_scr_reset;
static lv_obj_t *s_scr_fx;
static lv_obj_t *s_scr_bank;        /* v0.8: external soundfont picker */

static lv_obj_t *s_lbl_info_body;
static lv_obj_t *s_lbl_sx_body;
static int       s_page;   /* 0 player 1 system 2 sysex 3 reset 4 fx 5 bank 6 library */
#define UI_PAGES 7
static uint32_t  s_page_ms;

static lv_obj_t *s_lbl_title;
static lv_obj_t *s_lbl_time;
static lv_obj_t *s_lbl_bpm;
static lv_obj_t *s_lbl_vol;
static lv_obj_t *s_lbl_state;
static lv_obj_t *s_lbl_toast;
static lv_obj_t *s_lbl_mode;      /* v0.8: SEQ/SHUF + fav indicator on PLAYER */

/* ---- v0.8 external soundfont picker ------------------------------------- */
#define BANK_ROWS 5
static ext_sf2_bank_t s_bank_list[EXT_SF2_MAX_BANKS];
static int      s_bank_n;
static int      s_bank_sel;          /* highlighted row */
static int      s_bank_scroll;       /* first visible row */
static lv_obj_t *s_bank_row[BANK_ROWS];
static lv_obj_t *s_bank_name[BANK_ROWS];
static lv_obj_t *s_bank_meta[BANK_ROWS];
static lv_obj_t *s_bank_tag[BANK_ROWS];
static lv_obj_t *s_bank_hdr;

static lv_obj_t *s_bar_fill[16];
static lv_obj_t *s_bar_peak[16];
static lv_obj_t *s_lbl_prog[16];
static lv_obj_t *s_cell[16];
static uint8_t   s_cell_hot[16];

static lv_obj_t *s_progress;
static lv_obj_t *s_playhead;
static lv_obj_t *s_state_chip;
static lv_obj_t *s_scope_line;
static lv_obj_t *s_scope_glow;
static lv_point_precise_t s_scope_pts[SCOPE_N];
static lv_point_precise_t s_scope_pts2[SCOPE_N];

#define BROW_ROWS 6
static lv_obj_t *s_brow_rows[BROW_ROWS];
static lv_obj_t *s_brow_lbl[BROW_ROWS];
static lv_obj_t *s_brow_accent[BROW_ROWS];
static lv_obj_t *s_brow_count;

/* reset page widgets */
#define RST_N 3
static lv_obj_t *s_rst_card[RST_N];
static lv_obj_t *s_rst_bar[RST_N];
static lv_obj_t *s_rst_name[RST_N];
static lv_obj_t *s_rst_hex[RST_N];
static lv_obj_t *s_rst_chip[RST_N];
static lv_obj_t *s_rst_chip_lbl[RST_N];
static lv_obj_t *s_rst_mode;
static int       s_rst_sel;

/* fx page widgets */
/* v0.10: 6 effects + SPEED */
#define FX_N 7
static const char *s_fx_names[FX_N] = {
    "REVERB", "ECHO", "CHORUS", "FLANGER", "DELAY", "TREMOLO", "SPEED"
};
static lv_obj_t *s_fx_row[FX_N];
static lv_obj_t *s_fx_key[FX_N];
static lv_obj_t *s_fx_val[FX_N];
static lv_obj_t *s_fx_note;
static int       s_fx_sel;

static lv_timer_t *s_tick;
static uint32_t s_toast_until;
static uint32_t s_last_pos;
static int s_ev_cursor;
static uint8_t s_level[16];
static uint8_t s_active[16];
static uint8_t s_peak[16];
static uint8_t s_prog_shown[16] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
                                   0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
static uint32_t s_fill_color[16];
static lv_obj_t *s_well[16];
static lv_obj_t *s_num_lbl[16];
static lv_obj_t *s_hdr_accent;
static lv_obj_t *s_arc[16];
static int s_skin = 0;                  /* 0 cyber, 1 tech, 2 minimal, 3 ring */
static uint32_t s_shake_seen;
static int s_state_shown = -1;
static uint32_t s_sec_shown = 0xFFFFFFFF;

static uint32_t s_dur_ms;

/* ------------------------------------------------------------------ utils */
static lv_obj_t *mk_obj(lv_obj_t *parent, int x, int y, int w, int h, uint32_t bg, uint32_t border)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_radius(o, 2, 0);
    lv_obj_set_style_pad_all(o, 0, 0);
    lv_obj_set_style_bg_opa(o, bg ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
    if (bg) {
        lv_obj_set_style_bg_color(o, lv_color_hex(bg), 0);
    }
    lv_obj_set_style_border_width(o, border ? 1 : 0, 0);
    if (border) {
        lv_obj_set_style_border_color(o, lv_color_hex(border), 0);
    }
    return o;
}

static lv_obj_t *mk_label(lv_obj_t *parent, const char *txt, const lv_font_t *font, uint32_t color)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_label_set_text(l, txt);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    lv_obj_set_style_text_letter_space(l, 0, 0);
    return l;
}

static void fmt_time(char *out, size_t n, uint32_t ms)
{
    uint32_t s = ms / 1000;
    snprintf(out, n, "%02u:%02u", (unsigned)(s / 60), (unsigned)(s % 60));
}

/* -------------------------------------------------------------- playlist */
static bool has_midi_ext(const char *name)
{
    const char *dot = strrchr(name, '.');
    if (!dot) {
        return false;
    }
    return strcasecmp(dot, ".mid") == 0 || strcasecmp(dot, ".midi") == 0 ||
           strcasecmp(dot, ".rmi") == 0;
}

/* v0.8: display name without the .mid/.midi/.rmi extension, so a long title
   is not pushed off the single line. The real path keeps the extension. */
static void strip_midi_ext(char *dst, size_t cap, const char *name)
{
    size_t n = strlen(name);
    const char *dot = strrchr(name, '.');
    if (dot && has_midi_ext(name)) {
        n = (size_t)(dot - name);
    }
    if (n >= cap) {
        n = cap - 1;
    }
    memcpy(dst, name, n);
    dst[n] = 0;
}

/* exact-length path join, no truncation, no -Wformat-truncation noise */
static bool join_path(char *out, size_t cap, const char *dir, const char *name)
{
    size_t dl = strlen(dir), nl = strlen(name);
    if (dl + 1 + nl + 1 > cap) {
        return false;
    }
    memcpy(out, dir, dl);
    out[dl] = '/';
    memcpy(out + dl + 1, name, nl + 1);
    return true;
}

static void track_add(const char *dir, const char *name, uint32_t size)
{
    if (s_track_n >= (int)(sizeof(s_tracks) / sizeof(s_tracks[0]))) {
        return;
    }
    /* build the entry in a local first: the shift below overwrites the slot the
       old code was pointing at, which duplicated rows in the list */
    track_t fresh;
    memset(&fresh, 0, sizeof(fresh));
    strip_midi_ext(fresh.name, sizeof(fresh.name), name);  /* v0.8: no .mid suffix */
    if (!join_path(fresh.path, sizeof(fresh.path), dir, name)) {
        return;
    }
    fresh.size = size;

    /* FAT is case insensitive: /sdcard/midi and /sdcard/MIDI are the same
       directory, so drop repeats by path */
    for (int k = 0; k < s_track_n; k++) {
        if (strcasecmp(s_tracks[k].path, fresh.path) == 0) {
            return;
        }
    }

    int i = s_track_n;
    while (i > 0 && strcasecmp(s_tracks[i - 1].name, fresh.name) > 0) {
        s_tracks[i] = s_tracks[i - 1];
        i--;
    }
    s_tracks[i] = fresh;
    s_track_n++;
}

static void scan_dir(const char *dir)
{
    DIR *d = opendir(dir);
    if (!d) {
        return;
    }
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.') {
            continue;
        }
        if (!has_midi_ext(e->d_name)) {
            continue;
        }
        char path[320];
        if (!join_path(path, sizeof(path), dir, e->d_name)) {
            continue;
        }
        struct stat st;
        uint32_t size = 0;
        if (stat(path, &st) == 0) {
            size = (uint32_t)st.st_size;
        }
        track_add(dir, e->d_name, size);
    }
    closedir(d);
}

static void scan_tracks(void)
{
    s_track_n = 0;
    scan_dir("/sdcard");
    scan_dir("/sdcard/midi");
    scan_dir("/sdcard/MIDI");
    ESP_LOGI(TAG, "playlist: %d files", s_track_n);
}

/* ------------------------------------------------- v0.8 favorites / order */
static bool fav_get(int idx)
{
    if (idx < 0 || idx >= FAV_BITS) {
        return false;
    }
    return (s_fav[idx >> 3] >> (idx & 7)) & 1;
}

static void fav_set(int idx, bool on)
{
    if (idx < 0 || idx >= FAV_BITS) {
        return;
    }
    uint8_t *b = &s_fav[idx >> 3];
    uint8_t m = 1u << (idx & 7);
    if (on) {
        *b |= m;
    } else {
        *b &= (uint8_t)~m;
    }
}

static void fav_load(void)
{
    nvs_handle_t h;
    memset(s_fav, 0, sizeof(s_fav));
    if (nvs_open("sf2player", NVS_READONLY, &h) == ESP_OK) {
        size_t len = sizeof(s_fav);
        nvs_get_blob(h, "favorites", s_fav, &len);
        nvs_close(h);
    }
}

static void fav_save(void)
{
    nvs_handle_t h;
    if (nvs_open("sf2player", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_blob(h, "favorites", s_fav, sizeof(s_fav));
        nvs_commit(h);
        nvs_close(h);
    }
}

/* Fisher-Yates over the visible track set, seeded by the boot tick so the
 * order differs between sessions. Filled once when shuffle is selected. */
static void shuffle_rebuild(void)
{
    for (int i = 0; i < s_track_n; i++) {
        s_shuffle_order[i] = (uint16_t)i;
    }
    uint32_t seed = esp_random() ? esp_random() : (uint32_t)lv_tick_get();
    for (int i = s_track_n - 1; i > 0; i--) {
        uint32_t r = 0;
        /* xorshift from seed, deterministic per shuffle_rebuild call */
        seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5;
        r = seed;
        int j = (int)(r % (uint32_t)(i + 1));
        uint16_t t = s_shuffle_order[i];
        s_shuffle_order[i] = s_shuffle_order[j];
        s_shuffle_order[j] = t;
    }
    s_play_pos = -1;
}

/* Given the track index just played, return the next one honoring mode and
 * the favorites-only filter. Returns -1 when nothing is available. */
static int next_track_index(int after)
{
    if (s_track_n <= 0) {
        return -1;
    }
    if (s_play_mode == PM_SHUFFLE) {
        /* advance the queue cursor, skipping non-favorites in fav-only mode */
        for (int step = 1; step <= s_track_n; step++) {
            int p = s_play_pos + step;
            if (p >= s_track_n) {
                p -= s_track_n;
            }
            int idx = s_shuffle_order[p];
            if (idx >= 0 && idx < s_track_n && (!s_fav_only || fav_get(idx))) {
                s_play_pos = p;
                return idx;
            }
        }
        return -1;
    }
    /* sequential: wrap around, skip non-favorites in fav-only mode */
    for (int step = 1; step <= s_track_n; step++) {
        int idx = after + step;
        if (idx >= s_track_n) {
            idx -= s_track_n;
        }
        if (!s_fav_only || fav_get(idx)) {
            return idx;
        }
    }
    return -1;
}

/* --------------------------------------------------------------- screens */
static void build_player_screen(void)
{
    s_scr_player = lv_obj_create(NULL);
    lv_obj_remove_flag(s_scr_player, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(s_scr_player, lv_color_hex(C_BG), 0);
    lv_obj_set_style_bg_opa(s_scr_player, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(s_scr_player, 0, 0);

    /* header: gradient rail + accent + big clock ---------------------- */
    lv_obj_t *hdr = mk_obj(s_scr_player, 0, 0, 240, 28, C_PANEL2, 0);
    lv_obj_set_style_bg_grad_color(hdr, lv_color_hex(C_BG), 0);
    lv_obj_set_style_bg_grad_dir(hdr, LV_GRAD_DIR_VER, 0);

    lv_obj_t *accent = mk_obj(s_scr_player, 0, 0, 3, 28, C_CYAN, 0);
    lv_obj_set_style_bg_grad_color(accent, lv_color_hex(C_VIOLET), 0);
    lv_obj_set_style_bg_grad_dir(accent, LV_GRAD_DIR_VER, 0);
    s_hdr_accent = accent;

    lv_obj_t *badge = mk_obj(s_scr_player, 7, 5, 28, 14, C_CYAN, 0);
    lv_obj_set_style_radius(badge, 2, 0);
    lv_obj_t *bl = mk_label(badge, "SF2", &lv_font_montserrat_8, 0x001018);
    lv_obj_center(bl);
    lv_obj_set_style_text_letter_space(bl, 1, 0);

    s_lbl_title = mk_label(s_scr_player, "NO MIDI FILE", F_CJK, C_TEXT);
    lv_obj_set_pos(s_lbl_title, 39, 2);
    lv_obj_set_width(s_lbl_title, 92);
    lv_label_set_long_mode(s_lbl_title, LV_LABEL_LONG_DOT);

    s_lbl_time = mk_label(s_scr_player, "00:00", F_BIG, C_CYAN);
    lv_obj_set_pos(s_lbl_time, 134, 1);
    lv_obj_set_width(s_lbl_time, 104);
    lv_obj_set_style_text_align(s_lbl_time, LV_TEXT_ALIGN_RIGHT, 0);

    s_lbl_bpm = mk_label(s_scr_player, "-- BPM", F_TINY, C_DIM);
    lv_obj_set_pos(s_lbl_bpm, 39, 16);

    /* separator */
    mk_obj(s_scr_player, 0, 28, 240, 1, C_LINE, 0);

    /* channel grid: 2 rows x 8 slim VU cells ---------------------------- */
    for (int ch = 0; ch < 16; ch++) {
        int col = ch & 7;
        int row = ch >> 3;
        int x = GRID_X + col * (CELL_W + CELL_GAP);
        int y = GRID_TOP + row * (CELL_H + 1);

        lv_obj_t *cell = mk_obj(s_scr_player, x, y, CELL_W, CELL_H, C_PANEL, C_LINE);
        lv_obj_set_style_radius(cell, 3, 0);
        s_cell[ch] = cell;

        char num[4];
        snprintf(num, sizeof(num), "%d", ch + 1);
        lv_obj_t *cl = mk_label(cell, num, F_SMALL, s_ch_color[ch]);
        lv_obj_set_pos(cl, 2, -2);
        s_num_lbl[ch] = cl;

        s_lbl_prog[ch] = mk_label(cell, ch == 9 ? "DR" : "--", F_TINY, C_DIM);
        lv_obj_set_pos(s_lbl_prog[ch], 2, 20);

        /* meter well */
        s_well[ch] = mk_obj(cell, BAR_X, BAR_TOP, BAR_W, BAR_H, C_PANEL2, 0);

        /* meter fill, bottom-anchored, colour-shifted by level */
        lv_obj_t *fill = mk_obj(cell, BAR_X, BAR_TOP + BAR_H - 2, BAR_W, 2, s_ch_color[ch], 0);
        lv_obj_set_style_radius(fill, 3, 0);
        lv_obj_set_style_bg_grad_color(fill, lv_color_hex(0xFFFFFF), 0);
        lv_obj_set_style_bg_grad_dir(fill, LV_GRAD_DIR_HOR, 0);
        lv_obj_set_style_bg_grad_opa(fill, LV_OPA_COVER, 0);
        s_bar_fill[ch] = fill;

        lv_obj_t *peak = mk_obj(cell, BAR_X, BAR_TOP + BAR_H - 2, BAR_W, 1, 0xD8D8D8, 0);
        s_bar_peak[ch] = peak;

        /* skin D: 270 deg ring meter, same cell, hidden until selected */
        lv_obj_t *arc = lv_arc_create(cell);
        lv_obj_set_size(arc, 27, 27);
        lv_obj_set_pos(arc, 0, 3);
        lv_arc_set_range(arc, 0, 100);
        lv_arc_set_rotation(arc, 135);
        lv_arc_set_bg_angles(arc, 0, 270);
        lv_arc_set_value(arc, 0);
        lv_obj_remove_flag(arc, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_arc_width(arc, 3, LV_PART_MAIN);
        lv_obj_set_style_arc_width(arc, 3, LV_PART_INDICATOR);
        lv_obj_set_style_arc_color(arc, lv_color_hex(C_PANEL2), LV_PART_MAIN);
        lv_obj_set_style_arc_color(arc, lv_color_hex(s_ch_color[ch]), LV_PART_INDICATOR);
        lv_obj_set_style_bg_opa(arc, LV_OPA_TRANSP, LV_PART_KNOB);
        lv_obj_set_style_pad_all(arc, 0, LV_PART_KNOB);
        lv_obj_add_flag(arc, LV_OBJ_FLAG_HIDDEN);
        s_arc[ch] = arc;
    }

    /* oscilloscope: dim centre line + glow pass + bright pass ----------- */
    int mid = SCOPE_Y + SCOPE_H / 2;
    mk_obj(s_scr_player, 6, mid, 228, 1, 0x102338, 0);

    s_scope_glow = lv_line_create(s_scr_player);
    lv_obj_set_style_line_width(s_scope_glow, 3, 0);
    lv_obj_set_style_line_color(s_scope_glow, lv_color_hex(0x5A2E80), 0);
    lv_obj_set_style_line_opa(s_scope_glow, LV_OPA_COVER, 0);
    for (int i = 0; i < SCOPE_N; i++) {
        s_scope_pts2[i].x = 6 + (i * 228) / (SCOPE_N - 1);
        s_scope_pts2[i].y = mid;
    }
    lv_line_set_points(s_scope_glow, s_scope_pts2, SCOPE_N);

    s_scope_line = lv_line_create(s_scr_player);
    lv_obj_set_style_line_width(s_scope_line, 1, 0);
    lv_obj_set_style_line_color(s_scope_line, lv_color_hex(C_CYAN), 0);
    lv_obj_set_style_line_opa(s_scope_line, LV_OPA_COVER, 0);
    for (int i = 0; i < SCOPE_N; i++) {
        s_scope_pts[i].x = 6 + (i * 228) / (SCOPE_N - 1);
        s_scope_pts[i].y = mid;
    }
    lv_line_set_points(s_scope_line, s_scope_pts, SCOPE_N);

    /* progress: gradient track with a playhead ------------------------- */
    s_progress = lv_bar_create(s_scr_player);
    lv_obj_set_pos(s_progress, 2, 113);
    lv_obj_set_size(s_progress, 236, 4);
    lv_bar_set_range(s_progress, 0, 1000);
    lv_obj_set_style_bg_color(s_progress, lv_color_hex(C_PANEL2), 0);
    lv_obj_set_style_bg_opa(s_progress, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_progress, 2, 0);
    lv_obj_set_style_bg_color(s_progress, lv_color_hex(C_CYAN), LV_PART_INDICATOR);
    lv_obj_set_style_bg_grad_color(s_progress, lv_color_hex(C_MAGENTA), LV_PART_INDICATOR);
    lv_obj_set_style_bg_grad_dir(s_progress, LV_GRAD_DIR_HOR, LV_PART_INDICATOR);
    lv_obj_set_style_radius(s_progress, 2, LV_PART_INDICATOR);

    s_playhead = mk_obj(s_scr_player, 2, 111, 2, 8, 0xF0F8FF, 0);
    lv_obj_set_style_radius(s_playhead, 1, 0);

    /* footer: state chip, transport hints ------------------------------ */
    s_state_chip = mk_obj(s_scr_player, 2, 119, 38, 14, 0x0C2A18, 0);
    lv_obj_set_style_radius(s_state_chip, 2, 0);

    s_lbl_state = mk_label(s_state_chip, "PLAY", F_SMALL, C_LIME);
    lv_obj_center(s_lbl_state);

    s_lbl_vol = mk_label(s_scr_player, "VOL 75", F_TINY, C_DIM);
    lv_obj_set_pos(s_lbl_vol, 44, 120);

    /* v0.8: play-mode + favorite indicator (updated in tick_cb) */
    s_lbl_mode = mk_label(s_scr_player, "SEQ", F_TINY, C_AMBER);
    lv_obj_set_pos(s_lbl_mode, 92, 120);

    lv_obj_t *hint = mk_label(s_scr_player, "TAB PAGE  SPC PAUSE", F_TINY, C_DIM);
    lv_obj_set_pos(hint, 240 - 2, 120);
    lv_obj_set_width(hint, 150);
    lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_x(hint, 240 - 2 - 150);

    /* toast ----------------------------------------------------------- */
    s_lbl_toast = mk_label(s_scr_player, "", F_SMALL, C_AMBER);
    lv_obj_set_pos(s_lbl_toast, 40, 52);
    lv_obj_set_width(s_lbl_toast, 160);
    lv_obj_set_style_text_align(s_lbl_toast, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_bg_color(s_lbl_toast, lv_color_hex(C_PANEL_HI), 0);
    lv_obj_set_style_bg_opa(s_lbl_toast, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_lbl_toast, 1, 0);
    lv_obj_set_style_border_color(s_lbl_toast, lv_color_hex(C_AMBER), 0);
    lv_obj_set_style_radius(s_lbl_toast, 3, 0);
    lv_obj_set_style_pad_all(s_lbl_toast, 4, 0);
    lv_obj_add_flag(s_lbl_toast, LV_OBJ_FLAG_HIDDEN);
}

static void build_browser_screen(void)
{
    s_scr_browser = lv_obj_create(NULL);
    lv_obj_remove_flag(s_scr_browser, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(s_scr_browser, lv_color_hex(C_BG), 0);
    lv_obj_set_style_bg_opa(s_scr_browser, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(s_scr_browser, 0, 0);

    lv_obj_t *t = mk_label(s_scr_browser, "LIBRARY", F_MED, C_TEXT);
    lv_obj_set_pos(t, 4, 0);

    s_brow_count = mk_label(s_scr_browser, "0 FILES", F_TINY, C_DIM);
    lv_obj_set_pos(s_brow_count, 146, 3);
    lv_obj_set_width(s_brow_count, 90);
    lv_obj_set_style_text_align(s_brow_count, LV_TEXT_ALIGN_RIGHT, 0);

    lv_obj_t *rule = mk_obj(s_scr_browser, 0, 19, 240, 1, C_LINE, 0);
    (void)rule;

    for (int i = 0; i < BROW_ROWS; i++) {
        s_brow_rows[i] = mk_obj(s_scr_browser, 0, 19 + i * 16, 240, 15, 0, 0);
        s_brow_accent[i] = mk_obj(s_brow_rows[i], 0, 1, 2, 13, C_CYAN, 0);
        lv_obj_add_flag(s_brow_accent[i], LV_OBJ_FLAG_HIDDEN);
        s_brow_lbl[i] = mk_label(s_brow_rows[i], "", F_CJK, C_DIM);
        lv_obj_set_pos(s_brow_lbl[i], 20, 0);
        lv_obj_set_width(s_brow_lbl[i], 214);
        lv_label_set_long_mode(s_brow_lbl[i], LV_LABEL_LONG_DOT);
    }

    lv_obj_t *h = mk_label(s_scr_browser, "ESC BACK   ENTER PLAY", F_TINY, C_DIM);
    lv_obj_set_pos(h, 4, 119);
}

/* page 2: system / soundfont facts, one multiline label keeps LVGL footprint
   tiny (this screen used to be an empty stub) */
static void build_info_screen(void)
{
    s_scr_info = lv_obj_create(NULL);
    lv_obj_remove_flag(s_scr_info, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(s_scr_info, lv_color_hex(C_BG), 0);
    lv_obj_set_style_bg_opa(s_scr_info, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(s_scr_info, 0, 0);

    lv_obj_t *t = mk_label(s_scr_info, "SYSTEM", F_MED, C_CYAN);
    lv_obj_set_pos(t, 4, 0);
    lv_obj_t *n = mk_label(s_scr_info, "2/7", F_TINY, C_DIM);
    lv_obj_set_pos(n, 210, 3);
    mk_obj(s_scr_info, 0, 19, 240, 1, C_LINE, 0);

    s_lbl_info_body = mk_label(s_scr_info, "", F_TINY, C_TEXT);
    lv_obj_set_pos(s_lbl_info_body, 5, 21);
    lv_obj_set_width(s_lbl_info_body, 232);
    lv_obj_set_style_text_line_space(s_lbl_info_body, 2, 0);

    lv_obj_t *h = mk_label(s_scr_info, "TAB NEXT", F_TINY, C_DIM);
    lv_obj_set_pos(h, 4, 120);
}

/* page 3: live SysEx view */
static void build_sysex_screen(void)
{
    s_scr_sysex = lv_obj_create(NULL);
    lv_obj_remove_flag(s_scr_sysex, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(s_scr_sysex, lv_color_hex(C_BG), 0);
    lv_obj_set_style_bg_opa(s_scr_sysex, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(s_scr_sysex, 0, 0);

    lv_obj_t *t = mk_label(s_scr_sysex, "SYSEX LOG", F_MED, C_MAGENTA);
    lv_obj_set_pos(t, 4, 0);
    lv_obj_t *n = mk_label(s_scr_sysex, "3/7", F_TINY, C_DIM);
    lv_obj_set_pos(n, 210, 3);
    mk_obj(s_scr_sysex, 0, 19, 240, 1, C_LINE, 0);

    s_lbl_sx_body = mk_label(s_scr_sysex, "", F_TINY, C_TEXT);
    lv_obj_set_pos(s_lbl_sx_body, 5, 21);
    lv_obj_set_width(s_lbl_sx_body, 232);
    lv_obj_set_style_text_line_space(s_lbl_sx_body, 2, 0);

    lv_obj_t *h = mk_label(s_scr_sysex, "TAB NEXT", F_TINY, C_DIM);
    lv_obj_set_pos(h, 4, 120);
}


/* page 4: SysEx reset console ------------------------------------------------
 * Three cards, one per format, themed like a hardware module front panel:
 * colour-coded accent, the exact byte string the module sends, and a chip that
 * lights up once that reset has been seen (from a file or from this page).
 * ------------------------------------------------------------------------- */
static const uint32_t s_rst_col[RST_N] = {C_CYAN, C_MAGENTA, C_AMBER};
static const char *s_rst_title[RST_N] = {"GM  SYSTEM ON", "GS  RESET", "XG  SYSTEM ON"};
static const char *s_rst_bytes[RST_N] = {"F0 7E 7F 09 01 F7",
                                         "F0 41 10 42 12 40 00 7F 00 41 F7",
                                         "F0 43 10 4C 00 00 7E 00 F7"};

static void build_reset_screen(void)
{
    s_scr_reset = lv_obj_create(NULL);
    lv_obj_remove_flag(s_scr_reset, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(s_scr_reset, lv_color_hex(C_BG), 0);
    lv_obj_set_style_bg_opa(s_scr_reset, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(s_scr_reset, 0, 0);

    lv_obj_t *t = mk_label(s_scr_reset, "SYSEX RESET", F_MED, C_VIOLET);
    lv_obj_set_pos(t, 4, 0);
    lv_obj_t *hint = mk_label(s_scr_reset, "4/7  ENT TOGGLE", F_TINY, C_DIM);
    lv_obj_set_pos(hint, 136, 3);
    lv_obj_set_width(hint, 100);
    lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_RIGHT, 0);
    mk_obj(s_scr_reset, 0, 19, 240, 1, C_LINE, 0);

    s_rst_mode = mk_label(s_scr_reset, "MODE --   MASTER 127", F_TINY, C_DIM);
    lv_obj_set_pos(s_rst_mode, 6, 22);

    for (int i = 0; i < RST_N; i++) {
        int y = 38 + i * 31;
        lv_obj_t *card = mk_obj(s_scr_reset, 2, y, 236, 29, C_PANEL, C_LINE);
        lv_obj_set_style_radius(card, 3, 0);
        s_rst_card[i] = card;

        s_rst_bar[i] = mk_obj(card, 0, 1, 3, 27, s_rst_col[i], 0);
        lv_obj_set_style_radius(s_rst_bar[i], 2, 0);

        s_rst_name[i] = mk_label(card, s_rst_title[i], F_SMALL, C_TEXT);
        lv_obj_set_pos(s_rst_name[i], 8, 2);

        s_rst_hex[i] = mk_label(card, s_rst_bytes[i], F_TINY, C_DIM);
        lv_obj_set_pos(s_rst_hex[i], 8, 15);

        s_rst_chip[i] = mk_obj(card, 196, 8, 34, 13, C_PANEL2, C_LINE);
        lv_obj_set_style_radius(s_rst_chip[i], 7, 0);
        s_rst_chip_lbl[i] = mk_label(s_rst_chip[i], "IDLE", F_TINY, C_DIM);
        lv_obj_center(s_rst_chip_lbl[i]);
    }
    s_rst_sel = 0;
}

/* page 5: playing effects + tempo (v0.10: 6 effects with wet%) ------------- */
static void build_fx_screen(void)
{
    s_scr_fx = lv_obj_create(NULL);
    lv_obj_remove_flag(s_scr_fx, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(s_scr_fx, lv_color_hex(C_BG), 0);
    lv_obj_set_style_bg_opa(s_scr_fx, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(s_scr_fx, 0, 0);

    lv_obj_t *t = mk_label(s_scr_fx, "PLAY FX", F_MED, C_AMBER);
    lv_obj_set_pos(t, 4, 0);
    lv_obj_t *n = mk_label(s_scr_fx, "5/7", F_TINY, C_DIM);
    lv_obj_set_pos(n, 210, 3);
    mk_obj(s_scr_fx, 0, 17, 240, 1, C_LINE, 0);

    /* compact rows to fit 7 entries on the 135px glass */
    for (int i = 0; i < FX_N; i++) {
        int y = 19 + i * 15;
        lv_obj_t *row = mk_obj(s_scr_fx, 2, y, 236, 14, C_PANEL, C_LINE);
        lv_obj_set_style_radius(row, 2, 0);
        s_fx_row[i] = row;

        s_fx_key[i] = mk_label(row, s_fx_names[i], F_TINY, C_TEXT);
        lv_obj_set_pos(s_fx_key[i], 7, 0);

        s_fx_val[i] = mk_label(row, "", F_TINY, C_CYAN);
        lv_obj_set_pos(s_fx_val[i], 70, 0);
        lv_obj_set_width(s_fx_val[i], 160);
        lv_obj_set_style_text_align(s_fx_val[i], LV_TEXT_ALIGN_RIGHT, 0);
    }

    lv_obj_t *h = mk_label(s_scr_fx, "UP/DN SEL  L/R WET  ENT ON/OFF", F_TINY, C_DIM);
    lv_obj_set_pos(h, 4, 125);
    s_fx_sel = 0;
}

/* ------------------------------------------- v0.8 external soundfont picker */
static void build_bank_screen(void)
{
    s_scr_bank = lv_obj_create(NULL);
    lv_obj_remove_flag(s_scr_bank, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(s_scr_bank, lv_color_hex(C_BG), 0);
    lv_obj_set_style_bg_opa(s_scr_bank, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(s_scr_bank, 0, 0);

    lv_obj_t *t = mk_label(s_scr_bank, "SOUNDFONT", F_MED, C_AMBER);
    lv_obj_set_pos(t, 4, 0);
    lv_obj_t *n = mk_label(s_scr_bank, "6/7", F_TINY, C_DIM);
    lv_obj_set_pos(n, 210, 3);
    mk_obj(s_scr_bank, 0, 17, 240, 1, C_LINE, 0);

    /* header row: what the rows mean */
    s_bank_hdr = mk_label(s_scr_bank, "", F_TINY, C_DIM);
    lv_obj_set_pos(s_bank_hdr, 4, 19);

    for (int i = 0; i < BANK_ROWS; i++) {
        int y = 33 + i * 18;
        lv_obj_t *row = mk_obj(s_scr_bank, 2, y, 236, 17, C_PANEL, C_LINE);
        lv_obj_set_style_radius(row, 2, 0);
        s_bank_row[i] = row;

        s_bank_tag[i] = mk_label(row, "", F_TINY, C_CYAN);
        lv_obj_set_pos(s_bank_tag[i], 5, 1);

        s_bank_name[i] = mk_label(row, "", F_TINY, C_TEXT);
        lv_obj_set_pos(s_bank_name[i], 28, 1);
        lv_obj_set_width(s_bank_name[i], 200);
        lv_obj_set_style_text_align(s_bank_name[i], LV_TEXT_ALIGN_RIGHT, 0);

        s_bank_meta[i] = mk_label(row, "", F_TINY, C_DIM);
        lv_obj_set_pos(s_bank_meta[i], 28, 1);
        lv_obj_set_width(s_bank_meta[i], 200);
        lv_obj_set_style_text_align(s_bank_meta[i], LV_TEXT_ALIGN_RIGHT, 0);
    }

    lv_obj_t *h = mk_label(s_scr_bank, "UP/DN SEL  ENT LOAD  ESC BUILT-IN", F_TINY, C_DIM);
    lv_obj_set_pos(h, 2, 125);
    s_bank_sel = 0;
    s_bank_scroll = 0;
}

/* Redraw the list from the boot-time scan.
 *
 * Never call ext_sf2_scan() here: this runs from the UI/cmd tasks, and a
 * FATFS directory walk on the shared SD SPI bus races the MIDI reader when a
 * track is playing (observed as a core panic on the sdspi polling path).
 * The list is scanned once at boot in app_main and cached inside ext_sf2. */
static void refresh_bank_page(void)
{
    if (!s_scr_bank) {
        return;
    }
    s_bank_n = ext_sf2_cached(s_bank_list, EXT_SF2_MAX_BANKS);
    if (s_bank_sel >= s_bank_n) {
        s_bank_sel = s_bank_n > 0 ? s_bank_n - 1 : 0;
    }

    char hdr[64];
    int cur = ext_sf2_current();
    if (s_bank_n == 0) {
        snprintf(hdr, sizeof(hdr), "NO .SF2 ON CARD - PUT ONE IN /sf2");
    } else {
        snprintf(hdr, sizeof(hdr), "%d FOUND  CUR:%s", s_bank_n,
                 cur >= 0 ? ext_sf2_name() : "FLASH");
    }
    lv_label_set_text(s_bank_hdr, hdr);

    for (int i = 0; i < BANK_ROWS; i++) {
        int idx = s_bank_scroll + i;
        if (idx >= s_bank_n) {
            lv_obj_add_flag(s_bank_row[i], LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        lv_obj_clear_flag(s_bank_row[i], LV_OBJ_FLAG_HIDDEN);

        const ext_sf2_bank_t *b = &s_bank_list[idx];
        const char *tag = (idx == cur) ? ">" : " ";
        lv_label_set_text(s_bank_tag[i], tag);
        lv_label_set_text(s_bank_name[i], b->name);

        char meta[64];
        snprintf(meta, sizeof(meta), "%u.%1u MB", (unsigned)(b->file_size / 1048576),
                 (unsigned)((b->file_size % 1048576) / 104857));
        lv_label_set_text(s_bank_meta[i], meta);

        /* the selected row gets the accent colour */
        bool sel = (idx == s_bank_sel);
        lv_obj_set_style_bg_color(s_bank_row[i], lv_color_hex(sel ? 0x12324A : C_PANEL), 0);
        lv_obj_set_style_text_color(s_bank_name[i], lv_color_hex(sel ? C_TEXT : C_DIM), 0);
    }
}

/* Load the highlighted external bank. Playback has to be stopped first: the
 * sample pool and the index are rebuilt, so a sounding voice would point
 * into memory that is about to change.
 *
 * The built-in flash index is suspended while an external bank is loaded:
 * on this PSRAM-less board the built-in index alone is ~51 KB and the
 * external one wants the same again. */
/* Loading a bank builds a whole new index (thousands of zones) and walks a
 * file tree. It must NOT run on the keypad task: that task has only 3 KB of
 * stack and overflowed here. Run it in a dedicated task with a deep stack. */
static TaskHandle_t s_bank_load_task;
static volatile int s_bank_load_idx;

static void bank_load_worker(void *arg)
{
    (void)arg;
    int idx = s_bank_load_idx;
    char msg[48];

    player_stop_sync();
    synth_kill_all_voices();
    bank_suspend();

    esp_err_t err = ext_sf2_select(idx);
    if (err != ESP_OK) {
        bank_resume();
        const char *why;
        switch (err) {
        case ESP_ERR_INVALID_STATE: why = "BAD FORMAT"; break;
        case ESP_ERR_NOT_FOUND:     why = "NO FILE"; break;
        case ESP_ERR_NO_MEM:        why = "NO RAM"; break;
        case ESP_ERR_INVALID_SIZE:  why = "TOO BIG"; break;
        default:                    why = "ERR"; break;
        }
        snprintf(msg, sizeof(msg), "LOAD FAIL: %s (%d)", why, (int)err);
    } else {
        snprintf(msg, sizeof(msg), "LOADED %s", ext_sf2_name());
    }

    ui_toast(msg);
    refresh_bank_page();
    s_bank_load_task = NULL;
    vTaskDelete(NULL);
}

static void bank_page_load(void)
{
    if (s_bank_sel < 0 || s_bank_sel >= s_bank_n) {
        return;
    }
    if (s_bank_load_task) {
        return;   /* a load is already in progress */
    }
    s_bank_load_idx = s_bank_sel;
    if (xTaskCreatePinnedToCore(bank_load_worker, "bankload", 12288, NULL, 5,
                                &s_bank_load_task, 1) != pdPASS) {
        ui_toast("LOAD FAIL: NO TASK");
    }
}

#if 0  /* old in-task loader, replaced by bank_load_worker above */
static void bank_page_load_old(void)
{
    if (s_bank_sel < 0 || s_bank_sel >= s_bank_n) {
    /* Wait for the sequencer to really stop: it reads MIDI data from the
     * same SD SPI bus, and ext_sf2_select() is about to do a long read of
     * the SoundFont index. Overlapping the two can panic the core. */
    player_stop_sync();
    synth_kill_all_voices();   /* no release tail: the pool is about to go */

    /* free the built-in index first, so the external one has room */
    bank_suspend();

    esp_err_t err = ext_sf2_select(s_bank_sel);
    if (err != ESP_OK) {
        bank_resume();         /* put the built-in bank back */
        /* Show the reason on screen so a bad/unsupported bank can be
         * diagnosed without a serial monitor.
         *   INVALID_STATE = SF2 parsed but its chunk layout/format is not
         *                   supported (the common case for random banks)
         *   NOT_FOUND     = file vanished between the boot scan and now
         *   NO_MEM        = not enough RAM to build the index */
        const char *why;
        switch (err) {
        case ESP_ERR_INVALID_STATE: why = "BAD FORMAT"; break;
        case ESP_ERR_NOT_FOUND:     why = "NO FILE"; break;
        case ESP_ERR_NO_MEM:        why = "NO RAM"; break;
        case ESP_ERR_INVALID_SIZE:  why = "TOO BIG"; break;
        default:                    why = "ERR"; break;
        }
        char msg[32];
        snprintf(msg, sizeof(msg), "LOAD FAIL: %s (%d)", why, (int)err);
        ui_toast(msg);
        return;
    }
    char b[48];
    snprintf(b, sizeof(b), "LOADED %s", ext_sf2_name());
    ui_toast(b);
    refresh_bank_page();
}
#endif  /* old in-task loader */

static void refresh_info_page(void)
{
    if (!s_lbl_info_body) {
        return;
    }    char b[420];
    uint32_t fs = bank_file_size(), rom = bank_rom_bytes();
    uint32_t heap = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    uint32_t pos = 0, dur = 0;
    player_position(&pos, &dur);
    if (dur == 0) {
        dur = s_dur_ms;
    }
    player_state_t st = player_state();
    const char *ss = st == PLAYER_PLAYING ? "PLAY" : st == PLAYER_PAUSED ? "PAUSE"
                     : st == PLAYER_IDLE ? "STOP" : "IDLE";
    synth_sysex_t sx;
    synth_sysex_info(&sx);
    snprintf(b, sizeof(b),
             "BANK %.20s\n"
             "SF2  %luK / %luK\n"
             "SMP %u   PZ %u\n"
             "INS %u   ZONE %u\n"
             "HEAP %luK free\n"
             "VOICE %d/32  KFR %lu\n"
             "TRK %d/%d  %s\n"
             "VOL %d   SYSEX %lu",
             bank_name(), (unsigned long)(fs / 1024), (unsigned long)(rom / 1024),
             (unsigned)bank_sample_count(), (unsigned)bank_preset_count(),
             (unsigned)bank_inst_count(), (unsigned)bank_izone_count(),
             (unsigned long)(heap / 1024),
             synth_active_voices(), (unsigned long)synth_rendered_frames() / 1000,
             s_current + 1, s_track_n, ss,
             audio_get_volume(), (unsigned long)sx.count);
    lv_label_set_text(s_lbl_info_body, b);
}

static void refresh_sysex_page(void)
{
    if (!s_lbl_sx_body) {
        return;
    }
    synth_sysex_t sx;
    synth_sysex_info(&sx);
    char b[520];
    int w = 0;
    char mode[12];
    mode[0] = 0;
    if (sx.mode & 1) {
        strcat(mode, "GM ");
    }
    if (sx.mode & 2) {
        strcat(mode, "GS ");
    }
    if (sx.mode & 4) {
        strcat(mode, "XG");
    }
    if (!mode[0]) {
        strcpy(mode, "GM?");
    }
    w += snprintf(b + w, sizeof(b) - (size_t)w, "MSG %lu   MODE %s\nMASTER %u   VOL %d\n",
                  (unsigned long)sx.count, mode, (unsigned)sx.master, audio_get_volume());
    for (int i = 0; i < sx.n && i < 3; i++) {
        char hex[20];
        int hl = 0;
        hex[0] = 0;
        for (int k = 0; k < sx.len[i] && k < 4; k++) {
            hl += snprintf(hex + hl, sizeof(hex) - (size_t)hl, "%02X ", sx.bytes[i][k]);
        }
        w += snprintf(b + w, sizeof(b) - (size_t)w, "%.14s  %s\n", sx.tag[i], hex);
    }
    if (sx.n == 0) {
        w += snprintf(b + w, sizeof(b) - (size_t)w, "no sysex in this file\n");
    }
    lv_label_set_text(s_lbl_sx_body, b);
}

static void refresh_browser(void);

static void refresh_reset_page(void)
{
    if (!s_rst_mode) {
        return;
    }
    uint8_t m = synth_mode_bits();
    synth_sysex_t sx;
    synth_sysex_info(&sx);
    char b[48];
    snprintf(b, sizeof(b), "MODE %s%s%s   MASTER %u",
             (m & 1) ? "GM " : "", (m & 2) ? "GS " : "", (m & 4) ? "XG" : "--",
             (unsigned)sx.master);
    lv_label_set_text(s_rst_mode, b);

    for (int i = 0; i < RST_N; i++) {
        bool act = (m >> i) & 1;
        bool sel = (i == s_rst_sel);
        lv_label_set_text(s_rst_chip_lbl[i], act ? "ON" : "IDLE");
        lv_obj_set_style_text_color(s_rst_chip_lbl[i],
                                    lv_color_hex(act ? s_rst_col[i] : C_DIM), 0);
        lv_obj_set_style_bg_color(s_rst_chip[i],
                                  lv_color_hex(act ? 0x12283A : C_PANEL2), 0);
        lv_obj_set_style_border_color(s_rst_chip[i],
                                      lv_color_hex(act ? s_rst_col[i] : C_LINE), 0);
        lv_obj_set_style_bg_color(s_rst_card[i], lv_color_hex(sel ? C_PANEL_HI : C_PANEL), 0);
        lv_obj_set_style_border_color(s_rst_card[i], lv_color_hex(sel ? s_rst_col[i] : C_LINE), 0);
        lv_obj_set_style_border_width(s_rst_card[i], sel ? 2 : 1, 0);
    }
}

static void refresh_fx_page(void)
{
    if (!s_fx_key[0]) {
        return;
    }
    char b[24];
    for (int i = 0; i < 6; i++) {
        bool on = synth_fx_get((uint8_t)i);
        uint8_t wet = synth_fx_wet_get((uint8_t)i);
        snprintf(b, sizeof(b), "%s %3u%%", on ? "ON" : "OFF", (unsigned)wet);
        lv_label_set_text(s_fx_val[i], b);
    }
    uint16_t spd = player_get_speed();
    snprintf(b, sizeof(b), "%u.%02ux", (unsigned)(spd / 100), (unsigned)(spd % 100));
    lv_label_set_text(s_fx_val[6], b);

    for (int i = 0; i < FX_N; i++) {
        bool sel = (i == s_fx_sel);
        lv_obj_set_style_bg_color(s_fx_row[i], lv_color_hex(sel ? C_PANEL_HI : C_PANEL), 0);
        lv_obj_set_style_border_color(s_fx_row[i], lv_color_hex(sel ? C_AMBER : C_LINE), 0);
        lv_obj_set_style_border_width(s_fx_row[i], sel ? 2 : 1, 0);
        bool active = (i < 6) ? synth_fx_get((uint8_t)i) : (spd != 100);
        lv_obj_set_style_text_color(s_fx_val[i],
                                    lv_color_hex(active ? (sel ? C_AMBER : C_LIME) : C_DIM), 0);
    }
}

static void ui_show_page(int p)
{
    p %= UI_PAGES;
    if (p < 0) {
        p += UI_PAGES;
    }
    s_page = p;
    s_page_ms = 0;
    if (p == 1) {
        refresh_info_page();
        lv_screen_load(s_scr_info);
    } else if (p == 2) {
        refresh_sysex_page();
        lv_screen_load(s_scr_sysex);
    } else if (p == 3) {
        refresh_reset_page();
        lv_screen_load(s_scr_reset);
    } else if (p == 4) {
        refresh_fx_page();
        lv_screen_load(s_scr_fx);
    } else if (p == 5) {
        refresh_bank_page();
        lv_screen_load(s_scr_bank);
    } else if (p == 6) {
        refresh_browser();
        lv_screen_load(s_scr_browser);
    } else {
        lv_screen_load(s_scr_player);
    }
}

static void refresh_browser(void)
{
    char buf[64];
    /* v0.8: show mode + favorites filter in the header */
    snprintf(buf, sizeof(buf), "%s%s %d", s_fav_only ? "FAV " : "",
             s_play_mode == PM_SHUFFLE ? "SHUF" : "SEQ", s_track_n);
    lv_label_set_text(s_brow_count, buf);

    int first = 0;
    if (s_sel > BROW_ROWS - 1) {
        first = s_sel - (BROW_ROWS - 1);
    }
    for (int i = 0; i < BROW_ROWS; i++) {
        int idx = first + i;
        if (idx >= s_track_n) {
            lv_obj_add_flag(s_brow_rows[i], LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        lv_obj_remove_flag(s_brow_rows[i], LV_OBJ_FLAG_HIDDEN);

        bool sel = (idx == s_sel);
        bool now = (idx == s_current);
        lv_obj_set_style_bg_opa(s_brow_rows[i], sel ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
        lv_obj_set_style_bg_color(s_brow_rows[i], lv_color_hex(sel ? 0x0E2436 : 0), 0);
        if (sel) {
            lv_obj_remove_flag(s_brow_accent[i], LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_brow_accent[i], LV_OBJ_FLAG_HIDDEN);
        }
        lv_obj_set_style_text_color(s_brow_lbl[i],
                                    lv_color_hex(sel ? C_CYAN : now ? C_LIME : C_TEXT), 0);

        /* v0.8: "★ 02> title" - favorite star, zero-padded index, now-playing mark.
         * The .mid suffix was already stripped in track_add(). */
        const char *nm = s_tracks[idx].name;
        snprintf(buf, sizeof(buf), "%s %02d%s %s", fav_get(idx) ? "\xE2\x98\x85" : " ",
                 idx, now ? ">" : " ", nm);
        lv_label_set_text(s_brow_lbl[i], buf);
    }
}

static void meters_reset(void)
{
    memset(s_level, 0, sizeof(s_level));
    memset(s_active, 0, sizeof(s_active));
    memset(s_peak, 0, sizeof(s_peak));
    s_ev_cursor = 0;
    s_last_pos = 0;
}

/* --------------------------------------------------------------- skins */
typedef struct {
    uint32_t bg, panel, panel2, line, text, dim, a1, a2;
    const char *name;
} skin_t;

static const skin_t s_skins[4] = {
    {0x07060F, 0x120C22, 0x1E1236, 0x2A1B44, 0xFFFFFF, 0x8A7BA8, 0xFF2FA8, 0x22D3EE, "CYBER"},
    {0x04080F, 0x0A1622, 0x102434, 0x16364A, 0xE6F7FF, 0x5B7C8C, 0x22D3EE, 0xF59E0B, "TECH"},
    {0x000000, 0x000000, 0x1A1A1A, 0x1E1E1E, 0xFFFFFF, 0x777777, 0xFF3B0F, 0xFFFFFF, "MINIMAL"},
    {0x05030A, 0x140C24, 0x1E1034, 0x2A1B44, 0xFFFFFF, 0x9A8CB8, 0xB14CFF, 0x22D3EE, "RING"},
};

static void apply_skin(int id)
{
    id &= 3;
    s_skin = id;
    const skin_t *k = &s_skins[id];

    lv_obj_set_style_bg_color(s_scr_player, lv_color_hex(k->bg), 0);
    lv_obj_set_style_bg_color(s_scr_browser, lv_color_hex(k->bg), 0);
    if (s_scr_info) {
        lv_obj_set_style_bg_color(s_scr_info, lv_color_hex(k->bg), 0);
    }
    if (s_scr_sysex) {
        lv_obj_set_style_bg_color(s_scr_sysex, lv_color_hex(k->bg), 0);
    }
    if (s_scr_reset) {
        lv_obj_set_style_bg_color(s_scr_reset, lv_color_hex(k->bg), 0);
    }
    if (s_scr_fx) {
        lv_obj_set_style_bg_color(s_scr_fx, lv_color_hex(k->bg), 0);
    }
    if (s_scr_bank) {
        lv_obj_set_style_bg_color(s_scr_bank, lv_color_hex(k->bg), 0);
        for (int i = 0; i < BANK_ROWS; i++) {
            if (s_bank_row[i]) {
                lv_obj_set_style_border_color(s_bank_row[i], lv_color_hex(k->line), 0);
            }
        }
    }
    if (s_hdr_accent) {
        lv_obj_set_style_bg_color(s_hdr_accent, lv_color_hex(k->a1), 0);
        lv_obj_set_style_bg_grad_color(s_hdr_accent, lv_color_hex(k->a2), 0);
    }
    lv_obj_set_style_bg_color(s_progress, lv_color_hex(k->a1), LV_PART_INDICATOR);
    lv_obj_set_style_bg_grad_color(s_progress, lv_color_hex(k->a2), LV_PART_INDICATOR);
    lv_obj_set_style_line_color(s_scope_line, lv_color_hex(k->a1), 0);

    for (int ch = 0; ch < 16; ch++) {
        lv_obj_t *cell = s_cell[ch];
        lv_obj_set_style_bg_color(cell, lv_color_hex(k->panel), 0);
        lv_obj_set_style_border_color(cell, lv_color_hex(k->line), 0);
        lv_obj_set_style_border_width(cell, id == 2 ? 0 : 1, 0);
        lv_obj_set_style_radius(cell, id == 2 ? 0 : 3, 0);
        lv_obj_set_style_text_color(s_num_lbl[ch],
                                    lv_color_hex(id == 2 ? k->dim : s_ch_color[ch]), 0);
        lv_obj_set_style_text_color(s_lbl_prog[ch], lv_color_hex(k->dim), 0);

        if (id == 3) {                      /* ring meters */
            lv_obj_add_flag(s_well[ch], LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(s_bar_fill[ch], LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(s_bar_peak[ch], LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(s_lbl_prog[ch], LV_OBJ_FLAG_HIDDEN);
            lv_obj_remove_flag(s_arc[ch], LV_OBJ_FLAG_HIDDEN);
            lv_obj_set_style_arc_color(s_arc[ch], lv_color_hex(k->panel2), LV_PART_MAIN);
            lv_obj_set_style_arc_color(s_arc[ch], lv_color_hex(s_ch_color[ch]), LV_PART_INDICATOR);
            lv_obj_set_pos(s_num_lbl[ch], 9, 9);
            continue;
        }

        lv_obj_add_flag(s_arc[ch], LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_well[ch], LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_bar_fill[ch], LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_bar_peak[ch], LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_lbl_prog[ch], LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_pos(s_num_lbl[ch], 2, id == 1 ? 0 : -1);

        if (id == 1) {                      /* horizontal thin bars */
            lv_obj_set_pos(s_well[ch], 2, 22);
            lv_obj_set_size(s_well[ch], 24, 5);
            lv_obj_set_style_radius(s_well[ch], 2, 0);
            lv_obj_set_style_bg_color(s_well[ch], lv_color_hex(k->panel2), 0);
            lv_obj_set_pos(s_bar_fill[ch], 2, 22);
            lv_obj_set_size(s_bar_fill[ch], 2, 5);
            lv_obj_set_style_radius(s_bar_fill[ch], 2, 0);
            lv_obj_set_style_bg_grad_dir(s_bar_fill[ch], LV_GRAD_DIR_NONE, 0);
            lv_obj_set_style_bg_color(s_bar_fill[ch], lv_color_hex(s_ch_color[ch]), 0);
            lv_obj_set_pos(s_bar_peak[ch], 2, 20);
            lv_obj_set_size(s_bar_peak[ch], 2, 9);
            lv_obj_set_pos(s_lbl_prog[ch], 2, 10);
        } else if (id == 2) {               /* hairline ticks */
            lv_obj_set_pos(s_well[ch], 21, 2);
            lv_obj_set_size(s_well[ch], 1, 29);
            lv_obj_set_style_radius(s_well[ch], 0, 0);
            lv_obj_set_style_bg_color(s_well[ch], lv_color_hex(k->panel2), 0);
            lv_obj_set_pos(s_bar_fill[ch], 20, 2);
            lv_obj_set_size(s_bar_fill[ch], 3, 2);
            lv_obj_set_style_radius(s_bar_fill[ch], 0, 0);
            lv_obj_set_style_bg_grad_dir(s_bar_fill[ch], LV_GRAD_DIR_NONE, 0);
            lv_obj_set_style_bg_color(s_bar_fill[ch], lv_color_hex(k->text), 0);
            lv_obj_set_pos(s_bar_peak[ch], 19, 2);
            lv_obj_set_size(s_bar_peak[ch], 5, 1);
            lv_obj_set_pos(s_lbl_prog[ch], 2, 21);
        } else {                            /* cyberpunk vertical gradient */
            lv_obj_set_pos(s_well[ch], BAR_X, BAR_TOP);
            lv_obj_set_size(s_well[ch], BAR_W, BAR_H);
            lv_obj_set_style_radius(s_well[ch], 0, 0);
            lv_obj_set_style_bg_color(s_well[ch], lv_color_hex(k->panel2), 0);
            lv_obj_set_pos(s_bar_fill[ch], BAR_X, BAR_TOP + BAR_H - 2);
            lv_obj_set_size(s_bar_fill[ch], BAR_W, 2);
            lv_obj_set_style_radius(s_bar_fill[ch], 3, 0);
            lv_obj_set_style_bg_color(s_bar_fill[ch], lv_color_hex(s_ch_color[ch]), 0);
            lv_obj_set_style_bg_grad_color(s_bar_fill[ch], lv_color_hex(k->a1), 0);
            lv_obj_set_style_bg_grad_dir(s_bar_fill[ch], LV_GRAD_DIR_VER, 0);
            lv_obj_set_pos(s_bar_peak[ch], BAR_X, BAR_TOP + BAR_H - 2);
            lv_obj_set_size(s_bar_peak[ch], BAR_W, 1);
            lv_obj_set_pos(s_lbl_prog[ch], 2, 21);
        }
        s_fill_color[ch] = 0xFFFFFFFF;      /* force recolour next frame */
        s_cell_hot[ch] = 2;                 /* unknown -> repaint border */
    }
    ui_toast(s_skins[id].name);
    ESP_LOGI(TAG, "skin -> %s", s_skins[id].name);
}

static uint8_t s_arc_val[16];

static void apply_meter_frame(void)
{
    int maxch = 0;
    int maxlvl = 0;
    for (int ch = 0; ch < 16; ch++) {
        if (s_level[ch] > maxlvl) {
            maxlvl = s_level[ch];
            maxch = ch;
        }
    }
    const skin_t *k = &s_skins[s_skin];

    for (int ch = 0; ch < 16; ch++) {
        int lvl = s_level[ch];

        if (s_skin == 3) {
            if (lvl != s_arc_val[ch]) {
                s_arc_val[ch] = (uint8_t)lvl;
                lv_arc_set_value(s_arc[ch], lvl);
            }
            continue;
        }

        if (lvl == 0) {
            lv_obj_add_flag(s_bar_fill[ch], LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_remove_flag(s_bar_fill[ch], LV_OBJ_FLAG_HIDDEN);
        }

        uint32_t fc = s_ch_color[ch];

        if (s_skin == 1) {                  /* horizontal */
            int w = 2 + (lvl * (24 - 2)) / 100;
            if (w > 24) {
                w = 24;
            }
            lv_obj_set_width(s_bar_fill[ch], w);
            lv_obj_set_height(s_bar_fill[ch], 5);
            lv_obj_set_pos(s_bar_fill[ch], 2, 22);
            if (lvl >= 90) {
                fc = k->a2;
            }
            if (s_peak[ch] == 0) {
                lv_obj_add_flag(s_bar_peak[ch], LV_OBJ_FLAG_HIDDEN);
            } else {
                lv_obj_remove_flag(s_bar_peak[ch], LV_OBJ_FLAG_HIDDEN);
                lv_obj_set_pos(s_bar_peak[ch], 2 + (s_peak[ch] * 22) / 100, 20);
            }
        } else if (s_skin == 2) {           /* hairline */
            int h = 2 + (lvl * 27) / 100;
            lv_obj_set_size(s_bar_fill[ch], 3, h);
            lv_obj_set_pos(s_bar_fill[ch], 20, 2 + 29 - h);
            fc = (ch == maxch && maxlvl > 55) ? k->a1 : k->text;
            if (s_peak[ch] == 0) {
                lv_obj_add_flag(s_bar_peak[ch], LV_OBJ_FLAG_HIDDEN);
            } else {
                lv_obj_remove_flag(s_bar_peak[ch], LV_OBJ_FLAG_HIDDEN);
                lv_obj_set_pos(s_bar_peak[ch], 19, 2 + 29 - 1 - (s_peak[ch] * 28) / 100);
            }
        } else {                            /* cyber vertical */
            int h = 2 + (lvl * (BAR_H - 2)) / 100;
            if (h > BAR_H) {
                h = BAR_H;
            }
            lv_obj_set_size(s_bar_fill[ch], BAR_W, h);
            lv_obj_set_pos(s_bar_fill[ch], BAR_X, BAR_TOP + BAR_H - h);
            if (lvl >= 90) {
                fc = C_RED;
            } else if (lvl >= 70) {
                fc = k->a1;
            }
            if (s_peak[ch] == 0) {
                lv_obj_add_flag(s_bar_peak[ch], LV_OBJ_FLAG_HIDDEN);
            } else {
                lv_obj_remove_flag(s_bar_peak[ch], LV_OBJ_FLAG_HIDDEN);
                int ph = 1 + (s_peak[ch] * (BAR_H - 1)) / 100;
                lv_obj_set_pos(s_bar_peak[ch], BAR_X, BAR_TOP + BAR_H - ph);
            }
        }

        if (fc != s_fill_color[ch]) {
            s_fill_color[ch] = fc;
            lv_obj_set_style_bg_color(s_bar_fill[ch], lv_color_hex(fc), 0);
        }

        if (s_skin == 0) {                  /* hot cell outline only on cyber */
            int hot = lvl > 2 ? 1 : 0;
            if (hot != s_cell_hot[ch]) {
                s_cell_hot[ch] = (uint8_t)hot;
                lv_obj_set_style_border_color(s_cell[ch],
                                              lv_color_hex(hot ? s_ch_color[ch] : k->line), 0);
                lv_obj_set_style_bg_color(s_cell[ch],
                                          lv_color_hex(hot ? C_PANEL_HI : k->panel), 0);
            }
        } else if (s_cell_hot[ch] != 2) {
            s_cell_hot[ch] = 2;
            lv_obj_set_style_border_color(s_cell[ch], lv_color_hex(k->line), 0);
            lv_obj_set_style_bg_color(s_cell[ch], lv_color_hex(k->panel), 0);
        }
    }
}

static void advance_meters(uint32_t pos_ms)
{
    if (pos_ms + 200 < s_last_pos) {  /* seek backwards / new song */
        meters_reset();
    }
    s_last_pos = pos_ms;

    /* read straight from the mixer: works for any file size and always matches
       what is actually coming out of the speaker */
    for (int ch = 0; ch < 16; ch++) {
        int v = synth_channel_level((uint8_t)ch) * 3;   /* mixer headroom → bar scale */
        if (v > 100) {
            v = 100;
        }
        if (v > s_level[ch]) {
            s_level[ch] = (uint8_t)v;
        } else {
            s_level[ch] = (uint8_t)((s_level[ch] * 82) / 100);
        }
        if (s_level[ch] < 2) {
            s_level[ch] = 0;
        }
        if (s_level[ch] > s_peak[ch]) {
            s_peak[ch] = s_level[ch];
        } else if (s_peak[ch] > 0) {
            s_peak[ch] = (uint8_t)(s_peak[ch] - 2);
        }
        if (s_peak[ch] < s_level[ch]) {
            s_peak[ch] = s_level[ch];
        }
    }
}

static void update_scope(void)
{
    int8_t sc[AUDIO_SCOPE_POINTS];
    audio_get_scope(sc, AUDIO_SCOPE_POINTS);
    int mid = SCOPE_Y + SCOPE_H / 2;
    int amp = SCOPE_H / 2 - 1;
    for (int i = 0; i < SCOPE_N; i++) {
        int v = sc[i * AUDIO_SCOPE_POINTS / SCOPE_N];
        int y = mid - (v * amp) / 128;
        s_scope_pts[i].y = y;
        s_scope_pts2[i].y = y + 1;
    }
    lv_line_set_points(s_scope_line, s_scope_pts, SCOPE_N);
    lv_line_set_points(s_scope_glow, s_scope_pts2, SCOPE_N);
}

/* --------------------------------------------------------------- ticker */
static void tick_cb(lv_timer_t *t)
{
    (void)t;

    /* IMU: shake twice -> next skin */
    uint32_t sh = imu_shake_count();
    if (sh != s_shake_seen) {
        s_shake_seen = sh;
        apply_skin(s_skin + 1);
    }
    uint32_t pos = 0, dur = 0;
    player_position(&pos, &dur);
    if (dur == 0) {
        dur = s_dur_ms;
    }

    player_state_t st = player_state();
    const char *state = st == PLAYER_PLAYING ? "PLAY" : st == PLAYER_PAUSED ? "PAUSE" : "STOP";
    if ((int)st != s_state_shown) {
        s_state_shown = (int)st;
        uint32_t col = st == PLAYER_PLAYING ? C_LIME : st == PLAYER_PAUSED ? C_AMBER : C_DIM;
        uint32_t tint = st == PLAYER_PLAYING ? 0x0C2A18 : st == PLAYER_PAUSED ? 0x2A2210 : 0x1C1C1C;
        lv_label_set_text(s_lbl_state, state);
        lv_obj_set_style_text_color(s_lbl_state, lv_color_hex(col), 0);
        lv_obj_set_style_bg_color(s_state_chip, lv_color_hex(tint), 0);
        lv_obj_set_style_border_width(s_state_chip, 1, 0);
        lv_obj_set_style_border_color(s_state_chip, lv_color_hex(col), 0);
    }

    char tb[16];
    if (dur > 0) {
        char a[12];
        fmt_time(a, sizeof(a), pos);
        snprintf(tb, sizeof(tb), "%s", a);
        int permille = (int)((uint64_t)pos * 1000 / dur);
        if (permille > 1000) {
            permille = 1000;
        }
        lv_bar_set_value(s_progress, permille, LV_ANIM_OFF);
        lv_obj_set_x(s_playhead, 2 + (236 - 2) * permille / 1000);
    } else {
        snprintf(tb, sizeof(tb), "--:--");
    }
    /* only repaint the clock text when the second actually changes */
    uint32_t sec = pos / 1000;
    if (sec != s_sec_shown) {
        s_sec_shown = sec;
        lv_label_set_text(s_lbl_time, tb);
    }

    if (st != PLAYER_IDLE) {
        advance_meters(pos);
    } else {
        for (int ch = 0; ch < 16; ch++) {
            s_level[ch] = (uint8_t)((s_level[ch] * 80) / 100);
            s_peak[ch] = (uint8_t)((s_peak[ch] * 90) / 100);
        }
    }
    apply_meter_frame();
    update_scope();

    /* channel program labels follow the synth's live state, not a whole-file
       scan, so they stay correct on large GM files */
    for (int ch = 0; ch < 16; ch++) {
        uint8_t pg = synth_channel_program((uint8_t)ch);
        if (ch == 9) {
            pg = 0x80; /* marker: drum channel */
        }
        if (pg != s_prog_shown[ch]) {
            s_prog_shown[ch] = pg;
            /* two digits only: the meter bar starts at x=16 and "P48" at 10 px
               ran into it, which looked like a rendering glitch */
            char pb[8];
            if (ch == 9) {
                snprintf(pb, sizeof(pb), "DR");
            } else {
                snprintf(pb, sizeof(pb), "%02u", (unsigned)pg);
            }
            lv_label_set_text(s_lbl_prog[ch], pb);
        }
    }

    static uint32_t hb;
    if ((++hb % 50) == 0) {
        char lv[16 * 4 + 1];
        int w = 0;
        for (int ch = 0; ch < 16; ch++) {
            w += snprintf(lv + w, sizeof(lv) - (size_t)w, "%d,", s_level[ch]);
        }
        ESP_LOGI(TAG, "ui tick: pos=%u/%u state=%s bar=%s", (unsigned)pos, (unsigned)dur, state, lv);
    }

    char vb[16];
    snprintf(vb, sizeof(vb), "VOL %d", audio_get_volume());
    lv_label_set_text(s_lbl_vol, vb);

    /* v0.8: mode + current-track favorite indicator */
    if (s_lbl_mode) {
        char mb[16];
        bool fav = (s_current >= 0) ? fav_get(s_current) : false;
        snprintf(mb, sizeof(mb), "%s%s", s_play_mode == PM_SHUFFLE ? "SHUF" : "SEQ",
                 fav ? " *" : "");
        lv_label_set_text(s_lbl_mode, mb);
    }

    if (s_page >= 1 && s_page <= 4) {
        uint32_t now = lv_tick_get();
        if (now - s_page_ms > 250) {
            s_page_ms = now;
            if (s_page == 1) {
                refresh_info_page();
            } else if (s_page == 2) {
                refresh_sysex_page();
            } else if (s_page == 3) {
                refresh_reset_page();
            } else {
                refresh_fx_page();
            }
        }
    }

    if (s_toast_until && lv_tick_get() > s_toast_until) {
        lv_obj_add_flag(s_lbl_toast, LV_OBJ_FLAG_HIDDEN);
        s_toast_until = 0;
    }
}

/* ------------------------------------------------------------- playback */
static void play_index(int idx)
{
    if (idx < 0 || idx >= s_track_n) {
        return;
    }
    s_sel = idx;
    /* v0.8: keep the shuffle queue cursor in sync with whatever we play, so
     * auto-next continues from the right place. In shuffle mode the caller
     * passes a track index; find its slot in the shuffled order. */
    if (s_play_mode == PM_SHUFFLE) {
        for (int p = 0; p < s_track_n; p++) {
            if (s_shuffle_order[p] == idx) {
                s_play_pos = p;
                break;
            }
        }
    } else {
        s_play_pos = idx;
    }
    ESP_LOGW(TAG, "play_index %d: %s", idx, s_tracks[idx].path);

    /* the whole-file metadata pass is optional: large files cannot be held in
       RAM on this board, and playback itself streams through smf_stream */
    uint32_t dur_ms = 0;
    uint32_t bpm = 120;
    if (smf_load(s_tracks[idx].path) == ESP_OK) {
        const smf_info_t *info = smf_info();
        dur_ms = info->duration_ms;
        bpm = info->bpm ? info->bpm : 120;
        for (int ch = 0; ch < 16; ch++) {
            s_prog_shown[ch] = 0xFF;  /* let the tick refresh from the mixer */
        }
    } else {
        ESP_LOGW(TAG, "metadata pass skipped (large file), streaming anyway");
    }
    if (dur_ms) {
        player_set_duration(dur_ms);
    } else {
        player_set_duration(0);
    }
    s_dur_ms = dur_ms;
    s_sec_shown = 0xFFFFFFFF;
    lv_label_set_text(s_lbl_time, "00:00");
    lv_bar_set_value(s_progress, 0, LV_ANIM_OFF);
    lv_obj_set_x(s_playhead, 2);
    s_current = idx;

    lv_label_set_text(s_lbl_title, s_tracks[idx].name);
    char bb[24];
    snprintf(bb, sizeof(bb), "%u BPM", (unsigned)bpm);
    lv_label_set_text(s_lbl_bpm, bb);

    meters_reset();
    if (player_play(s_tracks[idx].path) != ESP_OK) {
        ESP_LOGE(TAG, "player_play failed for %s", s_tracks[idx].path);
    }
    refresh_browser();
}

/* used by the serial console: takes the LVGL lock itself, so it must not be
   called from a key handler (those already hold it) */
void ui_play_track(int idx)
{
    board_lvgl_lock();
    play_index(idx);
    board_lvgl_unlock();
}

/* v0.8: called by the player task when a track finishes naturally. Runs in
 * player-task context (no LVGL lock held), so we take the lock here. */
static void on_track_end(void)
{
    ESP_LOGW(TAG, "track end: cur=%d mode=%s auto=%d favonly=%d n=%d",
             s_current, s_play_mode == PM_SHUFFLE ? "SHUF" : "SEQ",
             (int)s_auto_next, (int)s_fav_only, s_track_n);
    if (!s_auto_next || s_track_n <= 0) {
        ESP_LOGW(TAG, "track end: auto-next disabled or no tracks -> STOP");
        return;
    }
    int nxt = next_track_index(s_current);
    ESP_LOGW(TAG, "track end: next=%d", nxt);
    if (nxt < 0) {
        return;
    }
    board_lvgl_lock();
    play_index(nxt);
    board_lvgl_unlock();
}

int ui_track_count(void)
{
    return s_track_n;
}

const char *ui_track_name(int idx)
{
    return (idx >= 0 && idx < s_track_n) ? s_tracks[idx].name : "";
}

const char *ui_track_path(int idx)
{
    return (idx >= 0 && idx < s_track_n) ? s_tracks[idx].path : "";
}

int ui_current_track(void)
{
    return s_current;
}

void ui_goto_player(void)
{
    board_lvgl_lock();
    s_page = 0;
    lv_screen_load(s_scr_player);
    refresh_browser();
    board_lvgl_unlock();
}

void ui_next_page(void)
{
    board_lvgl_lock();
    ui_show_page(s_page + 1);
    board_lvgl_unlock();
}

void ui_next_skin(void)
{
    board_lvgl_lock();
    apply_skin(s_skin + 1);
    board_lvgl_unlock();
}

void ui_toast(const char *msg)
{
    board_lvgl_lock();
    lv_label_set_text(s_lbl_toast, msg);
    lv_obj_remove_flag(s_lbl_toast, LV_OBJ_FLAG_HIDDEN);
    s_toast_until = lv_tick_get() + 1600;
    board_lvgl_unlock();
}

/* ---------------------------------------------------------------- input */
void ui_handle_key(key_code_t code, char ch)
{
    ESP_LOGI(TAG, "key code=%d ch=%d ('%c')", (int)code, (int)ch, ch ? ch : '.');
    board_lvgl_lock();

    lv_obj_t *act = lv_screen_active();

    /* v0.8: Fn + arrows -> skin / page shortcuts (work on every page) */
    if (code == KEY_FN_UP) {
        apply_skin(s_skin + 1);
        board_lvgl_unlock();
        return;
    }
    if (code == KEY_FN_DOWN) {
        apply_skin(s_skin + 3);   /* -1 wrapped by apply_skin's &3 */
        board_lvgl_unlock();
        return;
    }
    if (code == KEY_FN_LEFT) {
        ui_show_page(s_page - 1);
        board_lvgl_unlock();
        return;
    }
    if (code == KEY_FN_RIGHT) {
        ui_show_page(s_page + 1);
        board_lvgl_unlock();
        return;
    }

    if (code == KEY_TAB) {
        ui_show_page(s_page + 1);
        board_lvgl_unlock();
        return;
    }

    /* v0.10: global playback-mode / favorite shortcuts on every page except
     * the library (which keeps its own set acting on the highlighted row). */
    if (act != s_scr_browser && code == KEY_CHAR) {
        if (ch == 'm' || ch == 'M') {
            s_play_mode = (s_play_mode == PM_SEQUENTIAL) ? PM_SHUFFLE : PM_SEQUENTIAL;
            if (s_play_mode == PM_SHUFFLE) {
                shuffle_rebuild();
            }
            ui_toast(s_play_mode == PM_SEQUENTIAL ? "MODE SEQUENTIAL" : "MODE SHUFFLE");
            board_lvgl_unlock();
            return;
        } else if (ch == 't' || ch == 'T') {
            s_fav_only = !s_fav_only;
            ui_toast(s_fav_only ? "FAVORITES ONLY" : "ALL TRACKS");
            board_lvgl_unlock();
            return;
        } else if ((ch == 'f' || ch == 'F') && s_current >= 0) {
            fav_set(s_current, !fav_get(s_current));
            fav_save();
            ui_toast(fav_get(s_current) ? "FAV ADDED" : "FAV REMOVED");
            board_lvgl_unlock();
            return;
        }
    }

    /* ESC on any info page just goes back, it must not stop the song.
     * The soundfont page handles ESC itself: while an external bank is
     * loaded, the first ESC returns to the built-in flash bank and only the
     * second one leaves the page. */
    if (code == KEY_ESC && (act == s_scr_info || act == s_scr_sysex || act == s_scr_browser ||
                            act == s_scr_reset || act == s_scr_fx)) {
        ui_show_page(0);
        board_lvgl_unlock();
        return;
    }

    if (act == s_scr_reset) {
        if (code == KEY_UP) {
            s_rst_sel = (s_rst_sel + RST_N - 1) % RST_N;
        } else if (code == KEY_DOWN) {
            s_rst_sel = (s_rst_sel + 1) % RST_N;
        } else if (code == KEY_ENTER || (code == KEY_CHAR && ch >= '1' && ch <= '3')) {
            /* v0.10: ENT toggles. If the mode is on -> send OFF, else send ON.
             * Number keys 1/2/3 select + apply the same toggle. */
            if (code == KEY_CHAR) {
                s_rst_sel = ch - '1';
            }
            uint8_t bit = (uint8_t)(1 << s_rst_sel);
            bool is_on = (synth_mode_bits() & bit) != 0;
            char msg[24];
            if (is_on) {
                synth_send_reset_off((uint8_t)s_rst_sel);
                snprintf(msg, sizeof(msg), "%s OFF", s_rst_sel == 0 ? "GM" : s_rst_sel == 1 ? "GS" : "XG");
            } else {
                synth_send_reset((uint8_t)s_rst_sel);
                snprintf(msg, sizeof(msg), "%s ON", s_rst_sel == 0 ? "GM" : s_rst_sel == 1 ? "GS" : "XG");
            }
            ui_toast(msg);
        }
        refresh_reset_page();
        board_lvgl_unlock();
        return;
    }

    if (act == s_scr_fx) {
        char m[32];
        if (code == KEY_UP) {
            s_fx_sel = (s_fx_sel + FX_N - 1) % FX_N;
        } else if (code == KEY_DOWN) {
            s_fx_sel = (s_fx_sel + 1) % FX_N;
        } else if (code == KEY_ENTER) {
            if (s_fx_sel < 6) {
                bool cur = synth_fx_get((uint8_t)s_fx_sel);
                bool ok = synth_fx_set((uint8_t)s_fx_sel, !cur);
                ui_toast(ok ? (!cur ? "FX ON" : "FX OFF") : "NO RAM");
            } else {
                player_set_speed(100);
                ui_toast("SPEED 1.00x");
            }
        } else if (code == KEY_LEFT || code == KEY_RIGHT) {
            int dir = (code == KEY_RIGHT) ? 1 : -1;
            if (s_fx_sel < 6) {
                uint8_t wet = synth_fx_wet_get((uint8_t)s_fx_sel);
                int nw = (int)wet + dir * 5;
                if (nw < 0) nw = 0;
                if (nw > 100) nw = 100;
                synth_fx_wet_set((uint8_t)s_fx_sel, (uint8_t)nw);
                snprintf(m, sizeof(m), "%s WET %d%%", s_fx_names[s_fx_sel], nw);
                ui_toast(m);
            } else {
                uint16_t v = player_get_speed();
                int nv = (int)v + dir * 25;
                if (nv < 50) nv = 50;
                if (nv > 200) nv = 200;
                player_set_speed((uint16_t)nv);
                snprintf(m, sizeof(m), "SPEED %u.%02ux", (unsigned)nv / 100, (unsigned)nv % 100);
                ui_toast(m);
            }
        }
        refresh_fx_page();
        board_lvgl_unlock();
        return;
    }

    /* v0.10: external soundfont picker */
    if (act == s_scr_bank) {
        if (code == KEY_UP) {
            if (s_bank_sel > 0) {
                s_bank_sel--;
            }
            if (s_bank_sel < s_bank_scroll) {
                s_bank_scroll = s_bank_sel;
            }
        } else if (code == KEY_DOWN) {
            if (s_bank_sel < s_bank_n - 1) {
                s_bank_sel++;
            }
            if (s_bank_sel >= s_bank_scroll + BANK_ROWS) {
                s_bank_scroll = s_bank_sel - BANK_ROWS + 1;
            }
        } else if (code == KEY_ENTER) {
            bank_page_load();
        } else if (code == KEY_ESC && ext_sf2_active()) {
            /* ESC goes back to the built-in flash bank while an external
             * one is loaded; a second ESC leaves the page */
            player_stop();
            synth_kill_all_voices();
            ext_sf2_deselect();
            if (bank_resume() != ESP_OK) {
                ui_toast("BUILT-IN FAILED");
            } else {
                ui_toast("BUILT-IN BANK");
            }
            refresh_bank_page();
        } else if (code == KEY_ESC) {
            ui_show_page(0);
        }
        refresh_bank_page();
        board_lvgl_unlock();
        return;
    }

    if (code == KEY_CHAR && (ch == 'i' || ch == 'I') && act == s_scr_player) {
        char msg[40];
        const char *bn = bank_name();
        snprintf(msg, sizeof(msg), "%.12s  %d TRK", bn ? bn : "?", s_track_n);
        ui_toast(msg);
        board_lvgl_unlock();
        return;
    }

    if (act == s_scr_browser) {
        if (code == KEY_UP && s_sel > 0) {
            s_sel--;
            refresh_browser();
        } else if (code == KEY_DOWN && s_sel < s_track_n - 1) {
            s_sel++;
            refresh_browser();
        } else if (code == KEY_CHAR && (ch == 'f' || ch == 'F')) {
            /* toggle favorite on the selected track */
            fav_set(s_sel, !fav_get(s_sel));
            fav_save();
            ui_toast(fav_get(s_sel) ? "FAV ADDED" : "FAV REMOVED");
            refresh_browser();
        } else if (code == KEY_CHAR && (ch == 'm' || ch == 'M')) {
            /* toggle sequential / shuffle */
            s_play_mode = (s_play_mode == PM_SEQUENTIAL) ? PM_SHUFFLE : PM_SEQUENTIAL;
            if (s_play_mode == PM_SHUFFLE) {
                shuffle_rebuild();
            }
            ui_toast(s_play_mode == PM_SEQUENTIAL ? "MODE SEQUENTIAL" : "MODE SHUFFLE");
            refresh_browser();
        } else if (code == KEY_CHAR && (ch == 't' || ch == 'T')) {
            /* toggle favorites-only filter */
            s_fav_only = !s_fav_only;
            ui_toast(s_fav_only ? "FAVORITES ONLY" : "ALL TRACKS");
            refresh_browser();
        } else if (code == KEY_ENTER) {
            /* record the play cursor so auto-next continues in order */
            s_play_pos = s_sel;
            play_index(s_sel);
            ui_show_page(0);
        } else if (code == KEY_ESC || code == KEY_BACKSPACE) {
            ui_show_page(0);
        }
        board_lvgl_unlock();
        return;
    }

    switch (code) {
        case KEY_SPACE:
        case KEY_ENTER:
            player_toggle_pause();
            break;
        case KEY_ESC:
        case KEY_BACKSPACE:
            player_stop();
            break;
        case KEY_UP:
            audio_set_volume((uint8_t)(audio_get_volume() < 95 ? audio_get_volume() + 5 : 100));
            break;
        case KEY_DOWN:
            audio_set_volume((uint8_t)(audio_get_volume() > 5 ? audio_get_volume() - 5 : 0));
            break;
        case KEY_LEFT:
            if (s_track_n) {
                play_index((s_current <= 0) ? s_track_n - 1 : s_current - 1);
            }
            break;
        case KEY_RIGHT:
            if (s_track_n) {
                play_index((s_current + 1) % s_track_n);
            }
            break;
        default:
            break;
    }
    board_lvgl_unlock();
}

esp_err_t ui_init(void)
{
    board_lvgl_lock();

    fav_load();          /* v0.8: restore favorites from NVS */
    player_set_end_callback(on_track_end);   /* v0.8: auto-next on natural end */

    build_player_screen();
    build_browser_screen();
    build_info_screen();
    build_sysex_screen();
    build_reset_screen();
    build_fx_screen();
    build_bank_screen();

    {
        lv_mem_monitor_t m0;
        lv_mem_monitor(&m0);
        ESP_LOGI(TAG, "lvgl after build: used=%u free=%u (%u%%) frag=%u%% big=%u",
                 (unsigned)(m0.total_size - m0.free_size), (unsigned)m0.free_size,
                 (unsigned)m0.used_pct, (unsigned)m0.frag_pct,
                 (unsigned)m0.free_biggest_size);
    }

    scan_tracks();
    s_sel = 0;
    refresh_browser();

    /* bank banner */
    if (s_lbl_title) {
        lv_label_set_text(s_lbl_title, s_track_n ? "SELECT A TRACK" : "NO MIDI FILES");
    }

    lv_screen_load(s_scr_player);
    apply_skin(0);
    s_toast_until = 0;
    lv_obj_add_flag(s_lbl_toast, LV_OBJ_FLAG_HIDDEN);
    s_tick = lv_timer_create(tick_cb, 40, NULL);

    board_lvgl_unlock();

    lv_mem_monitor_t mon;
    lv_mem_monitor(&mon);
    ESP_LOGI(TAG, "ui ready, heap=%u lvgl used=%u (%u%%) frag=%u%% free_big=%u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)mon.total_size - mon.free_size, (unsigned)mon.used_pct,
             (unsigned)mon.frag_pct, (unsigned)mon.free_biggest_size);

    /* boot into a silent STOP state: the first track is pre-selected but only
       starts when SPACE / ENTER is pressed (pressing play on boot was never
       wanted, and it made the player look broken on power-up) */
    board_lvgl_lock();
    if (s_track_n > 0) {
        s_sel = 0;
        lv_label_set_text(s_lbl_title, s_tracks[0].name);
        lv_label_set_text(s_lbl_time, "00:00");
        lv_label_set_text(s_lbl_bpm, "-- BPM");
        lv_bar_set_value(s_progress, 0, LV_ANIM_OFF);
    }
    board_lvgl_unlock();
    ESP_LOGI(TAG, "boot: idle, %d track(s) queued", s_track_n);
    return ESP_OK;
}

