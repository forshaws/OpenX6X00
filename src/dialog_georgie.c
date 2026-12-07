/*
 *  SPDX-License-Identifier: LGPL-2.1-or-later
 *
 *  Georgie Boy as an app: opened from the APP grid it puts the Georgie Boy theme on the main screen (the theme set in
 *  Settings comes back when the app closes) and brings its own buttons: Band, Colour, ASC, Scan, Exit. The window
 *  itself is nothing to see: the display is georgie_panel.c's. The MFK press and turns go to georgie_mfk().
 */

#include "dialog_georgie.h"

#include "buttons.h"
#include "dialog_scan.h"
#include "georgie_panel.h"
#include "gui_events.h"
#include "keyboard.h"
#include "params/params.h"
#include "radio.h"
#include "screen_main.h"
#include "theme.h"

#include <strings.h>

static bool switching;      /* the theme is being put on: the window closes and opens again, nothing to restore */
static bool keep_theme;     /* leaving for the scanner: the theme stays */

static void switch_async(void *arg) {
    (void)arg;
    switching = true;
    main_screen_set_theme(THEME_GEORGIE_NAME);      /* closes the apps, and builds the screen again */
    switching = false;
    main_screen_start_app(ACTION_APP_GEORGIE);      /* now on the theme */
}

static void restore_async(void *arg) {
    (void)arg;
    if (theme_georgie) main_screen_set_theme(params.theme_name.x);
}

static void scan_async(void *arg) {
    (void)arg;
    dialog_scan_preset(SCAN_SRC_CB);
    keep_theme = true;
    main_screen_start_app(ACTION_APP_SCAN);         /* closes this window first */
}

static void band_cb(button_data_t *b) {
    (void)b;
    georgie_next_band();
}

static void color_cb(button_data_t *b) {
    (void)b;
    georgie_next_color();
}

static void asc_cb(button_data_t *b) {
    (void)b;
    georgie_toggle_asc();
}

static void scan_cb(button_data_t *b) {
    (void)b;
    lv_async_call(scan_async, NULL);
}

static void exit_cb(button_data_t *b) {
    (void)b;
    dialog_destruct();
}

static button_data_t btn_band   = {.type = BTN_TEXT, .label = "Band", .press = band_cb};
static button_data_t btn_color  = {.type = BTN_TEXT, .label = "Colour", .press = color_cb};
static button_data_t btn_asc    = {.type = BTN_TEXT, .label = "ASC", .press = asc_cb};
static button_data_t btn_scan   = {.type = BTN_TEXT, .label = "Scan", .press = scan_cb};
static button_data_t btn_exit   = {.type = BTN_TEXT, .label = "Exit", .press = exit_cb};

static buttons_page_t page = {.items = {&btn_band, &btn_color, &btn_asc, &btn_scan, &btn_exit}};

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
            georgie_mfk(0);
            break;
        case LV_KEY_ESC:
            dialog_destruct();
            break;
        case KEY_VOL_LEFT_EDIT:
        case KEY_VOL_LEFT_SELECT:
            radio_change_vol(-1);
            break;
        case KEY_VOL_RIGHT_EDIT:
        case KEY_VOL_RIGHT_SELECT:
            radio_change_vol(1);
            break;
        default:
            break;
    }
}

static void click_cb(lv_event_t *e) {
    (void)e;
    lv_indev_t *indev = lv_indev_get_act();

    if (indev && lv_indev_get_type(indev) == LV_INDEV_TYPE_ENCODER) georgie_mfk(0);
}

static void construct_cb(lv_obj_t *parent);
static void destruct_cb(void);

static dialog_t dialog = {
    .run          = false,
    .construct_cb = construct_cb,
    .destruct_cb  = destruct_cb,
    .btn_page     = &page,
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
    keep_theme = false;
    if (!theme_georgie) lv_async_call(switch_async, NULL);
}

static void destruct_cb(void) {
    lv_group_remove_obj(dialog.obj);
    if (!switching && !keep_theme && theme_georgie && strcasecmp(params.theme_name.x, THEME_GEORGIE_NAME) != 0)
        lv_async_call(restore_async, NULL);
    keep_theme = false;
}
