/*
 *  SPDX-License-Identifier: LGPL-2.1-or-later
 *
 *  OpenX6X00 - YSF (Modes > YSF): the radio linked to a YSF reflector over the internet. First version: a plain
 *  window, the link's state, who talks on the reflector and the last heard, Connect and a 3 s test stream. The helper
 *  (rootfs/usr/sbin/x6100-ysf, its header has the protocol and the lines of its socket) links to the reflector set in
 *  ysf.conf and sends the YSFD packets; this window only starts it, reads its lines and shows them. Nothing here
 *  keys the radio and nothing goes out over the air: the stream is on the internet alone.
 *
 *  Not yet: the voice. The stream is the protocol's packets with a placeholder frame (the helper's header says what
 *  is missing); the microphone, the vocoder and the speaker come next, and then the YSF-XTRA dashboard's layout.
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
#define HEARD_MAX  6
#define REAP_MS    3000     /* the helper unlinks and exits; after this it is killed */
#define STATUS_MS  250

extern char **environ;

typedef enum { CONN_OFF, CONN_CONNECTING, CONN_ONLINE, CONN_RETRY, CONN_ERROR } conn_t;

typedef struct {
    char     call[16];
    unsigned secs;
} heard_t;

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

static pid_t      pid = -1;             /* the helper, -1 none */
static int        fd  = -1;             /* its socket */
static pid_t      reaping = -1;         /* a helper told to end: waited for in the timer */
static uint64_t   reap_since;
static conn_t     conn;
static char       why[112], name[48], where[96], talker[16];
static char       ambe_msg[112];        /* the vocoder pen test result, kept across links */
static bool       ambe_run;             /* the helper running is the pen test, not a link */
static bool       talking, tx_on;
static heard_t    heard[HEARD_MAX];
static int        n_heard;

static uint64_t now_ms(void) {
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static void state_reset(void) {
    conn = CONN_OFF;
    why[0] = name[0] = where[0] = talker[0] = 0;
    talking = tx_on = false;
    n_heard = 0;
}

static void heard_add(const char *call, unsigned secs) {
    if (n_heard < HEARD_MAX) n_heard++;
    memmove(&heard[1], &heard[0], sizeof(heard[0]) * (size_t)(n_heard - 1));
    snprintf(heard[0].call, sizeof(heard[0].call), "%s", call);
    heard[0].secs = secs;
}

/* One line of the helper's (its header has them) */
static void line(char *text) {
    char a[16], b[96], c[64];
    int  port, s, n;

    if (!strcmp(text, "state connecting")) {
        conn = CONN_CONNECTING;
    } else if (sscanf(text, "state online %47s %95s %d", name, b, &port) == 3) {
        conn = CONN_ONLINE;
        snprintf(where, sizeof(where), "%s:%d", b, port);
    } else if (sscanf(text, "state retry %d %n", &s, &n) == 1) {
        conn = CONN_RETRY;
        snprintf(why, sizeof(why), "%s", text + n);
        talking = tx_on = false;
    } else if (!strncmp(text, "error ", 6)) {
        conn = CONN_ERROR;
        snprintf(why, sizeof(why), "%s", text + 6);
    } else if (sscanf(text, "call %15s %63s", a, c) == 2) {
        talking = true;
        snprintf(talker, sizeof(talker), "%s", a);
    } else if (sscanf(text, "end %15s %d", a, &s) == 2) {
        talking = false;
        heard_add(a, s < 0 ? 0 : (unsigned)s);
    } else if (!strncmp(text, "ambe ", 5)) {
        snprintf(ambe_msg, sizeof(ambe_msg), "%s", text + 5);
    } else if (!strcmp(text, "tx start")) {
        tx_on = true;
    } else if (!strncmp(text, "tx end", 6)) {
        tx_on = false;
    } else if (!strncmp(text, "tx refused", 10)) {
        tx_on = false;
        msg_update_text_fmt("YSF: %s", _("link to a reflector first"));
    }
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
    pid = p;
    fd  = sv[0];
    state_reset();
    ambe_run = !strcmp(mode, "ambe");
    conn     = ambe_run ? CONN_OFF : CONN_CONNECTING;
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
    state_reset();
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

static lv_obj_t   *head_lbl, *state_lbl, *talk_lbl, *heard_lbl;
static lv_timer_t *status_timer;
static bool        was_on;
static bool        was_tx;

static const char *conn_label(void) {
    return fd >= 0 && !ambe_run ? "Disconnect" : "Connect";
}

static const char *test_label(void) {
    return tx_on ? "Stop\ntest" : "Test\nstream";
}

static void show(void) {
    char buf[256];

    if (!head_lbl) return;
    lv_label_set_text_fmt(head_lbl, "#%06x YSF#  #%06x %s#", theme_hex(TC_text_head), theme_hex(TC_text_dim),
                          _("linked to a reflector over the internet, never on the air"));
    switch (conn) {
        case CONN_OFF:
            snprintf(buf, sizeof(buf), "%s", _("Not linked. Connect to the reflector in ysf.conf"));
            break;
        case CONN_CONNECTING:
            snprintf(buf, sizeof(buf), "%s", _("Linking..."));
            break;
        case CONN_ONLINE:
            snprintf(buf, sizeof(buf), "#%06x %s# %s  (%s)", theme_hex(TC_accent), _("Linked"), name, where);
            break;
        case CONN_RETRY:
            snprintf(buf, sizeof(buf), "%s: %s", _("Trying again"), why);
            break;
        default:
            snprintf(buf, sizeof(buf), "%s: %s", _("Stopped"), why);
            break;
    }
    lv_label_set_text(state_lbl, buf);
    if (tx_on) snprintf(buf, sizeof(buf), "#%06x %s# %s", theme_hex(TC_accent), _("Sending"), params.callsign.x);
    else if (talking) snprintf(buf, sizeof(buf), "#%06x %s# %s", theme_hex(TC_accent), _("Heard"), talker);
    else snprintf(buf, sizeof(buf), "%s", ambe_msg);
    lv_label_set_text(talk_lbl, buf);

    buf[0] = 0;
    for (int i = 0; i < n_heard; i++) {
        size_t len = strlen(buf);

        snprintf(buf + len, sizeof(buf) - len, "%s  %us\n", heard[i].call, heard[i].secs);
    }
    lv_label_set_text(heard_lbl, buf);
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
    if (fd >= 0 && n == 0) {        /* the helper ended: its last line (an error) stays on screen */
        conn_t last = conn;
        char   keep[sizeof(why)];

        snprintf(keep, sizeof(keep), "%s", why);
        helper_end();
        if (last == CONN_ERROR) {
            conn = CONN_ERROR;
            snprintf(why, sizeof(why), "%s", keep);
        }
    }
    if ((fd >= 0 && !ambe_run) != was_on) {
        was_on = fd >= 0 && !ambe_run;
        buttons_refresh(&btn_conn);
    }
    if (tx_on != was_tx) {
        was_tx = tx_on;
        buttons_refresh(&btn_test);
    }
    show();
}

static void conn_cb(button_data_t *b) {
    (void)b;
    if (ambe_run) return;
    if (fd >= 0) {
        helper_end();       /* closing the socket is the helper's cue to unlink */
        status_cb(NULL);
        return;
    }
    if (reaping > 0) {
        msg_update_text_fmt("YSF: %s", _("wait a moment"));
        return;
    }
    if (!params.callsign.x[0]) {
        msg_update_text_fmt("YSF: %s", _("set your callsign first (Settings > General)"));
        return;
    }
    if (!launch("run")) msg_update_text_fmt("YSF: %s", _("the helper could not start"));
    status_cb(NULL);
}

/* The AMBE vocoder pen on the USB host port: the helper asks it for its product ID and says what came back */
static void ambe_cb(button_data_t *b) {
    (void)b;
    if (fd >= 0) {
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
    const char *cmd = tx_on ? "tx stop" : "tx test";

    (void)b;
    if (fd < 0 || conn != CONN_ONLINE) {
        msg_update_text_fmt("YSF: %s", _("link to a reflector first"));
        return;
    }
    send(fd, cmd, strlen(cmd), MSG_NOSIGNAL);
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

static lv_obj_t *text(lv_coord_t y, const lv_font_t *font) {
    lv_obj_t *l = lv_label_create(dialog.obj);

    lv_label_set_recolor(l, true);
    lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
    lv_obj_set_width(l, 770);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, TC(text), 0);
    lv_obj_set_pos(l, 14, y);
    lv_label_set_text(l, "");
    return l;
}

static void construct_cb(lv_obj_t *parent) {
    dialog.obj = dialog_init(parent);
    buttons_load_page(&page_1);
    if (fd < 0) state_reset();

    head_lbl  = text(6, &sony_22);
    state_lbl = text(36, &sony_24);
    talk_lbl  = text(68, &sony_22);
    heard_lbl = text(104, &sony_20);
    lv_label_set_long_mode(heard_lbl, LV_LABEL_LONG_CLIP);
    lv_obj_set_height(heard_lbl, DIALOG_H - 112);

    lv_group_add_obj(keyboard_group, dialog.obj);
    lv_obj_add_event_cb(dialog.obj, key_cb, LV_EVENT_KEY, NULL);
    voice_focus_hint("YSF, linked to a reflector over the internet. Connect, then Test stream");
    lv_group_focus_obj(dialog.obj);
    lv_group_set_editing(keyboard_group, true);

    was_on = fd >= 0 && !ambe_run;
    was_tx = tx_on;
    status_timer = lv_timer_create(status_cb, STATUS_MS, NULL);
    status_cb(NULL);
}

/* Closing the window unlinks: the helper sees the socket end */
static void destruct_cb(void) {
    if (status_timer) lv_timer_del(status_timer);
    status_timer = NULL;
    helper_end();
    for (uint64_t t0 = now_ms(); reaping > 0 && now_ms() - t0 < 1500;) {    /* its unlink is quick */
        if (waitpid(reaping, NULL, WNOHANG) == reaping) reaping = -1;
        else usleep(20000);
    }
    reap_check();
    lv_group_remove_obj(dialog.obj);
    head_lbl = state_lbl = talk_lbl = heard_lbl = NULL;
}
