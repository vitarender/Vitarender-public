/* VitaRenderDX: Generic DirectSound 8 + DirectSound3D HLE implementation. */
#include "vren_dx_dsound8.h"
#include "vren_dx_com.h"
#include "vren_mixer.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define DS_OK                       0u
#define DSERR_INVALIDPARAM          0x80070057u
#define DSBCAPS_PRIMARYBUFFER       0x00000001u
#define DSBCAPS_CTRL3D              0x00000010u
#define DSBCAPS_MUTE3DATMAXDISTANCE 0x00020000u
#define DSBPLAY_LOOPING             0x00000001u
#define DSBSTATUS_PLAYING           0x00000001u
#define DSBSTATUS_LOOPING           0x00000004u
#define DS_MAX_TRACKED_BUFS         512

typedef struct {
    uint32_t va;
    int      refs;
} DsPcmOwner;

typedef struct {
    uint32_t     flags, bytes, data;
    DsPcmOwner  *pcm;
    uint32_t     rate, channels, bits, block, avg;
    int32_t      volume, pan;
    uint32_t     ds3d, notify;
    uint32_t     primary_pos;
    int          is3d, mode3d, pos_set;
    float        p3d[3], mind, maxd;
    VrenMixVoice v;
} DsBuf;

static VrenDxSoundConfig g_cfg = { 100, NULL, NULL, NULL };
static uint32_t          g_vt_ds, g_vt_buf, g_vt_3d, g_vt_lis, g_vt_ntf;
static uint32_t          g_ds;
static DsBuf            *g_all_bufs[DS_MAX_TRACKED_BUFS];
static struct {
    float pos[3], front[3], top[3], rolloff, distf;
} g_lis = { { 0.0f, 0.0f, 0.0f }, { 0.0f, 0.0f, 1.0f }, { 0.0f, 1.0f, 0.0f }, 1.0f, 1.0f };

static DsBuf *bufOf(uint32_t o)         { return (DsBuf *)((uint8_t *)hle_ptr(o) + 8); }
static int    isPrimary(const DsBuf *b) { return (b->flags & DSBCAPS_PRIMARYBUFFER) != 0u; }
static float  farg(int i)               { uint32_t v = A32(i); float f; memcpy(&f, &v, 4); return f; }

static void trackBuf(DsBuf *b) {
    int empty = -1;
    for (int i = 0; i < DS_MAX_TRACKED_BUFS; ++i) {
        if (g_all_bufs[i] == b) return;
        if (empty < 0 && !g_all_bufs[i]) empty = i;
    }
    if (empty >= 0) g_all_bufs[empty] = b;
}

static void untrackBuf(DsBuf *b) {
    for (int i = 0; i < DS_MAX_TRACKED_BUFS; ++i) {
        if (g_all_bufs[i] == b) { g_all_bufs[i] = NULL; return; }
    }
}

static uint32_t bufCursor(const DsBuf *b) {
    return isPrimary(b) ? b->primary_pos : b->v.pos;
}

static int32_t computeVolumeCb(const DsBuf *b) {
    if (g_cfg.volume_scale) {
        VrenDxSoundBufInfo info;
        info.flags         = b->flags;
        info.bytes         = b->bytes;
        info.rate          = b->rate;
        info.channels      = b->channels;
        info.bits          = b->bits;
        info.raw_volume_cb = b->volume;
        info.is_3d         = b->is3d != 0;
        return g_cfg.volume_scale(&info, g_cfg.user_data);
    }
    int32_t vol = b->volume;
    if (vol <= -10000 || g_cfg.master_volume_pct <= 0) return -10000;
    if (g_cfg.master_volume_pct < 100) {
        vol += (int32_t)(2000.0f * log10f((float)g_cfg.master_volume_pct / 100.0f));
    }
    return (vol < -10000) ? -10000 : ((vol > 0) ? 0 : vol);
}

static void updateGains(DsBuf *b) {
    if (isPrimary(b)) return;
    int32_t gl = 0, gr = 0;
    int32_t vol = computeVolumeCb(b);
    if (vol <= -10000) {
        b->v.gain_l = 0;
        b->v.gain_r = 0;
        return;
    }

    if (b->is3d && b->mode3d != 2) {
        float rel[3];
        for (int k = 0; k < 3; ++k) {
            rel[k] = (b->mode3d == 1) ? b->p3d[k] : (b->p3d[k] - g_lis.pos[k]);
        }
        float d    = sqrtf(rel[0] * rel[0] + rel[1] * rel[1] + rel[2] * rel[2]);
        float mind = (b->mind > 0.0f) ? b->mind : 1.0f;
        float maxd = (b->maxd > mind) ? b->maxd : 1e9f;
        float roll = (g_lis.rolloff > 0.0f) ? g_lis.rolloff : 1.0f;
        float att  = 0.0f;

        if (g_cfg.atten_3d) {
            VrenDx3dAttenInfo ainfo;
            ainfo.flags    = b->flags;
            ainfo.mode_3d  = b->mode3d;
            ainfo.pos_set  = b->pos_set != 0;
            ainfo.distance = d;
            ainfo.min_dist = mind;
            ainfo.max_dist = maxd;
            ainfo.rolloff  = roll;
            att = g_cfg.atten_3d(&ainfo, g_cfg.user_data);
            if (att > 1.0f) att = 1.0f;
        } else {
            if ((b->flags & DSBCAPS_MUTE3DATMAXDISTANCE) && d >= maxd) {
                b->v.gain_l = 0;
                b->v.gain_r = 0;
                return;
            }
            float dd = (d < mind) ? mind : ((d > maxd) ? maxd : d);
            att = mind / (mind + roll * (dd - mind));
            if (att < 0.002f) att = 0.0f;
        }
        if (att <= 0.0f) {
            b->v.gain_l = 0;
            b->v.gain_r = 0;
            return;
        }

        vrenMixerCalcGains(vol, 0, &gl, &gr);
        const float *f = g_lis.front, *t = g_lis.top;
        float right[3] = {
            t[1] * f[2] - t[2] * f[1],
            t[2] * f[0] - t[0] * f[2],
            t[0] * f[1] - t[1] * f[0]
        };
        float rn   = sqrtf(right[0] * right[0] + right[1] * right[1] + right[2] * right[2]);
        float side = (d > 1e-4f && rn > 1e-6f)
                   ? ((rel[0] * right[0] + rel[1] * right[1] + rel[2] * right[2]) / (d * rn))
                   : 0.0f;
        if (side >  1.0f) side =  1.0f;
        if (side < -1.0f) side = -1.0f;
        float pan_l = (side > 0.0f) ? (1.0f - 0.7f * side) : 1.0f;
        float pan_r = (side < 0.0f) ? (1.0f + 0.7f * side) : 1.0f;
        b->v.gain_l = (int32_t)((float)gl * att * pan_l);
        b->v.gain_r = (int32_t)((float)gr * att * pan_r);
    } else {
        vrenMixerCalcGains(vol, b->pan, &gl, &gr);
        b->v.gain_l = gl;
        b->v.gain_r = gr;
    }
}

void vrenDxSoundDefaultConfig(VrenDxSoundConfig *cfg) {
    if (!cfg) return;
    memset(cfg, 0, sizeof(*cfg));
    cfg->master_volume_pct = 100;
}

void vrenDxSoundConfigure(const VrenDxSoundConfig *cfg) {
    if (!cfg) vrenDxSoundDefaultConfig(&g_cfg);
    else      g_cfg = *cfg;
    vrenDxSoundRefreshGains();
}

void vrenDxSoundRefreshGains(void) {
    for (int i = 0; i < DS_MAX_TRACKED_BUFS; ++i) {
        if (g_all_bufs[i]) updateGains(g_all_bufs[i]);
    }
}

static void setupVoice(DsBuf *b) {
    VrenMixVoice *v = &b->v;
    memset(v, 0, sizeof(*v));
    v->data     = (const uint8_t *)hle_ptr(b->data);
    v->bytes    = b->bytes;
    v->rate     = b->rate;
    v->channels = b->channels;
    v->bits     = b->bits;
    v->block    = b->block ? b->block : (b->channels * b->bits / 8u);
    b->mind     = 1.0f;
    b->maxd     = 1e9f;
    b->mode3d   = 0;
    b->pos_set  = 0;
    trackBuf(b);
    updateGains(b);
    vrenMixerAddVoice(v);
}

static void s_CreateSoundBuffer(void) {
    const uint32_t *desc = (const uint32_t *)APTR(1);
    uint32_t *out        = (uint32_t *)APTR(2);
    if (!desc || !out) RET(DSERR_INVALIDPARAM, 4);

    uint32_t o = vrenDxComNew(g_vt_buf, 8u + (uint32_t)sizeof(DsBuf));
    DsBuf *b   = bufOf(o);
    b->flags   = desc[1];
    b->bytes   = isPrimary(b) ? 0x10000u : desc[2];

    const uint8_t *wfx = (const uint8_t *)hle_ptr(desc[4]);
    if (wfx) {
        b->channels = *(const uint16_t *)(wfx + 2);
        b->rate     = *(const uint32_t *)(wfx + 4);
        b->avg      = *(const uint32_t *)(wfx + 8);
        b->block    = *(const uint16_t *)(wfx + 12);
        b->bits     = *(const uint16_t *)(wfx + 14);
    } else {
        b->channels = 2u; b->rate = 44100u; b->bits = 16u; b->block = 4u; b->avg = 176400u;
    }

    void *p = hle_heap_alloc(b->bytes ? b->bytes : 4u, 1);
    b->data = hle_va(p);
    b->pcm  = (DsPcmOwner *)malloc(sizeof(DsPcmOwner));
    if (b->pcm) { b->pcm->va = b->data; b->pcm->refs = 1; }
    if (!isPrimary(b)) setupVoice(b);
    *out = o;
    RET(DS_OK, 4);
}

static void s_GetCaps(void) {
    uint32_t *c = (uint32_t *)APTR(1);
    if (c) {
        uint32_t n = c[0] ? c[0] : 96u;
        memset(c, 0, n);
        c[0] = n; c[1] = 0x00000F5Fu; c[2] = 100u; c[3] = 200000u;
    }
    RET(DS_OK, 2);
}

static void s_SetCooperativeLevel(void) { RET(DS_OK, 3); }
static void s_GetSpeakerConfig(void)    { uint32_t *p = (uint32_t *)APTR(1); if (p) *p = 4u; RET(DS_OK, 2); }

static void s_DuplicateSoundBuffer(void) {
    uint32_t src = A32(1), *out = (uint32_t *)APTR(2);
    if (!src || !out) RET(DSERR_INVALIDPARAM, 3);
    DsBuf *a = bufOf(src);
    if (isPrimary(a)) RET(DSERR_INVALIDPARAM, 3);

    uint32_t o = vrenDxComNew(g_vt_buf, 8u + (uint32_t)sizeof(DsBuf));
    DsBuf *b   = bufOf(o);
    b->flags    = a->flags;
    b->bytes    = a->bytes;
    b->data     = a->data;
    b->pcm      = a->pcm;
    if (b->pcm) b->pcm->refs++;
    b->rate     = a->rate;
    b->channels = a->channels;
    b->bits     = a->bits;
    b->block    = a->block;
    b->avg      = a->avg;
    b->volume   = a->volume;
    b->pan      = a->pan;
    setupVoice(b);
    if (a->is3d) {
        b->is3d    = 1;
        b->mode3d  = a->mode3d;
        b->mind    = a->mind;
        b->maxd    = a->maxd;
        b->pos_set = a->pos_set;
        memcpy(b->p3d, a->p3d, sizeof(b->p3d));
        updateGains(b);
    }
    b->v.freq = a->v.freq;
    *out      = o;
    RET(DS_OK, 3);
}

static void freeDsBuf(uint32_t o) {
    DsBuf *b = bufOf(o);
    untrackBuf(b);
    b->is3d = 0;
    if (b->ds3d && MEM32(b->ds3d) == g_vt_3d) MEM32(b->ds3d + 8) = 0u;
    b->ds3d = 0u;
    if (!isPrimary(b)) vrenMixerRemoveVoice(&b->v);
    if (b->pcm && --b->pcm->refs <= 0) {
        if (b->pcm->va) hle_heap_free(hle_ptr(b->pcm->va));
        free(b->pcm);
    }
    b->pcm  = NULL;
    b->data = 0u;
    hle_com_free(o);
}

static void freeDs3dObj(uint32_t o) {
    uint32_t parent = MEM32(o + 8);
    if (parent && MEM32(parent) == g_vt_buf) {
        DsBuf *b = bufOf(parent);
        if (b->ds3d == o) b->ds3d = 0u;
    }
    MEM32(o + 8) = 0u;
    hle_com_free(o);
}

void vrenDxSoundReleaseObj(uint32_t o) {
    if (!o) return;
    uint32_t vt = MEM32(o);
    uint32_t n  = MEM32(o + 4);
    if (n) MEM32(o + 4) = --n;
    if (!n) {
        if (vt == g_vt_buf) freeDsBuf(o);
        else if (vt == g_vt_3d) freeDs3dObj(o);
        else if (vt == g_vt_lis || vt == g_vt_ntf) hle_com_free(o);
    }
}

static void b_QueryInterface(void) {
    uint32_t self       = A32(0);
    const uint32_t *iid = (const uint32_t *)APTR(1);
    uint32_t *out       = (uint32_t *)APTR(2);
    if (!iid || !out) RET(DSERR_INVALIDPARAM, 3);
    DsBuf *b = bufOf(self);
    switch (iid[0]) {
    case 0x279AFA86u: /* IID_IDirectSound3DBuffer */
        if (!b->ds3d) {
            b->ds3d = vrenDxComNew(g_vt_3d, 16u);
            MEM32(b->ds3d + 8) = self;
        }
        if (!isPrimary(b) && !b->is3d) {
            b->is3d    = 1;
            b->mind    = 1.0f;
            b->maxd    = 1e9f;
            b->mode3d  = 0;
            b->pos_set = 0;
            updateGains(b);
        }
        *out = b->ds3d;
        break;
    case 0x279AFA84u: /* IID_IDirectSound3DListener */
        if (!b->ds3d) b->ds3d = vrenDxComNew(g_vt_lis, 16u);
        *out = b->ds3d;
        break;
    case 0xB0210783u: /* IID_IDirectSoundNotify */
        if (!b->notify) b->notify = vrenDxComNew(g_vt_ntf, 16u);
        *out = b->notify;
        break;
    default:
        *out = self;
        MEM32(self + 4)++;
        break;
    }
    RET(DS_OK, 3);
}

static void b_Release(void) {
    uint32_t o = A32(0), n = MEM32(o + 4);
    if (n) MEM32(o + 4) = --n;
    if (!n) freeDsBuf(o);
    RET(n, 1);
}

static void b_GetCaps(void) {
    DsBuf *b    = bufOf(A32(0));
    uint32_t *c = (uint32_t *)APTR(1);
    if (c) { c[0] = 20u; c[1] = b->flags; c[2] = b->bytes; c[3] = 0u; c[4] = 0u; }
    RET(DS_OK, 2);
}

static void b_GetCurrentPosition(void) {
    DsBuf *b     = bufOf(A32(0));
    uint32_t *pp = (uint32_t *)APTR(1);
    uint32_t *pw = (uint32_t *)APTR(2);
    uint32_t c   = bufCursor(b);
    if (pp) *pp = c;
    if (pw) *pw = b->bytes ? ((c + b->block * 256u) % b->bytes) : 0u;
    RET(DS_OK, 3);
}

static void b_GetFormat(void) {
    DsBuf *b     = bufOf(A32(0));
    uint8_t *w   = (uint8_t *)APTR(1);
    uint32_t *wr = (uint32_t *)APTR(3);
    if (w && A32(2) >= 16u) {
        memset(w, 0, A32(2) < 18u ? A32(2) : 18u);
        *(uint16_t *)w        = 1u;
        *(uint16_t *)(w + 2)  = (uint16_t)b->channels;
        *(uint32_t *)(w + 4)  = b->rate;
        *(uint32_t *)(w + 8)  = b->avg;
        *(uint16_t *)(w + 12) = (uint16_t)b->block;
        *(uint16_t *)(w + 14) = (uint16_t)b->bits;
    }
    if (wr) *wr = 18u;
    RET(DS_OK, 4);
}

static void b_GetVolume(void)    { uint32_t *p = (uint32_t *)APTR(1); if (p) *p = (uint32_t)bufOf(A32(0))->volume; RET(DS_OK, 2); }
static void b_GetPan(void)       { uint32_t *p = (uint32_t *)APTR(1); if (p) *p = (uint32_t)bufOf(A32(0))->pan;    RET(DS_OK, 2); }
static void b_GetFrequency(void) {
    DsBuf *b = bufOf(A32(0));
    uint32_t *p = (uint32_t *)APTR(1);
    if (p) *p = b->v.freq ? b->v.freq : b->rate;
    RET(DS_OK, 2);
}

static void b_GetStatus(void) {
    DsBuf *b    = bufOf(A32(0));
    uint32_t *p = (uint32_t *)APTR(1);
    if (p) {
        *p = isPrimary(b) ? DSBSTATUS_PLAYING
           : ((b->v.playing ? DSBSTATUS_PLAYING : 0u) | (b->v.playing && b->v.looping ? DSBSTATUS_LOOPING : 0u));
    }
    RET(DS_OK, 2);
}

uint32_t vrenDxSoundGetStatusFast(uint32_t dsb_va) {
    if (!dsb_va) return 0u;
    DsBuf *b = bufOf(dsb_va);
    return isPrimary(b) ? DSBSTATUS_PLAYING
         : ((b->v.playing ? DSBSTATUS_PLAYING : 0u) | (b->v.playing && b->v.looping ? DSBSTATUS_LOOPING : 0u));
}

uint32_t vrenDxSoundGetCurPosFast(uint32_t dsb_va, uint32_t *pp, uint32_t *pw) {
    if (!dsb_va) return 0u;
    DsBuf *b   = bufOf(dsb_va);
    uint32_t c = bufCursor(b);
    if (pp) *pp = c;
    if (pw) *pw = b->bytes ? ((c + b->block * 256u) % b->bytes) : 0u;
    return DS_OK;
}

static void b_Lock(void) {
    DsBuf *b     = bufOf(A32(0));
    uint32_t off = A32(1), n = A32(2), flags = A32(7);
    uint32_t *p1 = (uint32_t *)APTR(3), *n1 = (uint32_t *)APTR(4);
    uint32_t *p2 = (uint32_t *)APTR(5), *n2 = (uint32_t *)APTR(6);
    if (!b->bytes) RET(DSERR_INVALIDPARAM, 8);
    if (flags & 0x1u) off = (bufCursor(b) + b->block * 256u) % b->bytes;
    if (flags & 0x2u) n   = b->bytes;
    off %= b->bytes;
    if (n > b->bytes) n = b->bytes;
    uint32_t first = (b->bytes - off < n) ? (b->bytes - off) : n;
    if (p1) *p1 = b->data + off;
    if (n1) *n1 = first;
    if (p2) *p2 = (n > first) ? b->data : 0u;
    if (n2) *n2 = (n > first) ? (n - first) : 0u;
    RET(DS_OK, 8);
}

static void b_Play(void) {
    DsBuf *b       = bufOf(A32(0));
    uint32_t flags = A32(3);
    if (!isPrimary(b)) {
        vrenMixerLock();
        b->v.looping = (flags & DSBPLAY_LOOPING) != 0u;
        updateGains(b);
        b->v.playing = 1u;
        vrenMixerUnlock();
    }
    RET(DS_OK, 4);
}

static void b_SetCurrentPosition(void) {
    DsBuf *b     = bufOf(A32(0));
    uint32_t pos = b->bytes ? (A32(1) % b->bytes) : 0u;
    if (isPrimary(b)) {
        b->primary_pos = pos;
    } else {
        vrenMixerLock();
        b->v.pos  = pos - (pos % (b->v.block ? b->v.block : 1u));
        b->v.frac = 0u;
        vrenMixerUnlock();
    }
    RET(DS_OK, 2);
}

static void b_SetFormat(void) {
    DsBuf *b           = bufOf(A32(0));
    const uint8_t *w   = (const uint8_t *)APTR(1);
    if (w) {
        b->channels = *(const uint16_t *)(w + 2);
        b->rate     = *(const uint32_t *)(w + 4);
        b->avg      = *(const uint32_t *)(w + 8);
        b->block    = *(const uint16_t *)(w + 12);
        b->bits     = *(const uint16_t *)(w + 14);
    }
    RET(DS_OK, 2);
}

static void b_SetVolume(void)    { DsBuf *b = bufOf(A32(0)); b->volume = (int32_t)A32(1); updateGains(b); RET(DS_OK, 2); }
static void b_SetPan(void)       { DsBuf *b = bufOf(A32(0)); b->pan    = (int32_t)A32(1); updateGains(b); RET(DS_OK, 2); }
static void b_SetFrequency(void) { bufOf(A32(0))->v.freq = A32(1); RET(DS_OK, 2); }
static void b_Unlock(void)       { RET(DS_OK, 5); }
static void b_Restore(void)      { RET(DS_OK, 1); }

static void b_Stop(void) {
    DsBuf *b = bufOf(A32(0));
    if (!isPrimary(b)) {
        vrenMixerLock();
        b->v.playing = 0u;
        vrenMixerUnlock();
    }
    RET(DS_OK, 1);
}

static DsBuf *bufOf3d(uint32_t o3d) {
    uint32_t parent = o3d ? MEM32(o3d + 8) : 0u;
    if (!parent || MEM32(parent) != g_vt_buf) return NULL;
    return bufOf(parent);
}

static void t_Release(void) {
    uint32_t o = A32(0), n = MEM32(o + 4);
    if (n) MEM32(o + 4) = --n;
    if (!n) freeDs3dObj(o);
    RET(n, 1);
}

static void t_SetPosition(void) {
    DsBuf *b = bufOf3d(A32(0));
    if (b) {
        b->p3d[0] = farg(1); b->p3d[1] = farg(2); b->p3d[2] = farg(3);
        b->pos_set = 1;
        updateGains(b);
    }
    RET(DS_OK, 5);
}

static void t_GetPosition(void) {
    DsBuf *b = bufOf3d(A32(0));
    if (b && A32(1)) memcpy(hle_ptr(A32(1)), b->p3d, 12);
    RET(DS_OK, 2);
}

static void t_SetMinDistance(void) { DsBuf *b = bufOf3d(A32(0)); if (b) { b->mind   = farg(1); updateGains(b); } RET(DS_OK, 3); }
static void t_SetMaxDistance(void) { DsBuf *b = bufOf3d(A32(0)); if (b) { b->maxd   = farg(1); updateGains(b); } RET(DS_OK, 3); }
static void t_GetMinDistance(void) { DsBuf *b = bufOf3d(A32(0)); if (b && A32(1)) memcpy(hle_ptr(A32(1)), &b->mind, 4); RET(DS_OK, 2); }
static void t_GetMaxDistance(void) { DsBuf *b = bufOf3d(A32(0)); if (b && A32(1)) memcpy(hle_ptr(A32(1)), &b->maxd, 4); RET(DS_OK, 2); }
static void t_SetMode(void)        { DsBuf *b = bufOf3d(A32(0)); if (b) { b->mode3d = (int)A32(1); updateGains(b); } RET(DS_OK, 3); }
static void t_GetMode(void)        { DsBuf *b = bufOf3d(A32(0)); if (b && A32(1)) MEM32(A32(1)) = (uint32_t)b->mode3d; RET(DS_OK, 2); }

uint32_t vrenDxSound3dSetAllParamsFast(uint32_t ds3d_va, uint32_t p, uint32_t apply) {
    (void)apply;
    DsBuf *b = bufOf3d(ds3d_va);
    if (b && p) {
        memcpy(b->p3d,   hle_ptr(p + 4),  12);
        memcpy(&b->mind, hle_ptr(p + 52), 4);
        memcpy(&b->maxd, hle_ptr(p + 56), 4);
        b->mode3d  = (int)MEM32(p + 60);
        b->pos_set = 1;
        updateGains(b);
    }
    return DS_OK;
}

static void t_SetAllParameters(void) {
    (void)vrenDxSound3dSetAllParamsFast(A32(0), A32(1), A32(2));
    RET(DS_OK, 3);
}

static void t_GetAllParameters(void) {
    DsBuf *b   = bufOf3d(A32(0));
    uint32_t p = A32(1);
    if (b && p) {
        memset(hle_ptr(p + 4), 0, 60);
        memcpy(hle_ptr(p + 4), b->p3d, 12);
        MEM32(p + 28) = 360u;
        MEM32(p + 32) = 360u;
        memcpy(hle_ptr(p + 52), &b->mind, 4);
        memcpy(hle_ptr(p + 56), &b->maxd, 4);
        MEM32(p + 60) = (uint32_t)b->mode3d;
    }
    RET(DS_OK, 2);
}

static void t_ok2(void)   { RET(DS_OK, 3); }
static void t_ok3(void)   { RET(DS_OK, 4); }
static void t_ok4(void)   { RET(DS_OK, 5); }
static void t_zero1(void) { if (A32(1)) MEM32(A32(1)) = 0u; RET(DS_OK, 2); }
static void t_zero2(void) { if (A32(1)) MEM32(A32(1)) = 0u; if (A32(2)) MEM32(A32(2)) = 0u; RET(DS_OK, 3); }

static void l_SetPosition(void) {
    g_lis.pos[0] = farg(1); g_lis.pos[1] = farg(2); g_lis.pos[2] = farg(3);
    vrenDxSoundRefreshGains();
    RET(DS_OK, 5);
}

static void l_GetPosition(void) { if (A32(1)) memcpy(hle_ptr(A32(1)), g_lis.pos, 12); RET(DS_OK, 2); }

static void l_SetOrientation(void) {
    for (int k = 0; k < 3; ++k) {
        g_lis.front[k] = farg(1 + k);
        g_lis.top[k]   = farg(4 + k);
    }
    vrenDxSoundRefreshGains();
    RET(DS_OK, 8);
}

static void l_GetOrientation(void) {
    if (A32(1)) memcpy(hle_ptr(A32(1)), g_lis.front, 12);
    if (A32(2)) memcpy(hle_ptr(A32(2)), g_lis.top,   12);
    RET(DS_OK, 3);
}

static void l_SetRolloffFactor(void)  { g_lis.rolloff = farg(1); vrenDxSoundRefreshGains(); RET(DS_OK, 3); }
static void l_GetRolloffFactor(void)  { if (A32(1)) memcpy(hle_ptr(A32(1)), &g_lis.rolloff, 4); RET(DS_OK, 2); }
static void l_SetDistanceFactor(void) { g_lis.distf = farg(1); RET(DS_OK, 3); }
static void l_GetDistanceFactor(void) { if (A32(1)) memcpy(hle_ptr(A32(1)), &g_lis.distf, 4); RET(DS_OK, 2); }

static void l_SetAllParameters(void) {
    uint32_t p = A32(1);
    if (p) {
        memcpy(g_lis.pos,      hle_ptr(p + 4),  12);
        memcpy(g_lis.front,    hle_ptr(p + 28), 12);
        memcpy(g_lis.top,      hle_ptr(p + 40), 12);
        memcpy(&g_lis.distf,   hle_ptr(p + 52), 4);
        memcpy(&g_lis.rolloff, hle_ptr(p + 56), 4);
        vrenDxSoundRefreshGains();
    }
    RET(DS_OK, 3);
}

static void l_GetAllParameters(void) {
    uint32_t p = A32(1);
    if (p) {
        memset(hle_ptr(p + 4), 0, 60);
        memcpy(hle_ptr(p + 4),  g_lis.pos,      12);
        memcpy(hle_ptr(p + 28), g_lis.front,    12);
        memcpy(hle_ptr(p + 40), g_lis.top,      12);
        memcpy(hle_ptr(p + 52), &g_lis.distf,   4);
        memcpy(hle_ptr(p + 56), &g_lis.rolloff, 4);
        float one = 1.0f;
        memcpy(hle_ptr(p + 60), &one, 4);
    }
    RET(DS_OK, 2);
}

static void l_CommitDeferredSettings(void) { vrenDxSoundRefreshGains(); RET(DS_OK, 1); }

static void buildVtables(void) {
    static const VrenDxComImpl ds[] = {
        { "Release", vrenDxComReleaseKeep },
        { "CreateSoundBuffer", s_CreateSoundBuffer }, { "GetCaps", s_GetCaps },
        { "DuplicateSoundBuffer", s_DuplicateSoundBuffer }, { "SetCooperativeLevel", s_SetCooperativeLevel },
        { "GetSpeakerConfig", s_GetSpeakerConfig }, { NULL, NULL }
    };
    static const VrenDxComImpl bf[] = {
        { "QueryInterface", b_QueryInterface }, { "Release", b_Release }, { "GetCaps", b_GetCaps },
        { "GetCurrentPosition", b_GetCurrentPosition }, { "GetFormat", b_GetFormat },
        { "GetVolume", b_GetVolume }, { "GetPan", b_GetPan }, { "GetFrequency", b_GetFrequency },
        { "GetStatus", b_GetStatus }, { "Lock", b_Lock }, { "Play", b_Play },
        { "SetCurrentPosition", b_SetCurrentPosition }, { "SetFormat", b_SetFormat },
        { "SetVolume", b_SetVolume }, { "SetPan", b_SetPan }, { "SetFrequency", b_SetFrequency },
        { "Stop", b_Stop }, { "Unlock", b_Unlock }, { "Restore", b_Restore }, { NULL, NULL }
    };
    static const VrenDxComImpl b3d[] = {
        { "Release", t_Release }, { "GetAllParameters", t_GetAllParameters },
        { "GetConeAngles", t_zero2 }, { "GetConeOrientation", t_zero1 }, { "GetConeOutsideVolume", t_zero1 },
        { "GetMaxDistance", t_GetMaxDistance }, { "GetMinDistance", t_GetMinDistance },
        { "GetMode", t_GetMode }, { "GetPosition", t_GetPosition }, { "GetVelocity", t_zero1 },
        { "SetAllParameters", t_SetAllParameters }, { "SetConeAngles", t_ok3 },
        { "SetConeOrientation", t_ok4 }, { "SetConeOutsideVolume", t_ok2 },
        { "SetMaxDistance", t_SetMaxDistance }, { "SetMinDistance", t_SetMinDistance },
        { "SetMode", t_SetMode }, { "SetPosition", t_SetPosition }, { "SetVelocity", t_ok4 }, { NULL, NULL }
    };
    static const VrenDxComImpl lis[] = {
        { "Release", vrenDxComReleaseKeep }, { "GetAllParameters", l_GetAllParameters },
        { "GetDistanceFactor", l_GetDistanceFactor }, { "GetDopplerFactor", t_zero1 },
        { "GetOrientation", l_GetOrientation }, { "GetPosition", l_GetPosition },
        { "GetRolloffFactor", l_GetRolloffFactor }, { "GetVelocity", t_zero1 },
        { "SetAllParameters", l_SetAllParameters }, { "SetDistanceFactor", l_SetDistanceFactor },
        { "SetDopplerFactor", t_ok2 }, { "SetOrientation", l_SetOrientation },
        { "SetPosition", l_SetPosition }, { "SetRolloffFactor", l_SetRolloffFactor },
        { "SetVelocity", t_ok4 }, { "CommitDeferredSettings", l_CommitDeferredSettings }, { NULL, NULL }
    };
    g_vt_ds  = vrenDxComVtable("IDirectSound8", ds);
    g_vt_buf = vrenDxComVtable("IDirectSoundBuffer8", bf);
    g_vt_3d  = vrenDxComVtable("IDirectSound3DBuffer", b3d);
    g_vt_lis = vrenDxComVtable("IDirectSound3DListener", lis);
    g_vt_ntf = vrenDxComVtable("IDirectSoundNotify", NULL);
}

static void DirectSoundCreate8(void) {
    uint32_t *out = (uint32_t *)APTR(1);
    if (!g_vt_ds) buildVtables();
    vrenMixerInit();
    if (!g_ds) g_ds = vrenDxComNew(g_vt_ds, 16u);
    else       vrenDxComReuse(g_ds);
    if (out) *out = g_ds;
    RET(DS_OK, 3);
}

const win32hle_shim vren_dx_dsound8_shims[] = {
    { "dsound.dll#1",       DirectSoundCreate8 },
    { "DirectSoundCreate",  DirectSoundCreate8 },
    { "dsound.dll#11",      DirectSoundCreate8 },
    { "DirectSoundCreate8", DirectSoundCreate8 },
    { NULL, NULL }
};
