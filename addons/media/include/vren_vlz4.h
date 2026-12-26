/* VitaRenderMedia: Seekable block-LZ4 (.vlz4) archive reader with optional mods/ overlay. */
#ifndef VREN_VLZ4_H
#define VREN_VLZ4_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct VrenVlz4 VrenVlz4;

typedef struct VrenVlz4Entry {
    uint8_t  source_kind; /* 0 = base archive, 1 = loose mod file, 2 = mod .vlz4 pack */
    uint8_t  pack_index;
    uint32_t index;
    uint32_t size;
} VrenVlz4Entry;

typedef void (*VrenVlz4EnumCb)(const char *name, bool is_dir, uint32_t size, void *user);

VrenVlz4 *vrenVlz4Create(void);
void      vrenVlz4Destroy(VrenVlz4 *v);

/* Mount a seekable VLZ4 container (accepts "VLZ4" v1 headers) */
bool vrenVlz4Mount(VrenVlz4 *v, const char *path);

/* Optional: scan a mods directory for loose file overrides and overlay .vlz4 packs */
void vrenVlz4MountModsDir(VrenVlz4 *v, const char *mods_dir);

/* Lookup, random-access read, and virtual directory queries (relative paths, case-insensitive) */
bool     vrenVlz4Find(const VrenVlz4 *v, const char *rel_path, VrenVlz4Entry *out);
int32_t  vrenVlz4Read(VrenVlz4 *v, const VrenVlz4Entry *entry, uint64_t offset, void *dst, uint32_t len);
bool     vrenVlz4IsDir(const VrenVlz4 *v, const char *rel_dir);
void     vrenVlz4EnumDir(const VrenVlz4 *v, const char *rel_dir, VrenVlz4EnumCb cb, void *user);
uint32_t vrenVlz4FileCount(const VrenVlz4 *v);

#ifdef __cplusplus
}
#endif

#endif /* VREN_VLZ4_H */
