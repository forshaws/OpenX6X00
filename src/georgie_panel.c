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

#include "audio.h"
#include "band_keep.h"
#include "board.h"
#include "cb.h"
#include "cfg/cfg_api.h"
#include "clock.h"
#include "dialog_cb.h"
#include "dialog_georgie.h"
#include "gui_styles.h"
#include "main_call.h"
#include "msg_box.h"
#include "radio.h"
#include "radio_types.h"
#include "scan.h"
#include "screen_idle.h"
#include "screen_light.h"
#include "screen_main.h"
#include "smeter.h"
#include "theme.h"
#include "tx_meters.h"
#include "tx_player.h"

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* ---- the geometry ---- */
#define UNITS_W   760.0f
#define UNITS_H   262.0f
#define LCD_H     340            /* px: the display's height on the screen, the scope and the info line below it */
#define METER_N   28             /* segments in a bar */
#define BANDS_CH_MAX 120
#define SCOPE_MAX 120            /* bars of the scope at most (more channels share them) */

/* ---- what the receiver does (calibrate on the bench: ponytail) ---- */
#define IF_SHIFT_NFM  (-10000)   /* Hz: the IF shift of FM on the national plan */
#define ASC_DB_LO     (-121.0f)  /* the S-meter's dB at squelch 0 ... */
#define ASC_DB_HI     (-33.0f)   /* ... and at BOARD_SQL_MAX: a straight line, a guess until measured */
#define ASC_HANG_MS   500        /* the squelch stays open this long after the signal has gone under the level */
#define ROGER_HZ      650        /* the roger beep 1: a K at 15 wpm */
#define ROGER_AMP     9000.0f    /* of 32767, before the Voice Messages gain */
#define ASC_CREEP_DB  0.01f      /* the noise level let up every 100 ms while a signal holds it */

enum { GM_NORMAL, GM_BAND, GM_COLOR, GM_CLAR, GM_ASC, GM_HANG, GM_DWA, GM_DWB, GM_SPD, GM_DIM, GM_RFG, GM_SWRP, GM_STATES };
enum { GF_TX = 1, GF_LOCK = 2, GF_SPLIT = 4, GF_VFOB = 8, GF_SCAN = 16, GF_IFSHIFT = 32, GF_ASC = 64 };
enum { GI_NB, GI_NR, GI_DNF, GI_VOX, GI_ATU, GI_ATT };

typedef struct {
    int32_t  fa;
    int8_t   mode, ch, band, color, mfk, plan;
    uint8_t  flags;
    uint8_t  ind;               /* 1 << I_ */
    uint8_t  sbars, pbars, mbars;
    uint8_t  asc, emg, roger;   /* ASC level 0..3, EMG 0 normal 1 CH9 2 CH19, roger beep 0 off 1..3 */
    uint8_t  neg, pwrlv;        /* the negative screen, the power 0 LO 1 MED 2 HI */
    uint8_t  mon, dx;           /* the monitor open, RF gain on DX */
    int16_t  swrp;              /* SWR protection limit, tenths, 10 = off */
    uint8_t  dw, scopeon;       /* dual watch under way, scope mode under way */
    int16_t  swr10;             /* SWR on the air, tenths, 0 in RX */
    uint8_t  ovl;               /* a bar over the display: 0 none, 1 VOL, 2 SQL, 3 ASC trim */
    int16_t  ovl_v, ovl_max;
    char     ovl_txt[20];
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
static uint32_t asc_resume_at;
static bool     asc_above, asc_open;
static uint32_t asc_above_at, asc_below_at;

static int      gb_volsq;           /* what the VOL knob sets in the app: 0 volume, 1 squelch (the ASC trim while it is on) */
static int      ovl_kind;
static uint32_t ovl_until;
static int      emg;                /* 0 normal, 1 CH9, 2 CH19 */
static int32_t  emg_freq;
static int      emg_mode;
static uint32_t emg_grace;
static bool     roger_busy;
static bool     mon_on;             /* the monitor: the squelch held open */
static int      mon_saved;
static lv_timer_t *roger_timer;
static void roger_timer_cb(lv_timer_t *t);

/* ---- colours ---- */
static uint32_t glass_hex(void) {
    return theme_georgie_glass(cfg_gb_color ? param_i_get(cfg_gb_color) : 0);
}

int georgie_color(void) {
    return cfg_gb_color ? param_i_get(cfg_gb_color) : 0;
}

#define INK_HEX 0x1a1206

/* The glass: the colour, or black on the negative screen, where the colour is the ink */
static uint32_t bg_hex(int color, bool neg) {
    return neg ? 0x000000 : theme_georgie_glass(color);
}

static lv_color_t bgc(void) {
    return lv_color_hex(bg_hex(shown.color, shown.neg));
}

static lv_color_t ink(void) {
    return shown.neg ? lv_color_hex(theme_georgie_glass(shown.color)) : lv_color_hex(INK_HEX);
}

static lv_color_t ghost(void) {
    return lv_color_mix(ink(), bgc(), 30);
}

/* The unlit segments of the fourteen-segment cells: fainter than the others, or the line reads as a tangle */
static lv_color_t faint(void) {
    return lv_color_mix(ink(), bgc(), shown.neg ? 14 : 8);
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
static void digit7(float x, float y, int bits, float s) {
    static const uint8_t seven[10] = {0x3f, 0x06, 0x5b, 0x4f, 0x66, 0x6d, 0x7d, 0x07, 0x7f, 0x6f};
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
        case '0': return BIT14(GS_A) | BIT14(GS_B) | BIT14(GS_C) | BIT14(GS_D) | BIT14(GS_E) | BIT14(GS_F);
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
        case 'W': return BIT14(GS_F) | BIT14(GS_E) | BIT14(GS_B) | BIT14(GS_C) | BIT14(GS_K) | BIT14(GS_M);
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

static void say(const char *what);
static int watch_mode(void);
static int watch_cur(void);
static int watch_n(void);
static bool watch_visiting(int32_t *home_f, int *home_ch, float *home_db);
static bool lock_get(int band, int i);

static void scope_read(gb_state_t *st) {
    if (watch_mode() == 2) {
        int cnt = watch_n(), c = watch_cur();

        st->scope_cur = -1;
        if (cnt <= 0) return;
        int n = cnt < SCOPE_MAX ? cnt : SCOPE_MAX;

        st->scope_n = (int16_t)n;
        if (c >= 0 && c < cnt) st->scope_cur = (int16_t)((long)c * n / cnt);
        for (int j = 0; j < n; j++) {
            int   a = (int)((long)j * cnt / n), b = (int)((long)(j + 1) * cnt / n);
            float top = 0;

            if (b <= a) b = a + 1;
            for (int i = a; i < b && i < cnt; i++) {
                if (lvl[i] > top) top = lvl[i];
                lvl[i] *= 0.985f;    /* a few seconds to fade: the band as it has been */
            }
            st->scope[j] = (uint8_t)lroundf(top * 40) | (lock_get(param_i_get(cfg_gb_band), a) ? 0x80 : 0);
        }
        return;
    }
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
        st->scope[j] = (uint8_t)lroundf(top * 40) | (scan_locked(a) ? 0x80 : 0);
    }
}

/* The bar over the display after the VOL knob, a few seconds */
static void ovl_fill(gb_state_t *st) {
    if ((int32_t)(ovl_until - lv_tick_get()) <= 0) return;
    st->ovl = (uint8_t)ovl_kind;
    switch (ovl_kind) {
        case 1:
            st->ovl_v   = (int16_t)param_i_get(cfg_volume);
            st->ovl_max = BOARD_VOL_MAX;
            snprintf(st->ovl_txt, sizeof(st->ovl_txt), "VOLUME %d", st->ovl_v);
            break;
        case 2:
            st->ovl_v   = (int16_t)param_i_get(cfg_squelch);
            st->ovl_max = BOARD_SQL_MAX;
            snprintf(st->ovl_txt, sizeof(st->ovl_txt), "SQUELCH %d", st->ovl_v);
            break;
        default: {
            int t = param_i_get(cfg_gb_trim);

            st->ovl_v   = (int16_t)(t + 10);
            st->ovl_max = 30;
            snprintf(st->ovl_txt, sizeof(st->ovl_txt), "ASC TRIM %+d dB", t);
            break;
        }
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
    st->asc   = (uint8_t)param_i_get(cfg_gb_asc);
    st->emg   = (uint8_t)emg;
    st->roger = (uint8_t)param_i_get(cfg_gb_roger);
    st->neg   = (uint8_t)(param_i_get(cfg_gb_neg) != 0);
    {
        float pw = param_f_get(cfg_pwr);

        st->pwrlv = pw <= 2.5f ? 0 : pw <= 6.5f ? 1 : 2;
    }
    st->mon   = (uint8_t)mon_on;
    st->dx    = (uint8_t)(param_i_get(cfg_rfgain) >= 50);
    st->swrp  = (int16_t)param_i_get(cfg_swr_protect);
    st->dw    = (uint8_t)(watch_mode() != 0 && param_i_get(cfg_gb_dw));
    st->scopeon = (uint8_t)(watch_mode() == 2);
    ovl_fill(st);
    st->ind   = (param_i_get(cfg_nb) ? 1 << GI_NB : 0) | (param_i_get(cfg_nr) ? 1 << GI_NR : 0) |
                (param_i_get(cfg_dnf) ? 1 << GI_DNF : 0) | (param_i_get(cfg_vox_on) ? 1 << GI_VOX : 0) |
                (param_i_get(cfg_atu_enabled) ? 1 << GI_ATU : 0) | (cparam_i_get(cfg_cur_att) ? 1 << GI_ATT : 0);

    float pwr = 0, swr = 1, ext, bat;
    uint8_t cap;
    bool charge;
    time_t now = time(NULL);
    struct tm t;

    if (tx) {
        tx_info_get(&pwr, &swr);
        st->pbars = LV_CLAMP(0, (int)(pwr * METER_N / 10 + 0.5f), METER_N);                     /* 0..10 W */
        st->swr10 = (int16_t)(swr * 10 + 0.5f);
        st->mbars = LV_CLAMP(0, (int)((swr - 1.0f) * METER_N / 2.0f + 0.5f), METER_N);          /* SWR 1 to 3 */
    } else {
        int32_t hf;
        int     hc;
        float   hdb;

        st->sbars = (uint8_t)s_bars(watch_visiting(&hf, &hc, &hdb) ? hdb : meter_get_db());
    }
    clock_power_get(&ext, &bat, &cap, &charge);
    gmtime_r(&now, &t);
    st->pwr10   = (int16_t)((tx ? pwr : param_f_get(cfg_pwr)) * 10 + 0.5f);
    st->volts10 = (int16_t)((ext >= 3.0f ? ext : bat) * 10 + 0.5f);
    st->minute  = (int16_t)(t.tm_hour * 60 + t.tm_min);
    snprintf(st->call, sizeof(st->call), "%s", main_call());
    scope_read(st);
}

/* ---- the display: the mock-up's units (760 x 252), stretched to 800 x LCD_H ---- */
static void draw_lcd(const gb_state_t *st) {
    bool tx = st->flags & GF_TX;
    int  m = st->mode;
    char s[48];

    /* the top row */
    text(40, 66, "TX", tx, 42, 0);
    {
        lv_color_t c = tone(st->roger != 0);    /* the note: lit with a roger beep set */

        rectu(156, 56, 166, 64, c);
        seg(165.5f, 60, 165.5f, 40, 3, c);
        seg(165.5f, 40, 172, 48, 3, c);
    }
    text(200, 54, "BP", st->ind & 1 << GI_DNF, 19, 0);
    text(240, 54, "IF-10", st->flags & GF_IFSHIFT, 17, 0);
    {
        bool       asc = st->flags & GF_ASC;
        lv_color_t c   = tone(asc);

        static const char *const lvl_tag[4] = {"", "LO", "MED", "HI"};

        ringu(294, 36, 346, 68, 15, c);
        text(320, 60, "ASC", asc, 19, 1);
        if (st->asc) text(320, 31, lvl_tag[st->asc & 3], true, 16, 1);
    }
    if (st->mfk != GM_NORMAL) {
        static const char *const tag[GM_STATES] = {"", "BAND", "COLOUR", "CLAR", "ASC", "HANG", "WATCH A", "WATCH B", "SPEED", "DIM", "RF GAIN", "SWR PROT"};

        text(364, 30, tag[st->mfk], true, 17, 0);
    }
    text(362, 62, "AM", m == radio_mode_am || m == radio_mode_sam, 23, 0);
    text(404, 62, "FM", mode_fm(m), 23, 0);
    text(444, 62, "USB", m == radio_mode_usb, 23, 0);
    text(504, 62, "LSB", m == radio_mode_lsb, 23, 0);
    text(364, 86, "ANL NB", st->ind & 1 << GI_NB, 19, 0);
    text(366, 108, "HI-CUT", st->ind & 1 << GI_NR, 19, 0);
    text(398, 130, "NG", st->ind & 1 << GI_VOX, 19, 0);

    /* the bars: 28 segments flat, S, RF power, and the ALC where the CB set has its microphone gain */
    {
        const struct { const char *nm; int top, h, ly, lit; } row[3] = {
            {"SRF1", 92, 26, 84, st->sbars}, {"RF PWR", 140, 18, 134, st->pbars}, {"SWR", 178, 18, 172, st->mbars}};

        for (int k = 0; k < 3; k++) {
            for (int i = 0; i < METER_N; i++) {
                float x = 32 + i * 10.4f;

                rectu(x - 3.2f, row[k].top, x + 3.2f, row[k].top + row[k].h, tone(i < row[k].lit));
            }
            text(30, row[k].ly, row[k].nm, true, 15, 0);
            if (k == 1) text(334, row[k].ly, "MAX", true, 15, 2);
        }
        static const struct { int bar; const char *s; } sc[] = {{5, "3"}, {10, "5"}, {15, "7"}, {20, "9"}};

        for (int i = 0; i < 4; i++) text(32 + sc[i].bar * 10.4f, 84, sc[i].s, true, 15, 1);
        /* the SWR's scale, 1 to 3, with the 2.0 mark halfway and its warning over it */
        text(32, 172, "1", true, 15, 1);
        int lim = st->swrp > 10 && st->swrp <= 30 ? st->swrp : st->swrp > 30 ? 30 : 20;

        snprintf(s, sizeof(s), "%d.%d", lim / 10, lim % 10);
        text(32 + (lim - 10) * 28 / 20 * 10.4f, 172, s, st->swr10 >= lim, 15, 1);
        text(334, 172, "3", true, 15, 2);
        if (st->swr10 >= lim) text(150, 172, "HIGH!", true, 15, 1);
        text(334, 84, "+30dB", true, 15, 2);
    }

    /* the channel: two slanted digits, a dash for none */
    if (st->ch > 0) {
        digit7(486, 70, st->ch / 10, 1.5f);
        digit7(556, 70, st->ch % 10, 1.5f);
    } else {
        digit7(486, 70, -2, 1.5f);
        digit7(556, 70, -2, 1.5f);
    }
    text14(640, 84, region_label(), 2.3f, 3);
    text(640, 142, "BAND", true, 14, 0);
    s[0] = band_letter[LV_CLAMP(0, st->band, BANDS - 1)];
    s[1] = 0;
    text14(640, 148, s, 2.3f, 3);

    /* the frequency to 100 Hz, and the supply, or the clarifier while it is on */
    int32_t f = st->fa;

    snprintf(s, sizeof(s), "%d.%04dMHz", (int)(f / 1000000), (int)(f / 100 % 10000));
    text14(30, 204, s, 2.0f, 3);
    if (st->mfk == GM_CLAR || st->clar)
        snprintf(s, sizeof(s), "CL%c%d.%d", st->clar < 0 ? '-' : '+', abs(st->clar) / 1000, abs(st->clar) / 100 % 10);
    else
        snprintf(s, sizeof(s), "DC %d.%dV", st->volts10 / 10, st->volts10 % 10);
    text14(486, 196, s, 1.9f, 3);

    /* the bottom row */
    text(30, 258, "LOCK", st->flags & GF_LOCK, 17, 0);
    text(92, 258, "BT", false, 17, 0);
    text(130, 258, "PA", st->ind & 1 << GI_ATU, 17, 0);
    text(170, 258, "SCAN", st->flags & GF_SCAN, 17, 0);
    text(226, 258, "DW", st->dw, 17, 0);
    text(266, 258, st->flags & GF_VFOB ? "VFO B" : "VFO A", true, 17, 0);
    text(352, 258, "EMG", st->emg, 17, 0);
    if (st->roger) snprintf(s, sizeof(s), "RGR%d", st->roger);
    else snprintf(s, sizeof(s), "RGR");
    text(412, 258, s, st->roger, 17, 0);
    text(492, 258, "SCOPE", st->scopeon, 17, 0);
    text(580, 258, "MON", st->mon, 17, 0);
    text(644, 258, "LO", !st->dx, 17, 0);
    text(684, 258, "DX", st->dx, 17, 0);
}

/* The scope: a bar for each channel scanned, the level heard there, fading, the one being looked at marked */
static void draw_scope(const gb_state_t *st) {
    if (st->scope_n <= 0) return;
    const int x1 = 20, x2 = 780, y1 = LCD_H + 12, y2 = 416;
    float     w  = (float)(x2 - x1) / st->scope_n;

    lv_draw_rect_dsc_t dsc;
    lv_area_t a = {ox + x1 - 4, oy + y1 - 4, ox + x2 + 4, oy + y2 + 4};

    lv_draw_rect_dsc_init(&dsc);
    dsc.bg_opa       = LV_OPA_TRANSP;
    dsc.border_color = ink();
    dsc.border_width = 2;
    lv_draw_rect(ctx, &dsc, &a);
    for (int i = 0; i < st->scope_n; i++) {
        if (st->scope[i] & 0x80) {      /* locked out: an empty box */
            lv_area_t  l = {ox + x1 + (int)(i * w), oy + y2 - 9, ox + x1 + (int)((i + 1) * w) - (w > 4 ? 3 : 0), oy + y2};

            lv_draw_rect_dsc_init(&dsc);
            dsc.bg_opa       = LV_OPA_TRANSP;
            dsc.border_color = ink();
            dsc.border_width = 1;
            lv_draw_rect(ctx, &dsc, &l);
            continue;
        }
        int        h = 5 + st->scope[i] * (y2 - y1 - 8) / 40;
        lv_color_t c = i == st->scope_cur ? ink() : lv_color_mix(ink(), bgc(), 170);
        lv_area_t  b = {ox + x1 + (int)(i * w), oy + y2 - h, ox + x1 + (int)((i + 1) * w) - (w > 4 ? 2 : 0), oy + y2};

        lv_draw_rect_dsc_init(&dsc);
        dsc.bg_color = c;
        lv_draw_rect(ctx, &dsc, &b);
    }
}

/* Power, callsign and time: large under the glass, small under the scope while it scans */
static void draw_info(const gb_state_t *st) {
    char s[24];
    bool sc = st->scope_n > 0;
    int  y  = sc ? 440 : 412, size = sc ? 24 : 40;

    /* the power: LO MED HI over its digits, the set one lit, the rest the faint print of the glass */
    snprintf(s, sizeof(s), "%d.%dW", st->pwr10 / 10, st->pwr10 % 10);
    if (sc) {
        text14(24, 421, s, 1.0f, 2);
        text(108, 436, st->pwrlv == 0 ? "LO" : st->pwrlv == 1 ? "MED" : "HI", true, 17, 0);
    } else {
        text(24, 374, "LO", st->pwrlv == 0, 20, 0);
        text(64, 374, "MED", st->pwrlv == 1, 20, 0);
        text(126, 374, "HI", st->pwrlv == 2, 20, 0);
        text14(24, 382, s, 2.0f, 3);
    }
    snprintf(s, sizeof(s), "%02d:%02dZ", st->minute / 60, st->minute % 60);
    text(776, y, s, true, size, 2);
    if (st->call[0]) text(400, y, st->call, true, size, 1);
}

/* The VOL knob's bar: over the middle of the display for a few seconds, the value in figures and in 40 segments */
static void draw_overlay(const gb_state_t *st) {
    if (!st->ovl || st->ovl_max <= 0) return;
    const int          x1 = 110, x2 = 690, y1 = 110, y2 = 250, n = 40;
    lv_draw_rect_dsc_t dsc;
    lv_area_t          a = {ox + x1, oy + y1, ox + x2, oy + y2};

    lv_draw_rect_dsc_init(&dsc);
    dsc.bg_color     = bgc();
    dsc.border_color = ink();
    dsc.border_width = 4;
    dsc.radius       = 8;
    lv_draw_rect(ctx, &dsc, &a);
    text((x1 + x2) / 2, y1 + 56, st->ovl_txt, true, 40, 1);

    int   lit = (int)lroundf((float)st->ovl_v * n / st->ovl_max);
    float w   = (float)(x2 - x1 - 60) / n;

    for (int i = 0; i < n; i++) {
        lv_area_t b = {ox + x1 + 30 + (int)(i * w), oy + y1 + 80, ox + x1 + 30 + (int)((i + 1) * w) - 3, oy + y2 - 22};

        lv_draw_rect_dsc_init(&dsc);
        dsc.bg_color = i < lit ? ink() : ghost();
        lv_draw_rect(ctx, &dsc, &b);
    }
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
    sx = sy = 1;
    draw_scope(&shown);
    draw_info(&shown);
    draw_overlay(&shown);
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

static bool watch_settling(void);

static void asc_release(void) {
    if (asc_active) param_i_set(cfg_squelch, asc_saved);
    asc_active = false;
    asc_floor  = NAN;
    asc_above  = false;
    asc_open   = false;
}

/* ASC, off / LO / MED / HI: how far over the noise the squelch sits (dB, AM and FM) and how long a signal must hold over
 * that level before the squelch is let open (ms): a click or a burst of noise is shorter than a word */
static const float asc_margin_am[4] = {0, 5.0f, 8.0f, 12.0f};
static const float asc_margin_fm[4] = {0, 4.0f, 6.0f, 10.0f};
static const int   asc_attack_ms[4] = {0, 100, 200, 300};

/* The noise level follows the signal down at once and up slowly (not up at all over a signal, bar a creep so the
 * level can come up after a lasting change of the band), and the squelch sits over it by a margin. Closed, the squelch
 * is held shut until a signal has stayed over the level for the attack time; open, it shuts ASC_HANG_MS after the
 * signal is gone */
static void asc_run(const gb_state_t *st) {
    int  lv = param_i_get(cfg_gb_asc);

    if (mon_on) return;                 /* the monitor holds the squelch open */
    bool on = lv > 0 && !mode_ssb(st->mode) && st->mode != radio_mode_cw && st->mode != radio_mode_cwr &&
              scan_state() == SCAN_STOPPED;

    if (!on) {
        asc_release();
        return;
    }
    /* On the air it holds as it is, and the meter's first readings after the over are the transmitter's: left alone */
    if (radio_get_state() != RADIO_RX) {
        asc_resume_at = lv_tick_get() + 800;
        return;
    }
    if ((int32_t)(lv_tick_get() - asc_resume_at) < 0) return;     /* still before the resume */
    if (watch_settling()) return;       /* the receiver is on another channel, or only just back: not this channel's level */

    /* The dial moved (the channel knob, a memory, the watch): the noise level of the new channel, not the old one's */
    static int32_t fl_f[4];
    static float   fl_v[4];
    static int     fl_n;
    static int32_t last_f;
    int32_t        cf = cparam_i_get(cfg_fg_freq);

    if (cf != last_f) {
        if (last_f && !isnan(asc_floor)) {
            int k = 0;

            while (k < 4 && fl_f[k] != last_f) k++;
            if (k == 4) k = fl_n++ & 3;
            fl_f[k] = last_f;
            fl_v[k] = asc_floor;
        }
        int k = 0;

        while (k < 4 && fl_f[k] != cf) k++;
        asc_floor = k < 4 ? fl_v[k] : NAN;
        asc_open  = false;
        asc_above = false;
        last_f    = cf;
        asc_resume_at = lv_tick_get() + 150;
        if (asc_active) param_i_set(cfg_squelch, BOARD_SQL_MAX);
        return;
    }
    float db = meter_get_db();

    if (isnan(db)) return;

    if (!asc_active) {
        asc_saved  = param_i_get(cfg_squelch);
        asc_active = true;
    }
    if (isnan(asc_floor)) asc_floor = db;
    else if (db < asc_floor) asc_floor += (db - asc_floor) * 0.5f;
    else if (db < asc_floor + 4.0f) asc_floor += (db - asc_floor) * 0.02f;
    else asc_floor += ASC_CREEP_DB;

    float    thr = asc_floor + (mode_fm(st->mode) ? asc_margin_fm[lv] : asc_margin_am[lv]) + (float)param_i_get(cfg_gb_trim);
    uint32_t now = lv_tick_get();
    bool     above = db > thr;

    if (above) {
        if (!asc_above) asc_above_at = now;
        asc_above = true;
    } else {
        asc_above = false;
    }
    if (!asc_open) {
        if (above && (int32_t)(now - asc_above_at) >= asc_attack_ms[lv]) {
            asc_open     = true;
            asc_below_at = now;
        }
    } else if (above) {
        asc_below_at = now;
    } else if ((int32_t)(now - asc_below_at) >= ASC_HANG_MS) {
        asc_open = false;
    }

    int u = (int)lroundf((thr - ASC_DB_LO) * BOARD_SQL_MAX / (ASC_DB_HI - ASC_DB_LO));

    u = LV_CLAMP(0, u, BOARD_SQL_MAX);
    if (!asc_open) u = BOARD_SQL_MAX;
    if (u != param_i_get(cfg_squelch)) param_i_set(cfg_squelch, u);
}

/* ---- the channels locked out of the scan, kept for each band: a "g" then 20 hex digits (80 channels) for each band, channel i
 * on bit i % 4 of digit i / 4. The "g" keeps the database (a column of INTEGER affinity) from taking the digits for a number
 * and dropping the zeros ---- */
#define LOCK_DIGITS 20
#define LOCK_LEN    (1 + LOCK_DIGITS * BANDS)

static bool lock_get(int band, int i) {
    char buf[LOCK_LEN + 2] = "";
    int  k = 1 + band * LOCK_DIGITS + i / 4;

    param_t_get(cfg_gb_lock, buf, sizeof(buf));
    if (buf[0] != 'g' || i < 0 || i >= LOCK_DIGITS * 4 || k >= (int)strlen(buf)) return false;
    int d = buf[k] <= '9' ? buf[k] - '0' : buf[k] - 'a' + 10;

    return d >> (i % 4) & 1;
}

static void lock_set(int band, int i, bool on) {
    char buf[LOCK_LEN + 2] = "";
    int  k = 1 + band * LOCK_DIGITS + i / 4;

    if (i < 0 || i >= LOCK_DIGITS * 4) return;
    param_t_get(cfg_gb_lock, buf, sizeof(buf));
    if (buf[0] != 'g') strcpy(buf, "g");
    for (int n = (int)strlen(buf); n < LOCK_LEN; n++) buf[n] = '0', buf[n + 1] = 0;
    int d = buf[k] <= '9' ? buf[k] - '0' : buf[k] - 'a' + 10;

    d       = on ? d | 1 << (i % 4) : d & ~(1 << (i % 4));
    buf[k]  = "0123456789abcdef"[d];
    param_t_set(cfg_gb_lock, buf);
}

static int lock_count(int band, int n) {
    int c = 0;

    for (int i = 0; i < n; i++) c += lock_get(band, i);
    return c;
}

/* ---- the scan: the channels of the band, by the scanner's engine (scan.c), on this screen ---- */
static bool        scan_mine;
static int32_t     scan_tuned;
static uint32_t    scan_tuned_seq, scan_seq;
static lv_timer_t *scan_timer;

static int64_t mono_ms(void) {
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void scan_tune(int i) {
    int32_t f = i >= 0 ? band_base(param_i_get(cfg_gb_band), i + 1) : 0;

    if (!f) return;
    emg = 0;
    band_keep_tune(f);
    cparam_i_set(cfg_fg_freq, f);
    scan_tuned     = f;
    scan_tuned_seq = meter_seq();
}

static void scan_timer_cb(lv_timer_t *t) {
    int64_t      now = mono_ms();
    scan_state_t was = scan_state();

    if (!scan_mine) return;
    if (was == SCAN_STOPPED) {
        scan_mine = false;
        radio_set_scan_mute(false);
        return;
    }
    if (scan_tuned && cparam_i_get(cfg_fg_freq) != scan_tuned && was != SCAN_PAUSED) {
        scan_pause(true, now);          /* tuned by hand: stay there */
    } else if (radio_get_state() != RADIO_RX) {
        scan_touch(now);                /* on the air: its hang from the end of the over, no retune */
    } else {
        uint32_t seq = meter_seq();

        if (seq != scan_seq) {          /* each reading once, not the first after a retune (the meter's frame is the old one's) */
            scan_seq = seq;
            if (seq - scan_tuned_seq >= 2) scan_reading(now, meter_get_db());
        }
        scan_tune(scan_tick(now, time(NULL)));
    }
    radio_set_scan_mute(scan_state() == SCAN_SEEKING);
}

/* ---- dual watch and scope: the home channel (or the two) kept, the others looked at in between, muted ----
 * DW alone: the two channels turn about, the radio stays where it hears a signal until it has gone for the hang.
 * SCOPE: the home channel (or the DW pair) is where the radio sits; every other channel of the band is tuned for the two
 * frames the meter needs, its level goes on the scope, and back home. A signal on a watched channel holds the radio there
 * (the scope stops) until it has gone for the hang. The meter's frame rate limits how fast the band is swept. */
enum { W_OFF, W_DW, W_SCOPE };
enum { WP_HOME, WP_VISIT, WP_HOLD };

static int       wmode, wphase, wn, wband, whome, wvisit, wnext, wtoggle;
static int32_t   wtuned;
static uint32_t  wtuned_seq, wseq;
static int64_t   wat, wquiet_at;
static float     wfloor[BANDS_CH_MAX];
static bool      wfloor_ok[BANDS_CH_MAX];
static lv_timer_t *watch_timer;

static int watch_mode(void) { return wmode; }
static int watch_n(void)    { return wn; }
static int watch_cur(void)  { return wphase == WP_VISIT ? wvisit : whome; }

static float whome_db = -121.0f;

/* While a scope visit is under way: the channel it is listening to (frequency, number, last level) */
static bool watch_visiting(int32_t *home_f, int *home_ch, float *home_db) {
    if (wmode != W_SCOPE || wphase != WP_VISIT) return false;
    *home_f  = band_base(wband, whome + 1);
    *home_ch = whome + 1;
    *home_db = whome_db;
    return *home_f != 0;
}

static void watch_tune(int i) {
    int32_t f = band_base(wband, i + 1);

    if (!f) return;
    band_keep_tune(f);
    cparam_i_set(cfg_fg_freq, f);
    wtuned     = f;
    wtuned_seq = meter_seq();
}

/* A look at another channel: the base's receiver only, the dial (the VFO's settings, the screen) stays where it is.
 * radio_set_freq holds the transmitter off the dial at 0 W while it is away; the way back lets it go */
static bool watch_settling(void) {
    return wmode && (wphase == WP_VISIT || (int32_t)(meter_seq() - wtuned_seq) < 2);
}

static void watch_visit(int i) {
    int32_t f = band_base(wband, i + 1);

    if (!f) return;
    radio_set_freq(f);
    wtuned_seq = meter_seq();
}

static void watch_back(void) {
    if (param_i_get(cfg_gb_dw)) watch_tune(whome);
    radio_set_freq_dial();
    wtuned_seq = meter_seq();
}

static int dw_chan(int which) {
    int c = param_i_get(which ? cfg_gb_dwb : cfg_gb_dwa);

    return c > wn ? wn : c;
}

static int dwell_ms(void) {
    static const int ms[4] = {0, 400, 150, 40};

    return ms[LV_CLAMP(1, param_i_get(cfg_gb_spd), 3)];
}

static void watch_stop(void) {
    if (wphase == WP_VISIT) {
        wphase = WP_HOME;
        radio_set_freq_dial();
    }
    if (wmode) radio_set_scan_mute(false);
    wmode = W_OFF;
    if (cfg_gb_dw) param_i_set(cfg_gb_dw, 0);
    if (cfg_gb_scope) param_i_set(cfg_gb_scope, 0);
}

static void watch_home_set(void) {
    if (param_i_get(cfg_gb_dw)) whome = dw_chan(wtoggle) - 1;
    watch_tune(whome);
}

/* The squelch open on the home channel: the signal over the squelch's level (the ASC's own state while it rules), or well over the
 * channel's usual noise. Open, the scope looks no further until the channel has been quiet for the hang */
static bool home_open(float db, bool floor_hit) {
    (void)db;
    if (floor_hit) return true;
    return !mon_on && param_i_get(cfg_gb_asc) && asc_open;
}

static void watch_timer_cb(lv_timer_t *t) {
    int64_t now = mono_ms();
    bool    dw  = param_i_get(cfg_gb_dw) != 0, sc = param_i_get(cfg_gb_scope) != 0;
    int     want = sc ? W_SCOPE : dw ? W_DW : W_OFF;

    if (want != wmode) {
        if (want && scan_state() != SCAN_STOPPED) {
            say("Watch: stop the scan first");
            param_i_set(cfg_gb_dw, 0);
            param_i_set(cfg_gb_scope, 0);
            return;
        }
        if (wphase == WP_VISIT) {
            wphase = WP_HOME;
            radio_set_freq_dial();
        }
        radio_set_scan_mute(false);
        wmode = want;
        if (!wmode) return;
        wband = param_i_get(cfg_gb_band);
        wn    = cb_channels(band_plan(wband));
        if (wn <= 0 || wn > BANDS_CH_MAX) {
            watch_stop();
            return;
        }
        int ch = band_channel(wband, cparam_i_get(cfg_fg_freq));

        emg   = 0;
        whome = ch > 0 ? ch - 1 : 0;
        wnext = 0;
        wtoggle = 0;
        memset(wfloor_ok, 0, sizeof(wfloor_ok));
        wphase = WP_HOME;
        wat    = now;
        if (param_i_get(cfg_gb_dw)) {
            watch_home_set();
        } else {                                  /* the scope alone: the radio stays where it is */
            wtuned     = cparam_i_get(cfg_fg_freq);
            wtuned_seq = meter_seq();
        }
    }
    if (!wmode) return;
    if (param_i_get(cfg_gb_band) != wband) {      /* the band was changed: start again on it */
        if (wphase == WP_VISIT) {
            wphase = WP_HOME;
            radio_set_freq_dial();
        }
        wmode = W_OFF;
        return;
    }
    if (radio_get_state() != RADIO_RX) {          /* on the air: home, and wait */
        if (wphase == WP_VISIT) {
            wphase = WP_HOME;
            watch_back();
        }
        radio_set_scan_mute(false);
        wat = now + 300;
        return;
    }
    if (wtuned && cparam_i_get(cfg_fg_freq) != wtuned) {   /* tuned by hand: that is home now, hold there for the hang */
        int ch = band_channel(wband, cparam_i_get(cfg_fg_freq));

        if (wphase == WP_VISIT) radio_set_freq_dial();     /* away on a look: the receiver to the dial, the transmitter free */
        if (ch > 0) whome = ch - 1;
        wtuned    = cparam_i_get(cfg_fg_freq);
        wtuned_seq = meter_seq();
        wphase    = WP_HOLD;
        wquiet_at = now;
        radio_set_scan_mute(false);
        return;
    }
    uint32_t seq = meter_seq();
    bool     fresh = seq != wseq && seq - wtuned_seq >= 2;

    if (!fresh && wphase != WP_HOLD) return;
    if (fresh) wseq = seq;
    float db = meter_get_db();
    float v  = LV_CLAMP(0, (db + 121.0f) / 90.0f, 1);

    switch (wphase) {
    case WP_VISIT:
        if (!fresh) return;
        if (v > lvl[wvisit]) lvl[wvisit] = v;       /* a peak stays, and fades on the screen (scope_read) */
        wphase = WP_HOME;
        watch_back();
        break;
    case WP_HOME: {
        if (!fresh) return;
        lvl[whome] = v;
        whome_db   = db;
        bool active = home_open(db, wfloor_ok[whome] && db > wfloor[whome] + 9.0f);

        if (!wfloor_ok[whome]) {
            wfloor[whome]    = db;
            wfloor_ok[whome] = true;
        } else if (!active) {
            wfloor[whome] += (db - wfloor[whome]) * 0.1f;
        }
        if (active) {                          /* heard: stay, and listen */
            wphase    = WP_HOLD;
            wquiet_at = now;
            radio_set_scan_mute(false);
            break;
        }
        if (now < wat) break;
        if (wmode == W_DW && dw) {             /* the other of the pair, or on to the scope's sweep */
            wtoggle ^= 1;
            whome = dw_chan(wtoggle) - 1;
        }
        wat = now + dwell_ms();
        if (wmode == W_SCOPE) {
            int guard = 0;

            do {
                wnext = (wnext + 1) % wn;
            } while (((dw && (wnext == dw_chan(0) - 1 || wnext == dw_chan(1) - 1)) || wnext == whome || lock_get(wband, wnext)) &&
                     ++guard < wn);
            if (lock_get(wband, wnext) || wnext == whome) break;     /* nothing left to look at */
            wvisit = wnext;
            wphase = WP_VISIT;
            radio_set_scan_mute(true);
            watch_visit(wvisit);
        } else {
            radio_set_scan_mute(true);
            watch_tune(whome);
        }
        break;
    }
    case WP_HOLD:
        if (fresh) {
            if (home_open(db, wfloor_ok[whome] && db > wfloor[whome] + 6.0f)) wquiet_at = now;
            if (wfloor_ok[whome]) wfloor[whome] += wfloor[whome] < db ? 0.01f : (db - wfloor[whome]) * 0.1f;   /* a lasting rise of the noise is the new floor, in time */
            lvl[whome] = v;
        }
        if (now - wquiet_at >= param_i_get(cfg_gb_hang) * 1000) {
            wphase = WP_HOME;
            wat    = now;
        }
        break;
    }
}

static void scan_end(void) {
    if (scan_mine) {
        scan_stop();
        radio_set_scan_mute(false);
    }
    scan_mine = false;
}

static void poll_cb(lv_timer_t *t) {
    static uint32_t last_sig = ~0u;
    gb_state_t      st;

    if (emg && (int32_t)(emg_grace - lv_tick_get()) <= 0 &&
        band_channel(param_i_get(cfg_gb_band), cparam_i_get(cfg_fg_freq)) != (emg == 1 ? 9 : 19))
        emg = 0;
    uint32_t sig = (uint32_t)param_i_get(cfg_gb_asc) | (uint32_t)emg << 2 | (uint32_t)(param_i_get(cfg_nb) != 0) << 4 |
                   (uint32_t)(param_i_get(cfg_nr) != 0) << 5 | (uint32_t)(param_i_get(cfg_vox_on) != 0) << 6 |
                   (uint32_t)param_i_get(cfg_gb_roger) << 7 | (uint32_t)param_i_get(cfg_gb_hang) << 8 |
                   (uint32_t)georgie_scan_running() << 12 | (uint32_t)georgie_scan_paused() << 13 |
                   (uint32_t)georgie_scan_locked_count() << 14 | (uint32_t)param_i_get(cfg_gb_neg) << 20 |
                   (uint32_t)param_i_get(cfg_gb_dw) << 21 | (uint32_t)param_i_get(cfg_gb_scope) << 22 |
                   (uint32_t)param_i_get(cfg_gb_spd) << 23 | (uint32_t)georgie_pwr_level() << 25 | (uint32_t)mon_on << 27 |
                   (uint32_t)(param_i_get(cfg_rfgain) >= 50) << 28;

    if (sig != last_sig) {
        last_sig = sig;
        dialog_georgie_sync();
    }
    read_state(&st);
    if_shift_run(&st);
    asc_run(&st);
    if (memcmp(&st, &shown, sizeof(st))) {
        if (st.color != shown.color || st.neg != shown.neg) lv_obj_set_style_bg_color(panel, lv_color_hex(bg_hex(st.color, st.neg)), 0);
        shown = st;
        lv_obj_invalidate(panel);
    }
}

static void delete_cb(lv_event_t *e) {
    scan_end();
    lv_timer_del(scan_timer);
    scan_timer = NULL;
    lv_timer_del(roger_timer);
    roger_timer = NULL;
    if (mon_on) param_i_set(cfg_squelch, mon_saved);
    mon_on = false;
    watch_stop();
    lv_timer_del(watch_timer);
    watch_timer = NULL;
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
    lv_obj_set_style_bg_color(panel, lv_color_hex(bg_hex(georgie_color(), cfg_gb_neg && param_i_get(cfg_gb_neg))), 0);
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
    timer      = lv_timer_create(poll_cb, 100, NULL);
    scan_timer = lv_timer_create(scan_timer_cb, 50, NULL);
    watch_timer = lv_timer_create(watch_timer_cb, 20, NULL);
    roger_timer = lv_timer_create(roger_timer_cb, 20, NULL);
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

    emg = 0;
    param_i_set(cfg_gb_band, band);
    if (ch < 1) ch = 1;
    if (ch > cb_channels(pl)) ch = cb_channels(pl);
    int32_t f = band_base(band, ch);

    if (f && radio_get_state() == RADIO_RX) main_screen_set_freq(f);
}

static void theme_again(void *arg) {
    (void)arg;
    dialog_georgie_retheme();      /* the app open or not */
}

static const char *const asc_name[4] = {"ASC off", "ASC LO", "ASC MED", "ASC HI"};
static const char *const color_name[7] = {"Orange", "Yellow", "Ice", "Green", "Blue", "Aqua", "Magenta"};

void georgie_mfk_select(int which) {
    if (which == GM_DIM_SEL) gb_mfk = GM_DIM;
    say("Dimmer: turn");
}

bool georgie_mfk(int dir) {
    char s[40];

    if (!dir) {
        int next = (gb_mfk + 1) % GM_STATES;

        while (next == GM_DWA || next == GM_DWB) next = (next + 1) % GM_STATES;   /* the watch channels are set on the keys */
        if (gb_mfk == GM_COLOR) lv_async_call(theme_again, NULL);   /* the buttons and apps in the new colour */
        if (next == GM_CLAR && !mode_ssb(cparam_i_get(cfg_cur_mode))) next = GM_ASC;   /* the clarifier is for SSB */
        gb_mfk = next;
        static const char *const msg[GM_STATES] = {"MFK: normal", "Band: turn for A to F, N", "Colour: turn",
                                                    "Clarifier: turn", "ASC: turn for OFF LO MED HI", "Scan hang: turn",
                                                    "Watch A: turn for its channel", "Watch B: turn for its channel",
                                                    "Scope speed: turn", "Dimmer: turn", "RF gain: turn for LO or DX",
                                                    "SWR protection: turn"};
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
            int lv = LV_CLAMP(0, param_i_get(cfg_gb_asc) + (dir > 0 ? 1 : -1), 3);

            param_i_set(cfg_gb_asc, lv);
            say(asc_name[lv]);
            return true;
        }
        case GM_HANG: {
            int h = LV_CLAMP(1, param_i_get(cfg_gb_hang) + (dir > 0 ? 1 : -1), 10);

            param_i_set(cfg_gb_hang, h);
            if (scan_mine) scan_config(250, h * 1000, SCAN_AUTO, 10.0f);
            snprintf(s, sizeof(s), "Scan hang %d s", h);
            say(s);
            return true;
        }
        case GM_DWA:
        case GM_DWB: {
            ParamInt *pp = gb_mfk == GM_DWA ? cfg_gb_dwa : cfg_gb_dwb;
            int       n  = cb_channels(band_plan(param_i_get(cfg_gb_band)));
            int       c  = param_i_get(pp) + (dir > 0 ? 1 : -1);

            if (n < 1) n = 40;
            c = c > n ? 1 : c < 1 ? n : c;
            param_i_set(pp, c);
            snprintf(s, sizeof(s), "Watch %c: channel %d", gb_mfk == GM_DWA ? 'A' : 'B', c);
            say(s);
            return true;
        }
        case GM_RFG:
            georgie_gain_toggle();
            return true;
        case GM_SWRP: {
            int v = LV_CLAMP(10, param_i_get(cfg_swr_protect) + (dir > 0 ? 5 : -5), 50);

            param_i_set(cfg_swr_protect, v);
            if (v <= 10) say("SWR protection off");
            else {
                snprintf(s, sizeof(s), "SWR protection %d.%d", v / 10, v % 10);
                say(s);
            }
            return true;
        }
        case GM_SPD: {
            int v = LV_CLAMP(1, param_i_get(cfg_gb_spd) + (dir > 0 ? 1 : -1), 3);

            param_i_set(cfg_gb_spd, v);
            say(v == 1 ? "Scope speed LO" : v == 2 ? "Scope speed MED" : "Scope speed HI");
            return true;
        }
        case GM_DIM: {
            int16_t b = screen_bright_turn(params.brightness_normal, dir > 0 ? 1 : -1);

            backlight_set_normal(b);
            snprintf(s, sizeof(s), "Brightness %d", b);
            say(s);
            return true;
        }
        default: return false;
    }
}

/* The mode kept on the channel where it has it, else the one it has */
static void keep_mode(int plan, int ch) {
    int      cur  = cparam_i_get(cfg_cur_mode);
    cb_mode_t want = cur == radio_mode_nfm ? CB_FM : cur == radio_mode_usb ? CB_USB : cur == radio_mode_lsb ? CB_LSB :
                     cur == radio_mode_am || cur == radio_mode_sam ? CB_AM : CB_MODES;

    if (want < CB_MODES && !(cb_channel_modes(plan, ch) & CB_MODE_BIT(want)))
        cparam_i_set(cfg_cur_mode, dialog_cb_radio_mode(cb_channel_mode(plan, ch, want)));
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
    emg = 0;
    cparam_i_set(cfg_fg_freq, f);
    keep_mode(plan, ch);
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
    lv_async_call(theme_again, NULL);       /* the buttons and the rest in the new colour */
}

void georgie_asc_cycle(void) {
    int lv = (param_i_get(cfg_gb_asc) + 1) % 4;

    param_i_set(cfg_gb_asc, lv);
    say(asc_name[lv]);
}

int georgie_asc_level(void) {
    return param_i_get(cfg_gb_asc);
}

/* Scan from the button: start on the channel the radio is on (the channels locked out of the band left out). The button
 * while it runs does nothing here: the scan's own buttons are on the next page (dialog_georgie.c) */
void georgie_scan_toggle(void) {
    int64_t      now = mono_ms();
    scan_state_t st  = scan_state();

    if (scan_mine && st != SCAN_STOPPED) return;
    if (st != SCAN_STOPPED) {
        say("Scanner is running elsewhere");
        return;
    }
    if (radio_get_state() != RADIO_RX) {
        say("Scan: not while transmitting");
        return;
    }
    int band = param_i_get(cfg_gb_band);
    int n    = cb_channels(band_plan(band));
    int ch   = band_channel(band, cparam_i_get(cfg_fg_freq));

    if (n <= 0) return;
    emg = 0;
    scan_init(n);
    scan_config(250, param_i_get(cfg_gb_hang) * 1000, SCAN_AUTO, 10.0f);
    for (int i = 0; i < n; i++)
        if (lock_get(band, i)) scan_lockout(i, true);
    if (lock_count(band, n) >= n) {
        say("Scan: every channel is locked out");
        return;
    }
    scan_start(ch > 0 ? ch - 1 : 0, now);
    scan_mine = true;
    scan_seq  = meter_seq();
    scan_tune(scan_tick(now, time(NULL)));
    say("Scanning");
}

bool georgie_scan_running(void) {
    return scan_mine && scan_state() != SCAN_STOPPED;
}

bool georgie_scan_paused(void) {
    return scan_mine && scan_state() == SCAN_PAUSED;
}

void georgie_scan_stop(void) {
    if (!scan_mine) return;
    scan_end();
    say("Scan stopped");
}

/* Held on the channel by hand, or on again */
void georgie_scan_hold(void) {
    int64_t now = mono_ms();

    if (!scan_mine || scan_state() == SCAN_STOPPED) return;
    if (scan_state() == SCAN_PAUSED) {
        scan_pause(false, now);
        scan_tune(scan_tick(now, time(NULL)));
        say("Scan on");
    } else {
        scan_pause(true, now);
        say("Scan held");
    }
}

/* Out of the scan: the channel being looked at, and on to the next. Not scanning: the channel the radio is on, locked or
 * (when it was) let back in */
void georgie_scan_lockout(void) {
    char    s[40];
    int     band = param_i_get(cfg_gb_band);
    int64_t now  = mono_ms();

    if (georgie_scan_running()) {
        int i = scan_current();

        if (i < 0) return;
        lock_set(band, i, true);
        scan_lockout(i, true);
        snprintf(s, sizeof(s), "Channel %d locked out", i + 1);
        say(s);
        scan_skip(now);
        if (scan_state() == SCAN_STOPPED) {         /* nothing left to look at */
            scan_end();
            say("Scan stopped: every channel is locked out");
            return;
        }
        scan_tune(scan_tick(now, time(NULL)));
        return;
    }
    int ch = band_channel(band, cparam_i_get(cfg_fg_freq));

    if (ch < 1) {
        say("Lockout: not on a channel");
        return;
    }
    bool on = !lock_get(band, ch - 1);

    lock_set(band, ch - 1, on);
    snprintf(s, sizeof(s), "Channel %d %s", ch, on ? "locked out" : "let back in");
    say(s);
}

/* Every channel of the band back in */
void georgie_scan_unlock_all(void) {
    int band = param_i_get(cfg_gb_band);
    int n    = cb_channels(band_plan(band));

    for (int i = 0; i < n; i++) {
        lock_set(band, i, false);
        if (scan_mine) scan_lockout(i, false);
    }
    say("Lockouts cleared");
}

int georgie_scan_locked_count(void) {
    int band = param_i_get(cfg_gb_band);

    return lock_count(band, cb_channels(band_plan(band)));
}

/* The hang time, 1 2 3 5 8 s in turn */
void georgie_scan_hang_cycle(void) {
    static const int step[] = {1, 2, 3, 5, 8};
    int              h = param_i_get(cfg_gb_hang), next = step[0];
    char             s[24];

    for (size_t k = 0; k < sizeof(step) / sizeof(step[0]); k++)
        if (step[k] > h) {
            next = step[k];
            break;
        }
    param_i_set(cfg_gb_hang, next);
    if (scan_mine) scan_config(250, next * 1000, SCAN_AUTO, 10.0f);
    snprintf(s, sizeof(s), "Scan hang %d s", next);
    say(s);
}

int georgie_scan_hang(void) {
    return param_i_get(cfg_gb_hang);
}

/* ---- EMG: channel 9, then 19, then back to where it was ---- */
static void emg_goto(int ch) {
    int band = param_i_get(cfg_gb_band), plan = band_plan(band);
    int32_t f = band_base(band, ch);

    emg_grace = lv_tick_get() + 600;
    main_screen_set_freq(f);
    keep_mode(plan, ch);
}

void georgie_emg(void) {
    int band = param_i_get(cfg_gb_band), plan = band_plan(band);
    char s[24];

    if (radio_get_state() != RADIO_RX) {
        say("EMG: not while transmitting");
        return;
    }
    if (cb_channels(plan) < 19) {
        say("EMG: no channel 19 on this band");
        return;
    }
    if (georgie_scan_running()) scan_end();
    if (emg == 0) {
        emg_freq = cparam_i_get(cfg_fg_freq);
        emg_mode = cparam_i_get(cfg_cur_mode);
        emg_goto(9);
        emg = 1;
    } else if (emg == 1) {
        emg_goto(19);
        emg = 2;
    } else {
        emg_grace = lv_tick_get() + 600;
        main_screen_set_freq(emg_freq);
        cparam_i_set(cfg_cur_mode, emg_mode);
        emg = 0;
    }
    snprintf(s, sizeof(s), emg ? "EMG channel %d" : "EMG off", emg == 1 ? 9 : 19);
    say(s);
}

int georgie_emg_state(void) {
    return emg;
}

/* ---- the VOL knob in the app: volume, and by its press the squelch (the ASC's trim while the ASC is on) ---- */
static void ovl_show(int kind) {
    ovl_kind  = kind;
    ovl_until = lv_tick_get() + 2500;
}

void georgie_vol_press(void) {
    gb_volsq = !gb_volsq;
    ovl_show(!gb_volsq ? 1 : param_i_get(cfg_gb_asc) ? 3 : 2);
}

void georgie_vol(int dir) {
    if (!gb_volsq) {
        radio_change_vol(dir > 0 ? 1 : -1);
        ovl_show(1);
    } else if (param_i_get(cfg_gb_asc)) {
        param_i_set(cfg_gb_trim, LV_CLAMP(-10, param_i_get(cfg_gb_trim) + (dir > 0 ? 1 : -1), 20));
        ovl_show(3);
    } else {
        param_i_set(cfg_squelch, LV_CLAMP(0, param_i_get(cfg_squelch) + (dir > 0 ? BOARD_SQL_STEP : -BOARD_SQL_STEP), BOARD_SQL_MAX));
        ovl_show(2);
    }
    if (panel) {                    /* the bar at once, not at the next poll */
        gb_state_t st;

        read_state(&st);
        if (memcmp(&st, &shown, sizeof(st))) {
            shown = st;
            lv_obj_invalidate(panel);
        }
    }
}

/* ---- the roger beep. When a transmission with the microphone ends the radio keys again for the beep the way the Voice
 * Messages app sends its audio (radio_set_modem, audio_play): a short turn-round, then the beep. BEEP 1 a K, 650 Hz, 15 wpm;
 * BEEP 2 one beep, 800 Hz; BEEP 3 two rising chirps, a hail ---- */
#define ROGER_K_UNIT_MS 80      /* 15 wpm: 1200 / 15 */

static int roger_len(int kind) {            /* samples */
    int ms = kind == 1 ? 9 * ROGER_K_UNIT_MS : kind == 2 ? 220 : 290;

    return AUDIO_PLAY_RATE * ms / 1000;
}

/* A sweep from f0 to f1 over d samples, started at sample a: its phase and 5 ms edges */
static float roger_sweep(int t, int a, int d, float f0, float f1, float amp) {
    const int ramp = AUDIO_PLAY_RATE * 5 / 1000;

    if (t < a || t >= a + d) return 0;
    float x  = (float)(t - a) / AUDIO_PLAY_RATE, dur = (float)d / AUDIO_PLAY_RATE;
    float ph = 2.0f * (float)M_PI * (f0 * x + (f1 - f0) * x * x / (2.0f * dur));
    int   e  = t - a < a + d - 1 - t ? t - a : a + d - 1 - t;
    float g  = e < ramp ? 0.5f * (1.0f - cosf((float)M_PI * e / ramp)) : 1.0f;

    return amp * g * sinf(ph);
}

static void roger_fill(int16_t *buf, int from, int n, float amp, int kind) {
    const int unit = AUDIO_PLAY_RATE * ROGER_K_UNIT_MS / 1000;
    /* the K: dah, gap, dit, gap, dah, as on from-to in units */
    static const int on[3][2] = {{0, 3}, {4, 5}, {6, 9}};

    for (int i = 0; i < n; i++) {
        int   t = from + i;
        float v = 0;

        if (kind == 1) {
            for (int k = 0; k < 3; k++) {
                int a = on[k][0] * unit, b = on[k][1] * unit;

                v += roger_sweep(t, a, b - a, ROGER_HZ, ROGER_HZ, amp);
            }
        } else if (kind == 2) {
            v = roger_sweep(t, 0, roger_len(2), 800, 800, amp);
        } else {
            int d1 = AUDIO_PLAY_RATE * 110 / 1000, g = AUDIO_PLAY_RATE * 40 / 1000, d2 = AUDIO_PLAY_RATE * 140 / 1000;

            v = roger_sweep(t, 0, d1, 900, 1800, amp) + roger_sweep(t, d1 + g, d2, 1300, 2700, amp);
        }
        buf[i] = (int16_t)lroundf(v);
    }
}

static void *roger_thread(void *arg) {
    (void)arg;
    const int kind = param_i_get(cfg_gb_roger), total = roger_len(kind), chunk = AUDIO_PLAY_RATE / 50;
    int16_t   buf[AUDIO_PLAY_RATE / 50];
    float     amp = ROGER_AMP * powf(10.0f, (float)param_i_get(cfg_voice_msg_gain) / 20.0f);

    if (amp > 30000.0f) amp = 30000.0f;
    if (tx_player_claim()) {
        radio_set_modem(true);
        if (radio_get_modem()) {
            usleep(100000);
            for (int t = 0; t < total && !radio_get_ptt(); t += chunk) {
                int n = total - t < chunk ? total - t : chunk;

                roger_fill(buf, t, n, amp, kind);
                audio_play(buf, (size_t)n);
            }
            if (radio_get_ptt()) audio_play_flush();     /* keyed again meanwhile: the rest dropped */
            else audio_play_wait();
            radio_set_modem(false);
        }
        tx_player_release();
    }
    roger_busy = false;
    return NULL;
}

static void roger_timer_cb(lv_timer_t *t) {
    static bool     tx_prev, modem_seen;
    static uint32_t tx_since;
    bool            tx = radio_get_state() == RADIO_TX;
    int             m  = cparam_i_get(cfg_cur_mode);

    if (tx && !tx_prev) {
        tx_since   = lv_tick_get();
        modem_seen = false;
    }
    if (tx && (radio_get_modem() || roger_busy)) modem_seen = true;
    if (!tx && tx_prev && !modem_seen && !roger_busy && param_i_get(cfg_gb_roger) &&
        (mode_ssb(m) || mode_fm(m) || m == radio_mode_am || m == radio_mode_sam) && lv_tick_get() - tx_since >= 300) {
        pthread_t th;

        roger_busy = true;
        if (pthread_create(&th, NULL, roger_thread, NULL) == 0) pthread_detach(th);
        else roger_busy = false;
    }
    tx_prev = tx;
}

/* ---- the buttons' side: the beep, the power, the negative screen, the dual watch and the scope ---- */
void georgie_beep_cycle(void) {
    int v = (param_i_get(cfg_gb_roger) + 1) % 4;       /* BEEP 1, BEEP 2, BEEP 3, OFF: 1 2 3 0 */

    param_i_set(cfg_gb_roger, v);
    say(v ? (v == 1 ? "Beep 1: K, 15 wpm" : v == 2 ? "Beep 2: 800 Hz" : "Beep 3: hail") : "Beep off");
}

int georgie_beep(void) {
    return param_i_get(cfg_gb_roger);
}

void georgie_pwr_cycle(void) {
    static const float w[3] = {1.0f, 4.0f, 10.0f};
    float              cur  = param_f_get(cfg_pwr);
    int                lv   = cur <= 2.5f ? 0 : cur <= 6.5f ? 1 : 2;

    lv = (lv + 1) % 3;
    cfg_pwr_set(w[lv]);
    say(lv == 0 ? "Power LO: 1 W" : lv == 1 ? "Power MED: 4 W" : "Power HI: 10 W");
}

int georgie_pwr_level(void) {
    float cur = param_f_get(cfg_pwr);

    return cur <= 2.5f ? 0 : cur <= 6.5f ? 1 : 2;
}

void georgie_neg_toggle(void) {
    param_i_set(cfg_gb_neg, !param_i_get(cfg_gb_neg));
    say(param_i_get(cfg_gb_neg) ? "Negative screen" : "Positive screen");
    lv_async_call(theme_again, NULL);   /* the buttons and apps in the new colours */
}

bool georgie_neg(void) {
    return cfg_gb_neg && param_i_get(cfg_gb_neg) != 0;
}

void georgie_dw_toggle(void) {
    if (!param_i_get(cfg_gb_dw)) {
        if (scan_state() != SCAN_STOPPED) {
            say("Dual watch: stop the scan first");
            return;
        }
        if (param_i_get(cfg_gb_dwa) == param_i_get(cfg_gb_dwb)) {
            say("Dual watch: set two different channels");
            return;
        }
    }
    param_i_set(cfg_gb_dw, !param_i_get(cfg_gb_dw));
    char s[40];

    snprintf(s, sizeof(s), param_i_get(cfg_gb_dw) ? "Dual watch on: %d and %d" : "Dual watch off", param_i_get(cfg_gb_dwa),
             param_i_get(cfg_gb_dwb));
    say(s);
}

/* A or B: the channel the radio is on becomes that one of the pair */
void georgie_dw_set(int which) {
    int ch = band_channel(param_i_get(cfg_gb_band), cparam_i_get(cfg_fg_freq));
    char s[40];

    if (ch < 1) {
        say("Watch: tune a channel first");
        return;
    }
    param_i_set(which ? cfg_gb_dwb : cfg_gb_dwa, ch);
    snprintf(s, sizeof(s), "Watch %c is channel %d", which ? 'B' : 'A', ch);
    say(s);
}

void georgie_scope_toggle(void) {
    if (!param_i_get(cfg_gb_scope) && scan_state() != SCAN_STOPPED) {
        say("Scope: stop the scan first");
        return;
    }
    param_i_set(cfg_gb_scope, !param_i_get(cfg_gb_scope));
    say(param_i_get(cfg_gb_scope) ? "Scope on: this channel kept, the others sampled" : "Scope off");
}

void georgie_spd_cycle(void) {
    int v = param_i_get(cfg_gb_spd) % 3 + 1;

    param_i_set(cfg_gb_spd, v);
    say(v == 1 ? "Scope speed LO" : v == 2 ? "Scope speed MED" : "Scope speed HI");
}

int georgie_spd(void) {
    return param_i_get(cfg_gb_spd);
}

bool georgie_dw(void) {
    return param_i_get(cfg_gb_dw) != 0;
}

bool georgie_scope(void) {
    return param_i_get(cfg_gb_scope) != 0;
}

/* ---- the monitor, the RF gain LO / DX, and the memories ---- */
void georgie_mon_toggle(void) {
    if (!mon_on) {
        asc_release();                   /* the squelch back as the knob has it */
        mon_saved = param_i_get(cfg_squelch);
        mon_on    = true;
        param_i_set(cfg_squelch, 0);
        say("Monitor: squelch open");
    } else {
        mon_on = false;
        param_i_set(cfg_squelch, mon_saved);
        say("Monitor off");
    }
}

bool georgie_mon(void) {
    return mon_on;
}

#define GAIN_LO 35
#define GAIN_DX 63

void georgie_gain_toggle(void) {
    bool dx = param_i_get(cfg_rfgain) >= 50;

    param_i_set(cfg_rfgain, dx ? GAIN_LO : GAIN_DX);
    say(dx ? "RF gain LO (local)" : "RF gain DX");
}

bool georgie_dx(void) {
    return param_i_get(cfg_rfgain) >= 50;
}

static ParamInt *mem_param(int i) {
    ParamInt *const p[4] = {cfg_gb_m1, cfg_gb_m2, cfg_gb_m3, cfg_gb_m4};

    return p[LV_CLAMP(0, i, 3)];
}

/* The channel in memory i (0 to 3), 0 when it is empty */
int georgie_mem_channel(int i) {
    int v = param_i_get(mem_param(i));

    return v & 0x10000 ? v & 0x7f : 0;
}

void georgie_mem_store(int i) {
    int band = param_i_get(cfg_gb_band);
    int ch   = band_channel(band, cparam_i_get(cfg_fg_freq));
    char s[40];

    if (ch < 1) {
        say("Memory: tune a channel first");
        return;
    }
    param_i_set(mem_param(i), 0x10000 | cparam_i_get(cfg_cur_mode) << 10 | band << 7 | ch);
    snprintf(s, sizeof(s), "M%d stored: channel %d", i + 1, ch);
    say(s);
}

void georgie_mem_recall(int i) {
    int v = param_i_get(mem_param(i));
    char s[40];

    if (!(v & 0x10000)) {
        snprintf(s, sizeof(s), "M%d is empty: hold it to store", i + 1);
        say(s);
        return;
    }
    if (radio_get_state() != RADIO_RX) {
        say("Memory: not while transmitting");
        return;
    }
    int ch = v & 0x7f, band = v >> 7 & 7, mode = v >> 10 & 0x3f;
    int32_t f = band_base(band, ch);

    if (!f || band >= BANDS) return;
    emg = 0;
    param_i_set(cfg_gb_band, band);
    main_screen_set_freq(f);
    cparam_i_set(cfg_cur_mode, mode);
    snprintf(s, sizeof(s), "M%d: channel %d", i + 1, ch);
    say(s);
}
