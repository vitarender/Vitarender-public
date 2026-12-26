/* VitaRenderMedia: 48 kHz stereo PCM audio mixer implementation. */
#include "vren_mixer.h"

#include <vitarender.h>
#include <math.h>
#include <string.h>
#include <psp2/audioout.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>

#define MIX_GRAIN 256

static VrenMixVoice        *g_voices[VREN_MIX_MAX_VOICES];
static int                  g_nvoices;
static VrenMixMusic        *g_music[VREN_MIX_MAX_MUSIC];
static int                  g_nmusic;
static SceKernelLwMutexWork g_lock;
static volatile int         g_running;
static SceUID               g_thread = -1;
static int                  g_ready;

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

static void mixVoiceInto(VrenMixVoice *v, int32_t *acc, int n) {
    if (!v->data || !v->bytes || !v->block) {
        v->playing = 0;
        return;
    }
    uint32_t frames = v->bytes / v->block;
    uint32_t rate   = v->freq ? v->freq : v->rate;
    if (!frames || !rate) {
        v->playing = 0;
        return;
    }
    uint32_t step   = (uint32_t)(((uint64_t)rate << 16) / VREN_MIX_RATE);
    uint32_t pos    = v->pos / v->block;
    uint32_t frac   = v->frac;
    int32_t  gl     = v->gain_l;
    int32_t  gr     = v->gain_r;
    int      stereo = (v->channels == 2u);
    int      wide   = (v->bits == 16u);

    for (int i = 0; i < n; ++i) {
        if (pos >= frames) {
            if (!v->looping) {
                v->playing = 0;
                pos  = 0;
                frac = 0;
                break;
            }
            pos %= frames;
        }
        uint32_t nx = (pos + 1u < frames) ? (pos + 1u) : (v->looping ? 0u : pos);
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
        int32_t l = l0 + (int32_t)(((int64_t)(l1 - l0) * (int64_t)frac) >> 16);
        int32_t r = r0 + (int32_t)(((int64_t)(r1 - r0) * (int64_t)frac) >> 16);
        acc[i * 2]     += (l * gl) >> 15;
        acc[i * 2 + 1] += (r * gr) >> 15;
        frac += step;
        pos  += frac >> 16;
        frac &= 0xFFFFu;
    }

    if (pos >= frames) {
        if (!v->looping) {
            v->playing = 0;
            v->pos     = 0;
            v->frac    = 0;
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
    static int16_t out[2][MIX_GRAIN * 2];
    static int32_t acc[MIX_GRAIN * 2];

    int port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_MAIN, MIX_GRAIN,
                                   (int)VREN_MIX_RATE, SCE_AUDIO_OUT_MODE_STEREO);
    if (port < 0) return 0;

    int vol[2] = { SCE_AUDIO_VOLUME_0DB, SCE_AUDIO_VOLUME_0DB };
    sceAudioOutSetVolume(port, SCE_AUDIO_VOLUME_FLAG_L_CH | SCE_AUDIO_VOLUME_FLAG_R_CH, vol);

    int buf = 0;
    while (g_running) {
        memset(acc, 0, sizeof(acc));
        vrenMixerLock();
        for (int i = 0; i < g_nvoices; ++i) {
            if (g_voices[i]->playing) mixVoiceInto(g_voices[i], acc, MIX_GRAIN);
        }
        for (int i = 0; i < g_nmusic; ++i) {
            mixMusicInto(g_music[i], acc, MIX_GRAIN);
        }
        vrenMixerUnlock();

        int16_t *o = out[buf];
        for (int i = 0; i < MIX_GRAIN * 2; ++i) {
            int32_t s = acc[i];
            /* Smooth soft-clipper above +-24576 avoids digital crackling under heavy SFX load */
            if (s > 24576) {
                int32_t e = s - 24576;
                s = 24576 + (int32_t)(((int64_t)e * 8191) / (8191 + e));
                if (s > 32767) s = 32767;
            } else if (s < -24576) {
                int32_t e = -24576 - s;
                s = -24576 - (int32_t)(((int64_t)e * 8191) / (8191 + e));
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

bool vrenMixerInit(void) {
    if (g_ready) return true;
    sceKernelCreateLwMutex(&g_lock, "vren_mix", SCE_KERNEL_MUTEX_ATTR_RECURSIVE, 0, NULL);
    g_ready   = 1;
    g_running = 1;

    int aff = vrenHasCore3() ? (int)VREN_CPU_MASK_CORE3 : SCE_KERNEL_CPU_MASK_USER_1;
    g_thread = sceKernelCreateThread("vren_mix", mixerThreadFn, 0x40, 64 * 1024, 0, aff, NULL);
    if (g_thread < 0 && aff != SCE_KERNEL_CPU_MASK_USER_1) {
        g_thread = sceKernelCreateThread("vren_mix", mixerThreadFn, 0x40, 64 * 1024, 0,
                                         SCE_KERNEL_CPU_MASK_USER_1, NULL);
    }
    if (g_thread < 0) {
        g_running = 0;
        return false;
    }
    sceKernelStartThread(g_thread, 0, NULL);
    return true;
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
