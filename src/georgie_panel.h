/*
 *  SPDX-License-Identifier: LGPL-2.1-or-later
 *
 *  Georgie Boy: the radio's state on the LCD of a CB radio (georgie_panel.c), a theme of its own beside Amber Trey
 */

#pragma once

#include "lvgl/lvgl.h"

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
void georgie_toggle_asc(void);
void georgie_scan_toggle(void);

/* The main knob turned diff detents at old (screen_main.c): the channel steps of the chosen band, true when it did
 * that (false when the radio is not on the 27 MHz channels: the knob tunes as it does) */
bool georgie_knob(int32_t old, int16_t diff);

#ifdef __cplusplus
}
#endif
