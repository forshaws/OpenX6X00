/*
 *  SPDX-License-Identifier: LGPL-2.1-or-later
 *
 *  Georgie Boy: the radio's state on the LCD of a CB radio (georgie_panel.c), a theme of its own beside Amber Trey
 */

#pragma once

#include "lvgl/lvgl.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Over the main screen from the top, height px tall; the display, the scan scope and the info line */
lv_obj_t *georgie_panel_init(lv_obj_t *parent, lv_coord_t height);

/* The MFK of the main screen (screen_main.c): dir 0 is the press, -1 / +1 a turn. The press goes round
 * normal > band (A to F) > LCD colour > clarifier (SSB) > ASC > normal; a turn changes what the press chose. True when
 * taken here, false for a turn with nothing chosen (the MFK's own control) */
bool georgie_mfk(int dir);
void georgie_next_band(void);
void georgie_next_color(void);

/* The ASC button: off, LO, MED, HI in turn (0..3) */
void georgie_asc_cycle(void);
int  georgie_asc_level(void);

/* EMG: channel 9, then 19, then back where it was; the state 0 normal, 1 CH9, 2 CH19 */
void georgie_emg(void);
int  georgie_emg_state(void);

/* The scan: the button starts it; while it runs the scan's own controls (hold, lockout of the channel, hang time) */
void georgie_scan_toggle(void);
bool georgie_scan_running(void);
bool georgie_scan_paused(void);
void georgie_scan_stop(void);
void georgie_scan_hold(void);
void georgie_scan_lockout(void);
void georgie_scan_unlock_all(void);
int  georgie_scan_locked_count(void);
void georgie_scan_hang_cycle(void);
int  georgie_scan_hang(void);

/* The VOL knob in the app: a turn sets the volume, or after the press the squelch (the ASC trim while it is on), a bar
 * over the display for a few seconds */
void georgie_vol(int dir);
void georgie_vol_press(void);
#define GM_DIM_SEL 1
void georgie_mfk_select(int which);            /* the MFK on its dimmer step */
void georgie_beep_cycle(void);                 /* BEEP 1, 2, 3, OFF */
int  georgie_beep(void);                       /* 0 off, 1..3 */
void georgie_pwr_cycle(void);                  /* LO 1 W, MED 4 W, HI 10 W */
int  georgie_pwr_level(void);                  /* 0..2 */
void georgie_neg_toggle(void);                 /* the negative screen */
bool georgie_neg(void);
void georgie_dw_toggle(void);                  /* dual watch */
void georgie_dw_set(int which);                /* 0 A, 1 B: the channel the radio is on */
bool georgie_dw(void);
void georgie_scope_toggle(void);
bool georgie_scope(void);
void georgie_spd_cycle(void);
void georgie_mon_toggle(void);                 /* the monitor: the squelch open */
bool georgie_mon(void);
void georgie_gain_toggle(void);                /* RF gain LO 35, DX 63 */
bool georgie_dx(void);
int  georgie_mem_channel(int i);               /* M1 to M4 as 0..3: its channel, 0 empty */
void georgie_mem_store(int i);
void georgie_mem_recall(int i);
int  georgie_spd(void);

/* The main knob turned diff detents at old (screen_main.c): the channel steps of the chosen band, true when it did
 * that (false when the radio is not on the 27 MHz channels: the knob tunes as it does) */
bool georgie_knob(int32_t old, int16_t diff);

#ifdef __cplusplus
}
#endif
