/*
 * ysf.h - the YSF app's session: the helper (x6100-ysf) in the internet voice apps' session (voice_net.c), which gives
 * the PTT key and the hand mic to the app while its window is open and never keys the radio
 */
#pragma once

#include "voice_net.h"

#include <stdbool.h>
#include <time.h>

#define YSF_HEARD_MAX 6

typedef enum { YSF_OFF, YSF_CONNECTING, YSF_ONLINE, YSF_RETRY, YSF_ERROR } ysf_conn_t;

typedef struct {
    char     call[16], dest[16];
    unsigned secs;
    time_t   when;                  /* the station's start */
} ysf_heard_t;

typedef struct {
    bool        on;                 /* a session of this app */
    ysf_conn_t  conn;
    char        why[112], name[48], where[96], talker[16];
    char        rxdec[64];          /* who decodes what is heard: "AMBE chip", or "software (the reason)"; "" not told yet */
    bool        talking;            /* a station is heard */
    bool        tx_on;              /* we send */
    char        dest[16];           /* who the station heard talks to */
    unsigned    secs;               /* how long the station heard, or our over, has gone on */
    ysf_heard_t heard[YSF_HEARD_MAX];
    int         n_heard;
} ysf_status_t;

extern const vnet_app_t ysf_app;

void ysf_status(ysf_status_t *out);
bool ysf_connect(void);
void ysf_disconnect(void);
void ysf_window_opened(void);
/* The YSF window is open (the hand mic F1 key is its push to talk) */
bool ysf_is_open(void);
void ysf_window_closed(void);
void ysf_command(const char *line);     /* a command line to the helper, with its newline */
