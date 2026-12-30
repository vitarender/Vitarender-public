/* VitaRenderDX: Lightweight 250 us Core 3 sampling profiler for pcrecomp ports. */
#ifndef VREN_DX_PROF_H
#define VREN_DX_PROF_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VREN_DX_PROF_MAX_TAGS 8

typedef enum VrenDxProfDefaultTag {
    VREN_PROF_TAG_GAME   = 0,
    VREN_PROF_TAG_STATE  = 1,
    VREN_PROF_TAG_UNIF   = 2,
    VREN_PROF_TAG_UPLOAD = 3,
    VREN_PROF_TAG_DRAW   = 4,
    VREN_PROF_TAG_SWAP   = 5
} VrenDxProfDefaultTag;

typedef void (*VrenDxProfLogFn)(const char *line);

/* Start the background 250 us sampling thread (Core 3 with Core 2 fallback).
 * Pass &g_cur_func from the game thread. tag_names may be NULL for defaults. */
void vrenDxProfStart(const volatile uint32_t *cur_func_ptr,
                     const char *const *tag_names, int tag_count);
void vrenDxProfSetEnabled(bool enable);
bool vrenDxProfIsEnabled(void);
void vrenDxProfSetTag(int tag);
void vrenDxProfDumpAndReset(VrenDxProfLogFn log_fn);

#ifdef __cplusplus
}
#endif

#endif /* VREN_DX_PROF_H */
