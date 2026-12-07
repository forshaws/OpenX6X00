/*
 *  SPDX-License-Identifier: LGPL-2.1-or-later
 *
 *  Georgie Boy: the radio's state on the LCD of a CB radio. Three flat bars of segments (S, RF power, and the ALC where the
 *  CB set has its microphone gain), the channel in two slanted seven-segment digits, the band letter and the region in
 *  fourteen segments, the frequency and the supply on a fourteen-segment line, the mode and the indicators round them.
 *  The backlight is one of seven colours. Under the display a line of power, callsign and time; while the scanner runs
 *  a scope of its channels (a bar each, the level it heard there, fading, the one being looked at marked).
 *
 *  What goes with it: the VFO knob steps the channels of the chosen band (A to F: the export grids of cb.c and the
 *  national plan between them), the MFK's press goes round band, colour, clarifier and ASC; FM on the national 27 MHz
 *  plan puts the IF 10 kHz down (the base's IF shift) for the receiver's NFM, back when the mode or the channels
 *  go; ASC sets the receiver's squelch from the noise it hears.
 *
 *  Layout in the units of the mock-up (760 x 252), stretched to the screen. Drawn again only when the state changes.
 */

#include "georgie_panel.h"

#include "board.h"
#include "cb.h"
#include "cfg/cfg_api.h"
#include "clock.h"
#include "dialog_cb.h"
#include "gui_styles.h"
#include "main_call.h"
#include "msg_box.h"
#include "radio.h"
#include "radio_types.h"
#include "scan.h"
#include "screen_main.h"
#include "smeter.h"
#include "theme.h"
#include "tx_meters.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ---- the geometry ---- */
#define UNITS_W   760.0f
#define UNITS_H   252.0f
#define LCD_H     296            /* px: the display's height on the screen, the rest below it */
#define METER_N   28             /* segments in a bar */
#define SCOPE_MAX 120            /* bars of the scope at most (more channels share them) */

/* ---- what the receiver does (calibrate on the bench: ponytail) ---- */
#define IF_SHIFT_NFM  (-10000)   /* Hz: the IF shift of FM on the national plan */
#define ASC_DB_LO     (-121.0f)  /* the S-meter's dB at squelch 0 ... */
#define ASC_DB_HI     (-33.0f)   /* ... and at BOARD_SQL_MAX: a straight line, a guess until measured */
#define ASC_MARGIN_AM 8.0f       /* dB over the noise: the squelch opens above it */
#define ASC_MARGIN_FM 6.0f
#define ASC_CREEP_DB  0.01f      /* the noise level let up every 100 ms while a signal holds it */

enum { GM_NORMAL, GM_BAND, GM_COLOR, GM_CLAR, GM_ASC, GM_STATES };
enum { GF_TX = 1, GF_LOCK = 2, GF_SPLIT = 4, GF_VFOB = 8, GF_SCAN = 16, GF_IFSHIFT = 32, GF_ASC = 64 };
enum { GI_NB, GI_NR, GI_DNF, GI_VOX, GI_ATU, GI_ATT };

typedef struct {
    int32_t  fa;
    int8_t   mode, ch, band, color, mfk, plan;
    uint8_t  flags;
    uint8_t  ind;               /* 1 << I_ */
    uint8_t  sbars, pbars, mbars;
    int16_t  clar;              /* the RIT, Hz */
    int16_t  pwr10, volts10, minute;
    int16_t  scope_n, scope_cur;
    uint8_t  scope[SCOPE_MAX];  /* 0..40 */
    char     call[16];
} gb_state_t;

static lv_obj_t    *panel;
static lv_timer_t  *timer;
static gb_state_t   shown;
static lv_draw_ctx_t *ctx;
static lv_coord_t   ox, oy;
static float        sx = 1, sy = 1;

static int      gb_mfk = GM_NORMAL;
static float    lvl[SCAN_MAX];  /* the scope's levels, 0..1 */
static bool     if_on;          /* the IF shift is ours */
static int32_t  if_saved;
static bool     asc_active;
static int32_t  asc_saved;
static float    asc_floor = NAN;

/* ---- colours ---- */
static uint32_t glass_hex(void) {
    return theme_georgie_glass(cfg_gb_color ? param_i_get(cfg_gb_color) : 0);
}

int georgie_color(void) {
    return cfg_gb_color ? param_i_get(cfg_gb_color) : 0;
}

#define INK_HEX 0x1a1206

static lv_color_t ink(void) {
    return lv_color_hex(INK_HEX);
}

static lv_color_t ghost(void) {
    return lv_color_mix(ink(), lv_color_hex(theme_georgie_glass(shown.color)), 30);
}

/* The unlit segments of the fourteen-segment cells: fainter than the others, or the line reads as a tangle */
static lv_color_t faint(void) {
    return lv_color_mix(ink(), lv_color_hex(theme_georgie_glass(shown.color)), 12);
}

static lv_color_t tone(bool lit) {
    return lit ? ink() : ghost();
}

/* ---- primitives, in units ---- */
static lv_coord_t UX(float v) {
    return lroundf(v * sx);
}

static lv_coord_t UY(float v) {
    return lroundf(v * sy);
}

static const lv_font_t *font_for(float units) {
    static const struct { int n; const lv_font_t *f; } fonts[] = {
        {14, &sony_14}, {16, &sony_16}, {18, &sony_18}, {20, &sony_20}, {22, &sony_22}, {24, &sony_24}, {26, &sony_26},
        {28, &sony_28}, {30, &sony_30}, {32, &sony_32}, {34, &sony_34}, {36, &sony_36}, {38, &sony_38}, {40, &sony_40},
        {42, &sony_42}, {44, &sony_44},
    };
    int want = (int)lroundf(units * sx), best = 0;

    for (size_t i = 0; i < sizeof(fonts) / sizeof(fonts[0]); i++)
        if (abs(fonts[i].n - want) < abs(fonts[best].n - want)) best = (int)i;
    return fonts[best].f;
}

/* Text with its left edge (align 0), middle (1) or right edge (2) at x and its baseline at y */
static void text(float x, float y, const char *s, bool lit, float size, int align) {
    lv_draw_label_dsc_t dsc;
    lv_point_t          sz;
    const lv_font_t    *font = font_for(size);

    lv_draw_label_dsc_init(&dsc);
    dsc.font  = font;
    dsc.color = tone(lit);
    lv_txt_get_size(&sz, s, font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    lv_area_t a;
    a.x1 = ox + UX(x) - (align == 1 ? sz.x / 2 : align == 2 ? sz.x : 0);
    a.y1 = oy + UY(y) - (font->line_height - font->base_line);
    a.x2 = a.x1 + sz.x;
    a.y2 = a.y1 + sz.y;
    lv_draw_label(ctx, &dsc, &a, s, NULL);
}

static void rectu(float x1, float y1, float x2, float y2, lv_color_t c) {
    lv_draw_rect_dsc_t dsc;

    lv_draw_rect_dsc_init(&dsc);
    dsc.bg_color = c;
    lv_area_t a = {ox + UX(x1), oy + UY(y1), ox + UX(x2) - 1, oy + UY(y2) - 1};
    lv_draw_rect(ctx, &dsc, &a);
}

static void ringu(float x1, float y1, float x2, float y2, float r, lv_color_t c) {
    lv_draw_rect_dsc_t dsc;

    lv_draw_rect_dsc_init(&dsc);
    dsc.bg_opa       = LV_OPA_TRANSP;
    dsc.border_color = c;
    dsc.border_width = 2;
    dsc.radius       = UY(r);
    lv_area_t a = {ox + UX(x1), oy + UY(y1), ox + UX(x2), oy + UY(y2)};
    lv_draw_rect(ctx, &dsc, &a);
}

/* A segment of width w (px) from (x1, y1) to (x2, y2) (units) */
static void seg(float x1, float y1, float x2, float y2, int w, lv_color_t c) {
    lv_draw_line_dsc_t dsc;

    lv_draw_line_dsc_init(&dsc);
    dsc.color = c;
    dsc.width = w;
    lv_point_t p1 = {ox + UX(x1), oy + UY(y1)}, p2 = {ox + UX(x2), oy + UY(y2)};
    lv_draw_line(ctx, &dsc, &p1, &p2);
}

static void polyu(const float (*p)[2], int n, lv_color_t c) {
    lv_draw_rect_dsc_t dsc;
    lv_point_t         q[8];

    lv_draw_rect_dsc_init(&dsc);
    dsc.bg_color = c;
    for (int i = 0; i < n; i++) q[i] = (lv_point_t){ox + UX(p[i][0]), oy + UY(p[i][1])};
    lv_draw_polygon(ctx, &dsc, q, (uint16_t)n);
}

/* ---- seven segments: the channel, slanted ---- */
#define SKEW 0.1405f      /* tan 8 degrees: the top leans right */

static void hseg(float x, float y, float s, float x1, float x2, float yc, float t, lv_color_t c) {
    float u[6][2] = {{x1, yc}, {x1 + t / 2, yc - t / 2}, {x2 - t / 2, yc - t / 2}, {x2, yc}, {x2 - t / 2, yc + t / 2},
                     {x1 + t / 2, yc + t / 2}};

    for (int i = 0; i < 6; i++) {
        float px = u[i][0] * s, py = u[i][1] * s;

        u[i][0] = x + px - SKEW * py;
        u[i][1] = y + py;
    }
    polyu(u, 6, c);
}

static void vseg(float x, float y, float s, float y1, float y2, float xc, float t, lv_color_t c) {
    float u[6][2] = {{xc, y1}, {xc + t / 2, y1 + t / 2}, {xc + t / 2, y2 - t / 2}, {xc, y2}, {xc - t / 2, y2 - t / 2},
                     {xc - t / 2, y1 + t / 2}};

    for (int i = 0; i < 6; i++) {
        float px = u[i][0] * s, py = u[i][1] * s;

        u[i][0] = x + px - SKEW * py;
        u[i][1] = y + py;
    }
    polyu(u, 6, c);
}

/* A digit at (x, y) units, a to g as bits 0 to 6; blank is -1, a dash is the middle bar alone */
static void digit7(float x, float y, int bits) {
    static const uint8_t seven[10] = {0x3f, 0x06, 0x5b, 0x4f, 0x66, 0x6d, 0x7d, 0x07, 0x7f, 0x6f};
    const float          s = 1.5f;
    int                  m = bits >= 0 && bits <= 9 ? seven[bits] : bits == -2 ? 0x40 : 0;

    hseg(x, y, s, 4, 36, 3.5f, 7, tone(m & 1));
    vseg(x, y, s, 4.5f, 31, 36.5f, 7, tone(m & 2));
    vseg(x, y, s, 39, 65.5f, 36.5f, 7, tone(m & 4));
    hseg(x, y, s, 4, 36, 66.5f, 7, tone(m & 8));
    vseg(x, y, s, 39, 65.5f, 3.5f, 7, tone(m & 16));
    vseg(x, y, s, 4.5f, 31, 3.5f, 7, tone(m & 32));
    hseg(x, y, s, 4, 36, 35, 7, tone(m & 64));
}

/* ---- fourteen segments: the region, the band and the frequency line ---- */
enum { GS_A, GS_B, GS_C, GS_D, GS_E, GS_F, GS_G1, GS_G2, GS_H, GS_I, GS_J, GS_K, GS_L, GS_M, GS_COUNT };
static const float seg_pts[GS_COUNT][4] = {
    {1.5f, 1, 8.5f, 1},    {9, 1.5f, 9, 8.5f},    {9, 9.5f, 9, 16.5f},   {1.5f, 17, 8.5f, 17},
    {1, 9.5f, 1, 16.5f},   {1, 1.5f, 1, 8.5f},    {1.5f, 9, 4.6f, 9},    {5.4f, 9, 8.5f, 9},
    {1.8f, 1.8f, 4.4f, 7.8f}, {5, 1.8f, 5, 8.2f}, {8.2f, 1.8f, 5.6f, 7.8f}, {1.8f, 16.2f, 4.4f, 10.2f},
    {5, 9.8f, 5, 16.2f},   {8.2f, 16.2f, 5.6f, 10.2f},
};

#define BIT14(n) (1u << (n))
static uint16_t glyph14(char c) {
    switch (c) {
        case '0': return BIT14(GS_A) | BIT14(GS_B) | BIT14(GS_C) | BIT14(GS_D) | BIT14(GS_E) | BIT14(GS_F) | BIT14(GS_J) | BIT14(GS_K);
        case '1': return BIT14(GS_B) | BIT14(GS_C);
        case '2': return BIT14(GS_A) | BIT14(GS_B) | BIT14(GS_G1) | BIT14(GS_G2) | BIT14(GS_E) | BIT14(GS_D);
        case '3': return BIT14(GS_A) | BIT14(GS_B) | BIT14(GS_C) | BIT14(GS_D) | BIT14(GS_G2);
        case '4': return BIT14(GS_F) | BIT14(GS_G1) | BIT14(GS_G2) | BIT14(GS_B) | BIT14(GS_C);
        case '5': return BIT14(GS_A) | BIT14(GS_F) | BIT14(GS_G1) | BIT14(GS_G2) | BIT14(GS_C) | BIT14(GS_D);
        case '6': return BIT14(GS_A) | BIT14(GS_F) | BIT14(GS_E) | BIT14(GS_D) | BIT14(GS_C) | BIT14(GS_G1) | BIT14(GS_G2);
        case '7': return BIT14(GS_A) | BIT14(GS_B) | BIT14(GS_C);
        case '8': return BIT14(GS_A) | BIT14(GS_B) | BIT14(GS_C) | BIT14(GS_D) | BIT14(GS_E) | BIT14(GS_F) | BIT14(GS_G1) | BIT14(GS_G2);
        case '9': return BIT14(GS_A) | BIT14(GS_B) | BIT14(GS_C) | BIT14(GS_D) | BIT14(GS_F) | BIT14(GS_G1) | BIT14(GS_G2);
        case 'A': return BIT14(GS_A) | BIT14(GS_B) | BIT14(GS_C) | BIT14(GS_E) | BIT14(GS_F) | BIT14(GS_G1) | BIT14(GS_G2);
        case 'B': return BIT14(GS_A) | BIT14(GS_B) | BIT14(GS_C) | BIT14(GS_D) | BIT14(GS_I) | BIT14(GS_L) | BIT14(GS_G2);
        case 'C': return BIT14(GS_A) | BIT14(GS_F) | BIT14(GS_E) | BIT14(GS_D);
        case 'D': return BIT14(GS_A) | BIT14(GS_D) | BIT14(GS_I) | BIT14(GS_L) | BIT14(GS_B) | BIT14(GS_C);
        case 'E': return BIT14(GS_A) | BIT14(GS_F) | BIT14(GS_E) | BIT14(GS_D) | BIT14(GS_G1);
        case 'F': return BIT14(GS_A) | BIT14(GS_F) | BIT14(GS_E) | BIT14(GS_G1) | BIT14(GS_G2);
        case 'H': return BIT14(GS_E) | BIT14(GS_F) | BIT14(GS_B) | BIT14(GS_C) | BIT14(GS_G1) | BIT14(GS_G2);
        case 'K': return BIT14(GS_F) | BIT14(GS_E) | BIT14(GS_G1) | BIT14(GS_J) | BIT14(GS_M);
        case 'M': return BIT14(GS_E) | BIT14(GS_F) | BIT14(GS_B) | BIT14(GS_C) | BIT14(GS_H) | BIT14(GS_J);
        case 'U': return BIT14(GS_F) | BIT14(GS_E) | BIT14(GS_D) | BIT14(GS_C) | BIT14(GS_B);
        case 'V': return BIT14(GS_F) | BIT14(GS_E) | BIT14(GS_K) | BIT14(GS_J);
        case 'Z': return BIT14(GS_A) | BIT14(GS_D) | BIT14(GS_J) | BIT14(GS_K);
        case 'G': return BIT14(GS_A) | BIT14(GS_F) | BIT14(GS_E) | BIT14(GS_D) | BIT14(GS_C) | BIT14(GS_G2);
        case 'L': return BIT14(GS_F) | BIT14(GS_E) | BIT14(GS_D);
        case 'N': return BIT14(GS_E) | BIT14(GS_F) | BIT14(GS_B) | BIT14(GS_C) | BIT14(GS_H) | BIT14(GS_M);
        case 'O': return BIT14(GS_A) | BIT14(GS_B) | BIT14(GS_C) | BIT14(GS_D) | BIT14(GS_E) | BIT14(GS_F);
        case 'P': return BIT14(GS_A) | BIT14(GS_B) | BIT14(GS_F) | BIT14(GS_E) | BIT14(GS_G1) | BIT14(GS_G2);
        case 'S': return BIT14(GS_A) | BIT14(GS_F) | BIT14(GS_G1) | BIT14(GS_G2) | BIT14(GS_C) | BIT14(GS_D);
        case '+': return BIT14(GS_G1) | BIT14(GS_G2) | BIT14(GS_I) | BIT14(GS_L);
        case '-': return BIT14(GS_G1) | BIT14(GS_G2);
        default:  return 0;
    }
}

/* A string of cells s units wide each (12 s apart), the left top at (x, y) units; a point takes no cell of its own, it
 * joins the cell before. Unlit segments faint. */
static void text14(float x, float y, const char *str, float s, int w) {
    float px = x, prev = x;

    for (const char *p = str; *p; p++) {
        char c = *p;

        if (c == '.') {
            rectu(prev + 10.2f * s, y + 16.2f * s, prev + 10.2f * s + 2 * s, y + 16.2f * s + 2 * s, ink());
            continue;
        }
        if (c >= 'a' && c <= 'z') c -= 'a' - 'A';
        uint16_t m = glyph14(c);

        for (int k = 0; k < GS_COUNT; k++)
            seg(px + seg_pts[k][0] * s, y + seg_pts[k][1] * s, px + seg_pts[k][2] * s, y + seg_pts[k][3] * s, w,
                (m & BIT14(k)) ? ink() : faint());
        rectu(px + 10.2f * s, y + 16.2f * s, px + 10.2f * s + 2 * s, y + 16.2f * s + 2 * s, faint());
        prev = px;
        px += 12 * s;
    }
}

/* ---- the plan, the band, the channel ---- */
static int home_plan(void) {
    return dialog_cb_plan();
}

/* The export letters as the sets have them: D the standard 40 (26.965 to 27.405 MHz), each letter 450 kHz from the next,
 * A 25.615, B 26.065, C 26.515, E 27.415, F 27.865 MHz at the first channel. The seventh is the national plan (the
 * home plan of the CB app: UK 27/81, CEPT, ...), shown as N */
#define BANDS 7
#define BAND_NATIONAL 6
static const char band_letter[BANDS + 1] = "ABCDEFN";

static int band_plan(int band) {
    return band == BAND_NATIONAL ? home_plan() : CB_PLAN_CEPT;
}

static int32_t band_shift(int band) {
    return band == BAND_NATIONAL ? 0 : (band - 3) * 450000;
}

static int32_t band_base(int band, int ch) {
    int32_t f = cb_freq(band_plan(band), ch);

    return f ? f + band_shift(band) : 0;
}

static int band_channel(int band, int32_t hz) {
    return cb_channel_at(band_plan(band), hz - band_shift(band));
}

static const char *region_label(void) {
    switch (home_plan()) {
        case CB_PLAN_DE: return "DE";
        case CB_PLAN_UK: return "UK";
        case CB_PLAN_US: return "US";
        case CB_PLAN_AU: return "AU";
        case CB_PLAN_PL: return "PL";
        default:         return "EU";
    }
}

/* ---- the radio's state ---- */
static bool mode_ssb(int m) {
    return m == radio_mode_usb || m == radio_mode_lsb;
}

static bool mode_fm(int m) {
    return m == radio_mode_nfm || m == radio_mode_wfm;
}

static int s_bars(float db) {
    int n = db < S1 ? 0 : db <= S9 ? 1 + (int)((db - S1) * 19 / (S9 - S1)) : 20 + (int)((db - S9) * 8 / 30.0f + 0.5f);

    return LV_CLAMP(0, n, METER_N);
}

static void scope_read(gb_state_t *st) {
    int cnt = scan_count();

    st->scope_cur = -1;
    if (scan_state() == SCAN_STOPPED || cnt <= 0) return;
    int n = cnt < SCOPE_MAX ? cnt : SCOPE_MAX;
    int c = scan_current();

    st->scope_n = (int16_t)n;
    if (c >= 0 && c < cnt) {
        float v = LV_CLAMP(0, (meter_get_db() - (-121.0f)) / 90.0f, 1);

        if (v > lvl[c]) lvl[c] = v;
        st->scope_cur = (int16_t)((long)c * n / cnt);
    }
    for (int j = 0; j < n; j++) {
        int a = (int)((long)j * cnt / n), b = (int)((long)(j + 1) * cnt / n);
        float top = 0;

        if (b <= a) b = a + 1;
        for (int i = a; i < b && i < cnt; i++) {
            if (lvl[i] > top) top = lvl[i];
            lvl[i] *= 0.93f;     /* the next look at it, fainter */
        }
        st->scope[j] = (uint8_t)lroundf(top * 40);
    }
}

static void read_state(gb_state_t *st) {
    bool tx = radio_get_state() == RADIO_TX;

    memset(st, 0, sizeof(*st));
    st->fa    = cparam_i_get(cfg_fg_freq);
    st->mode  = cparam_i_get(cfg_cur_mode);
    st->band  = param_i_get(cfg_gb_band);
    st->color = param_i_get(cfg_gb_color);
    st->mfk   = gb_mfk;
    st->plan  = home_plan();
    st->ch    = band_channel(st->band, st->fa);
    st->clar  = (int16_t)param_i_get(cfg_rit);
    st->flags = (tx ? GF_TX : 0) | (main_screen_freq_locked() ? GF_LOCK : 0) | (param_i_get(cfg_band_split) ? GF_SPLIT : 0) |
                (param_i_get(cfg_band_current_vfo) == RADIO_VFO_B ? GF_VFOB : 0) |
                (scan_state() != SCAN_STOPPED ? GF_SCAN : 0) | (if_on ? GF_IFSHIFT : 0) |
                (param_i_get(cfg_gb_asc) ? GF_ASC : 0);
    st->ind   = (param_i_get(cfg_nb) ? 1 << GI_NB : 0) | (param_i_get(cfg_nr) ? 1 << GI_NR : 0) |
                (param_i_get(cfg_dnf) ? 1 << GI_DNF : 0) | (param_i_get(cfg_vox_on) ? 1 << GI_VOX : 0) |
                (param_i_get(cfg_atu_enabled) ? 1 << GI_ATU : 0) | (cparam_i_get(cfg_cur_att) ? 1 << GI_ATT : 0);

    float pwr = 0, swr = 1, ext, bat;
    uint8_t cap;
    bool charge, greyed = false;
    time_t now = time(NULL);
    struct tm t;

    if (tx) {
        tx_info_get(&pwr, &swr);
        st->pbars = LV_CLAMP(0, (int)(pwr * METER_N / 10 + 0.5f), METER_N);                     /* 0..10 W */
        st->mbars = LV_CLAMP(0, (int)(tx_info_get_alc(&greyed) * METER_N / 10 + 0.5f), METER_N); /* ALC 0..10 */
    } else {
        st->sbars = (uint8_t)s_bars(meter_get_db());
    }
    clock_power_get(&ext, &bat, &cap, &charge);
    gmtime_r(&now, &t);
    st->pwr10   = (int16_t)((tx ? pwr : param_f_get(cfg_pwr)) * 10 + 0.5f);
    st->volts10 = (int16_t)((ext >= 3.0f ? ext : bat) * 10 + 0.5f);
    st->minute  = (int16_t)(t.tm_hour * 60 + t.tm_min);
    snprintf(st->call, sizeof(st->call), "%s", main_call());
    scope_read(st);
}

/* ---- the display ---- */
static void draw_lcd(const gb_state_t *st) {
    bool tx = st->flags & GF_TX;
    int  m = st->mode;
    char s[48];

    /* the top row */
    text(44, 66, "TX", tx, 36, 0);
    /* the note: a head, a stem and a flag, always on the glass */
    {
        lv_color_t c = tone(true);

        rectu(160, 57, 168, 63, c);
        seg(167.5f, 60, 167.5f, 44, 2, c);
        seg(167.5f, 44, 172, 50, 2, c);
    }
    text(206, 53, "BP", st->ind & 1 << GI_DNF, 15, 0);
    text(244, 53, "IF-10", st->flags & GF_IFSHIFT, 13, 0);
    {
        bool       asc = st->flags & GF_ASC;
        lv_color_t c   = tone(asc);

        ringu(304, 40, 348, 66, 13, c);
        text(326, 59, "ASC", asc, 15, 1);
    }
    text(362, 58, "AM", m == radio_mode_am || m == radio_mode_sam, 19, 0);
    text(396, 58, "FM", mode_fm(m), 19, 0);
    text(430, 58, "USB", m == radio_mode_usb, 19, 0);
    text(470, 58, "LSB", m == radio_mode_lsb, 19, 0);
    text(364, 80, "ANL NB", st->ind & 1 << GI_NB, 15, 0);
    text(366, 100, "HI-CUT", st->ind & 1 << GI_NR, 15, 0);
    text(398, 120, "NG", st->ind & 1 << GI_VOX, 15, 0);

    /* the bars */
    {
        const struct { const char *nm; int top, h, ly, lit; } row[3] = {
            {"SRF1", 84, 18, 80, st->sbars}, {"RF PWR", 128, 12, 124, st->pbars}, {"MIC GAIN", 162, 12, 158, st->mbars}};

        for (int k = 0; k < 3; k++) {
            for (int i = 0; i < METER_N; i++) {
                float x = 63.5f + i * 9.85f;

                rectu(x - 3, row[k].top, x + 3, row[k].top + row[k].h, tone(i < row[k].lit));
            }
            text(62, row[k].ly, row[k].nm, true, 11, 0);
            if (k > 0) text(333, row[k].ly, "MAX", true, 11, 2);
        }
        static const struct { int bar; const char *s; } sc[] = {{5, "3"}, {10, "5"}, {15, "7"}, {20, "9"}};

        for (int i = 0; i < 4; i++) text(63.5f + sc[i].bar * 9.85f, 80, sc[i].s, true, 11, 1);
        text(333, 80, "+30dB", true, 11, 2);
    }

    /* the channel: two slanted digits, a dash for none */
    if (st->ch > 0) {
        digit7(482, 66, st->ch / 10);
        digit7(552, 66, st->ch % 10);
    } else {
        digit7(482, 66, -2);
        digit7(552, 66, -2);
    }
    text14(634, 84, region_label(), 2, 3);
    text(636, 132, "BAND", true, 10, 0);
    s[0] = band_letter[LV_CLAMP(0, st->band, BANDS - 1)];
    s[1] = 0;
    text14(634, 138, s, 2, 3);

    /* the frequency line: MHz to 100 Hz, then the supply, or the clarifier while it is on */
    int32_t f = st->fa;

    if (st->mfk == GM_CLAR || st->clar)
        snprintf(s, sizeof(s), "%d.%04dMHz C%c%d.%d", (int)(f / 1000000), (int)(f / 100 % 10000), st->clar < 0 ? '-' : '+',
                 abs(st->clar) / 1000, abs(st->clar) / 100 % 10);
    else
        snprintf(s, sizeof(s), "%d.%04dMHz DC %d.%dV", (int)(f / 1000000), (int)(f / 100 % 10000), st->volts10 / 10,
                 st->volts10 % 10);
    text14(356, 190, s, 1.55f, 3);

    /* the bottom row */
    text(62, 236, "LOCK", st->flags & GF_LOCK, 12, 0);
    text(112, 236, "BT", false, 12, 0);
    text(140, 236, "PA", st->ind & 1 << GI_ATU, 12, 0);
    text(168, 236, "SCAN", st->flags & GF_SCAN, 12, 0);
    text(212, 236, "DW", st->flags & GF_SPLIT, 12, 0);
    text(244, 236, st->flags & GF_VFOB ? "VFO B" : "VFO A", true, 12, 0);
}

/* What the MFK's press has chosen, on the glass: BAND, COLOUR, CLAR or ASC */
static void draw_state_tag(const gb_state_t *st) {
    static const char *const tag[GM_STATES] = {"", "BAND", "COLOUR", "CLAR", "ASC"};

    if (st->mfk != GM_NORMAL) text(640, 40, tag[st->mfk], true, 12, 0);
}

/* The scope: a bar for each channel scanned, the level heard, the one looked at marked */
static void draw_scope(const gb_state_t *st) {
    if (st->scope_n <= 0) return;
    const int x1 = 20, x2 = 780, y2 = LCD_H + 112;
    float     w  = (float)(x2 - x1) / st->scope_n;

    lv_draw_rect_dsc_t dsc;
    lv_area_t a = {ox + x1 - 4, oy + LCD_H + 4, ox + x2 + 4, oy + y2 + 6};

    lv_draw_rect_dsc_init(&dsc);
    dsc.bg_opa       = LV_OPA_TRANSP;
    dsc.border_color = ink();
    dsc.border_width = 2;
    lv_draw_rect(ctx, &dsc, &a);
    for (int i = 0; i < st->scope_n; i++) {
        int        h = 4 + st->scope[i] * 92 / 40;
        lv_color_t c = i == st->scope_cur ? ink() : lv_color_mix(ink(), lv_color_hex(theme_georgie_glass(st->color)), 170);
        lv_area_t  b = {ox + x1 + (int)(i * w), oy + y2 - h, ox + x1 + (int)((i + 1) * w) - (w > 4 ? 2 : 0), oy + y2};

        lv_draw_rect_dsc_init(&dsc);
        dsc.bg_color = c;
        lv_draw_rect(ctx, &dsc, &b);
    }
}

static void draw_info(const gb_state_t *st) {
    char s[24];

    sx = sy = 1;
    snprintf(s, sizeof(s), "%d.%dW", st->pwr10 / 10, st->pwr10 % 10);
    text(30, 427, s, true, 24, 0);
    snprintf(s, sizeof(s), "%02d:%02dZ", st->minute / 60, st->minute % 60);
    text(770, 427, s, true, 24, 2);
    if (st->call[0]) text(400, 427, st->call, true, 24, 1);
}

static void draw_cb(lv_event_t *e) {
    lv_area_t a;

    ctx = lv_event_get_draw_ctx(e);
    lv_obj_get_coords(panel, &a);
    ox = a.x1;
    oy = a.y1;
    sx = 800.0f / UNITS_W;
    sy = (float)LCD_H / UNITS_H;
    draw_lcd(&shown);
    draw_state_tag(&shown);
    sx = sy = 1;
    draw_scope(&shown);
    draw_info(&shown);
}

/* ---- the IF shift of FM on the national plan, ASC: what the radio does about it ---- */
static void if_shift_run(const gb_state_t *st) {
    bool want = mode_fm(st->mode) && (home_plan() == CB_PLAN_UK || home_plan() == CB_PLAN_CEPT) && st->ch > 0 &&
                radio_get_state() != RADIO_TX;

    if (want && !if_on) {
        if_saved = param_i_get(cfg_band_if_shift);
        param_i_set(cfg_band_if_shift, IF_SHIFT_NFM);
        if_on = true;
    } else if (!want && if_on && radio_get_state() != RADIO_TX) {
        param_i_set(cfg_band_if_shift, if_saved);
        if_on = false;
    }
}

static void asc_release(void) {
    if (asc_active) param_i_set(cfg_squelch, asc_saved);
    asc_active = false;
    asc_floor  = NAN;
}

/* The noise level follows the signal down at once and up slowly (not up at all over a signal, bar a creep so the
 * level can come up after a lasting change of the band), and the squelch sits over it by a margin */
static void asc_run(const gb_state_t *st) {
    bool on = param_i_get(cfg_gb_asc) && radio_get_state() == RADIO_RX && !mode_ssb(st->mode) &&
              st->mode != radio_mode_cw && st->mode != radio_mode_cwr;

    if (!on) {
        asc_release();
        return;
    }
    float db = meter_get_db();

    if (!asc_active) {
        asc_saved  = param_i_get(cfg_squelch);
        asc_active = true;
    }
    if (isnan(asc_floor)) asc_floor = db;
    else if (db < asc_floor) asc_floor += (db - asc_floor) * 0.5f;
    else if (db < asc_floor + 4.0f) asc_floor += (db - asc_floor) * 0.02f;
    else asc_floor += ASC_CREEP_DB;

    float thr = asc_floor + (mode_fm(st->mode) ? ASC_MARGIN_FM : ASC_MARGIN_AM);
    int   u   = (int)lroundf((thr - ASC_DB_LO) * BOARD_SQL_MAX / (ASC_DB_HI - ASC_DB_LO));

    u = LV_CLAMP(0, u, BOARD_SQL_MAX);
    if (u != param_i_get(cfg_squelch)) param_i_set(cfg_squelch, u);
}

static void poll_cb(lv_timer_t *t) {
    gb_state_t st;

    read_state(&st);
    if_shift_run(&st);
    asc_run(&st);
    if (memcmp(&st, &shown, sizeof(st))) {
        if (st.color != shown.color) lv_obj_set_style_bg_color(panel, lv_color_hex(theme_georgie_glass(st.color)), 0);
        shown = st;
        lv_obj_invalidate(panel);
    }
}

static void delete_cb(lv_event_t *e) {
    if (if_on) param_i_set(cfg_band_if_shift, if_saved);
    if_on = false;
    asc_release();
    lv_timer_del(timer);
    timer = NULL;
    panel = NULL;
}

lv_obj_t *georgie_panel_init(lv_obj_t *parent, lv_coord_t height) {
    panel = lv_obj_create(parent);
    lv_obj_remove_style_all(panel);
    lv_obj_set_pos(panel, 0, 0);
    lv_obj_set_size(panel, 800, height);
    lv_obj_set_style_bg_opa(panel, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(panel, lv_color_hex(glass_hex()), 0);
    lv_obj_clear_flag(panel, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(panel, draw_cb, LV_EVENT_DRAW_MAIN_END, NULL);
    lv_obj_add_event_cb(panel, delete_cb, LV_EVENT_DELETE, NULL);
    /* a shift left by a run that did not end well: ours to take off when the mode or the channels go */
    if (!if_on && param_i_get(cfg_band_if_shift) == IF_SHIFT_NFM) {
        if_on    = true;
        if_saved = 0;
    }
    memset(lvl, 0, sizeof(lvl));
    read_state(&shown);
    timer = lv_timer_create(poll_cb, 100, NULL);
    return panel;
}

/* ---- the MFK and the VFO knob ---- */
static void say(const char *what) {
    msg_update_text_fmt("%s", what);
}

/* A band (letter) chosen: the same channel there (the first when none), its mode kept where the channel has it */
static void band_set(int band) {
    int32_t fa = cparam_i_get(cfg_fg_freq);
    int     ch = band_channel(param_i_get(cfg_gb_band), fa);
    int     pl = band_plan(band);

    param_i_set(cfg_gb_band, band);
    if (ch < 1) ch = 1;
    if (ch > cb_channels(pl)) ch = cb_channels(pl);
    int32_t f = band_base(band, ch);

    if (f && radio_get_state() == RADIO_RX) main_screen_set_freq(f);
}

static void theme_again(void *arg) {
    (void)arg;
    main_screen_set_theme(THEME_GEORGIE_NAME);
}

static const char *const color_name[7] = {"Orange", "Yellow", "Ice", "Green", "Blue", "Aqua", "Magenta"};

bool georgie_mfk(int dir) {
    char s[40];

    if (!dir) {
        int next = (gb_mfk + 1) % GM_STATES;

        if (gb_mfk == GM_COLOR) lv_async_call(theme_again, NULL);   /* the buttons and apps in the new colour */
        if (next == GM_CLAR && !mode_ssb(cparam_i_get(cfg_cur_mode))) next = GM_ASC;   /* the clarifier is for SSB */
        gb_mfk = next;
        static const char *const msg[GM_STATES] = {"MFK: normal", "Band: turn for A to F, N", "Colour: turn",
                                                    "Clarifier: turn", "ASC: turn"};
        say(msg[gb_mfk]);
        return true;
    }
    switch (gb_mfk) {
        case GM_BAND: {
            int b = (param_i_get(cfg_gb_band) + (dir > 0 ? 1 : BANDS - 1)) % BANDS;

            band_set(b);
            snprintf(s, sizeof(s), "Band %c", band_letter[b]);
            say(s);
            return true;
        }
        case GM_COLOR: {
            int c = (param_i_get(cfg_gb_color) + (dir > 0 ? 1 : 6)) % 7;

            param_i_set(cfg_gb_color, c);
            say(color_name[c]);
            return true;
        }
        case GM_CLAR: {
            int r = LV_CLAMP(-BOARD_RIT_MAX, param_i_get(cfg_rit) + dir * 100, BOARD_RIT_MAX);

            param_i_set(cfg_rit, r);
            return true;
        }
        case GM_ASC: {
            int on = dir > 0;

            param_i_set(cfg_gb_asc, on);
            say(on ? "ASC on" : "ASC off");
            return true;
        }
        default: return false;
    }
}

bool georgie_knob(int32_t old, int16_t diff) {
    int     band = param_i_get(cfg_gb_band), plan = band_plan(band);
    int32_t base = old - band_shift(band);

    if (!diff || !cb_in_plan(plan, base)) return false;
    if (radio_get_state() != RADIO_RX) return true;    /* on the air: this channel, till it ends */

    int32_t f  = cb_step(plan, base, diff);
    int     ch = cb_channel_at(plan, f);

    if (f == base || ch < 1) return true;
    f += band_shift(band);
    cparam_i_set(cfg_fg_freq, f);

    /* the mode kept where the channel has it, else the one it has */
    int      cur  = cparam_i_get(cfg_cur_mode);
    cb_mode_t want = cur == radio_mode_nfm ? CB_FM : cur == radio_mode_usb ? CB_USB : cur == radio_mode_lsb ? CB_LSB :
                     cur == radio_mode_am || cur == radio_mode_sam ? CB_AM : CB_MODES;

    if (want < CB_MODES && !(cb_channel_modes(plan, ch) & CB_MODE_BIT(want)))
        cparam_i_set(cfg_cur_mode, dialog_cb_radio_mode(cb_channel_mode(plan, ch, want)));
    return true;
}

/* The same steps from the buttons of the Georgie Boy app (dialog_georgie.c) */
void georgie_next_band(void) {
    char s[16];
    int  b = (param_i_get(cfg_gb_band) + 1) % BANDS;

    band_set(b);
    snprintf(s, sizeof(s), "Band %c", band_letter[b]);
    say(s);
}

void georgie_next_color(void) {
    int c = (param_i_get(cfg_gb_color) + 1) % 7;

    param_i_set(cfg_gb_color, c);
    say(color_name[c]);
}

void georgie_toggle_asc(void) {
    int on = !param_i_get(cfg_gb_asc);

    param_i_set(cfg_gb_asc, on);
    say(on ? "ASC on" : "ASC off");
}
