/* VitaRenderDX: Generic DirectShow + VMR-9 renderless video HLE over vren_video. */
#ifndef VREN_DX_DSHOW_H
#define VREN_DX_DSHOW_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Optional callback to allocate a guest D3D9 surface for VMR-9 AllocateSurfaceHelper */
typedef uint32_t (*VrenDxDShowAllocSurfaceFn)(uint32_t w, uint32_t h, uint32_t d3d_fmt, void *user);
/* Optional callback invoked on fresh frames (gl_tex != 0) and stop/EOF (gl_tex == 0) */
typedef void (*VrenDxDShowPresentFn)(uint32_t gl_tex, int w, int h, void *user);

typedef struct VrenDxDShowConfig {
    VrenDxDShowAllocSurfaceFn alloc_surface;
    VrenDxDShowPresentFn      present_video;
    uint32_t                  surface_width;  /* Default 512 */
    uint32_t                  surface_height; /* Default 512 */
    uint32_t                  aspect_num;     /* Default 4 */
    uint32_t                  aspect_den;     /* Default 3 */
    void                     *user_data;
} VrenDxDShowConfig;

void vrenDxDShowDefaultConfig(VrenDxDShowConfig *cfg);
void vrenDxDShowInit(const VrenDxDShowConfig *cfg);
void vrenDxDShowStop(void);
bool vrenDxDShowIsPlaying(void);

#ifdef __cplusplus
}
#endif

#endif /* VREN_DX_DSHOW_H */
