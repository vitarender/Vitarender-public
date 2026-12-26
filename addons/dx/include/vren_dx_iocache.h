/* VitaRenderDX: Generic Win32 RAM LRU read cache + transparent VLZ4 archive I/O. */
#ifndef VREN_DX_IOCACHE_H
#define VREN_DX_IOCACHE_H

#include <stdint.h>
#include <stdbool.h>
#include "win32hle.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Optional hook to redirect read-only CreateFileA opens (return true + fill out_guest_path) */
typedef bool (*VrenDxIoRedirectFn)(const char *guest_path, char *out_guest_path,
                                   uint32_t out_cap, void *user);
/* Optional callback invoked after each uncached/VLZ4 read or cache hit */
typedef void (*VrenDxIoStatsFn)(uint64_t read_us, uint32_t bytes, bool cache_hit, void *user);

typedef struct VrenDxIoCacheConfig {
    uint32_t           pool_bytes;     /* RAM cache size, aligned up to 4 KiB (0 disables LRU; default 20 MiB) */
    uint32_t           min_read_bytes; /* Minimum read size to cache (default 4 KiB) */
    uint32_t           max_read_bytes; /* Maximum read size to cache (default 5 MiB) */
    const char *const *extensions;     /* NULL-terminated list (default {".pak",".afs",".pac",NULL}) */
    VrenDxIoRedirectFn redirect_open;
    VrenDxIoStatsFn    on_read;
    void              *user_data;
} VrenDxIoCacheConfig;

void vrenDxIoCacheDefaultConfig(VrenDxIoCacheConfig *cfg);
void vrenDxIoCacheInit(const VrenDxIoCacheConfig *cfg);
void vrenDxIoCacheShutdown(void);
void vrenDxIoCacheGetStats(uint32_t *out_hits, uint32_t *out_misses, uint64_t *out_saved_bytes);

/* Direct host VFS handle supporting both raw and single-file VLZ4 archives */
typedef struct VrenDxVfsFile VrenDxVfsFile;
VrenDxVfsFile *vrenDxVfsOpen(const char *host_path);
bool           vrenDxVfsReadAt(VrenDxVfsFile *f, uint64_t offset, void *dst, uint32_t len);
uint32_t       vrenDxVfsSize(const VrenDxVfsFile *f);
void           vrenDxVfsClose(VrenDxVfsFile *f);

extern const win32hle_shim vren_dx_iocache_shims[];

#ifdef __cplusplus
}
#endif

#endif /* VREN_DX_IOCACHE_H */
