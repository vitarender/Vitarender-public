/* VitaRenderDX: Generic DirectSound 8 + DirectSound3D HLE backed by VitaRenderMedia mixer. */
#ifndef VREN_DX_DSOUND8_H
#define VREN_DX_DSOUND8_H

#include <stdint.h>
#include <stdbool.h>
#include "win32hle.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct VrenDxSoundBufInfo {
    uint32_t flags;
    uint32_t bytes;
    uint32_t rate;
    uint32_t channels;
    uint32_t bits;
    int32_t  raw_volume_cb;
    bool     is_3d;
} VrenDxSoundBufInfo;

typedef struct VrenDx3dAttenInfo {
    uint32_t flags;
    int      mode_3d;      /* DS3DMODE_NORMAL=0, HEADRELATIVE=1, DISABLE=2 */
    bool     pos_set;      /* False if Play() ran before SetPosition() */
    float    distance;     /* Distance from listener */
    float    min_dist;
    float    max_dist;
    float    rolloff;
} VrenDx3dAttenInfo;

/* Optional hook to scale/filter DirectSound centibel volume (-10000..0) per buffer */
typedef int32_t (*VrenDxVolumeScaleFn)(const VrenDxSoundBufInfo *info, void *user);

/* Optional 3D attenuation callback returning linear gain 0.0..1.0.
 * Useful for games that call Play() before SetPosition() or
 * set large max_dist sentinels (e.g. min=20, max=10000) where distant 3D
 * emitters stack loudly unless clamped with a custom falloff curve. */
typedef float (*VrenDx3dAttenFn)(const VrenDx3dAttenInfo *info, void *user);

typedef struct VrenDxSoundConfig {
    int                 master_volume_pct; /* 0..100 (default 100) */
    VrenDxVolumeScaleFn volume_scale;      /* NULL = apply master_volume_pct */
    VrenDx3dAttenFn     atten_3d;          /* NULL = standard inverse-distance rolloff */
    void               *user_data;
} VrenDxSoundConfig;

void     vrenDxSoundDefaultConfig(VrenDxSoundConfig *cfg);
void     vrenDxSoundConfigure(const VrenDxSoundConfig *cfg);
void     vrenDxSoundRefreshGains(void);

/* Fast direct helpers for lifted hooks */
uint32_t vrenDxSoundGetStatusFast(uint32_t dsb_va);
uint32_t vrenDxSoundGetCurPosFast(uint32_t dsb_va, uint32_t *out_play, uint32_t *out_write);
uint32_t vrenDxSound3dSetAllParamsFast(uint32_t ds3d_va, uint32_t params_va, uint32_t apply);
void     vrenDxSoundReleaseObj(uint32_t obj_va);

extern const win32hle_shim vren_dx_dsound8_shims[];

#ifdef __cplusplus
}
#endif

#endif /* VREN_DX_DSOUND8_H */
