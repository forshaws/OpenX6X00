/*
 *  SPDX-License-Identifier: LGPL-2.1-or-later
 *
 *  OpenX6X00 - YSF (Modes > YSF): the radio linked to a YSF reflector over the internet. First version: a plain
 *  window, the link's state, who talks on the reflector and the last heard, Connect and a 3 s test stream. The helper
 *  (rootfs/usr/sbin/x6100-ysf, its header has the protocol and the lines of its socket) links to the reflector set in
 *  ysf.conf and sends the YSFD packets; this window only starts it, reads its lines and shows them. Nothing here
 *  keys the radio and nothing goes out over the air: the stream is on the internet alone.
 *
 *  The link runs in the internet voice apps' session (ysf.c, voice_net.c) as Zello's and SVXConnect's do: with this
 *  window open the radio's PTT key talks on the reflector from the hand mic and never keys the radio. What the
 *  reflector sends is decoded here (ysf_voice.c) and plays on the speaker. The AMBE pen test is the helper's own run.
 *
 *  The reflector is HOST= in ysf.conf (BOARD_DATA/ysf), the callsign is the radio's (Settings > General). Closing the
 *  window unlinks.
 *
 *  Copyright (c) 2026 Joeri Van Dooren ON6URE / Guru-RF
 */
#include "dialog_ysf.h"

#include "board.h"
#include "events.h"
#include "gui_events.h"
#include "buttons.h"
#include "i18n.h"
#include "keyboard.h"
#include "msg_box.h"
#include "params/params.h"
#include "radio.h"
#include "styles.h"
#include "theme.h"
#include "voice_focus.h"
#include "ysf.h"
#include "ysf_voice.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef X6100_SBIN
#define X6100_SBIN "/usr/sbin"
#endif

#define HELPER     X6100_SBIN "/x6100-ysf"
#define YSF_DIR    BOARD_DATA "/ysf"
#define YSF_LOG    BOARD_DATA "/app_logs/ysf.txt"
#define LOG_MAX    (256 * 1024)
#define REAP_MS    3000     /* the helper unlinks and exits; after this it is killed */
#define STATUS_MS  250

extern char **environ;

static void construct_cb(lv_obj_t *parent);
static void destruct_cb(void);
static void conn_cb(button_data_t *b);
static void test_cb(button_data_t *b);
static void ambe_cb(button_data_t *b);
static const char *conn_label(void);
static const char *test_label(void);

static button_data_t btn_conn = {.type = BTN_TEXT_FN, .label_fn = conn_label, .press = conn_cb};
static button_data_t btn_test = {.type = BTN_TEXT_FN, .label_fn = test_label, .press = test_cb};
static button_data_t btn_ambe = {.type = BTN_TEXT, .label = "AMBE\ntest", .press = ambe_cb};

static buttons_page_t page_1 = {{&btn_conn, &btn_test, &btn_ambe}};

static dialog_t dialog = {
    .run          = false,
    .construct_cb = construct_cb,
    .destruct_cb  = destruct_cb,
    .btn_page     = &page_1,
};

dialog_t *dialog_ysf = &dialog;

/* ---------- the helper and what it says ---------- */

static pid_t      pid = -1;             /* the AMBE pen test's helper, -1 none */
static int        fd  = -1;             /* its socket */
static pid_t      reaping = -1;         /* a helper told to end: waited for in the timer */
static uint64_t   reap_since;
static char       ambe_msg[112];        /* the vocoder pen test result, kept across links */
static bool       ambe_run;             /* the helper running is the pen test */
static ysf_status_t ys;                 /* the link, from the session */

static uint64_t now_ms(void) {
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

/* One line of the pen test helper's */
static void line(char *text) {
    if (!strncmp(text, "ambe ", 5)) snprintf(ambe_msg, sizeof(ambe_msg), "%s", text + 5);
}

static int open_log(posix_spawn_file_actions_t *fa) {
    struct stat sb;
    int         flags = O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, f;

    mkdir(BOARD_DATA "/app_logs", 0755);
    if (stat(YSF_LOG, &sb) == 0 && sb.st_size > LOG_MAX) flags |= O_TRUNC;
    f = open(YSF_LOG, flags, 0644);
    if (f >= 0) posix_spawn_file_actions_adddup2(fa, f, 2);
    else posix_spawn_file_actions_addopen(fa, 2, "/dev/null", O_WRONLY, 0);
    return f;
}

/* The GUI's environment with this build's data folder for the helper */
static char **helper_env(void) {
    static char *ours = "X6100_YSF_DIR=" YSF_DIR;
    size_t       n = 0, k = 0;

    while (environ[n]) n++;
    char **env = calloc(n + 2, sizeof(char *));

    if (!env) return NULL;
    for (size_t i = 0; i < n; i++)
        if (strncmp(environ[i], "X6100_YSF_DIR=", 14) != 0) env[k++] = environ[i];
    env[k++] = ours;
    return env;
}

static bool launch(const char *mode) {
    int                        sv[2];
    posix_spawn_file_actions_t fa;
    posix_spawnattr_t          attr;
    sigset_t                   none, dfl;
    char                       call[24];
    char                      *argv[] = {(char *)HELPER, (char *)mode, call, NULL};
    char                     **env    = helper_env();
    pid_t                      p;

    snprintf(call, sizeof(call), "%s", params.callsign.x);
    if (!env) return false;
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0) {
        free(env);
        return false;
    }
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, sv[1], 0);
    posix_spawn_file_actions_adddup2(&fa, sv[1], 1);
    int log_fd = open_log(&fa);

    posix_spawnattr_init(&attr);
    sigemptyset(&none);
    sigemptyset(&dfl);
    sigaddset(&dfl, SIGTERM);
    sigaddset(&dfl, SIGPIPE);
    sigaddset(&dfl, SIGINT);
    sigaddset(&dfl, SIGCHLD);
    posix_spawnattr_setsigmask(&attr, &none);
    posix_spawnattr_setsigdefault(&attr, &dfl);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF);
    int r = posix_spawn(&p, HELPER, &fa, &attr, argv, env);

    posix_spawn_file_actions_destroy(&fa);
    posix_spawnattr_destroy(&attr);
    free(env);
    close(sv[1]);
    if (log_fd >= 0) close(log_fd);
    if (r != 0) {
        close(sv[0]);
        return false;
    }
    pid      = p;
    fd       = sv[0];
    ambe_run = true;
    return true;
}

/* The socket closed: the helper unlinks and exits; the timer waits for it (reap_check) */
static void helper_end(void) {
    if (fd >= 0) close(fd);
    fd = -1;
    if (pid > 0) {
        reaping    = pid;
        reap_since = now_ms();
    }
    pid      = -1;
    ambe_run = false;
}

static void reap_check(void) {
    if (reaping <= 0) return;
    if (waitpid(reaping, NULL, WNOHANG) == reaping) {
        reaping = -1;
    } else if (now_ms() - reap_since > REAP_MS) {
        kill(reaping, SIGKILL);
        waitpid(reaping, NULL, 0);
        reaping = -1;
    }
}

/* ---------- the window ---------- */

static lv_obj_t   *hdr_live, *hdr_call, *hdr_clock, *call_lbl, *box_lbl, *time_lbl, *lvl_bar, *pen_lbl, *last_lbl,
                  *banner_name, *banner_right, *heard_hint, *heard_call, *heard_info;
static int         heard_rows;
static lv_timer_t *status_timer;
static bool        was_on;
static bool        was_tx;

static const char *conn_label(void) {
    return ys.on ? "Disconnect" : "Connect";
}

static const char *test_label(void) {
    return ys.tx_on ? "Stop\ntest" : "Test\nstream";
}

static void mmss(char *out, size_t n, unsigned secs) {
    snprintf(out, n, "%02u:%02u", secs / 60 % 100, secs % 60);
}

static void hms(char *out, size_t n, time_t t) {
    struct tm tm;

    localtime_r(&t, &tm);
    snprintf(out, n, "%02d:%02d:%02d", tm.tm_hour, tm.tm_min, tm.tm_sec);
}

static void show(void) {
    char buf[256], a[16], b[16];

    if (!call_lbl) return;
    hms(buf, sizeof(buf), time(NULL));
    lv_label_set_text(hdr_clock, buf);
    lv_label_set_text(hdr_live, ys.conn == YSF_ONLINE ? "LIVE" : ys.conn == YSF_OFF ? "OFFLINE" : "...");
    lv_label_set_text(hdr_call, params.callsign.x);

    /* the big line: who talks, our own over, or the last station, dim */
    const char *who = ys.tx_on ? params.callsign.x : ys.talking ? ys.talker : ys.n_heard ? ys.heard[0].call : "--";
    bool        busy = ys.tx_on || ys.talking;

    lv_label_set_text(call_lbl, who);
    lv_obj_set_style_text_color(call_lbl, busy ? TC(text_value) : TC(text_mute), 0);
    lv_label_set_text(box_lbl, ys.tx_on ? "TX" : ys.talking ? "BUSY" : ys.conn == YSF_ONLINE ? "IDLE" : "OFF");
    lv_obj_set_style_text_color(box_lbl, ys.tx_on ? TC(err_strong) : busy ? TC(ok) : TC(text_dim), 0);
    mmss(buf, sizeof(buf), busy ? ys.secs : ys.n_heard ? ys.heard[0].secs : 0);
    lv_label_set_text(time_lbl, buf);
    lv_obj_set_style_text_color(time_lbl, busy ? TC(text_value) : TC(text_mute), 0);

    lv_bar_set_value(lvl_bar, ys.talking ? ysf_voice_level() : 0, LV_ANIM_OFF);
    lv_label_set_text(pen_lbl, ambe_msg);

    if (ys.n_heard) {
        hms(a, sizeof(a), ys.heard[0].when);
        snprintf(buf, sizeof(buf), "#%06x LAST# %s %s %s", theme_hex(TC_info), a, ys.heard[0].dest[0] ? "TO" : "",
                 ys.heard[0].dest);
    } else {
        snprintf(buf, sizeof(buf), "#%06x LAST# --", theme_hex(TC_info));
    }
    lv_label_set_text(last_lbl, buf);

    /* the banner: the reflector, or why not */
    switch (ys.conn) {
        case YSF_ONLINE:
            lv_label_set_text(banner_name, ys.name);
            lv_label_set_text(banner_right, ys.where);
            break;
        case YSF_CONNECTING:
            lv_label_set_text(banner_name, _("Linking..."));
            lv_label_set_text(banner_right, "");
            break;
        case YSF_RETRY:
            snprintf(buf, sizeof(buf), "%s: %s", _("Trying again"), ys.why);
            lv_label_set_text(banner_name, buf);
            lv_label_set_text(banner_right, "");
            break;
        case YSF_ERROR:
            snprintf(buf, sizeof(buf), "%s: %s", _("Stopped"), ys.why);
            lv_label_set_text(banner_name, buf);
            lv_label_set_text(banner_right, "");
            break;
        default:
            lv_label_set_text(banner_name, _("Not linked"));
            lv_label_set_text(banner_right, _("press Connect"));
            break;
    }

    lv_label_set_text(heard_hint, ys.conn == YSF_ONLINE ? _("PTT key talks") : "");
    char calls[256] = "", info[256] = "";

    for (int i = 0; i < ys.n_heard && i < heard_rows; i++) {
        size_t n1 = strlen(calls), n2 = strlen(info);

        hms(a, sizeof(a), ys.heard[i].when);
        mmss(b, sizeof(b), ys.heard[i].secs);
        snprintf(calls + n1, sizeof(calls) - n1, "%s%s", i ? "\n" : "", ys.heard[i].call);
        snprintf(info + n2, sizeof(info) - n2, "%s%s  %s", i ? "\n" : "", a, b);
    }
    lv_label_set_text(heard_call, calls);
    lv_label_set_text(heard_info, info);
}

static void status_cb(lv_timer_t *t) {
    char    rec[512];
    ssize_t n = -1;

    (void)t;
    reap_check();
    while (fd >= 0 && (n = recv(fd, rec, sizeof(rec) - 1, MSG_DONTWAIT)) != 0) {
        if (n < 0) {
            if (errno == EINTR) continue;
            break;      /* EAGAIN: nothing more now */
        }
        rec[n] = 0;
        line(rec);
    }
    if (fd >= 0 && n == 0) helper_end();    /* the pen test's helper ended: its last line stays on screen */
    ysf_status(&ys);
    if (ys.on != was_on) {
        was_on = ys.on;
        buttons_refresh(&btn_conn);
    }
    if (ys.tx_on != was_tx) {
        was_tx = ys.tx_on;
        buttons_refresh(&btn_test);
    }
    show();
}

static void conn_cb(button_data_t *b) {
    (void)b;
    if (ambe_run) return;
    if (ys.on) {
        ysf_disconnect();
        status_cb(NULL);
        return;
    }
    if (!params.callsign.x[0]) {
        msg_update_text_fmt("YSF: %s", _("set your callsign first (Settings > General)"));
        return;
    }
    if (!ysf_connect()) msg_update_text_fmt("YSF: %s", _("the helper could not start"));
    status_cb(NULL);
}

/* The AMBE vocoder pen on the USB host port: the helper asks it for its product ID and says what came back */
static void ambe_cb(button_data_t *b) {
    (void)b;
    if (ys.on) {
        msg_update_text_fmt("YSF: %s", _("disconnect first"));
        return;
    }
    if (reaping > 0) {
        msg_update_text_fmt("YSF: %s", _("wait a moment"));
        return;
    }
    snprintf(ambe_msg, sizeof(ambe_msg), "%s", _("AMBE pen: testing..."));
    if (!launch("ambe")) snprintf(ambe_msg, sizeof(ambe_msg), "%s", _("the helper could not start"));
    status_cb(NULL);
}

static void test_cb(button_data_t *b) {
    (void)b;
    if (!ys.on || ys.conn != YSF_ONLINE) {
        msg_update_text_fmt("YSF: %s", _("link to a reflector first"));
        return;
    }
    ysf_command(ys.tx_on ? "tx stop" : "tx test");
}

static void key_cb(lv_event_t *e) {
    switch (*((uint32_t *)lv_event_get_param(e))) {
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

static lv_obj_t *rect(lv_coord_t x, lv_coord_t y, lv_coord_t w, lv_coord_t h, lv_color_t c) {
    lv_obj_t *o = lv_obj_create(dialog.obj);

    lv_obj_remove_style_all(o);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_bg_color(o, c, 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_clear_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    return o;
}

static lv_obj_t *text(lv_coord_t x, lv_coord_t y, lv_coord_t w, const lv_font_t *font, lv_color_t color,
                      lv_text_align_t align) {
    lv_obj_t *l = lv_label_create(dialog.obj);

    lv_label_set_recolor(l, true);
    lv_label_set_long_mode(l, LV_LABEL_LONG_CLIP);
    lv_obj_set_width(l, w);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, color, 0);
    lv_obj_set_style_text_align(l, align, 0);
    lv_obj_set_pos(l, x, y);
    lv_label_set_text(l, "");
    return l;
}

/* The dashboard's layout (DIALOG_W x DIALOG_H, about 796 x 300): a red bar, the big callsign with its state box and
 * timer, the level, the last station, the reflector's blue banner and the stations heard */
static void build(void) {
    const lv_coord_t w = DIALOG_W;
    lv_obj_t        *o;

    rect(0, 0, w, 30, TC(err_strong));
    o = rect(8, 4, 52, 22, TC(text_value));
    lv_obj_set_style_radius(o, 4, 0);
    lv_label_set_text(text(8, 5, 52, &sony_18, TC(dialog), LV_TEXT_ALIGN_CENTER), "YSF");
    o = rect(68, 4, 84, 22, TC(info));
    lv_obj_set_style_radius(o, 4, 0);
    hdr_live = text(68, 5, 84, &sony_18, TC(text_value), LV_TEXT_ALIGN_CENTER);
    hdr_call = text(166, 4, 160, &sony_22, TC(text_value), LV_TEXT_ALIGN_LEFT);
    hdr_clock = text(w - 400, 4, 388, &sony_22, TC(text_value), LV_TEXT_ALIGN_RIGHT);

    call_lbl = text(14, 30, 520, &sony_60, TC(text_mute), LV_TEXT_ALIGN_LEFT);
    box_lbl  = text(w - 190, 38, 176, &sony_28, TC(text_dim), LV_TEXT_ALIGN_RIGHT);
    time_lbl = text(w - 220, 76, 206, &sony_44, TC(text_mute), LV_TEXT_ALIGN_RIGHT);

    lv_label_set_text(text(14, 116, 56, &sony_18, TC(info), LV_TEXT_ALIGN_LEFT), "LVL");
    lvl_bar = lv_bar_create(dialog.obj);
    lv_obj_set_pos(lvl_bar, 64, 118);
    lv_obj_set_size(lvl_bar, 460, 14);
    lv_bar_set_range(lvl_bar, 0, 100);
    lv_obj_set_style_bg_color(lvl_bar, TC(panel), LV_PART_MAIN);
    lv_obj_set_style_bg_color(lvl_bar, TC(info), LV_PART_INDICATOR);
    lv_obj_set_style_radius(lvl_bar, 2, LV_PART_MAIN);
    lv_obj_set_style_radius(lvl_bar, 2, LV_PART_INDICATOR);
    pen_lbl = text(536, 114, w - 546, &sony_16, TC(text_dim), LV_TEXT_ALIGN_RIGHT);

    last_lbl = text(14, 140, w - 28, &sony_24, TC(text), LV_TEXT_ALIGN_LEFT);

    rect(0, 170, w, 32, TC(info));
    banner_name  = text(14, 172, w - 260, &sony_26, TC(text_value), LV_TEXT_ALIGN_LEFT);
    banner_right = text(w - 250, 176, 236, &sony_20, TC(text_value), LV_TEXT_ALIGN_RIGHT);

    lv_label_set_text(text(14, 208, 160, &sony_20, TC(err_strong), LV_TEXT_ALIGN_LEFT), "HEARD");
    heard_hint = text(w - 340, 208, 326, &sony_18, TC(text_dim), LV_TEXT_ALIGN_RIGHT);

    heard_rows = (DIALOG_H - 236) / 27;
    if (heard_rows < 1) heard_rows = 1;
    if (heard_rows > YSF_HEARD_MAX) heard_rows = YSF_HEARD_MAX;
    heard_call = text(14, 234, 380, &sony_22, TC(text), LV_TEXT_ALIGN_LEFT);
    heard_info = text(w - 380, 234, 366, &sony_22, TC(text_dim), LV_TEXT_ALIGN_RIGHT);
    lv_obj_set_style_text_line_space(heard_call, 3, 0);
    lv_obj_set_style_text_line_space(heard_info, 3, 0);
}

static void construct_cb(lv_obj_t *parent) {
    dialog.obj = dialog_init(parent);
    buttons_load_page(&page_1);
    ysf_window_opened();

    build();

    lv_group_add_obj(keyboard_group, dialog.obj);
    lv_obj_add_event_cb(dialog.obj, key_cb, LV_EVENT_KEY, NULL);
    voice_focus_hint("YSF, linked to a reflector over the internet. Connect, then hold the PTT key to talk");
    lv_group_focus_obj(dialog.obj);
    lv_group_set_editing(keyboard_group, true);

    ysf_status(&ys);
    was_on = ys.on;
    was_tx = ys.tx_on;
    status_timer = lv_timer_create(status_cb, STATUS_MS, NULL);
    status_cb(NULL);
}

/* Closing the window unlinks: the helper sees the socket end */
static void destruct_cb(void) {
    ysf_window_closed();
    ysf_voice_stop();
    if (status_timer) lv_timer_del(status_timer);
    status_timer = NULL;
    helper_end();
    for (uint64_t t0 = now_ms(); reaping > 0 && now_ms() - t0 < 1500;) {    /* its unlink is quick */
        if (waitpid(reaping, NULL, WNOHANG) == reaping) reaping = -1;
        else usleep(20000);
    }
    reap_check();
    lv_group_remove_obj(dialog.obj);
    call_lbl = NULL;
}
