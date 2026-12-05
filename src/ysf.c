/*
 * ysf.c - the YSF app's session. The helper /usr/sbin/x6100-ysf run CALLSIGN links to the reflector in ysf.conf; its
 * lines (state, call, end, tx, v) are read here in the session's play thread. The voice it hears comes as
 * "v <70 hex digits>" (five AMBE frames), decoded and played by ysf_voice.c. What the user says (PTT key, Talk) the
 * session records from the hand mic at 16 kHz and sends to the helper as audio records, with "ptt on" and "ptt off".
 */
#include "ysf.h"

#include "board.h"
#include "params/params.h"
#include "radio.h"
#include "util.h"
#include "ysf_voice.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef X6100_SBIN
#define X6100_SBIN "/usr/sbin"
#endif

#define HELPER X6100_SBIN "/x6100-ysf"

static pthread_mutex_t st_lock = PTHREAD_MUTEX_INITIALIZER;
static ysf_status_t    st;
static uint64_t        talk_since, tx_since;   /* get_time() of the station's start, of our over's */
static char            call_dest[16];

static char *const *s_argv(void) {
    static char  path[64], call[24];
    static char *argv[] = {path, "run", call, NULL};

    snprintf(path, sizeof(path), "%s", HELPER);
    snprintf(call, sizeof(call), "%s", params.callsign.x);
    return call[0] ? argv : NULL;
}

static void s_reset(void) {
    pthread_mutex_lock(&st_lock);
    memset(&st, 0, sizeof(st));
    st.conn = YSF_CONNECTING;
    pthread_mutex_unlock(&st_lock);
    ysf_voice_reset();
}

static void heard_add(const char *call, unsigned secs) {
    time_t now = time(NULL);

    if (st.n_heard < YSF_HEARD_MAX) st.n_heard++;
    memmove(&st.heard[1], &st.heard[0], sizeof(st.heard[0]) * (size_t)(st.n_heard - 1));
    snprintf(st.heard[0].call, sizeof(st.heard[0].call), "%s", call);
    snprintf(st.heard[0].dest, sizeof(st.heard[0].dest), "%s", call_dest);
    st.heard[0].secs = secs;
    st.heard[0].when = now - (time_t)secs;
}

static int hex_val(int c) {
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

/* A line of the helper's (the play thread) */
static void s_line(char *text) {
    char a[16], b[96], c[64];
    int  port, s, n;

    if (text[0] == 'v' && text[1] == ' ') {     /* a packet's voice */
        uint8_t rec[YSF_VOICE_BYTES];

        for (int i = 0; i < YSF_VOICE_BYTES; i++) {
            int h = hex_val(text[2 + 2 * i]), l = h < 0 ? -1 : hex_val(text[3 + 2 * i]);

            if (h < 0 || l < 0) return;
            rec[i] = (uint8_t)(h << 4 | l);
        }
        ysf_voice_push(rec);
        return;
    }
    if (text[0] == 'p' && text[1] == ' ') {     /* a packet's voice, decoded by the AMBE chip: 800 samples */
        static int16_t pcm[YSF_PCM_SAMPLES];

        if (strlen(text + 2) < 4 * YSF_PCM_SAMPLES) return;
        for (int i = 0; i < YSF_PCM_SAMPLES; i++) {
            int b0 = hex_val(text[2 + 4 * i]), b1 = b0 < 0 ? -1 : hex_val(text[3 + 4 * i]);
            int b2 = b1 < 0 ? -1 : hex_val(text[4 + 4 * i]), b3 = b2 < 0 ? -1 : hex_val(text[5 + 4 * i]);

            if (b3 < 0) return;
            pcm[i] = (int16_t)((b2 << 12) | (b3 << 8) | (b0 << 4) | b1);   /* little-endian pairs of hex digits */
        }
        ysf_voice_push_pcm(pcm);
        return;
    }
    if (!strncmp(text, "rx ", 3)) {             /* who decodes what is heard */
        pthread_mutex_lock(&st_lock);
        if (!strcmp(text + 3, "hw")) snprintf(st.rxdec, sizeof(st.rxdec), "AMBE chip");
        else snprintf(st.rxdec, sizeof(st.rxdec), "software (%s)", !strncmp(text + 3, "sw ", 3) ? text + 6 : "?");
        pthread_mutex_unlock(&st_lock);
        return;
    }
    pthread_mutex_lock(&st_lock);
    if (!strcmp(text, "state connecting")) {
        st.conn = YSF_CONNECTING;
    } else if (sscanf(text, "state online %47s %95s %d", st.name, b, &port) == 3) {
        st.conn = YSF_ONLINE;
        snprintf(st.where, sizeof(st.where), "%s:%d", b, port);
        pthread_mutex_unlock(&st_lock);
        vnet_set_connected(true);
        return;
    } else if (sscanf(text, "state retry %d %n", &s, &n) == 1) {
        st.conn = YSF_RETRY;
        snprintf(st.why, sizeof(st.why), "%s", text + n);
        st.talking = st.tx_on = false;
        pthread_mutex_unlock(&st_lock);
        vnet_set_connected(false);
        vnet_set_talker(false);
        return;
    } else if (!strncmp(text, "error ", 6)) {
        st.conn = YSF_ERROR;
        snprintf(st.why, sizeof(st.why), "%s", text + 6);
        pthread_mutex_unlock(&st_lock);
        vnet_set_connected(false);
        vnet_gave_up();
        return;
    } else if (sscanf(text, "call %15s %63s", a, c) == 2) {
        st.talking = true;
        talk_since = get_time();
        snprintf(st.talker, sizeof(st.talker), "%s", a);
        snprintf(call_dest, sizeof(call_dest), "%.15s", c);
        snprintf(st.dest, sizeof(st.dest), "%s", call_dest);
        pthread_mutex_unlock(&st_lock);
        ysf_voice_reset();      /* no vnet_set_talker: the link would claim the speaker and cut ysf_voice, a listener */
        return;
    } else if (sscanf(text, "end %15s %d", a, &s) == 2) {
        st.talking = false;
        heard_add(a, s < 0 ? 0 : (unsigned)s);
        pthread_mutex_unlock(&st_lock);
        return;
    } else if (!strcmp(text, "tx start")) {
        st.tx_on = true;
        tx_since = get_time();
        pthread_mutex_unlock(&st_lock);
        vnet_talk_event(VNET_TALK_ON, NULL);
        return;
    } else if (!strncmp(text, "tx end", 6)) {
        st.tx_on = false;
    } else if (!strcmp(text, "tx limit")) {
        st.tx_on = false;
        pthread_mutex_unlock(&st_lock);
        vnet_talk_event(VNET_TALK_OFF, "time limit");
        return;
    } else if (!strncmp(text, "tx refused", 10)) {
        st.tx_on = false;
        snprintf(b, sizeof(b), "%s", text[10] ? text + 11 : "refused");
        pthread_mutex_unlock(&st_lock);
        vnet_talk_event(VNET_TALK_REFUSED, b);
        return;
    }
    pthread_mutex_unlock(&st_lock);
}

/* The user's over: the helper's PTT. The mic's audio follows as records */
static void s_talk(bool start, bool bt, bool link) {
    (void)bt;
    (void)link;
    radio_set_link_talk(start);     /* the speaker and the monitor off for the over: no voice out of the speaker */
    vnet_send(start ? "ptt on\n" : "ptt off\n");
}

const vnet_app_t ysf_app = {
    .name    = "YSF",
    .net     = "YSF",
    .badge   = "YSF LINK",
    .tag     = "Y",
    .not_yet = "not linked to the reflector yet",
    .user    = AUDIO_USER_YSF,
    .argv    = s_argv,
    .log     = BOARD_DATA "/app_logs/ysf.txt",
    .reset   = s_reset,
    .line    = s_line,
    .talk    = s_talk,
};

void ysf_status(ysf_status_t *out) {
    vnet_status_t v;

    vnet_status(&ysf_app, &v);
    pthread_mutex_lock(&st_lock);
    *out = st;
    pthread_mutex_unlock(&st_lock);
    out->on = v.on;
    out->secs = out->tx_on ? (unsigned)((get_time() - tx_since) / 1000)
                           : out->talking ? (unsigned)((get_time() - talk_since) / 1000) : 0;
    if (!v.on) {
        out->conn    = YSF_OFF;
        out->talking = out->tx_on = false;
    }
}

bool ysf_connect(void) {
    return vnet_connect(&ysf_app);
}

void ysf_disconnect(void) {
    vnet_disconnect(&ysf_app);
}

static bool window_open;

void ysf_window_opened(void) {
    window_open = true;
    vnet_window_opened(&ysf_app);
    radio_set_link_squelch(true);       /* the receiver's own noise would play under the reflector's voice */
}

void ysf_window_closed(void) {
    window_open = false;
    radio_set_link_talk(false);
    radio_set_link_squelch(false);
    vnet_window_closed(&ysf_app);
}

bool ysf_is_open(void) {
    return window_open;
}

void ysf_command(const char *line) {
    if (vnet_current() == &ysf_app) vnet_send(line);
}
