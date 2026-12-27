/* VitaRenderMedia: 48 kHz stereo PCM audio mixer on Core 3 (with Core 1 fallback). */
#ifndef VREN_MIXER_H
#define VREN_MIXER_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VREN_MIX_RATE          48000u
#define VREN_MIX_DEFAULT_GRAIN 256u
#define VREN_MIX_MAX_GRAIN     1024u
#define VREN_MIX_MAX_VOICES    512
#define VREN_MIX_MAX_MUSIC     8

typedef uint32_t (*VrenMixStreamReadFn)(void *user, int16_t *dst, uint32_t max_frames);
typedef void     (*VrenMixStreamSeekFn)(void *user, uint32_t frame);

typedef struct VrenMixVoice {
    const uint8_t     *data;          /* PCM sample memory (NULL for pull-stream voices) */
    uint32_t           bytes;         /* Total byte length (PCM voices) */
    uint32_t           rate;          /* Native sample rate in Hz */
    uint32_t           channels;      /* 1 (mono) or 2 (stereo) */
    uint32_t           bits;          /* 8 or 16 */
    uint32_t           block;         /* Bytes per sample frame */
    volatile uint32_t  playing;       /* Non-zero while active */
    volatile uint32_t  looping;       /* Non-zero to wrap at end */
    volatile uint32_t  pos;           /* Byte cursor (frame-aligned, PCM voices) */
    uint32_t           frac;          /* 0.32 fixed-point phase fraction (zero-drift) */
    volatile int32_t   gain_l;        /* 1.15 fixed-point left gain */
    volatile int32_t   gain_r;        /* 1.15 fixed-point right gain */
    volatile uint32_t  freq;          /* Playback rate override (0 = use rate) */

    /* Optional zero-default extensions */
    uint8_t            use_matrix;    /* Non-zero: use mat[0..3] instead of gain_l/gain_r */
    uint8_t            use_loops_left;/* Non-zero: use loops_left (-1=inf, 0=none, >0=extra) */
    uint8_t            bus_bgm;       /* Non-zero: route voice onto the BGM bus */
    uint8_t            stream_primed; /* Internal: reset to 0 after seeking/starting a stream */
    int32_t            mat[4];        /* 1.15 2x2 pan matrix: L=m0*l+m1*r, R=m2*l+m3*r */
    float              pitch;         /* Pitch multiplier (<=0.0f treated as 1.0f) */
    int32_t            loops_left;    /* Remaining loop passes when use_loops_left != 0 */

    /* Optional pull-based streaming callbacks (used when data == NULL) */
    VrenMixStreamReadFn stream_read;
    VrenMixStreamSeekFn stream_seek;
    void               *stream_user;
    int16_t            *stream_chunk;     /* Caller-owned buffer (stream_chunk_cap * channels) */
    uint32_t            stream_chunk_cap; /* Capacity in frames */
    uint32_t            stream_chunk_len;
    uint32_t            stream_chunk_pos;
    int16_t             stream_s0[2];
    int16_t             stream_s1[2];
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

bool     vrenMixerInit(void);
bool     vrenMixerInitEx(uint32_t grain_frames); /* 64..1024 aligned to 64 (default 256) */
void     vrenMixerShutdown(void);
uint32_t vrenMixerGetGrain(void);
double   vrenMixerClock(void);
void     vrenMixerLock(void);
void     vrenMixerUnlock(void);
void     vrenMixerAddVoice(VrenMixVoice *v);
void     vrenMixerRemoveVoice(VrenMixVoice *v);
void     vrenMixerAddMusic(VrenMixMusic *m);
void     vrenMixerRemoveMusic(VrenMixMusic *m);

/* Convert centibel volume (-10000..0) and pan (-10000..10000) to 1.15 gains */
void vrenMixerCalcGains(int32_t volume_cb, int32_t pan_cb, int32_t *out_gl, int32_t *out_gr);

/* Compute 1.15 equal-power stereo panning matrix (pan in -1.0..+1.0, channels 1 or 2) */
void vrenMixerCalcEqualPowerMatrix(float gain, float pan, uint32_t channels, int32_t out_m[4]);

#ifdef __cplusplus
}
#endif

#endif /* VREN_MIXER_H */
