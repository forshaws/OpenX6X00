/*
 *  SPDX-License-Identifier: LGPL-2.1-or-later
 *
 *  Georgie Boy as an app: opened from the APP grid it puts the Georgie Boy theme on the main screen (the theme set in
 *  Settings comes back when the app closes) and brings its own buttons: Band, Colour, ASC, Scan, Exit. The window
 *  itself is nothing to see: the display is georgie_panel.c's. The MFK press and turns go to georgie_mfk().
 */

#include "dialog_georgie.h"

#include "buttons.h"
#include "georgie_panel.h"
#include "gui_events.h"
#include "cfg/cfg_api.h"
#include "keyboard.h"
#include "msg_box.h"
#include "params/params.h"
#include "radio.h"
#include "screen_main.h"
#include "theme.h"

#include <stdio.h>
#include <strings.h>

static bool switching;      /* the theme is being put on: the window closes and opens again, nothing to restore */

static void switch_async(void *arg) {
    (void)arg;
    switching = true;
    main_screen_set_theme(THEME_GEORGIE_NAME);      /* closes the apps, and builds the screen again */
    switching = false;
    main_screen_start_app(ACTION_APP_GEORGIE);      /* now on the theme */
}

static void retheme_async(void *arg) {
    (void)arg;
    bool open = dialog_type_is_run(dialog_georgie);

    switching = true;
    main_screen_set_theme(THEME_GEORGIE_NAME);
    switching = false;
    if (open) main_screen_start_app(ACTION_APP_GEORGIE);
}

void dialog_georgie_retheme(void) {
    lv_async_call(retheme_async, NULL);
}

static void restore_async(void *arg) {
    (void)arg;
    if (theme_georgie) main_screen_set_theme(params.theme_name.x);
}

static void exit_cb(button_data_t *b) {
    (void)b;
    dialog_destruct();
}

static button_data_t btn_mon, btn_emg, btn_asc, btn_scan, btn_more;
static button_data_t btn_nb, btn_hicut, btn_ng, btn_pwr, btn_next;
static button_data_t btn_beep, btn_gain, btn_neg, btn_watch, btn_next3;
static button_data_t btn_m1, btn_m2, btn_m3, btn_m4, btn_back5;
static button_data_t btn_dw, btn_wa, btn_wb, btn_scope, btn_back4;
static button_data_t btn_lock, btn_hold, btn_hang, btn_unlock, btn_stop;

static buttons_page_t page_main = {.items = {&btn_mon, &btn_emg, &btn_asc, &btn_scan, &btn_more}};
static buttons_page_t page_more = {.items = {&btn_nb, &btn_hicut, &btn_ng, &btn_pwr, &btn_next}};
static buttons_page_t page_p3   = {.items = {&btn_beep, &btn_gain, &btn_neg, &btn_watch, &btn_next3}};
static buttons_page_t page_mem  = {.items = {&btn_m1, &btn_m2, &btn_m3, &btn_m4, &btn_back5}};
static buttons_page_t page_watch = {.items = {&btn_dw, &btn_wa, &btn_wb, &btn_scope, &btn_back4}};
static buttons_page_t page_scan = {.items = {&btn_lock, &btn_hold, &btn_hang, &btn_unlock, &btn_stop}};

/* The page the app's own buttons come back to: the scan's while it runs */
static buttons_page_t *home(void) {
    return georgie_scan_running() ? &page_scan : &page_main;
}

/* The marks of the filter buttons as the settings are */
static void marks_update(void) {
    buttons_mark(&btn_nb, param_i_get(cfg_nb) != 0);
    buttons_mark(&btn_hicut, param_i_get(cfg_nr) != 0);
    buttons_mark(&btn_ng, param_i_get(cfg_vox_on) != 0);
    buttons_mark(&btn_mon, georgie_mon());
    buttons_mark(&btn_gain, georgie_dx());
    buttons_mark(&btn_beep, georgie_beep() != 0);
    buttons_mark(&btn_neg, georgie_neg());
    buttons_mark(&btn_dw, georgie_dw());
    buttons_mark(&btn_scope, georgie_scope());
}

void dialog_georgie_sync(void) {
    if (!dialog_type_is_run(dialog_georgie)) return;
    marks_update();
    buttons_refresh(&btn_emg);
    buttons_refresh(&btn_asc);
    buttons_refresh(&btn_hold);
    buttons_refresh(&btn_hang);
    buttons_refresh(&btn_unlock);
    buttons_refresh(&btn_pwr);
    buttons_refresh(&btn_gain);
    buttons_refresh(&btn_m1);
    buttons_refresh(&btn_m2);
    buttons_refresh(&btn_m3);
    buttons_refresh(&btn_m4);
    buttons_refresh(&btn_beep);
    buttons_refresh(&btn_wa);
    buttons_refresh(&btn_wb);

    buttons_page_t *cur = buttons_get_cur_page();

    if (georgie_scan_running() && cur == &page_main) buttons_load_page(&page_scan);
    else if (!georgie_scan_running() && cur == &page_scan) buttons_load_page(&page_main);
}

static const char *emg_label(void) {
    static const char *const t[3] = {"EMG:\nNORM", "EMG:\n9", "EMG:\n19"};

    return t[georgie_emg_state() % 3];
}

static const char *asc_label(void) {
    static const char *const t[4] = {"ASC:\nOFF", "ASC:\nLO", "ASC:\nMED", "ASC:\nHI"};

    return t[georgie_asc_level() & 3];
}

static const char *pwr_label(void) {
    static const char *const t[3] = {"PWR:\nLO 1W", "PWR:\nMED 4W", "PWR:\nHI 10W"};

    return t[georgie_pwr_level() % 3];
}

static const char *beep_label(void) {
    static const char *const t[4] = {"Beep:\nOFF", "Beep:\n1", "Beep:\n2", "Beep:\n3"};

    return t[georgie_beep() & 3];
}

static const char *gain_label(void) {
    return georgie_dx() ? "Gain:\nDX" : "Gain:\nLO";
}

static const char *mem_label(int i) {
    static char s[4][16];
    int         ch = georgie_mem_channel(i);

    if (ch) snprintf(s[i], sizeof(s[i]), "M%d:\n%d", i + 1, ch);
    else snprintf(s[i], sizeof(s[i]), "M%d:\n--", i + 1);
    return s[i];
}

static const char *m1_label(void) { return mem_label(0); }
static const char *m2_label(void) { return mem_label(1); }
static const char *m3_label(void) { return mem_label(2); }
static const char *m4_label(void) { return mem_label(3); }

static const char *wa_label(void) {
    static char s[24];

    snprintf(s, sizeof(s), "A:\n%d", param_i_get(cfg_gb_dwa));
    return s;
}

static const char *wb_label(void) {
    static char s[24];

    snprintf(s, sizeof(s), "B:\n%d", param_i_get(cfg_gb_dwb));
    return s;
}

static const char *hold_label(void) {
    return georgie_scan_paused() ? "Resume" : "Hold";
}

static const char *hang_label(void) {
    static char s[24];

    snprintf(s, sizeof(s), "Hang:\n%d s", georgie_scan_hang());
    return s;
}

static const char *unlock_label(void) {
    static char s[24];

    snprintf(s, sizeof(s), "Unlock:\n%d", georgie_scan_locked_count());
    return s;
}

static void mon_cb(button_data_t *b) {
    (void)b;
    georgie_mon_toggle();
    dialog_georgie_sync();
}

static void emg_cb(button_data_t *b) {
    (void)b;
    georgie_emg();
    dialog_georgie_sync();
}

static void asc_cb(button_data_t *b) {
    (void)b;
    georgie_asc_cycle();
    dialog_georgie_sync();
}

static void scan_cb(button_data_t *b) {
    (void)b;
    georgie_scan_toggle();
    dialog_georgie_sync();
}

static void more_cb(button_data_t *b) {
    (void)b;
    buttons_load_page(&page_more);
}

static void next_cb(button_data_t *b) {
    (void)b;
    buttons_load_page(&page_p3);
}

static void pwr_cb(button_data_t *b) {
    (void)b;
    georgie_pwr_cycle();
    dialog_georgie_sync();
}

static void beep_cb(button_data_t *b) {
    (void)b;
    georgie_beep_cycle();
    dialog_georgie_sync();
}

static void gain_cb(button_data_t *b) {
    (void)b;
    georgie_gain_toggle();
    dialog_georgie_sync();
}

static void next3_cb(button_data_t *b) {
    (void)b;
    buttons_load_page(&page_mem);
}

static void mem_recall(int i) {
    georgie_mem_recall(i);
    dialog_georgie_sync();
}

static void mem_store(int i) {
    georgie_mem_store(i);
    dialog_georgie_sync();
}

static void m1_cb(button_data_t *b) { (void)b; mem_recall(0); }
static void m2_cb(button_data_t *b) { (void)b; mem_recall(1); }
static void m3_cb(button_data_t *b) { (void)b; mem_recall(2); }
static void m4_cb(button_data_t *b) { (void)b; mem_recall(3); }
static void m1_hold(button_data_t *b) { (void)b; mem_store(0); }
static void m2_hold(button_data_t *b) { (void)b; mem_store(1); }
static void m3_hold(button_data_t *b) { (void)b; mem_store(2); }
static void m4_hold(button_data_t *b) { (void)b; mem_store(3); }

static void neg_cb(button_data_t *b) {
    (void)b;
    georgie_neg_toggle();
    dialog_georgie_sync();
}

static void watch_cb(button_data_t *b) {
    (void)b;
    buttons_load_page(&page_watch);
}

static void dw_cb(button_data_t *b) {
    (void)b;
    georgie_dw_toggle();
    dialog_georgie_sync();
}

static void wa_cb(button_data_t *b) {
    (void)b;
    georgie_dw_set(0);
    dialog_georgie_sync();
}

static void wb_cb(button_data_t *b) {
    (void)b;
    georgie_dw_set(1);
    dialog_georgie_sync();
}

static void scope_cb(button_data_t *b) {
    (void)b;
    georgie_scope_toggle();
    dialog_georgie_sync();
}

static void spd_cb(button_data_t *b) {
    (void)b;
    georgie_spd_cycle();
}

static void back_cb(button_data_t *b) {
    (void)b;
    buttons_load_page(home());
}

static void toggle(ParamInt *p, const char *name) {
    int on = !param_i_get(p);

    param_i_set(p, on);
    msg_update_text_fmt("%s %s", name, on ? "on" : "off");
    dialog_georgie_sync();
}

static void nb_cb(button_data_t *b) {
    (void)b;
    toggle(cfg_nb, "ANL NB");
}

static void hicut_cb(button_data_t *b) {
    (void)b;
    toggle(cfg_nr, "HI-CUT (NR)");
}

static void ng_cb(button_data_t *b) {
    (void)b;
    toggle(cfg_vox_on, "NG (VOX)");
}

static void lock_cb(button_data_t *b) {
    (void)b;
    georgie_scan_lockout();
    dialog_georgie_sync();
}

static void hold_cb(button_data_t *b) {
    (void)b;
    georgie_scan_hold();
    dialog_georgie_sync();
}

static void hang_cb(button_data_t *b) {
    (void)b;
    georgie_scan_hang_cycle();
    dialog_georgie_sync();
}

static void unlock_cb(button_data_t *b) {
    (void)b;
    georgie_scan_unlock_all();
    dialog_georgie_sync();
}

static void stop_cb(button_data_t *b) {
    (void)b;
    georgie_scan_stop();
    dialog_georgie_sync();
}

/* The buttons: Band, EMG, ASC, Scan, More (the filters and the roger beep; held, it leaves the app). While the scan
 * runs its own page: Lockout, Hold, Hang time, Unlock all, Stop */
static button_data_t btn_mon    = {.type = BTN_TEXT, .label = "Mon", .press = mon_cb};
static button_data_t btn_emg    = {.type = BTN_TEXT_FN, .label_fn = emg_label, .press = emg_cb};
static button_data_t btn_asc    = {.type = BTN_TEXT_FN, .label_fn = asc_label, .press = asc_cb};
static button_data_t btn_scan   = {.type = BTN_TEXT, .label = "Scan", .press = scan_cb};
static button_data_t btn_more   = {.type = BTN_TEXT, .label = "More", .press = more_cb, .hold = exit_cb};
static button_data_t btn_nb     = {.type = BTN_TEXT, .label = "ANL NB", .press = nb_cb};
static button_data_t btn_hicut  = {.type = BTN_TEXT, .label = "HI-CUT", .press = hicut_cb};
static button_data_t btn_ng     = {.type = BTN_TEXT, .label = "NG", .press = ng_cb};
static button_data_t btn_pwr    = {.type = BTN_TEXT_FN, .label_fn = pwr_label, .press = pwr_cb};
static button_data_t btn_next   = {.type = BTN_TEXT, .label = "Next", .press = next_cb, .hold = exit_cb};
static button_data_t btn_beep   = {.type = BTN_TEXT_FN, .label_fn = beep_label, .press = beep_cb};
static button_data_t btn_gain   = {.type = BTN_TEXT_FN, .label_fn = gain_label, .press = gain_cb};
static button_data_t btn_neg    = {.type = BTN_TEXT, .label = "Neg", .press = neg_cb};
static button_data_t btn_watch  = {.type = BTN_TEXT, .label = "Watch", .press = watch_cb};
static button_data_t btn_next3  = {.type = BTN_TEXT, .label = "Next", .press = next3_cb, .hold = exit_cb};
static button_data_t btn_m1     = {.type = BTN_TEXT_FN, .label_fn = m1_label, .press = m1_cb, .hold = m1_hold};
static button_data_t btn_m2     = {.type = BTN_TEXT_FN, .label_fn = m2_label, .press = m2_cb, .hold = m2_hold};
static button_data_t btn_m3     = {.type = BTN_TEXT_FN, .label_fn = m3_label, .press = m3_cb, .hold = m3_hold};
static button_data_t btn_m4     = {.type = BTN_TEXT_FN, .label_fn = m4_label, .press = m4_cb, .hold = m4_hold};
static button_data_t btn_back5  = {.type = BTN_TEXT, .label = "Back", .press = back_cb, .hold = exit_cb};
static button_data_t btn_dw     = {.type = BTN_TEXT, .label = "DW", .press = dw_cb};
static button_data_t btn_wa     = {.type = BTN_TEXT_FN, .label_fn = wa_label, .press = wa_cb};
static button_data_t btn_wb     = {.type = BTN_TEXT_FN, .label_fn = wb_label, .press = wb_cb};
static button_data_t btn_scope  = {.type = BTN_TEXT, .label = "Scope", .press = scope_cb, .hold = spd_cb};
static button_data_t btn_back4  = {.type = BTN_TEXT, .label = "Back", .press = back_cb, .hold = exit_cb};
static button_data_t btn_lock   = {.type = BTN_TEXT, .label = "Lockout", .press = lock_cb};
static button_data_t btn_hold   = {.type = BTN_TEXT_FN, .label_fn = hold_label, .press = hold_cb};
static button_data_t btn_hang   = {.type = BTN_TEXT_FN, .label_fn = hang_label, .press = hang_cb};
static button_data_t btn_unlock = {.type = BTN_TEXT_FN, .label_fn = unlock_label, .press = unlock_cb};
static button_data_t btn_stop   = {.type = BTN_TEXT, .label = "Stop", .press = stop_cb};

/* Another menu on the buttons (VOL, MFK): the key brings the app's own back first */
static bool buttons_back(void) {
    if (buttons_get_cur_page() == home()) return false;
    buttons_load_page(home());
    return true;
}

static void key_cb(lv_event_t *e) {
    switch (*((uint32_t *)lv_event_get_param(e))) {
        case LV_KEY_UP:
        case LV_KEY_LEFT:
            georgie_mfk(-1);
            break;
        case LV_KEY_DOWN:
        case LV_KEY_RIGHT:
            georgie_mfk(1);
            break;
        case LV_KEY_ENTER:
            if (!buttons_back()) georgie_mfk(0);
            break;
        case LV_KEY_ESC:
            if (!buttons_back()) dialog_destruct();
            break;
        case KEY_VOL_LEFT_EDIT:
        case KEY_VOL_LEFT_SELECT:
            georgie_vol(-1);
            break;
        case KEY_VOL_RIGHT_EDIT:
        case KEY_VOL_RIGHT_SELECT:
            georgie_vol(1);
            break;
        case KEY_VOL_PRESS:
            georgie_vol_press();
            break;
        default:
            break;
    }
}

static void click_cb(lv_event_t *e) {
    (void)e;
    lv_indev_t *indev = lv_indev_get_act();

    if (indev && lv_indev_get_type(indev) == LV_INDEV_TYPE_ENCODER && !buttons_back()) georgie_mfk(0);
}

static void construct_cb(lv_obj_t *parent);
static void destruct_cb(void);

static dialog_t dialog = {
    .run          = false,
    .construct_cb = construct_cb,
    .destruct_cb  = destruct_cb,
    .btn_page     = &page_main,
};

dialog_t *dialog_georgie = &dialog;

static void construct_cb(lv_obj_t *parent) {
    /* A window with nothing in it: it only takes the MFK for the display under it */
    dialog.obj = lv_obj_create(parent);
    lv_obj_remove_style_all(dialog.obj);
    lv_obj_set_size(dialog.obj, 1, 1);
    lv_obj_set_pos(dialog.obj, 0, 0);
    lv_obj_clear_flag(dialog.obj, LV_OBJ_FLAG_SCROLLABLE);
    lv_group_add_obj(keyboard_group, dialog.obj);
    lv_obj_add_event_cb(dialog.obj, key_cb, LV_EVENT_KEY, NULL);
    lv_obj_add_event_cb(dialog.obj, click_cb, LV_EVENT_CLICKED, NULL);
    lv_group_focus_obj(dialog.obj);
    lv_group_set_editing(keyboard_group, true);
    marks_update();
    if (!theme_georgie) lv_async_call(switch_async, NULL);
}

static void destruct_cb(void) {
    lv_group_remove_obj(dialog.obj);
    if (!switching && theme_georgie && strcasecmp(params.theme_name.x, THEME_GEORGIE_NAME) != 0)
        lv_async_call(restore_async, NULL);
}
