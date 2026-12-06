/*
 * ysf_voice.h - YSF receive audio: AMBE+2 voice frames from the helper, decoded with mbelib and played on the speaker
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#define YSF_VOICE_BYTES 35      /* five voice frames of 49 bits, each in 7 bytes, MSB first */

void ysf_voice_push(const uint8_t *rec);    /* GUI thread: one YSFD packet's voice */
#define YSF_PCM_SAMPLES 800                 /* the same packet decoded by the AMBE chip: 5 x 160 samples of 8 kHz */
void ysf_voice_push_pcm(const int16_t *pcm);   /* GUI thread: one YSFD packet's voice, already decoded */
void ysf_voice_reset(void);                 /* a new talker: the decoder starts clean */
void ysf_voice_stop(void);                  /* the window closes: the player thread ends */

int ysf_voice_level(void);                  /* 0..100: the last frames' level, for the window's meter */

void ysf_voice_beep(void);                  /* GUI thread: a soft beep on the same listener, after a station's over */
#define YSF_SPEC_BINS 32                    /* the 3D scope: 125 Hz a bin, 0 to 4 kHz */
/* The last packet's, 0..255, of what is heard (tx false) or of what the mic says (tx true); the count of packets so far */
unsigned ysf_voice_spectrum(uint8_t out[YSF_SPEC_BINS], bool tx);
void ysf_voice_tx_tap(const int16_t *pcm, int n);   /* the mic's audio, 16 kHz, from the audio thread (vnet_set_audio_tap) */
