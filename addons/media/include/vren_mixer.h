/* VitaRenderMedia: 48 kHz stereo PCM audio mixer on Core 3 (with Core 1 fallback). */
#ifndef VREN_MIXER_H
#define VREN_MIXER_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VREN_MIX_RATE       48000u
#define VREN_MIX_MAX_VOICES 512
#define VREN_MIX_MAX_MUSIC  8

typedef struct VrenMixVoice {
    const uint8_t     *data;          /* PCM sample memory */
    uint32_t           bytes;         /* Total byte length */
    uint32_t           rate;          /* Native sample rate in Hz */
    uint32_t           channels;      /* 1 (mono) or 2 (stereo) */
    uint32_t           bits;          /* 8 or 16 */
    uint32_t           block;         /* Bytes per sample frame */
    volatile uint32_t  playing;       /* Non-zero while active */
    volatile uint32_t  looping;       /* Non-zero to wrap at end */
    volatile uint32_t  pos;           /* Byte cursor (frame-aligned) */
    uint32_t           frac;          /* 0.16 fixed-point phase fraction */
    volatile int32_t   gain_l;        /* 1.15 fixed-point left gain */
    volatile int32_t   gain_r;        /* 1.15 fixed-point right gain */
    volatile uint32_t  freq;          /* Playback rate override (0 = use rate) */
} VrenMixVoice;

typedef struct VrenMixMusic {
    int16_t           *ring;          /* 48 kHz stereo interleaved ring buffer */
    uint32_t           ring_frames;   /* Must be a power of two */
    volatile uint32_t  rd;            /* Consumer frame counter */
    volatile uint32_t  wr;            /* Producer frame counter */
    volatile int       on;            /* Non-zero while playing */
    volatile float     volume;        /* Linear volume 0.0..1.0 */
    volatile int       fading;        /* Non-zero while fade is active */
    volatile float     fade_from;
    volatile float     fade_to;
    volatile uint32_t  fade_ms;
    volatile uint64_t  fade_t0_us;
    volatile int       eof;           /* Producer reached end of stream */
    volatile int       finished;      /* Set once eof && rd == wr */
} VrenMixMusic;

bool vrenMixerInit(void);
void vrenMixerShutdown(void);
void vrenMixerLock(void);
void vrenMixerUnlock(void);
void vrenMixerAddVoice(VrenMixVoice *v);
void vrenMixerRemoveVoice(VrenMixVoice *v);
void vrenMixerAddMusic(VrenMixMusic *m);
void vrenMixerRemoveMusic(VrenMixMusic *m);

/* Convert centibel volume (-10000..0) and pan (-10000..10000) to 1.15 gains */
void vrenMixerCalcGains(int32_t volume_cb, int32_t pan_cb, int32_t *out_gl, int32_t *out_gr);

#ifdef __cplusplus
}
#endif

#endif /* VREN_MIXER_H */
