/*
 * ysf_voice.c - YSF receive audio
 *
 * The helper (x6100-ysf) takes the five voice channels out of a YSFD packet. With the AMBE chip (the ThumbDV on the USB
 * host port) it decodes them there and sends the sound (ysf_voice_push_pcm); without the chip, or when it stops
 * answering, it sends the 49 AMBE+2 bits of each frame and they are decoded here with mbelib (the DMR app's decoder).
 * Both are played through audio_listen_*, the way the DMR app plays.
 */
#include "ysf_voice.h"

#include "audio.h"
#include "olivia_resamp.h"
#include "radio.h"
#include "util.h"

#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "mbelib.h"

#define RATE        8000
#define FRAME_PCM   160
#define PACKET_PCM  (5 * FRAME_PCM)
#define QUEUE       64
#define TAIL_MS     1000
#define QUIET_MS    1000
#define STALL_MS    3000
#define GAP_MS      1000        /* no voice for this long: the talker is over */
#define OPEN_AGAIN_MS 5000
#define GAIN_START  7.0f
#define GAIN_MAX    50.0f
#define GAIN_HW_START 1.0f
#define GAIN_HW_MAX 4.0f
#define PEAK_WANT   11000.0f
#define GAIN_RISE   0.05f
#define UV_QUALITY  3
#define USER        AUDIO_USER_DMR      /* the DMR app's claim: both are mbelib listeners, one at a time */

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  cond = PTHREAD_COND_INITIALIZER;
typedef struct {
    bool    pcm;                            /* decoded by the AMBE chip: pcm_s; else the bits */
    uint8_t bits[YSF_VOICE_BYTES];
    int16_t pcm_s[YSF_PCM_SAMPLES];
} qent_t;

static qent_t          queue[QUEUE];
static int             q_head, q_count;
static bool            reset_req;
static pthread_t       thread;
static bool            thread_live;
static atomic_bool     running;
static atomic_int      level;           /* 0..100 */
static atomic_bool     beep_req;        /* a soft two-note beep after the station's over */
static uint8_t         spec[2][YSF_SPEC_BINS];  /* the last packet's spectrum, 0..255, 125 Hz a bin from 0: heard, mic */
static atomic_uint     spec_seq[2];

static bool keep_listening(void) {
    return atomic_load(&running) && radio_get_state() == RADIO_RX && !radio_get_modem() && !radio_get_ptt();
}

typedef struct {
    mbe_parms       cur, prev, prev_enh;
    float           gain, hw_gain;      /* mbelib's output is small and gets a big gain; the chip's is about right */
    olivia_resamp_t rs;
    float           in[PACKET_PCM];
    float          *out;
    int16_t        *out16;
    int             out_max;
    bool            open;
    uint64_t        last_voice, open_again;
} player_t;

static void dec_reset(player_t *p) {
    mbe_initMbeParms(&p->cur, &p->prev, &p->prev_enh);
    p->gain    = GAIN_START;
    p->hw_gain = GAIN_HW_START;
}

static void cut_off(player_t *p) {
    audio_listen_end(USER);
    p->open = false;
}

static void call_over(player_t *p) {
    if (!p->open) return;
    int n = AUDIO_PLAY_RATE * TAIL_MS / 1000;

    memset(p->out16, 0, sizeof(int16_t) * (size_t)p->out_max);
    while (n > 0) {
        int k = n < p->out_max ? n : p->out_max;

        if (audio_listen_play(USER, p->out16, (size_t)k, keep_listening, STALL_MS) != 0) break;
        n -= k;
    }
    audio_listen_end(USER);
    p->open = false;
}

static void emit(player_t *p, uint64_t now);

/* The packet's spectrum: YSF_SPEC_BINS Goertzel bins of 125 Hz (0 to 4 kHz), Hann windowed, in dB over 50 dB */
static void spectrum(const float *x, int which) {
    static float win[PACKET_PCM];
    uint8_t      m[YSF_SPEC_BINS];

    if (!win[1])
        for (int n = 0; n < PACKET_PCM; n++) win[n] = 0.5f - 0.5f * cosf(2.0f * (float)M_PI * (float)n / PACKET_PCM);
    for (int k = 0; k < YSF_SPEC_BINS; k++) {
        float f = 2.0f * cosf(2.0f * (float)M_PI * (((float)k + 0.5f) * 125.0f) / RATE), s1 = 0, s2 = 0;

        for (int n = 0; n < PACKET_PCM; n++) {
            float s0 = x[n] * win[n] + f * s1 - s2;

            s2 = s1;
            s1 = s0;
        }
        float mag = sqrtf(s1 * s1 + s2 * s2 - f * s1 * s2) * 2.0f / (PACKET_PCM * 0.5f);
        float v   = (20.0f * log10f(mag + 1e-5f) + 60.0f) / 50.0f;

        m[k] = (uint8_t)(v < 0 ? 0 : v > 1 ? 255 : v * 255.0f);
    }
    memcpy(spec[which], m, sizeof(m));
    atomic_fetch_add(&spec_seq[which], 1);
}

/* The mic's audio at 16 kHz: pairs averaged to 8 kHz, a packet's worth (800) at a time */
void ysf_voice_tx_tap(const int16_t *pcm, int n) {
    static float x[PACKET_PCM];
    static int   fill;
    static int   odd = -100000;

    for (int i = 0; i < n; i++) {
        if (odd == -100000) {
            odd = pcm[i];
            continue;
        }
        x[fill++] = (float)(odd + pcm[i]) / 65536.0f;
        odd       = -100000;
        if (fill == PACKET_PCM) {
            spectrum(x, 1);
            fill = 0;
        }
    }
}

/* A soft rising two-note beep at about -20 dB: 50 ms of 880 Hz, then 50 ms of 1320 Hz, edges ramped */
static void beep(player_t *p, uint64_t now) {
    for (int n = 0; n < PACKET_PCM; n++) {
        float hz   = n < PACKET_PCM / 2 ? 880.0f : 1320.0f;
        int   k    = n % (PACKET_PCM / 2);
        float ramp = k < 40 ? (float)k / 40.0f : k > PACKET_PCM / 2 - 40 ? (float)(PACKET_PCM / 2 - k) / 40.0f : 1.0f;

        p->in[n] = 0.10f * ramp * sinf(2.0f * (float)M_PI * hz * (float)n / RATE);
    }
    emit(p, now);
}

static void play(player_t *p, const qent_t *e) {
    uint64_t now = get_time();

    for (int f = 0; f < 5; f++) {
        char   d[49], err_str[64];
        float  out[FRAME_PCM], peak = 0;
        int    errs = 0, errs2 = 0;
        float *gain     = e->pcm ? &p->hw_gain : &p->gain;
        float  gain_max = e->pcm ? GAIN_HW_MAX : GAIN_MAX;

        if (e->pcm) {
            for (int i = 0; i < FRAME_PCM; i++) out[i] = (float)e->pcm_s[f * FRAME_PCM + i];
        } else {
            for (int i = 0; i < 49; i++) d[i] = (e->bits[f * 7 + i / 8] >> (7 - (i & 7))) & 1;
            mbe_processAmbe2450Dataf(out, &errs, &errs2, err_str, d, &p->cur, &p->prev, &p->prev_enh, UV_QUALITY);
        }
        for (int i = 0; i < FRAME_PCM; i++) {
            float a = fabsf(out[i]);

            if (a > peak) peak = a;
        }
        if (peak > 1.0f) {
            float want = PEAK_WANT / peak;

            if (want < *gain) *gain = want;
            else *gain += (want - *gain) * GAIN_RISE;
        }
        if (*gain > gain_max) *gain = gain_max;
        {
            int lv = (int)(peak * *gain / 32768.0f * 100.0f * 2.0f);

            atomic_store(&level, lv > 100 ? 100 : lv);
        }
        for (int i = 0; i < FRAME_PCM; i++) {
            float s = out[i] * *gain;

            p->in[f * FRAME_PCM + i] = (s > 32000.0f ? 32000.0f : s < -32000.0f ? -32000.0f : s) / 32768.0f;
        }
    }
    spectrum(p->in, 0);
    emit(p, now);
}

/* PACKET_PCM samples in p->in to the listener: opened if it is not, resampled, played */
static void emit(player_t *p, uint64_t now) {
    p->last_voice = now;
    if (!p->open) {
        if (now < p->open_again || !keep_listening() || !audio_listen_resume(USER, QUIET_MS)) return;
        if (audio_listen_open(USER) < 0) {
            audio_listen_end(USER);
            p->open_again = now + OPEN_AGAIN_MS;
            return;
        }
        p->open = true;
        olivia_resamp_reset(&p->rs);
    }
    int n = olivia_resamp_process(&p->rs, p->in, PACKET_PCM, p->out);

    for (int i = 0; i < n; i++) {
        float v = p->out[i] * 32767.0f;

        p->out16[i] = (int16_t)(v > 32767.0f ? 32767 : v < -32768.0f ? -32768 : v);
    }
    int res = audio_listen_play(USER, p->out16, (size_t)n, keep_listening, STALL_MS);

    if (res == -1) cut_off(p);
    else if (res < 0) {
        cut_off(p);
        p->open_again = now + OPEN_AGAIN_MS;
    }
}

static void *player_fn(void *arg) {
    player_t p = {0};
    static qent_t rec;

    (void)arg;
    dec_reset(&p);
    if (olivia_resamp_init(&p.rs, RATE, AUDIO_PLAY_RATE) == 0) {
        p.out_max = olivia_resamp_max_out(&p.rs, PACKET_PCM);
        p.out     = malloc(sizeof(float) * (size_t)p.out_max);
        p.out16   = malloc(sizeof(int16_t) * (size_t)p.out_max);
    }
    audio_listen_begin(USER);
    while (p.out && p.out16 && atomic_load(&running)) {
        struct timespec ts;
        bool            have = false, rst;

        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 100 * 1000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec++;
            ts.tv_nsec -= 1000000000L;
        }
        pthread_mutex_lock(&lock);
        if (!q_count && !reset_req) pthread_cond_timedwait(&cond, &lock, &ts);
        rst       = reset_req;
        reset_req = false;
        if (q_count) {
            memcpy(&rec, &queue[q_head], sizeof(rec));
            q_head = (q_head + 1) % QUEUE;
            q_count--;
            have = true;
        }
        pthread_mutex_unlock(&lock);
        if (rst) {
            call_over(&p);
            dec_reset(&p);
        }
        if (!have && atomic_exchange(&beep_req, false)) beep(&p, get_time());
        if (p.open && !keep_listening()) cut_off(&p);
        else if (p.open && !have && get_time() - p.last_voice > GAP_MS) call_over(&p);
        if (have) play(&p, &rec);
    }
    if (p.open) cut_off(&p);
    audio_listen_end(USER);
    if (p.out) olivia_resamp_free(&p.rs);
    free(p.out);
    free(p.out16);
    return NULL;
}

static void push(const uint8_t *bits, const int16_t *pcm) {
    if (!thread_live) {
        atomic_store(&running, true);
        if (pthread_create(&thread, NULL, player_fn, NULL) != 0) return;
        thread_live = true;
    }
    pthread_mutex_lock(&lock);
    if (q_count < QUEUE) {
        qent_t *e = &queue[(q_head + q_count) % QUEUE];

        e->pcm = pcm != NULL;
        if (pcm) memcpy(e->pcm_s, pcm, sizeof(e->pcm_s));
        else memcpy(e->bits, bits, YSF_VOICE_BYTES);
        q_count++;
    }
    pthread_cond_signal(&cond);
    pthread_mutex_unlock(&lock);
}

void ysf_voice_push(const uint8_t *rec) {
    push(rec, NULL);
}

void ysf_voice_push_pcm(const int16_t *pcm) {
    push(NULL, pcm);
}

/* The thread is started here too: a beep may come before any voice */
void ysf_voice_beep(void) {
    if (!thread_live) {
        atomic_store(&running, true);
        if (pthread_create(&thread, NULL, player_fn, NULL) != 0) return;
        thread_live = true;
    }
    atomic_store(&beep_req, true);
    pthread_mutex_lock(&lock);
    pthread_cond_signal(&cond);
    pthread_mutex_unlock(&lock);
}

unsigned ysf_voice_spectrum(uint8_t out[YSF_SPEC_BINS], bool tx) {
    memcpy(out, spec[tx ? 1 : 0], YSF_SPEC_BINS);
    return atomic_load(&spec_seq[tx ? 1 : 0]);
}

void ysf_voice_reset(void) {
    pthread_mutex_lock(&lock);
    reset_req = true;
    pthread_cond_signal(&cond);
    pthread_mutex_unlock(&lock);
}

void ysf_voice_stop(void) {
    if (!thread_live) return;
    atomic_store(&running, false);
    pthread_mutex_lock(&lock);
    pthread_cond_signal(&cond);
    pthread_mutex_unlock(&lock);
    pthread_join(thread, NULL);
    thread_live = false;
    q_count = q_head = 0;
}

int ysf_voice_level(void) {
    return atomic_load(&level);
}
