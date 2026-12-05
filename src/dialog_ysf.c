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

static buttons_page_t page_1, page_2;

static button_data_t btn_page1 = {.type = BTN_TEXT, .label = "(YSF 1:2)", .press = button_next_page_cb,
                                  .hold = button_prev_page_cb, .next = &page_2, .prev = &page_2};
static button_data_t btn_page2 = {.type = BTN_TEXT, .label = "(YSF 2:2)", .press = button_next_page_cb,
                                  .hold = button_prev_page_cb, .next = &page_1, .prev = &page_1};

static buttons_page_t page_1 = {{&btn_conn, &btn_refl, &btn_get, &btn_test, &btn_page1}};
static buttons_page_t page_2 = {{&btn_pos, &btn_ambe, NULL, NULL, &btn_page2}};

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

static uint64_t now_ms(void) {
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

/* One line of the pen test helper's */
static void line(char *text) {
    if (!strncmp(text, "ambe ", 5)) snprintf(ambe_msg, sizeof(ambe_msg), "%s", text + 5);
    else if (!strncmp(text, "list ok", 7)) snprintf(ambe_msg, sizeof(ambe_msg), "%s: %s", _("Reflector list"), text + 8);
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

static lv_obj_t *list_box, *list_roller, *list_title;
static refl_t   *list_all;
static int       list_total;
static int      *list_view;         /* the rows shown: indexes into list_all */
static int       list_n;
static char      list_filter[32];
static bool      list_popup_num;    /* the text window open is Go to number, not Find */
static uint64_t  list_key_ms;

static buttons_page_t page_list;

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

/* The rows the filter leaves, the roller's text and the title over it; sel the entry (index in list_all) to stand on,
 * -1 the first */
static void list_show(int sel_entry) {
    size_t cap = (size_t)list_total * 100 + 16, len = 0;
    char  *txt = malloc(cap);
    int    sel = 0;
    char   t[120];

    if (!txt) return;
    txt[0] = 0;
    list_n = 0;
    for (int i = 0; i < list_total; i++) {
        const refl_t *r = &list_all[i];

        if (list_filter[0] && !ci_has(r->name, list_filter) && !ci_has(r->desc, list_filter) &&
            !ci_has(r->id, list_filter))
            continue;
        if (i == sel_entry) sel = list_n;
        list_view[list_n++] = i;
        len += (size_t)snprintf(txt + len, cap - len, "%s%-6.6s %-16.16s %.40s", list_n > 1 ? "\n" : "", r->id, r->name,
                                r->desc);
    }
    lv_roller_set_options(list_roller, txt, LV_ROLLER_MODE_NORMAL);
    lv_roller_set_selected(list_roller, (uint16_t)sel, LV_ANIM_OFF);
    free(txt);
    if (list_filter[0])
        snprintf(t, sizeof(t), "%s \"%s\": %d / %d", _("Reflectors matching"), list_filter, list_n, list_total);
    else
        snprintf(t, sizeof(t), "%s: %d", _("Reflectors, A to Z"), list_total);
    lv_label_set_text(list_title, t);
}

static void list_close(bool page) {
    if (!list_box) return;
    lv_obj_del(list_box);
    list_box = list_roller = list_title = NULL;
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
    if (list_box && txt[0]) {
        if (list_popup_num) {
            int want = atoi(txt), at = -1;

            for (int i = 0; i < list_total && at < 0; i++)
                if (list_all[i].id[0] && atoi(list_all[i].id) == want) at = i;
            if (at < 0) {
                msg_update_text_fmt("YSF: %s %d", _("no reflector number"), want);
            } else {
                list_filter[0] = 0;
                list_show(at);
            }
        } else {
            char keep[sizeof(list_filter)];

            snprintf(keep, sizeof(keep), "%s", list_filter);
            snprintf(list_filter, sizeof(list_filter), "%s", txt);
            list_show(-1);
            if (!list_n) {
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
    int sel = list_roller ? lv_roller_get_selected(list_roller) : -1;

    if (sel < 0 || sel >= list_n) return;
    const refl_t *r = &list_all[list_view[sel]];
    char          host[64];
    int           port = r->port;

    snprintf(host, sizeof(host), "%s", r->host);
    if (!conf_set(host, port)) {
        msg_update_text_fmt("YSF: %s", _("could not write ysf.conf"));
        return;
    }
    list_close(true);
    if (ys.on) ysf_disconnect();
    msg_update_text_fmt("YSF: %s %s:%d, %s", _("reflector set to"), host, port, _("press Connect"));
    status_cb(NULL);
}

static void find_cb(button_data_t *b) { (void)b; popup_open(false); }
static void num_cb(button_data_t *b) { (void)b; popup_open(true); }
static void pick_cb(button_data_t *b) { (void)b; list_choose(); }
static void close_cb(button_data_t *b) { (void)b; list_close(true); }

static void all_cb(button_data_t *b) {
    (void)b;
    if (!list_box) return;
    int cur = list_n ? list_view[lv_roller_get_selected(list_roller)] : -1;

    list_filter[0] = 0;
    list_show(cur);
}

static button_data_t btn_find  = {.type = BTN_TEXT, .label = "Find\nname", .press = find_cb};
static button_data_t btn_num   = {.type = BTN_TEXT, .label = "Go to\nnumber", .press = num_cb};
static button_data_t btn_all   = {.type = BTN_TEXT, .label = "Show\nall", .press = all_cb};
static button_data_t btn_pick  = {.type = BTN_TEXT, .label = "Choose", .press = pick_cb};
static button_data_t btn_close = {.type = BTN_TEXT, .label = "Close", .press = close_cb};

static buttons_page_t page_list = {{&btn_find, &btn_num, &btn_all, &btn_pick, &btn_close}};

/* The turn: one row, ten when it is turned fast */
static void list_step(int dir) {
    int      sel  = lv_roller_get_selected(list_roller);
    uint64_t t    = now_ms();
    int      step = (t - list_key_ms < 120) ? 10 : 1;

    list_key_ms = t;
    sel += dir * step;
    if (sel < 0) sel = 0;
    if (sel >= list_n) sel = list_n - 1;
    lv_roller_set_selected(list_roller, (uint16_t)sel, LV_ANIM_OFF);
}

static void list_open(void) {
    char cur[64];
    int  cport, at = -1;

    if (list_box) return;
    if (!list_load()) {
        msg_update_text_fmt("YSF: %s", _("no reflector list, linking to ysf.conf (Get list fetches one)"));
        return;
    }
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
    lv_obj_set_pos(list_title, 14, 6);

    list_roller = lv_roller_create(list_box);
    lv_obj_set_style_text_font(list_roller, &sony_22, 0);
    lv_obj_set_style_text_color(list_roller, TC(text), 0);
    lv_obj_set_style_bg_color(list_roller, TC(panel), 0);
    lv_obj_set_style_bg_color(list_roller, TC(info), LV_PART_SELECTED);
    lv_obj_set_style_text_color(list_roller, TC(text_value), LV_PART_SELECTED);
    lv_obj_set_style_border_width(list_roller, 0, 0);
    lv_obj_set_pos(list_roller, 14, 36);
    lv_obj_set_size(list_roller, DIALOG_W - 28, DIALOG_H - 46);
    lv_roller_set_visible_row_count(list_roller, (DIALOG_H - 46) / 30);

    conf_host(cur, sizeof(cur), &cport);
    for (int i = 0; i < list_total && at < 0; i++)
        if (!strcmp(list_all[i].host, cur) && list_all[i].port == cport) at = i;
    list_show(at);
    buttons_load_page(&page_list);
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
    pos_on         = conf_flag("POS");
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
    list_free();
    list_box = list_roller = list_title = NULL;
    lv_group_remove_obj(dialog.obj);
    call_lbl = NULL;
}
