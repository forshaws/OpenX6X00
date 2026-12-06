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
#include "station.h"
#include "msg_box.h"
#include "params/params.h"
#include "radio.h"
#include "styles.h"
#include "text_popup.h"
#include "theme.h"
#include "voice_focus.h"
#include "ysf.h"
#include "ysf_voice.h"

#include <errno.h>
#include <ctype.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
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
static void refl_cb(button_data_t *b);
static void get_cb(button_data_t *b);
static const char *conn_label(void);
static const char *test_label(void);

static button_data_t btn_conn = {.type = BTN_TEXT_FN, .label_fn = conn_label, .press = conn_cb};
static button_data_t btn_test = {.type = BTN_TEXT_FN, .label_fn = test_label, .press = test_cb};
static button_data_t btn_ambe = {.type = BTN_TEXT, .label = "AMBE\ntest", .press = ambe_cb};

static void pos_cb(button_data_t *b);
static const char *pos_label(void);

static button_data_t btn_refl = {.type = BTN_TEXT, .label = "Reflector\nlist", .press = refl_cb};
static button_data_t btn_get  = {.type = BTN_TEXT, .label = "Get\nlist", .press = get_cb};
static button_data_t btn_pos  = {.type = BTN_TEXT_FN, .label_fn = pos_label, .press = pos_cb};

static void scope_cb(button_data_t *b);
static void beep_cb(button_data_t *b);
static const char *scope_label(void);
static const char *beep_label(void);

static button_data_t btn_scope = {.type = BTN_TEXT_FN, .label_fn = scope_label, .press = scope_cb};
static button_data_t btn_beep  = {.type = BTN_TEXT_FN, .label_fn = beep_label, .press = beep_cb};

static buttons_page_t page_1, page_2;

static button_data_t btn_page1 = {.type = BTN_TEXT, .label = "(YSF 1:2)", .press = button_next_page_cb,
                                  .hold = button_prev_page_cb, .next = &page_2, .prev = &page_2};
static button_data_t btn_page2 = {.type = BTN_TEXT, .label = "(YSF 2:2)", .press = button_next_page_cb,
                                  .hold = button_prev_page_cb, .next = &page_1, .prev = &page_1};

static buttons_page_t page_1 = {{&btn_conn, &btn_refl, &btn_scope, &btn_test, &btn_page1}};
static buttons_page_t page_2 = {{&btn_pos, &btn_get, &btn_beep, &btn_ambe, &btn_page2}};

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
static bool         pos_on;             /* Position: On (below) */
static char         pos_src[12];        /* where the position is from now: "GPS", "Phone", "Locator", "" none */
static void         pos_tick(void);
static char         cur_label[96];      /* the reflector in ysf.conf: its number and name from the list, else host:port */
static void         cur_refresh(void);
static void         recent_add(const char *host, int port);
static void         conf_host(char *host, size_t hn, int *port);
static bool         conf_flag(const char *key);
static bool         conf_put(const char *key, const char *val);

static uint64_t now_ms(void) {
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

/* One line of the pen test helper's */
static void line(char *text) {
    if (!strncmp(text, "ambe ", 5)) snprintf(ambe_msg, sizeof(ambe_msg), "%s", text + 5);
    else if (!strncmp(text, "list ok", 7)) {
        snprintf(ambe_msg, sizeof(ambe_msg), "%s: %s", _("Reflector list"), text + 8);
        cur_refresh();
    }
    else if (!strncmp(text, "list error", 10))
        snprintf(ambe_msg, sizeof(ambe_msg), "%s: %s", _("Reflector list failed"), text + 11);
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
static lv_obj_t   *heard_title, *wf_obj;
static void        wf_draw_cb(lv_event_t *e);
static void        scope_apply(void);
static bool        scope_on;            /* SCOPE=1 in ysf.conf: the 3D scope of the voice in place of the heard list */
static bool        beep_on;             /* BEEP=1: a soft beep when the station heard is over */
static bool        was_talking;
static bool        was_online;
static lv_timer_t *wf_timer;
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

/* ---------- the 3D scope ----------
 * The voice heard as the YSF-XTRA dashboard draws it: WF_ROWS spectra, the newest in front, each row a little behind
 * and smaller than the one before it, 2 x YSF_SPEC_BINS bars (0 in the middle, 4 kHz at the edges), blue to red with
 * the level. A row every WF_MS; while nobody talks the rows run down to nothing */
#define WF_ROWS 8
#define WF_MS   100
#define WF_BARS (2 * YSF_SPEC_BINS)

static uint8_t  wf[WF_ROWS][YSF_SPEC_BINS];     /* [0] the newest */
static unsigned wf_seq;
static bool     wf_was_tx;

static void wf_draw_cb(lv_event_t *e) {
    lv_draw_ctx_t *dc = lv_event_get_draw_ctx(e);
    lv_area_t      a;
    lv_draw_rect_dsc_t d;

    lv_obj_get_coords(wf_obj, &a);
    lv_coord_t w = lv_area_get_width(&a), h = lv_area_get_height(&a), depth = h / 3, maxh = h - depth - 2;

    for (int r = WF_ROWS - 1; r >= 0; r--) {            /* the back first */
        float      persp = 1.0f - 0.25f * (float)r / (WF_ROWS - 1);
        lv_coord_t base  = a.y2 - 1 - depth * r / (WF_ROWS - 1);
        float      span  = (float)w * persp, pitch = span / WF_BARS;
        lv_coord_t x0    = a.x1 + (lv_coord_t)(((float)w - span) / 2);
        lv_coord_t bw    = pitch > 3.0f ? (lv_coord_t)(pitch - 1.5f) : 2;

        for (int b = 0; b < WF_BARS; b++) {
            int   k = b < YSF_SPEC_BINS ? YSF_SPEC_BINS - 1 - b : b - YSF_SPEC_BINS;
            float v = (float)wf[r][k] / 255.0f;

            lv_coord_t bh = 1 + (lv_coord_t)(v * (float)maxh * persp);
            lv_coord_t x  = x0 + (lv_coord_t)(pitch * (float)b);

            lv_draw_rect_dsc_init(&d);
            d.bg_color = lv_color_hsv_to_rgb((uint16_t)(210.0f * (1.0f - v)), 90, r ? 70 + (uint8_t)(30 - 30 * r / WF_ROWS) : 100);
            d.bg_opa   = LV_OPA_COVER;
            lv_area_t bar = {x, base - bh, x + bw - 1, base};

            lv_draw_rect(dc, &d, &bar);
        }
    }
}

static void wf_tick(lv_timer_t *t) {
    uint8_t  now[YSF_SPEC_BINS];
    unsigned seq = ysf_voice_spectrum(now, ys.tx_on);
    bool     live = ys.tx_on || ys.talking;

    (void)t;
    if (!scope_on || !wf_obj) return;
    if (ys.tx_on != wf_was_tx) {                /* the source changes: a clean start */
        wf_was_tx = ys.tx_on;
        memset(wf, 0, sizeof(wf));
        lv_label_set_text(heard_title, ys.tx_on ? "SCOPE  TX" : "SCOPE");
    }
    memmove(&wf[1], &wf[0], sizeof(wf) - sizeof(wf[0]));
    if (live && seq != wf_seq) {
        memcpy(wf[0], now, sizeof(wf[0]));
    } else if (live) {
        memcpy(wf[0], wf[1], sizeof(wf[0]));
    } else {
        for (int k = 0; k < YSF_SPEC_BINS; k++) wf[0][k] = wf[1][k] > 40 ? (uint8_t)(wf[1][k] / 2) : 0;
    }
    wf_seq = seq;
    lv_obj_invalidate(wf_obj);
}

/* The heard list or the scope: the one shown, the heading and the timer for it */
static void scope_apply(void) {
    if (!wf_obj) return;
    if (scope_on) lv_obj_clear_flag(wf_obj, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(wf_obj, LV_OBJ_FLAG_HIDDEN);
    if (scope_on) {
        lv_obj_add_flag(heard_call, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(heard_info, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_clear_flag(heard_call, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(heard_info, LV_OBJ_FLAG_HIDDEN);
    }
    lv_label_set_text(heard_title, scope_on ? "SCOPE" : "HEARD");
}

static const char *scope_label(void) {
    return scope_on ? "Show:\n3D scope" : "Show:\nheard list";
}

static void scope_cb(button_data_t *b) {
    (void)b;
    scope_on = !scope_on;
    conf_put("SCOPE", scope_on ? "1" : "0");
    memset(wf, 0, sizeof(wf));
    scope_apply();
    buttons_refresh(&btn_scope);
}

static const char *beep_label(void) {
    return beep_on ? "End beep:\nOn" : "End beep:\nOff";
}

static void beep_cb(button_data_t *b) {
    (void)b;
    beep_on = !beep_on;
    conf_put("BEEP", beep_on ? "1" : "0");
    buttons_refresh(&btn_beep);
    if (beep_on) ysf_voice_beep();      /* what it sounds like */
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
    if (ambe_msg[0] || !ys.on || !ys.rxdec[0]) {
        lv_label_set_text(pen_lbl, ambe_msg);
    } else {
        char rx[96];

        snprintf(rx, sizeof(rx), "RX: %s", ys.rxdec);
        lv_label_set_text(pen_lbl, rx);
    }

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
            lv_label_set_text(banner_name, cur_label[0] ? cur_label : ys.name);
            lv_label_set_text(banner_right, ys.where);
            break;
        case YSF_CONNECTING:
            snprintf(buf, sizeof(buf), "%s %s", _("Linking..."), cur_label);
            lv_label_set_text(banner_name, buf);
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
            snprintf(buf, sizeof(buf), "%s%s%s", cur_label[0] ? _("Ready: ") : _("Not linked"), cur_label[0] ? "" : "", cur_label);
            lv_label_set_text(banner_name, buf);
            lv_label_set_text(banner_right, _("press Connect"));
            break;
    }

    if (ys.conn != YSF_ONLINE) {
        lv_label_set_text(heard_hint, "");
    } else {
        snprintf(buf, sizeof(buf), "%s%s%s", _("PTT key or F1 talks"), pos_on && pos_src[0] ? "  pos " : "",
                 pos_on && pos_src[0] ? pos_src : "");
        lv_label_set_text(heard_hint, buf);
    }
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
    pos_tick();
    bool online = ys.on && ys.conn == YSF_ONLINE;

    if (online && !was_online) {        /* linked: the reflector joins the recent ones */
        char host[64];
        int  port;

        conf_host(host, sizeof(host), &port);
        if (host[0]) recent_add(host, port);
    }
    was_online = online;
    if (was_talking && !ys.talking && !ys.tx_on && online && beep_on) ysf_voice_beep();
    was_talking = ys.talking;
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

/* ---------- the reflector list ----------
 * reflectors.txt next to ysf.conf: Pi-Star's YSF_Hosts.txt lines "number;name;description;host;port;..." (Get list
 * fetches it) or a hand-made file of "name;description;host;port" lines (no numbers); # lines are comments. Shown by
 * name, A to Z, with the number in front. While it is open the buttons are its own: Find (letters or digits of a
 * name, its description or its number, the rows left), Go to number (a reflector's number: the list is shown whole
 * with it picked), Show all, Choose, Close. Choosing writes HOST= and PORT= into ysf.conf, the other keys stay. No
 * list file: ysf.conf is what is linked to, as it always was */
#define LIST_FILE  YSF_DIR "/reflectors.txt"
#define CONF_FILE  YSF_DIR "/ysf.conf"
#define LIST_MAX   4000

typedef struct {
    char     id[8];         /* the reflector's number as the list has it ("00009"), "" for a hand-made list */
    char     name[24];
    char     desc[48];
    char     host[64];
    uint16_t port;
} refl_t;

static lv_obj_t *list_box, *list_title;
static refl_t   *list_all;
static int       list_total;
static int      *list_view;         /* the rows shown: indexes into list_all */
static int       list_n;
static char      list_filter[32];
static bool      list_popup_num;    /* the text window open is Go to number, not Find */
static uint64_t  list_key_ms;

static void list_free(void) {
    free(list_all);
    free(list_view);
    list_all = NULL;
    list_view = NULL;
    list_total = list_n = 0;
    list_filter[0] = 0;
}

static void conf_host(char *host, size_t hn, int *port) {
    FILE *f = fopen(CONF_FILE, "r");
    char  ln[256];

    host[0] = 0;
    *port   = 42000;
    if (!f) return;
    while (fgets(ln, sizeof(ln), f)) {
        ln[strcspn(ln, "\r\n")] = 0;
        if (!strncmp(ln, "HOST=", 5)) snprintf(host, hn, "%s", ln + 5);
        else if (!strncmp(ln, "PORT=", 5) && atoi(ln + 5) > 0) *port = atoi(ln + 5);
    }
    fclose(f);
}

/* ysf.conf with this HOST and PORT, every other line as it was */
static bool conf_set(const char *host, int port) {
    char  *keep[64];
    int    n = 0;
    char   ln[256];
    FILE  *f = fopen(CONF_FILE, "r");
    bool   ok = false;

    while (f && n < 60 && fgets(ln, sizeof(ln), f)) {
        if (!strncmp(ln, "HOST=", 5) || !strncmp(ln, "PORT=", 5)) continue;
        keep[n++] = strdup(ln);
    }
    if (f) fclose(f);
    mkdir(YSF_DIR, 0755);
    f = fopen(CONF_FILE ".tmp", "w");
    if (f) {
        fprintf(f, "HOST=%s\nPORT=%d\n", host, port);
        for (int i = 0; i < n; i++) {
            fputs(keep[i], f);
            if (!strchr(keep[i], '\n')) fputc('\n', f);
        }
        ok = fclose(f) == 0 && rename(CONF_FILE ".tmp", CONF_FILE) == 0;
    }
    for (int i = 0; i < n; i++) free(keep[i]);
    return ok;
}

/* ysf.conf with this one key set (KEY=value), every other line as it was */
static bool conf_put(const char *key, const char *val) {
    char  *keep[64];
    int    n = 0;
    char   ln[256], pre[24];
    FILE  *f = fopen(CONF_FILE, "r");
    bool   ok = false;

    snprintf(pre, sizeof(pre), "%s=", key);
    while (f && n < 60 && fgets(ln, sizeof(ln), f)) {
        if (!strncmp(ln, pre, strlen(pre))) continue;
        keep[n++] = strdup(ln);
    }
    if (f) fclose(f);
    mkdir(YSF_DIR, 0755);
    f = fopen(CONF_FILE ".tmp", "w");
    if (f) {
        for (int i = 0; i < n; i++) {
            fputs(keep[i], f);
            if (!strchr(keep[i], '\n')) fputc('\n', f);
        }
        fprintf(f, "%s=%s\n", key, val);
        ok = fclose(f) == 0 && rename(CONF_FILE ".tmp", CONF_FILE) == 0;
    }
    for (int i = 0; i < n; i++) free(keep[i]);
    return ok;
}

static int refl_cmp(const void *a, const void *b) {
    const refl_t *x = a, *y = b;
    const char   *p = x->name, *q = y->name;

    for (; *p && *q; p++, q++) {
        int c = tolower((unsigned char)*p) - tolower((unsigned char)*q);

        if (c) return c;
    }
    return tolower((unsigned char)*p) - tolower((unsigned char)*q);
}

/* The file into list_all, A to Z; false none */
static bool list_load(void) {
    FILE *f = fopen(LIST_FILE, "r");
    char  ln[512];

    if (!f) return false;
    list_all  = calloc(LIST_MAX, sizeof(refl_t));
    list_view = calloc(LIST_MAX, sizeof(int));
    if (!list_all || !list_view) {
        fclose(f);
        list_free();
        return false;
    }
    while (list_total < LIST_MAX && fgets(ln, sizeof(ln), f)) {
        char *fld[8] = {0};
        int   nf = 0;

        ln[strcspn(ln, "\r\n")] = 0;
        if (ln[0] == '#' || !ln[0]) continue;
        for (char *p = ln; nf < 8; nf++) {
            fld[nf] = p;
            p       = strchr(p, ';');
            if (!p) {
                nf++;
                break;
            }
            *p++ = 0;
        }
        const char *id = "", *name, *desc, *host, *port;

        if (nf >= 5) {              /* number;name;description;host;port;... */
            id = fld[0]; name = fld[1]; desc = fld[2]; host = fld[3]; port = fld[4];
        } else if (nf == 4) {       /* name;description;host;port */
            name = fld[0]; desc = fld[1]; host = fld[2]; port = fld[3];
        } else {
            continue;
        }
        if (!*host || atoi(port) <= 0 || atoi(port) > 65535) continue;
        refl_t *r = &list_all[list_total++];

        snprintf(r->id, sizeof(r->id), "%s", id);
        snprintf(r->name, sizeof(r->name), "%s", name);
        snprintf(r->desc, sizeof(r->desc), "%s", desc);
        snprintf(r->host, sizeof(r->host), "%s", host);
        r->port = (uint16_t)atoi(port);
    }
    fclose(f);
    if (!list_total) {
        list_free();
        return false;
    }
    qsort(list_all, (size_t)list_total, sizeof(refl_t), refl_cmp);
    return true;
}

static bool ci_has(const char *hay, const char *needle) {
    size_t n = strlen(needle);

    if (!n) return true;
    for (; *hay; hay++)
        if (!strncasecmp(hay, needle, n)) return true;
    return false;
}

/* ---------- favourites and recents ----------
 * favourites.txt and recent.txt next to ysf.conf: one reflector a line, "host port". The reflector is the host and
 * port, so the lines stay good when a new list comes. Recent: the last REC_MAX reflectors linked to, newest first */
#define FAV_FILE  YSF_DIR "/favourites.txt"
#define REC_FILE  YSF_DIR "/recent.txt"
#define FAV_MAX   64
#define REC_MAX   12

typedef struct {
    char host[64];
    int  port;
} hp_t;

static hp_t favs[FAV_MAX], recs[REC_MAX];
static int  n_fav, n_rec;

static int hp_load(const char *file, hp_t *out, int max) {
    FILE *f = fopen(file, "r");
    char  ln[160];
    int   n = 0;

    while (f && n < max && fgets(ln, sizeof(ln), f)) {
        char host[64];
        int  port;

        if (sscanf(ln, "%63s %d", host, &port) == 2 && port > 0 && port < 65536) {
            snprintf(out[n].host, sizeof(out[n].host), "%s", host);
            out[n++].port = port;
        }
    }
    if (f) fclose(f);
    return n;
}

static void hp_save(const char *file, const hp_t *a, int n) {
    char  tmp[96];
    FILE *f;

    mkdir(YSF_DIR, 0755);
    snprintf(tmp, sizeof(tmp), "%s.tmp", file);
    f = fopen(tmp, "w");
    if (!f) return;
    for (int i = 0; i < n; i++) fprintf(f, "%s %d\n", a[i].host, a[i].port);
    if (fclose(f) == 0) rename(tmp, file);
}

static int hp_find(const hp_t *a, int n, const char *host, int port) {
    for (int i = 0; i < n; i++)
        if (a[i].port == port && !strcmp(a[i].host, host)) return i;
    return -1;
}

static void recent_add(const char *host, int port) {
    int at;

    n_rec = hp_load(REC_FILE, recs, REC_MAX);
    at    = hp_find(recs, n_rec, host, port);
    if (at == 0) return;
    if (at < 0) {
        if (n_rec == REC_MAX) n_rec--;
        at = n_rec++;
    }
    memmove(&recs[1], &recs[0], sizeof(hp_t) * (size_t)at);
    snprintf(recs[0].host, sizeof(recs[0].host), "%s", host);
    recs[0].port = port;
    hp_save(REC_FILE, recs, n_rec);
}

/* The number and name of the reflector in ysf.conf, from the list file: what the window says it is linked to */
static void cur_refresh(void) {
    char  host[64], ln[512];
    int   port;
    FILE *f;

    conf_host(host, sizeof(host), &port);
    cur_label[0] = 0;
    if (!host[0]) return;
    snprintf(cur_label, sizeof(cur_label), "%s:%d", host, port);
    f = fopen(LIST_FILE, "r");
    while (f && fgets(ln, sizeof(ln), f)) {
        char *fld[6] = {0};
        int   nf = 0;

        ln[strcspn(ln, "\r\n")] = 0;
        if (ln[0] == '#' || !ln[0]) continue;
        for (char *p = ln; nf < 6; nf++) {
            fld[nf] = p;
            p       = strchr(p, ';');
            if (!p) {
                nf++;
                break;
            }
            *p++ = 0;
        }
        if (nf >= 5 && !strcmp(fld[3], host) && atoi(fld[4]) == port) {
            snprintf(cur_label, sizeof(cur_label), "%s %s", fld[0], fld[1]);
            break;
        }
        if (nf == 4 && !strcmp(fld[2], host) && atoi(fld[3]) == port) {
            snprintf(cur_label, sizeof(cur_label), "%s", fld[0]);
            break;
        }
    }
    if (f) fclose(f);
}

/* ---------- the picker ----------
 * Fixed rows (LIST_ROWS_MAX at most) that are redrawn from the view: a row is a number, a name and a description. The
 * view is every reflector A to Z, the favourites (A to Z) or the recent ones (newest first), narrowed by Find. */
#define LIST_ROWS_MAX 12
#define ROW_H         30

enum { V_ALL, V_FAV, V_REC, V_N };

static int       list_mode, list_sel, list_top, list_rows;
static lv_obj_t *row_bg[LIST_ROWS_MAX], *row_mark[LIST_ROWS_MAX], *row_id[LIST_ROWS_MAX], *row_name[LIST_ROWS_MAX],
                *row_desc[LIST_ROWS_MAX];

static const char *view_label(void) {
    return list_mode == V_FAV ? "View:\nFavourites" : list_mode == V_REC ? "View:\nRecent" : "View:\nAll";
}

static bool list_cur_fav(void) {
    return list_n && list_sel < list_n && hp_find(favs, n_fav, list_all[list_view[list_sel]].host,
                                                  list_all[list_view[list_sel]].port) >= 0;
}

static const char *fav_label(void) {
    return list_cur_fav() ? "Remove\nfavourite" : "Add\nfavourite";
}

static button_data_t btn_view;
static button_data_t btn_fav;

static void list_draw(void) {
    char t[120];

    if (!list_box) return;
    for (int r = 0; r < list_rows; r++) {
        int i = list_top + r;

        if (i >= list_n) {
            lv_obj_add_flag(row_bg[r], LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        const refl_t *e   = &list_all[list_view[i]];
        bool          sel = i == list_sel;
        lv_color_t    c   = sel ? TC(text_value) : TC(text);

        lv_obj_clear_flag(row_bg[r], LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_style_bg_opa(row_bg[r], sel ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
        lv_obj_set_style_text_color(row_mark[r], sel ? TC(text_value) : TC(err_strong), 0);
        lv_obj_set_style_text_color(row_id[r], sel ? TC(text_value) : TC(info), 0);
        lv_obj_set_style_text_color(row_name[r], c, 0);
        lv_obj_set_style_text_color(row_desc[r], sel ? TC(text_value) : TC(text_dim), 0);
        lv_label_set_text(row_mark[r], hp_find(favs, n_fav, e->host, e->port) >= 0 ? "*" : "");
        lv_label_set_text(row_id[r], e->id);
        lv_label_set_text(row_name[r], e->name);
        lv_label_set_text(row_desc[r], e->desc);
    }
    const char *what = list_mode == V_FAV ? _("Favourites") : list_mode == V_REC ? _("Recent") : _("Reflectors, A to Z");

    if (!list_n && !list_filter[0] && list_mode == V_FAV)
        snprintf(t, sizeof(t), "%s: %s", what, _("none yet: pick one, then Add favourite (page 2)"));
    else if (!list_n && !list_filter[0] && list_mode == V_REC)
        snprintf(t, sizeof(t), "%s: %s", what, _("none yet: they appear once you link"));
    else if (list_filter[0])
        snprintf(t, sizeof(t), "%s - \"%s\": %d / %d", what, list_filter, list_n ? list_sel + 1 : 0, list_n);
    else
        snprintf(t, sizeof(t), "%s: %d / %d", what, list_n ? list_sel + 1 : 0, list_n);
    lv_label_set_text(list_title, t);
}

static void list_view_load(void) {
    list_n = 0;
    if (list_mode == V_REC) {
        for (int k = 0; k < n_rec; k++)
            for (int i = 0; i < list_total; i++)
                if (list_all[i].port == recs[k].port && !strcmp(list_all[i].host, recs[k].host)) {
                    list_view[list_n++] = i;
                    break;
                }
    } else {
        for (int i = 0; i < list_total; i++)
            if (list_mode == V_ALL || hp_find(favs, n_fav, list_all[i].host, list_all[i].port) >= 0)
                list_view[list_n++] = i;
    }
    if (!list_filter[0]) return;
    int k = 0;

    for (int i = 0; i < list_n; i++) {
        const refl_t *r = &list_all[list_view[i]];

        if (ci_has(r->name, list_filter) || ci_has(r->desc, list_filter) || ci_has(r->id, list_filter))
            list_view[k++] = list_view[i];
    }
    list_n = k;
}

/* The view as the mode and the filter make it; sel_entry (an index in list_all) is stood on, -1 the first */
static void list_show(int sel_entry) {
    list_view_load();
    list_sel = 0;
    for (int i = 0; i < list_n && sel_entry >= 0; i++)
        if (list_view[i] == sel_entry) list_sel = i;
    list_top = list_sel - list_rows / 2;
    if (list_top > list_n - list_rows) list_top = list_n - list_rows;
    if (list_top < 0) list_top = 0;
    list_draw();
    buttons_refresh(&btn_view);
    buttons_refresh(&btn_fav);
}

static void list_close(bool page) {
    if (!list_box) return;
    lv_obj_del(list_box);
    list_box = list_title = NULL;
    list_free();
    if (page) buttons_load_page(&page_1);
}

/* The dialog back in the keyboard group once the text window is done with the keys */
static void list_refocus(void *arg) {
    (void)arg;
    if (!list_box) return;
    lv_group_add_obj(keyboard_group, dialog.obj);
    lv_group_focus_obj(dialog.obj);
    lv_group_set_editing(keyboard_group, true);
}

static bool popup_ok_cb(void) {
    char txt[32];

    snprintf(txt, sizeof(txt), "%s", textarea_window_get());
    for (char *e = txt + strlen(txt); e > txt && (e[-1] == ' ' || e[-1] == '\t'); e--) e[-1] = 0;
    if (list_box) {
        if (list_popup_num) {
            int want = atoi(txt), at = -1;

            for (int i = 0; i < list_total && at < 0 && txt[0]; i++)
                if (list_all[i].id[0] && atoi(list_all[i].id) == want) at = i;
            if (at < 0 && txt[0]) {
                msg_update_text_fmt("YSF: %s %d", _("no reflector number"), want);
            } else if (at >= 0) {
                list_mode      = V_ALL;
                list_filter[0] = 0;
                list_show(at);
            }
        } else {
            char keep[sizeof(list_filter)];

            snprintf(keep, sizeof(keep), "%s", list_filter);
            snprintf(list_filter, sizeof(list_filter), "%s", txt);     /* nothing typed: the whole view again */
            list_show(-1);
            if (!list_n && txt[0]) {
                msg_update_text_fmt("YSF: %s \"%s\"", _("nothing matches"), txt);
                snprintf(list_filter, sizeof(list_filter), "%s", keep);
                list_show(-1);
            }
        }
    }
    lv_async_call(list_refocus, NULL);
    return true;
}

static bool popup_cancel_cb(void) {
    lv_async_call(list_refocus, NULL);
    return true;
}

static void popup_open(bool num) {
    if (!list_box) return;
    list_popup_num = num;
    lv_group_remove_obj(dialog.obj);
    textarea_window_open(popup_ok_cb, popup_cancel_cb);
    lv_textarea_set_max_length(textarea_window_text(), (uint32_t)(sizeof(list_filter) - 1));
    lv_textarea_set_placeholder_text(textarea_window_text(), num ? _("Reflector number") : _("Part of a name"));
    if (num) lv_textarea_set_accepted_chars(textarea_window_text(), "0123456789");
}

static void list_choose(void) {
    if (!list_box || list_sel < 0 || list_sel >= list_n) return;
    const refl_t *r = &list_all[list_view[list_sel]];
    char          host[64], name[80];
    int           port = r->port;

    snprintf(host, sizeof(host), "%s", r->host);
    snprintf(name, sizeof(name), "%s %s", r->id, r->name);
    if (!conf_set(host, port)) {
        msg_update_text_fmt("YSF: %s", _("could not write ysf.conf"));
        return;
    }
    recent_add(host, port);
    list_close(true);
    cur_refresh();
    if (ys.on) ysf_disconnect();
    msg_update_text_fmt("YSF: %s %s, %s", _("reflector set to"), name, _("press Connect"));
    status_cb(NULL);
}

static void find_cb(button_data_t *b) { (void)b; popup_open(false); }
static void num_cb(button_data_t *b) { (void)b; popup_open(true); }
static void pick_cb(button_data_t *b) { (void)b; list_choose(); }
static void close_cb(button_data_t *b) { (void)b; list_close(true); }

static void view_cb(button_data_t *b) {
    (void)b;
    if (!list_box) return;
    int cur = list_n ? list_view[list_sel] : -1;

    list_mode      = (list_mode + 1) % V_N;
    list_filter[0] = 0;
    list_show(cur);
}

static void fav_cb(button_data_t *b) {
    (void)b;
    if (!list_box || !list_n) return;
    const refl_t *r  = &list_all[list_view[list_sel]];
    int           at = hp_find(favs, n_fav, r->host, r->port);
    int           keep = list_view[list_sel];

    if (at >= 0) {
        memmove(&favs[at], &favs[at + 1], sizeof(hp_t) * (size_t)(n_fav - at - 1));
        n_fav--;
        msg_update_text_fmt("YSF: %s %s", r->name, _("removed from the favourites"));
    } else if (n_fav < FAV_MAX) {
        snprintf(favs[n_fav].host, sizeof(favs[n_fav].host), "%s", r->host);
        favs[n_fav++].port = r->port;
        msg_update_text_fmt("YSF: %s %s", r->name, _("is a favourite"));
    } else {
        msg_update_text_fmt("YSF: %s", _("the favourites are full"));
        return;
    }
    hp_save(FAV_FILE, favs, n_fav);
    list_show(keep);
}

static button_data_t btn_find  = {.type = BTN_TEXT, .label = "Find\nname", .press = find_cb};
static button_data_t btn_num   = {.type = BTN_TEXT, .label = "Go to\nnumber", .press = num_cb};
static button_data_t btn_view  = {.type = BTN_TEXT_FN, .label_fn = view_label, .press = view_cb};
static button_data_t btn_pick  = {.type = BTN_TEXT, .label = "Choose", .press = pick_cb};
static button_data_t btn_fav   = {.type = BTN_TEXT_FN, .label_fn = fav_label, .press = fav_cb};
static button_data_t btn_close = {.type = BTN_TEXT, .label = "Close", .press = close_cb};

static buttons_page_t page_l1, page_l2;

static button_data_t btn_pagel1 = {.type = BTN_TEXT, .label = "(List 1:2)", .press = button_next_page_cb,
                                   .hold = button_prev_page_cb, .next = &page_l2, .prev = &page_l2};
static button_data_t btn_pagel2 = {.type = BTN_TEXT, .label = "(List 2:2)", .press = button_next_page_cb,
                                   .hold = button_prev_page_cb, .next = &page_l1, .prev = &page_l1};

static buttons_page_t page_l1 = {{&btn_find, &btn_num, &btn_view, &btn_pick, &btn_pagel1}};
static buttons_page_t page_l2 = {{&btn_fav, &btn_close, NULL, NULL, &btn_pagel2}};

/* The turn: one row, ten when it is turned fast */
static void list_step(int dir) {
    uint64_t t    = now_ms();
    int      step = (t - list_key_ms < 120) ? 10 : 1;

    list_key_ms = t;
    if (!list_n) return;
    list_sel += dir * step;
    if (list_sel < 0) list_sel = 0;
    if (list_sel >= list_n) list_sel = list_n - 1;
    if (list_sel < list_top) list_top = list_sel;
    if (list_sel >= list_top + list_rows) list_top = list_sel - list_rows + 1;
    list_draw();
    buttons_refresh(&btn_fav);
}

/* A touch on a row: the row is picked, a second touch on it chooses it */
static void row_click_cb(lv_event_t *e) {
    int r = (int)(intptr_t)lv_event_get_user_data(e), i = list_top + r;

    if (!list_box || i >= list_n) return;
    if (i == list_sel) {
        list_choose();
        return;
    }
    list_sel = i;
    list_draw();
    buttons_refresh(&btn_fav);
}

static lv_obj_t *row_label(lv_obj_t *parent, lv_coord_t x, lv_coord_t w) {
    lv_obj_t *l = lv_label_create(parent);

    lv_label_set_long_mode(l, LV_LABEL_LONG_CLIP);
    lv_obj_set_width(l, w);
    lv_obj_set_style_text_font(l, &sony_22, 0);
    lv_obj_set_pos(l, x, 2);
    lv_label_set_text(l, "");
    return l;
}

static void list_open(void) {
    char cur[64];
    int  cport, at = -1;

    if (list_box) return;
    if (!list_load()) {
        msg_update_text_fmt("YSF: %s", _("no reflector list, linking to ysf.conf (Get list fetches one)"));
        return;
    }
    n_fav     = hp_load(FAV_FILE, favs, FAV_MAX);
    n_rec     = hp_load(REC_FILE, recs, REC_MAX);
    list_mode = V_ALL;
    list_rows = (DIALOG_H - 34) / ROW_H;
    if (list_rows > LIST_ROWS_MAX) list_rows = LIST_ROWS_MAX;
    if (list_rows < 3) list_rows = 3;

    list_box = lv_obj_create(dialog.obj);
    lv_obj_remove_style_all(list_box);
    lv_obj_set_pos(list_box, 0, 0);
    lv_obj_set_size(list_box, DIALOG_W, DIALOG_H);
    lv_obj_set_style_bg_color(list_box, TC(panel), 0);
    lv_obj_set_style_bg_opa(list_box, LV_OPA_COVER, 0);
    lv_obj_clear_flag(list_box, LV_OBJ_FLAG_SCROLLABLE);

    list_title = lv_label_create(list_box);
    lv_obj_set_style_text_font(list_title, &sony_20, 0);
    lv_obj_set_style_text_color(list_title, TC(info), 0);
    lv_obj_set_width(list_title, DIALOG_W - 28);
    lv_label_set_long_mode(list_title, LV_LABEL_LONG_CLIP);
    lv_obj_set_pos(list_title, 14, 5);

    for (int r = 0; r < list_rows; r++) {
        lv_obj_t *o = lv_obj_create(list_box);

        lv_obj_remove_style_all(o);
        lv_obj_set_pos(o, 6, 32 + r * ROW_H);
        lv_obj_set_size(o, DIALOG_W - 12, ROW_H - 2);
        lv_obj_set_style_bg_color(o, TC(info), 0);
        lv_obj_set_style_bg_opa(o, LV_OPA_TRANSP, 0);
        lv_obj_set_style_radius(o, 3, 0);
        lv_obj_clear_flag(o, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(o, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(o, row_click_cb, LV_EVENT_CLICKED, (void *)(intptr_t)r);
        row_bg[r]   = o;
        row_mark[r] = row_label(o, 4, 18);
        row_id[r]   = row_label(o, 24, 74);
        row_name[r] = row_label(o, 104, 330);
        row_desc[r] = row_label(o, 440, DIALOG_W - 12 - 446);
    }

    conf_host(cur, sizeof(cur), &cport);
    for (int i = 0; i < list_total && at < 0; i++)
        if (!strcmp(list_all[i].host, cur) && list_all[i].port == cport) at = i;
    list_show(at);
    buttons_load_page(&page_l1);
}

/* ---------- the position ----------
 * Position On (POS=1 in ysf.conf, off as it comes): the radio's position goes in the data channel of the overs, as a
 * Yaesu radio's does: its GPS's fix, else the phone's, else the centre of the QTH locator (station.h). The helper is
 * told when the link comes up and every 30 s; Off tells it none */
#define POS_EVERY_MS 30000

static uint64_t pos_sent_ms;
static bool     pos_was_online;

static bool conf_flag(const char *key) {
    FILE *f = fopen(CONF_FILE, "r");
    char  ln[256], pre[24];
    bool  on = false;

    snprintf(pre, sizeof(pre), "%s=", key);
    while (f && fgets(ln, sizeof(ln), f))
        if (!strncmp(ln, pre, strlen(pre))) on = atoi(ln + strlen(pre)) != 0;
    if (f) fclose(f);
    return on;
}

static void pos_send(void) {
    double      lat, lon;
    const char *src;
    char        cmd[64];

    pos_sent_ms = now_ms();
    if (!pos_on || !station_position(&lat, &lon, &src)) {
        pos_src[0] = 0;
        ysf_command("pos off");
        return;
    }
    snprintf(pos_src, sizeof(pos_src), "%s", src);
    snprintf(cmd, sizeof(cmd), "pos %.5f %.5f", lat, lon);
    ysf_command(cmd);
}

/* From the window's timer: the position again at the link's coming up and every POS_EVERY_MS */
static void pos_tick(void) {
    bool online = ys.on && ys.conn == YSF_ONLINE;

    if (online && (!pos_was_online || now_ms() - pos_sent_ms >= POS_EVERY_MS)) pos_send();
    pos_was_online = online;
}

static const char *pos_label(void) {
    static char t[32];

    if (!pos_on) return "Position:\nOff";
    snprintf(t, sizeof(t), "Position:\nOn %s", pos_src[0] ? pos_src : "none");
    return t;
}

static void pos_cb(button_data_t *b) {
    (void)b;
    pos_on = !pos_on;
    if (!conf_put("POS", pos_on ? "1" : "0")) msg_update_text_fmt("YSF: %s", _("could not write ysf.conf"));
    pos_send();
    buttons_refresh(&btn_pos);
    if (pos_on && !pos_src[0]) msg_update_text_fmt("YSF: %s", _("no position yet: set the QTH locator or wait for a GPS fix"));
}

static void refl_cb(button_data_t *b) {
    (void)b;
    if (list_box) list_close(true);
    else list_open();
}

static void get_cb(button_data_t *b) {
    (void)b;
    if (ys.on) {
        msg_update_text_fmt("YSF: %s", _("disconnect first"));
        return;
    }
    if (reaping > 0 || ambe_run) {
        msg_update_text_fmt("YSF: %s", _("wait a moment"));
        return;
    }
    snprintf(ambe_msg, sizeof(ambe_msg), "%s", _("Reflector list: fetching..."));
    if (!launch("list")) snprintf(ambe_msg, sizeof(ambe_msg), "%s", _("the helper could not start"));
    status_cb(NULL);
}

static void key_cb(lv_event_t *e) {
    if (list_box) {
        switch (*((uint32_t *)lv_event_get_param(e))) {
            case LV_KEY_ESC:
                list_close(true);
                return;
            case LV_KEY_ENTER:
                list_choose();
                return;
            case LV_KEY_RIGHT:
            case LV_KEY_DOWN:
                list_step(1);
                return;
            case LV_KEY_LEFT:
            case LV_KEY_UP:
                list_step(-1);
                return;
            default:
                break;      /* the volume keys below */
        }
    }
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

    heard_title = text(14, 208, 160, &sony_20, TC(err_strong), LV_TEXT_ALIGN_LEFT);
    lv_label_set_text(heard_title, "HEARD");
    heard_hint = text(w - 340, 208, 326, &sony_18, TC(text_dim), LV_TEXT_ALIGN_RIGHT);

    heard_rows = (DIALOG_H - 236) / 27;
    if (heard_rows < 1) heard_rows = 1;
    if (heard_rows > YSF_HEARD_MAX) heard_rows = YSF_HEARD_MAX;
    heard_call = text(14, 234, 380, &sony_22, TC(text), LV_TEXT_ALIGN_LEFT);
    heard_info = text(w - 380, 234, 366, &sony_22, TC(text_dim), LV_TEXT_ALIGN_RIGHT);
    lv_obj_set_style_text_line_space(heard_call, 3, 0);
    lv_obj_set_style_text_line_space(heard_info, 3, 0);

    wf_obj = lv_obj_create(dialog.obj);
    lv_obj_remove_style_all(wf_obj);
    lv_obj_set_pos(wf_obj, 8, 232);
    lv_obj_set_size(wf_obj, w - 16, DIALOG_H - 234);
    lv_obj_clear_flag(wf_obj, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(wf_obj, wf_draw_cb, LV_EVENT_DRAW_MAIN, NULL);
    scope_apply();
}

static void construct_cb(lv_obj_t *parent) {
    dialog.obj = dialog_init(parent);
    pos_on         = conf_flag("POS");
    scope_on       = conf_flag("SCOPE");
    beep_on        = conf_flag("BEEP");
    was_talking = was_online = false;
    memset(wf, 0, sizeof(wf));
    cur_refresh();
    pos_src[0]     = 0;
    pos_was_online = false;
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
    vnet_set_audio_tap(ysf_voice_tx_tap);
    wf_was_tx    = false;
    status_timer = lv_timer_create(status_cb, STATUS_MS, NULL);
    wf_timer     = lv_timer_create(wf_tick, WF_MS, NULL);
    status_cb(NULL);
}

/* Closing the window unlinks: the helper sees the socket end */
static void destruct_cb(void) {
    ysf_window_closed();
    ysf_voice_stop();
    if (status_timer) lv_timer_del(status_timer);
    status_timer = NULL;
    vnet_set_audio_tap(NULL);
    if (wf_timer) lv_timer_del(wf_timer);
    wf_timer = NULL;
    wf_obj   = NULL;
    helper_end();
    for (uint64_t t0 = now_ms(); reaping > 0 && now_ms() - t0 < 1500;) {    /* its unlink is quick */
        if (waitpid(reaping, NULL, WNOHANG) == reaping) reaping = -1;
        else usleep(20000);
    }
    reap_check();
    list_free();
    list_box = list_title = NULL;
    lv_group_remove_obj(dialog.obj);
    call_lbl = NULL;
}
