/* VitaRenderMedia: 48 kHz stereo PCM & pull-stream audio mixer implementation. */
#include "vren_mixer.h"

#include <vitarender.h>
#include <math.h>
#include <string.h>
#include <psp2/audioout.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>

#define VREN_HALF_PI 1.57079632679489661923

static VrenMixVoice        *g_voices[VREN_MIX_MAX_VOICES];
static int                  g_nvoices;
static VrenMixMusic        *g_music[VREN_MIX_MAX_MUSIC];
static int                  g_nmusic;
static SceKernelLwMutexWork g_lock;
static volatile int         g_running;
static SceUID               g_thread = -1;
static int                  g_ready;
static uint32_t             g_grain = VREN_MIX_DEFAULT_GRAIN;

uint32_t vrenMixerGetGrain(void) {
    return g_grain;
}

double vrenMixerClock(void) {
    return (double)sceKernelGetProcessTimeWide() * 1e-6;
}

void vrenMixerLock(void) {
    if (g_ready) sceKernelLockLwMutex(&g_lock, 1, NULL);
}

void vrenMixerUnlock(void) {
    if (g_ready) sceKernelUnlockLwMutex(&g_lock, 1);
}

void vrenMixerAddVoice(VrenMixVoice *v) {
    if (!v) return;
    vrenMixerLock();
    int i;
    for (i = 0; i < g_nvoices && g_voices[i] != v; ++i) {}
    if (i == g_nvoices && g_nvoices < VREN_MIX_MAX_VOICES) {
        g_voices[g_nvoices++] = v;
    }
    vrenMixerUnlock();
}

void vrenMixerRemoveVoice(VrenMixVoice *v) {
    if (!v) return;
    vrenMixerLock();
    for (int i = 0; i < g_nvoices; ++i) {
        if (g_voices[i] == v) {
            g_voices[i] = g_voices[--g_nvoices];
            break;
        }
    }
    vrenMixerUnlock();
}

void vrenMixerAddMusic(VrenMixMusic *m) {
    if (!m) return;
    vrenMixerLock();
    int i;
    for (i = 0; i < g_nmusic && g_music[i] != m; ++i) {}
    if (i == g_nmusic && g_nmusic < VREN_MIX_MAX_MUSIC) {
        g_music[g_nmusic++] = m;
    }
    vrenMixerUnlock();
}

void vrenMixerRemoveMusic(VrenMixMusic *m) {
    if (!m) return;
    vrenMixerLock();
    for (int i = 0; i < g_nmusic; ++i) {
        if (g_music[i] == m) {
            g_music[i] = g_music[--g_nmusic];
            break;
        }
    }
    vrenMixerUnlock();
}

void vrenMixerCalcGains(int32_t volume_cb, int32_t pan_cb, int32_t *out_gl, int32_t *out_gr) {
    if (volume_cb > 0) volume_cb = 0;
    if (volume_cb < -10000) volume_cb = -10000;
    if (pan_cb < -10000) pan_cb = -10000;
    if (pan_cb > 10000) pan_cb = 10000;
    float g = (volume_cb <= -10000) ? 0.0f : powf(10.0f, (float)volume_cb / 2000.0f);
    float l = g, r = g;
    if (pan_cb > 0)      l *= powf(10.0f, (float)(-pan_cb) / 2000.0f);
    else if (pan_cb < 0) r *= powf(10.0f, (float)pan_cb / 2000.0f);
    if (out_gl) *out_gl = (int32_t)(l * 32768.0f);
    if (out_gr) *out_gr = (int32_t)(r * 32768.0f);
}

void vrenMixerCalcEqualPowerMatrix(float gain, float pan, uint32_t channels, int32_t out_m[4]) {
    if (!out_m) return;
    if (gain < 0.0f) gain = 0.0f;
    if (pan < -1.0f) pan = -1.0f;
    if (pan >  1.0f) pan =  1.0f;
    float m[4];
    if (channels <= 1u) {
        double x = (double)(pan + 1.0f) * 0.5 * VREN_HALF_PI;
        m[0] = gain * (float)cos(x);
        m[1] = 0.0f;
        m[2] = 0.0f;
        m[3] = gain * (float)sin(x);
    } else if (pan <= 0.0f) {
        double x = (double)(pan + 1.0f) * VREN_HALF_PI;
        m[0] = gain;
        m[1] = gain * (float)cos(x);
        m[2] = 0.0f;
        m[3] = gain * (float)sin(x);
    } else {
        double x = (double)pan * VREN_HALF_PI;
        m[0] = gain * (float)cos(x);
        m[1] = 0.0f;
        m[2] = gain * (float)sin(x);
        m[3] = gain;
    }
    for (int i = 0; i < 4; ++i) {
        out_m[i] = (int32_t)(m[i] * 32768.0f + (m[i] >= 0.0f ? 0.5f : -0.5f));
    }
}

static inline bool voiceCanLoop(VrenMixVoice *v) {
    if (v->use_loops_left) {
        if (v->loops_left == 0) return false;
        if (v->loops_left > 0) v->loops_left--;
        return true;
    }
    return v->looping != 0u;
}

static inline bool voicePeekLoop(const VrenMixVoice *v) {
    return v->use_loops_left ? (v->loops_left != 0) : (v->looping != 0u);
}

static bool streamNextFrame(VrenMixVoice *v, int16_t out[2]) {
    uint32_t ch = (v->channels > 1u) ? v->channels : 1u;
    if (v->stream_chunk_pos >= v->stream_chunk_len) {
        v->stream_chunk_len = v->stream_read(v->stream_user, v->stream_chunk, v->stream_chunk_cap);
        v->stream_chunk_pos = 0u;
        if (v->stream_chunk_len == 0u) {
            if (!voiceCanLoop(v) || !v->stream_seek) return false;
            v->stream_seek(v->stream_user, 0u);
            v->stream_chunk_len = v->stream_read(v->stream_user, v->stream_chunk, v->stream_chunk_cap);
            if (v->stream_chunk_len == 0u) return false;
        }
    }
    const int16_t *p = v->stream_chunk + (size_t)v->stream_chunk_pos++ * ch;
    out[0] = p[0];
    out[1] = (ch > 1u) ? p[1] : p[0];
    return true;
}

static void mixStreamVoiceInto(VrenMixVoice *v, int32_t *acc, int n,
                               int32_t m0, int32_t m1, int32_t m2, int32_t m3,
                               uint32_t step_int, uint32_t step_frac)
{
    if (!v->stream_chunk || v->stream_chunk_cap == 0u) {
        v->playing = 0u;
        return;
    }
    if (!v->stream_primed) {
        if (!streamNextFrame(v, v->stream_s0)) {
            v->playing = 0u;
            return;
        }
        if (!streamNextFrame(v, v->stream_s1)) {
            v->stream_s1[0] = v->stream_s0[0];
            v->stream_s1[1] = v->stream_s0[1];
        }
        v->stream_primed = 1u;
    }

    uint32_t frac = v->frac;
    for (int i = 0; i < n; ++i) {
        int32_t f16 = (int32_t)(frac >> 16);
        int32_t l   = (int32_t)v->stream_s0[0] + (((int32_t)(v->stream_s1[0] - v->stream_s0[0]) * f16) >> 16);
        int32_t r   = (int32_t)v->stream_s0[1] + (((int32_t)(v->stream_s1[1] - v->stream_s0[1]) * f16) >> 16);
        acc[i * 2]     += (m0 * l + m1 * r) >> 15;
        acc[i * 2 + 1] += (m2 * l + m3 * r) >> 15;

        uint64_t nf = (uint64_t)frac + step_frac;
        frac = (uint32_t)nf;
        uint32_t adv = step_int + (uint32_t)(nf >> 32);
        while (adv-- > 0u) {
            v->stream_s0[0] = v->stream_s1[0];
            v->stream_s0[1] = v->stream_s1[1];
            if (!streamNextFrame(v, v->stream_s1)) {
                v->playing       = 0u;
                v->stream_primed = 0u;
                v->frac          = 0u;
                return;
            }
        }
    }
    v->frac = frac;
}

static void mixVoiceInto(VrenMixVoice *v, int32_t *acc, int n, uint32_t scale_q15) {
    uint32_t base_rate = v->freq ? v->freq : v->rate;
    if (!base_rate) {
        v->playing = 0u;
        return;
    }

    double eff_rate = (double)base_rate * ((v->pitch > 0.0f) ? (double)v->pitch : 1.0);
    uint64_t step   = (uint64_t)((eff_rate / (double)VREN_MIX_RATE) * 4294967296.0 + 0.5);
    if (step == 0u) step = 1u;
    uint32_t step_int  = (uint32_t)(step >> 32);
    uint32_t step_frac = (uint32_t)step;

    int32_t m0, m1, m2, m3;
    if (v->use_matrix) {
        m0 = v->mat[0]; m1 = v->mat[1]; m2 = v->mat[2]; m3 = v->mat[3];
        if (scale_q15 < 32768u) {
            m0 = (int32_t)(((int64_t)m0 * (int64_t)scale_q15) >> 15);
            m1 = (int32_t)(((int64_t)m1 * (int64_t)scale_q15) >> 15);
            m2 = (int32_t)(((int64_t)m2 * (int64_t)scale_q15) >> 15);
            m3 = (int32_t)(((int64_t)m3 * (int64_t)scale_q15) >> 15);
        }
    } else {
        m0 = (scale_q15 < 32768u) ? (int32_t)(((int64_t)v->gain_l * (int64_t)scale_q15) >> 15) : v->gain_l;
        m1 = 0;
        m2 = 0;
        m3 = (scale_q15 < 32768u) ? (int32_t)(((int64_t)v->gain_r * (int64_t)scale_q15) >> 15) : v->gain_r;
    }

    if (!v->data && v->stream_read) {
        mixStreamVoiceInto(v, acc, n, m0, m1, m2, m3, step_int, step_frac);
        return;
    }

    if (!v->data || !v->bytes || !v->block) {
        v->playing = 0u;
        return;
    }
    uint32_t frames = v->bytes / v->block;
    if (!frames) {
        v->playing = 0u;
        return;
    }

    uint32_t pos    = v->pos / v->block;
    uint32_t frac   = v->frac;
    int      stereo = (v->channels >= 2u);
    int      wide   = (v->bits == 16u);
    int      cross  = (m1 != 0 || m2 != 0);

    /* Fast path 1: native 48 kHz 16-bit PCM (step == 1.0, frac == 0 -> zero interpolation) */
    if (wide && step_int == 1u && step_frac == 0u && frac == 0u) {
        const int16_t *s = (const int16_t *)v->data;
        for (int i = 0; i < n; ++i) {
            if (pos >= frames) {
                if (!voiceCanLoop(v)) {
                    v->playing = 0u;
                    v->pos     = 0u;
                    v->frac    = 0u;
                    return;
                }
                pos %= frames;
            }
            int32_t l = stereo ? s[pos * 2u]     : s[pos];
            int32_t r = stereo ? s[pos * 2u + 1u] : l;
            if (cross) {
                acc[i * 2]     += (m0 * l + m1 * r) >> 15;
                acc[i * 2 + 1] += (m2 * l + m3 * r) >> 15;
            } else {
                acc[i * 2]     += (m0 * l) >> 15;
                acc[i * 2 + 1] += (m3 * r) >> 15;
            }
            pos++;
        }
        if (pos >= frames) {
            if (!voiceCanLoop(v)) {
                v->playing = 0u;
                v->pos     = 0u;
                v->frac    = 0u;
                return;
            }
            pos %= frames;
        }
        v->pos  = pos * v->block;
        v->frac = 0u;
        return;
    }

    /* Fast path 2: 16-bit PCM at <= 48 kHz (step_int == 0, e.g. 44.1 kHz / 22.05 kHz).
     * Keeps s0/s1 in registers and advances via 32-bit carry (zero-drift 32.32 phase). */
    if (wide && step_int == 0u) {
        const int16_t *s = (const int16_t *)v->data;
        if (pos >= frames) {
            if (!voiceCanLoop(v)) {
                v->playing = 0u;
                v->pos     = 0u;
                v->frac    = 0u;
                return;
            }
            pos %= frames;
        }
        uint32_t nx  = (pos + 1u < frames) ? (pos + 1u) : (voicePeekLoop(v) ? 0u : pos);
        int32_t  s0l = stereo ? s[pos * 2u]      : s[pos];
        int32_t  s0r = stereo ? s[pos * 2u + 1u] : s0l;
        int32_t  s1l = stereo ? s[nx * 2u]       : s[nx];
        int32_t  s1r = stereo ? s[nx * 2u + 1u]  : s1l;

        for (int i = 0; i < n; ++i) {
            int32_t f16 = (int32_t)(frac >> 16);
            int32_t l   = s0l + (((s1l - s0l) * f16) >> 16);
            int32_t r   = s0r + (((s1r - s0r) * f16) >> 16);
            if (cross) {
                acc[i * 2]     += (m0 * l + m1 * r) >> 15;
                acc[i * 2 + 1] += (m2 * l + m3 * r) >> 15;
            } else {
                acc[i * 2]     += (m0 * l) >> 15;
                acc[i * 2 + 1] += (m3 * r) >> 15;
            }
            uint32_t nf = frac + step_frac;
            if (nf < frac) {
                pos++;
                if (pos >= frames) {
                    if (!voiceCanLoop(v)) {
                        v->playing = 0u;
                        v->pos     = 0u;
                        v->frac    = 0u;
                        return;
                    }
                    pos = 0u;
                }
                s0l = s1l;
                s0r = s1r;
                uint32_t nnx = (pos + 1u < frames) ? (pos + 1u) : (voicePeekLoop(v) ? 0u : pos);
                s1l = stereo ? s[nnx * 2u]      : s[nnx];
                s1r = stereo ? s[nnx * 2u + 1u] : s1l;
            }
            frac = nf;
        }
        v->pos  = pos * v->block;
        v->frac = frac;
        return;
    }

    /* General PCM path (8-bit or upsampled > 48 kHz) */
    for (int i = 0; i < n; ++i) {
        if (pos >= frames) {
            if (!voiceCanLoop(v)) {
                v->playing = 0u;
                v->pos     = 0u;
                v->frac    = 0u;
                return;
            }
            pos %= frames;
        }
        uint32_t nx = (pos + 1u < frames) ? (pos + 1u) : (voicePeekLoop(v) ? 0u : pos);
        int32_t l0, r0, l1, r1;
        if (wide) {
            const int16_t *s = (const int16_t *)v->data;
            if (stereo) {
                l0 = s[pos * 2u];     r0 = s[pos * 2u + 1u];
                l1 = s[nx * 2u];      r1 = s[nx * 2u + 1u];
            } else {
                l0 = r0 = s[pos];
                l1 = r1 = s[nx];
            }
        } else {
            const uint8_t *s = v->data;
            if (stereo) {
                l0 = ((int32_t)s[pos * 2u]      - 128) << 8;
                r0 = ((int32_t)s[pos * 2u + 1u] - 128) << 8;
                l1 = ((int32_t)s[nx * 2u]       - 128) << 8;
                r1 = ((int32_t)s[nx * 2u + 1u]  - 128) << 8;
            } else {
                l0 = r0 = ((int32_t)s[pos] - 128) << 8;
                l1 = r1 = ((int32_t)s[nx]  - 128) << 8;
            }
        }
        int32_t f16 = (int32_t)(frac >> 16);
        int32_t l   = l0 + (((l1 - l0) * f16) >> 16);
        int32_t r   = r0 + (((r1 - r0) * f16) >> 16);
        if (cross) {
            acc[i * 2]     += (m0 * l + m1 * r) >> 15;
            acc[i * 2 + 1] += (m2 * l + m3 * r) >> 15;
        } else {
            acc[i * 2]     += (m0 * l) >> 15;
            acc[i * 2 + 1] += (m3 * r) >> 15;
        }
        uint64_t nf = (uint64_t)frac + step_frac;
        frac = (uint32_t)nf;
        pos += step_int + (uint32_t)(nf >> 32);
    }

    if (pos >= frames) {
        if (!voiceCanLoop(v)) {
            v->playing = 0u;
            v->pos     = 0u;
            v->frac    = 0u;
            return;
        }
        pos %= frames;
    }
    v->pos  = pos * v->block;
    v->frac = frac;
}

static void mixMusicInto(VrenMixMusic *m, int32_t *acc, int n) {
    if (!m->on || !m->ring || m->ring_frames == 0u) return;
    float vol = m->volume;
    if (m->fading) {
        uint64_t elapsed_ms = (sceKernelGetProcessTimeWide() - m->fade_t0_us) / 1000u;
        if (m->fade_ms == 0u || elapsed_ms >= m->fade_ms) {
            vol       = m->fade_to;
            m->fading = 0;
        } else {
            vol = m->fade_from + (m->fade_to - m->fade_from) * ((float)elapsed_ms / (float)m->fade_ms);
        }
        m->volume = vol;
    }
    int32_t  g     = (int32_t)(vol * 32768.0f);
    uint32_t ready = m->wr - m->rd;
    uint32_t take  = (ready < (uint32_t)n) ? ready : (uint32_t)n;
    uint32_t mask  = m->ring_frames - 1u;
    uint32_t rd    = m->rd;
    for (uint32_t i = 0; i < take; ++i, ++rd) {
        const int16_t *s = m->ring + (rd & mask) * 2u;
        acc[i * 2]     += (s[0] * g) >> 15;
        acc[i * 2 + 1] += (s[1] * g) >> 15;
    }
    __sync_synchronize();
    m->rd = rd;
    if (take < (uint32_t)n && m->eof && m->wr == m->rd) {
        m->finished = 1;
    }
}

static int mixerThreadFn(SceSize args, void *argp) {
    (void)args;
    (void)argp;
    static int16_t out[2][VREN_MIX_MAX_GRAIN * 2];
    static int32_t acc_sfx[VREN_MIX_MAX_GRAIN * 2];
    static int32_t acc_bgm[VREN_MIX_MAX_GRAIN * 2];

    const int grain = (int)g_grain;
    int port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_MAIN, grain,
                                   (int)VREN_MIX_RATE, SCE_AUDIO_OUT_MODE_STEREO);
    if (port < 0) return 0;

    int vol[2] = { SCE_AUDIO_VOLUME_0DB, SCE_AUDIO_VOLUME_0DB };
    sceAudioOutSetVolume(port, SCE_AUDIO_VOLUME_FLAG_L_CH | SCE_AUDIO_VOLUME_FLAG_R_CH, vol);

    int buf = 0;
    while (g_running) {
        memset(acc_sfx, 0, (size_t)grain * 2u * sizeof(int32_t));
        memset(acc_bgm, 0, (size_t)grain * 2u * sizeof(int32_t));
        vrenMixerLock();
        for (int i = 0; i < g_nvoices; ++i) {
            VrenMixVoice *v = g_voices[i];
            if (!v->playing) continue;
            /* Route explicit BGM streams and large looping stereo tracks to the BGM bus */
            int is_stream = v->bus_bgm || (!v->data && v->stream_read != NULL) ||
                            (v->channels >= 2u && v->bytes >= 65536u && v->looping != 0u);
            if (is_stream) {
                mixVoiceInto(v, acc_bgm, grain, 32768u);
                continue;
            }
            /* Compress simultaneous duplicate voices sharing the same PCM buffer
             * so stacked triggers cannot clip +20 dB. */
            uint32_t scale_q15 = 32768u;
            if (v->data && v->block) {
                int n_same  = 1;
                int n_phase = 1;
                int64_t f_i = (int64_t)(v->pos / v->block);
                for (int j = 0; j < g_nvoices; ++j) {
                    if (j == i) continue;
                    VrenMixVoice *o = g_voices[j];
                    if (!o->playing || o->data != v->data || !o->block) continue;
                    if (!o->use_matrix && o->gain_l <= 0 && o->gain_r <= 0) continue;
                    n_same++;
                    int64_t df = f_i - (int64_t)(o->pos / o->block);
                    if (df < 0) df = -df;
                    if (df <= 4096) n_phase++;
                }
                if (n_same > 1) {
                    float sc = 1.0f / sqrtf((float)n_same);
                    if (n_phase > 1) {
                        float sc_p = 1.15f / (float)n_phase;
                        if (sc_p < sc) sc = sc_p;
                    }
                    scale_q15 = (uint32_t)(sc * 32768.0f);
                    if (scale_q15 < 1024u) scale_q15 = 1024u;
                }
            }
            mixVoiceInto(v, acc_sfx, grain, scale_q15);
        }
        for (int i = 0; i < g_nmusic; ++i) {
            mixMusicInto(g_music[i], acc_bgm, grain);
        }
        vrenMixerUnlock();

        int16_t *o = out[buf];
        for (int i = 0; i < grain * 2; ++i) {
            /* Soft-limit the SFX bus independently so loud SFX bursts never crush BGM */
            int32_t sx = acc_sfx[i];
            if (sx > 16384) {
                int32_t e = sx - 16384;
                sx = 16384 + (int32_t)(((int64_t)e * 6144) / (6144 + e));
            } else if (sx < -16384) {
                int32_t e = -16384 - sx;
                sx = -16384 - (int32_t)(((int64_t)e * 6144) / (6144 + e));
            }
            int32_t s = acc_bgm[i] + sx;
            /* Final smooth soft-clipper above +-26624 avoids digital crackling */
            if (s > 26624) {
                int32_t e = s - 26624;
                s = 26624 + (int32_t)(((int64_t)e * 6143) / (6143 + e));
                if (s > 32767) s = 32767;
            } else if (s < -26624) {
                int32_t e = -26624 - s;
                s = -26624 - (int32_t)(((int64_t)e * 6143) / (6143 + e));
                if (s < -32768) s = -32768;
            }
            o[i] = (int16_t)s;
        }
        sceAudioOutOutput(port, o);
        buf ^= 1;
    }

    sceAudioOutOutput(port, NULL);
    sceAudioOutReleasePort(port);
    return 0;
}

bool vrenMixerInitEx(uint32_t grain_frames) {
    if (g_ready) return true;
    if (grain_frames < 64u) grain_frames = VREN_MIX_DEFAULT_GRAIN;
    if (grain_frames > VREN_MIX_MAX_GRAIN) grain_frames = VREN_MIX_MAX_GRAIN;
    grain_frames = (grain_frames + 63u) & ~63u;
    g_grain = grain_frames;

    sceKernelCreateLwMutex(&g_lock, "vren_mix", SCE_KERNEL_MUTEX_ATTR_RECURSIVE, 0, NULL);
    g_ready   = 1;
    g_running = 1;

    int aff = vrenHasCore3() ? (int)VREN_CPU_MASK_CORE3 : SCE_KERNEL_CPU_MASK_USER_1;
    g_thread = sceKernelCreateThread("vren_mix", mixerThreadFn, 0x40, 128 * 1024, 0, aff, NULL);
    if (g_thread < 0 && aff != SCE_KERNEL_CPU_MASK_USER_1) {
        g_thread = sceKernelCreateThread("vren_mix", mixerThreadFn, 0x40, 128 * 1024, 0,
                                         SCE_KERNEL_CPU_MASK_USER_1, NULL);
    }
    if (g_thread < 0) {
        g_running = 0;
        g_ready   = 0;
        sceKernelDeleteLwMutex(&g_lock);
        return false;
    }
    sceKernelStartThread(g_thread, 0, NULL);
    return true;
}

bool vrenMixerInit(void) {
    return vrenMixerInitEx(VREN_MIX_DEFAULT_GRAIN);
}

void vrenMixerShutdown(void) {
    if (!g_ready) return;
    g_running = 0;
    if (g_thread >= 0) {
        sceKernelWaitThreadEnd(g_thread, NULL, NULL);
        sceKernelDeleteThread(g_thread);
        g_thread = -1;
    }
    sceKernelDeleteLwMutex(&g_lock);
    g_nvoices = 0;
    g_nmusic  = 0;
    g_ready   = 0;
}
