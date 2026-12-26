#include "vren_internal.h"

#include <psp2/kernel/threadmgr.h>
#include <stdlib.h>
#include <string.h>

/*
 * GPU memory manager for VitaRender:
 * - Off-pool CPU metadata with 24-bin segregated free lists + O(1) bitmask lookup
 * - Slab-recycled block descriptors (zero malloc/free churn during gameplay)
 * - Open-addressing pointer lookup table for O(1) vrenFree / vrenDeferredFree
 * - Recursive LwMutex thread safety across allocator and deferred GC
 * - Per-frame bump scratch ring in GPU-mapped uncached LPDDR
 * - Typed frame-delayed garbage collector for GPU buffers, patched programs,
 *   registered shaders, and render targets safe for multi-buffered SceGxm queues
 */

#define VREN_NUM_FREE_BINS 24u
#define VREN_BLK_SLAB_CAP  256u

typedef struct VrenMemBlock {
    uint32_t offset;
    uint32_t size;
    bool     used;
    uint8_t  bin;
    struct VrenMemBlock *prev;
    struct VrenMemBlock *next;
    struct VrenMemBlock *free_prev;
    struct VrenMemBlock *free_next;
} VrenMemBlock;

typedef struct VrenBlockSlab {
    struct VrenBlockSlab *next;
    VrenMemBlock          nodes[VREN_BLK_SLAB_CAP];
} VrenBlockSlab;

typedef struct VrenPoolState {
    SceUID       uid;
    uint8_t     *base;
    uint32_t     size;
    uint32_t     used_bytes;
    uint32_t     peak_bytes;
    uint32_t     alloc_count;
    unsigned int usse_offset;
    bool         is_usse_v;
    bool         is_usse_f;
    VrenMemBlock *head;
    VrenMemBlock *free_bins[VREN_NUM_FREE_BINS];
    uint32_t      free_bitmap;
} VrenPoolState;

/* Pointer -> (pool, block) hash table */
#define VREN_PTR_MAP_CAP  16384u
#define VREN_PTR_MAP_MASK (VREN_PTR_MAP_CAP - 1u)

typedef struct VrenPtrEntry {
    uintptr_t    key;       /* 0 = empty */
    VrenMemBlock *block;
    uint8_t      pool_id;
} VrenPtrEntry;

typedef enum VrenGcKind {
    VREN_GC_MEM   = 0,
    VREN_GC_VP    = 1,
    VREN_GC_FP    = 2,
    VREN_GC_UNREG = 3,
    VREN_GC_HEAP  = 4,
    VREN_GC_RT    = 5
} VrenGcKind;

typedef struct VrenGcItem {
    void    *ptr;
    uint8_t  kind;
} VrenGcItem;

/* Deferred GC queue per frame slot */
typedef struct VrenGcSlot {
    VrenGcItem *items;
    uint32_t    count;
    uint32_t    cap;
} VrenGcSlot;

static VrenPoolState g_pools[VREN_MEM_POOL_COUNT];
static VrenPtrEntry  g_ptr_map[VREN_PTR_MAP_CAP];

/* Slab pool for VrenMemBlock descriptors */
static VrenBlockSlab *g_blk_slabs    = NULL;
static VrenMemBlock  *g_blk_freelist = NULL;

/* Lightweight recursive mutex protecting pool metadata and GC queues */
static SceKernelLwMutexWork g_mem_mtx;
static bool                 g_mem_mtx_ready = false;

static inline void memLock(void) {
    if (g_mem_mtx_ready) sceKernelLockLwMutex(&g_mem_mtx, 1, NULL);
}

static inline void memUnlock(void) {
    if (g_mem_mtx_ready) sceKernelUnlockLwMutex(&g_mem_mtx, 1);
}

static VrenMemBlock *allocBlockNode(void) {
    if (!g_blk_freelist) {
        VrenBlockSlab *slab = (VrenBlockSlab *)calloc(1, sizeof(VrenBlockSlab));
        if (!slab) return NULL;
        slab->next  = g_blk_slabs;
        g_blk_slabs = slab;
        for (uint32_t i = 0; i < VREN_BLK_SLAB_CAP - 1u; ++i) {
            slab->nodes[i].free_next = &slab->nodes[i + 1u];
        }
        slab->nodes[VREN_BLK_SLAB_CAP - 1u].free_next = NULL;
        g_blk_freelist = &slab->nodes[0];
    }
    VrenMemBlock *blk = g_blk_freelist;
    g_blk_freelist = blk->free_next;
    memset(blk, 0, sizeof(*blk));
    return blk;
}

static void freeBlockNode(VrenMemBlock *blk) {
    if (!blk) return;
    blk->free_next = g_blk_freelist;
    g_blk_freelist = blk;
}

static inline uint32_t sizeToBin(uint32_t size) {
    uint32_t s = size >> 4;
    if (s <= 1u) return 0u;
    uint32_t bin = 31u - (uint32_t)__builtin_clz(s);
    return (bin >= VREN_NUM_FREE_BINS) ? (VREN_NUM_FREE_BINS - 1u) : bin;
}

static inline void freeListInsert(VrenPoolState *p, VrenMemBlock *blk) {
    uint32_t b = sizeToBin(blk->size);
    blk->bin       = (uint8_t)b;
    blk->free_prev = NULL;
    blk->free_next = p->free_bins[b];
    if (p->free_bins[b]) p->free_bins[b]->free_prev = blk;
    p->free_bins[b] = blk;
    p->free_bitmap |= (1u << b);
}

static inline void freeListRemove(VrenPoolState *p, VrenMemBlock *blk) {
    uint32_t b = blk->bin;
    if (blk->free_prev) blk->free_prev->free_next = blk->free_next;
    else                p->free_bins[b]           = blk->free_next;
    if (blk->free_next) blk->free_next->free_prev = blk->free_prev;
    blk->free_prev = NULL;
    blk->free_next = NULL;
    if (!p->free_bins[b]) {
        p->free_bitmap &= ~(1u << b);
    }
}

/* Scratch ring state */
static SceUID   g_scratch_uid        = -1;
static uint8_t *g_scratch_base       = NULL;
static uint32_t g_scratch_per_frame  = 0;
static uint32_t g_scratch_num_slots  = 0;
static uint32_t g_scratch_cur_slot   = 0;
static uint32_t g_scratch_cur_offset = 0;

/* Deferred GC ring */
static VrenGcSlot g_gc_slots[VREN_GC_RING_SLOTS];
static uint32_t  g_gc_cur_slot = 0;

static inline uint32_t ptrHash(uintptr_t p) {
    uint32_t x = (uint32_t)(p >> 4);
    x ^= x >> 16;
    x *= 0x7FEB352Du;
    x ^= x >> 15;
    return x & VREN_PTR_MAP_MASK;
}

static void ptrMapInsert(void *ptr, uint8_t pool_id, VrenMemBlock *blk) {
    uintptr_t key = (uintptr_t)ptr;
    uint32_t idx = ptrHash(key);
    for (uint32_t i = 0; i < VREN_PTR_MAP_CAP; ++i) {
        VrenPtrEntry *e = &g_ptr_map[(idx + i) & VREN_PTR_MAP_MASK];
        if (e->key == 0 || e->key == key) {
            e->key     = key;
            e->pool_id = pool_id;
            e->block   = blk;
            return;
        }
    }
    vrenLog("mem: ptr map overflow (cap=%u)", VREN_PTR_MAP_CAP);
}

static bool ptrMapRemove(void *ptr, uint8_t *out_pool, VrenMemBlock **out_blk) {
    uintptr_t key = (uintptr_t)ptr;
    uint32_t idx = ptrHash(key);
    for (uint32_t i = 0; i < VREN_PTR_MAP_CAP; ++i) {
        uint32_t pos = (idx + i) & VREN_PTR_MAP_MASK;
        VrenPtrEntry *e = &g_ptr_map[pos];
        if (e->key == 0) return false;
        if (e->key == key) {
            *out_pool = e->pool_id;
            *out_blk  = e->block;
            /* Backward-shift subsequent cluster entries so tombstones never accumulate */
            uint32_t hole = pos;
            for (uint32_t step = 1; step < VREN_PTR_MAP_CAP; ++step) {
                uint32_t cur = (pos + step) & VREN_PTR_MAP_MASK;
                if (g_ptr_map[cur].key == 0) break;
                uint32_t home = ptrHash(g_ptr_map[cur].key);
                if (((hole - home) & VREN_PTR_MAP_MASK) < ((cur - home) & VREN_PTR_MAP_MASK)) {
                    g_ptr_map[hole] = g_ptr_map[cur];
                    hole = cur;
                }
            }
            g_ptr_map[hole].key   = 0;
            g_ptr_map[hole].block = NULL;
            return true;
        }
    }
    return false;
}

static bool initPool(VrenMemPool id, const char *name, SceKernelMemBlockType mtype,
                     uint32_t size, uint32_t align, bool map_v_usse, bool map_f_usse) {
    VrenPoolState *p = &g_pools[id];
    memset(p, 0, sizeof(*p));
    p->uid = -1;
    if (size == 0) return true;

    size = VREN_ALIGN_UP(size, align);
    SceUID uid = sceKernelAllocMemBlock(name, mtype, (int)size, NULL);
    if (uid < 0) {
        vrenLog("mem: sceKernelAllocMemBlock(%s, %u bytes) failed: 0x%08X", name, size, uid);
        return false;
    }

    void *base = NULL;
    int r = sceKernelGetMemBlockBase(uid, &base);
    if (r < 0 || !base) {
        vrenLog("mem: sceKernelGetMemBlockBase(%s) failed: 0x%08X", name, r);
        sceKernelFreeMemBlock(uid);
        return false;
    }

    if (map_v_usse) {
        r = sceGxmMapVertexUsseMemory(base, size, &p->usse_offset);
        p->is_usse_v = true;
    } else if (map_f_usse) {
        r = sceGxmMapFragmentUsseMemory(base, size, &p->usse_offset);
        p->is_usse_f = true;
    } else {
        r = sceGxmMapMemory(base, size, SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE);
    }
    if (r < 0) {
        vrenLog("mem: GXM map failed for %s: 0x%08X", name, r);
        sceKernelFreeMemBlock(uid);
        return false;
    }

    VrenMemBlock *root = allocBlockNode();
    if (!root) {
        if (map_v_usse)      sceGxmUnmapVertexUsseMemory(base);
        else if (map_f_usse) sceGxmUnmapFragmentUsseMemory(base);
        else                 sceGxmUnmapMemory(base);
        sceKernelFreeMemBlock(uid);
        return false;
    }
    root->offset = 0;
    root->size   = size;
    root->used   = false;

    p->uid  = uid;
    p->base = (uint8_t *)base;
    p->size = size;
    p->head = root;
    freeListInsert(p, root);

    vrenLog("mem: pool %-12s base=%p size=%u KiB%s",
           name, base, size / 1024u,
           (map_v_usse || map_f_usse) ? " (USSE)" : "");
    return true;
}

static void destroyPool(VrenMemPool id) {
    VrenPoolState *p = &g_pools[id];
    VrenMemBlock *blk = p->head;
    while (blk) {
        VrenMemBlock *nxt = blk->next;
        freeBlockNode(blk);
        blk = nxt;
    }
    if (p->base) {
        if (p->is_usse_v)      sceGxmUnmapVertexUsseMemory(p->base);
        else if (p->is_usse_f) sceGxmUnmapFragmentUsseMemory(p->base);
        else                   sceGxmUnmapMemory(p->base);
    }
    if (p->uid >= 0) {
        sceKernelFreeMemBlock(p->uid);
    }
    memset(p, 0, sizeof(*p));
    p->uid = -1;
}

bool vrenMemInit(const VrenConfig *cfg) {
    memset(g_pools, 0, sizeof(g_pools));
    memset(g_ptr_map, 0, sizeof(g_ptr_map));
    memset(g_gc_slots, 0, sizeof(g_gc_slots));
    g_blk_slabs    = NULL;
    g_blk_freelist = NULL;

    if (!g_mem_mtx_ready) {
        if (sceKernelCreateLwMutex(&g_mem_mtx, "vren_mem", SCE_KERNEL_MUTEX_ATTR_RECURSIVE, 0, NULL) >= 0) {
            g_mem_mtx_ready = true;
        }
    }

    SceKernelFreeMemorySizeInfo free_info;
    memset(&free_info, 0, sizeof(free_info));
    free_info.size = sizeof(free_info);
    sceKernelGetFreeMemorySize(&free_info);
    vrenLog("mem: free before pools: user=%u MiB, cdram=%u MiB, phycont=%u MiB",
           (uint32_t)(free_info.size_user / (1024u * 1024u)),
           (uint32_t)(free_info.size_cdram / (1024u * 1024u)),
           (uint32_t)(free_info.size_phycont / (1024u * 1024u)));

    /* 1. Allocate fixed-size USSE, SLOW, and scratch ring first so RAM pool sizes accurately */
    uint32_t v_usse_size = cfg->patcher_v_usse_size ? cfg->patcher_v_usse_size : 2u << 20;
    uint32_t f_usse_size = cfg->patcher_f_usse_size ? cfg->patcher_f_usse_size : 2u << 20;

    if (!initPool(VREN_MEM_SLOW,   "VREN_SLOW",   SCE_KERNEL_MEMBLOCK_TYPE_USER_RW,         2u << 20,   4096u, false, false)) return false;
    if (!initPool(VREN_MEM_USSE_V, "VREN_USSE_V", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, v_usse_size, 4096u, true,  false)) return false;
    if (!initPool(VREN_MEM_USSE_F, "VREN_USSE_F", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, f_usse_size, 4096u, false, true))  return false;

    /* Per-frame scratch ring buffer */
    g_scratch_num_slots = (cfg->display_buffers >= 2 && cfg->display_buffers <= VREN_MAX_DISPLAY_BUFFERS)
                          ? cfg->display_buffers : 3u;
    g_scratch_per_frame = cfg->scratch_size_per_frame ? VREN_ALIGN_UP(cfg->scratch_size_per_frame, 4096u) : (4u << 20);
    uint32_t total_scratch = g_scratch_per_frame * g_scratch_num_slots;

    g_scratch_uid = sceKernelAllocMemBlock("VREN_SCRATCH", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE,
                                           (int)total_scratch, NULL);
    if (g_scratch_uid < 0) {
        vrenLog("mem: failed to alloc scratch ring (%u KiB): 0x%08X", total_scratch / 1024u, g_scratch_uid);
        return false;
    }
    void *sbase = NULL;
    sceKernelGetMemBlockBase(g_scratch_uid, &sbase);
    int r = sceGxmMapMemory(sbase, total_scratch, SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE);
    if (r < 0) {
        vrenLog("mem: failed to map scratch ring: 0x%08X", r);
        return false;
    }
    g_scratch_base       = (uint8_t *)sbase;
    g_scratch_cur_slot   = 0;
    g_scratch_cur_offset = 0;

    /* 2. Query remaining free memory and size CDRAM & GPU-mapped RAM pools */
    sceKernelGetFreeMemorySize(&free_info);

    uint32_t cdram_size = cfg->cdram_pool_size;
    if (cdram_size == 0) {
        /* Leave headroom for display FBs + depth buffer (~16 MiB) plus any caller reserve */
        uint32_t reserve = cfg->cdram_reserve_bytes ? (cfg->cdram_reserve_bytes + (12u << 20)) : (16u << 20);
        uint32_t avail   = (free_info.size_cdram > (int)reserve) ? (uint32_t)(free_info.size_cdram - (int)reserve) : (16u << 20);
        cdram_size = avail & ~((256u << 10) - 1u);
        if (cdram_size < (8u << 20)) cdram_size = (8u << 20);
    }

    uint32_t ram_size = cfg->ram_pool_size;
    if (ram_size == 0) {
        /* Leave caller reserve + 8 MiB headroom for GXM context rings and OS threads */
        uint32_t reserve = (cfg->ram_reserve_bytes ? cfg->ram_reserve_bytes : (16u << 20)) + (8u << 20);
        uint32_t avail   = (free_info.size_user > (int)reserve) ? (uint32_t)(free_info.size_user - (int)reserve) : (8u << 20);
        ram_size = avail & ~4095u;
        if (ram_size > (64u << 20)) ram_size = (64u << 20);
        if (ram_size < (4u << 20)) ram_size = (4u << 20);
    }

    if (!initPool(VREN_MEM_VRAM, "VREN_CDRAM", SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW,   cdram_size, 256u << 10, false, false)) return false;
    if (!initPool(VREN_MEM_RAM,  "VREN_RAM",   SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, ram_size,   4096u,      false, false)) return false;

    vrenLog("mem: scratch ring base=%p (%u slots x %u KiB)",
           sbase, g_scratch_num_slots, g_scratch_per_frame / 1024u);
    return true;
}

void vrenMemShutdown(void) {
    vrenGcFlushAll();

    for (uint32_t i = 0; i < VREN_GC_RING_SLOTS; ++i) {
        free(g_gc_slots[i].items);
        g_gc_slots[i].items = NULL;
        g_gc_slots[i].count = 0;
        g_gc_slots[i].cap   = 0;
    }

    if (g_scratch_base) {
        sceGxmUnmapMemory(g_scratch_base);
        g_scratch_base = NULL;
    }
    if (g_scratch_uid >= 0) {
        sceKernelFreeMemBlock(g_scratch_uid);
        g_scratch_uid = -1;
    }

    for (int i = VREN_MEM_POOL_COUNT - 1; i >= 0; --i) {
        destroyPool((VrenMemPool)i);
    }

    while (g_blk_slabs) {
        VrenBlockSlab *nxt = g_blk_slabs->next;
        free(g_blk_slabs);
        g_blk_slabs = nxt;
    }
    g_blk_freelist = NULL;

    if (g_mem_mtx_ready) {
        sceKernelDeleteLwMutex(&g_mem_mtx);
        g_mem_mtx_ready = false;
    }
}

void vrenMemGetUsseBase(VrenMemPool pool, void **base, uint32_t *size, unsigned int *offset) {
    VrenPoolState *p = &g_pools[pool];
    if (base)   *base   = p->base;
    if (size)   *size   = p->size;
    if (offset) *offset = p->usse_offset;
}

void *vrenAllocAligned(uint32_t size, uint32_t alignment, VrenMemPool pool) {
    if (size == 0 || pool >= VREN_MEM_POOL_COUNT) return NULL;
    if (alignment < 16u) alignment = 16u;
    if (size > 0xFFFFFFF0u) return NULL;
    size = VREN_ALIGN_UP(size, 16u);

    memLock();
    VrenPoolState *p = &g_pools[pool];
    if (!p->base) {
        memUnlock();
        return NULL;
    }

    uint32_t min_bin = sizeToBin(size);
    uint32_t mask    = p->free_bitmap & (~0u << min_bin);
    VrenMemBlock *chosen = NULL;
    uint32_t chosen_aligned_off = 0;
    uint32_t chosen_pad         = 0;

    while (mask != 0u) {
        uint32_t b = (uint32_t)__builtin_ctz(mask);
        for (VrenMemBlock *blk = p->free_bins[b]; blk; blk = blk->free_next) {
            uint32_t aligned_off = VREN_ALIGN_UP(blk->offset, alignment);
            if (aligned_off < blk->offset) continue; /* uint32 wrap guard */
            uint32_t pad = aligned_off - blk->offset;
            if (pad <= blk->size && (blk->size - pad) >= size) {
                chosen             = blk;
                chosen_aligned_off = aligned_off;
                chosen_pad         = pad;
                break;
            }
        }
        if (chosen) break;
        mask &= mask - 1u;
    }

    if (!chosen) {
        uint32_t free_b = p->size - p->used_bytes;
        (void)free_b;
        memUnlock();
        vrenLog("mem: OOM in pool %d (req=%u align=%u free=%u)",
               (int)pool, size, alignment, free_b);
        return NULL;
    }

    VrenMemBlock *blk = chosen;
    freeListRemove(p, blk);

    /* Split leading alignment padding if non-zero */
    if (chosen_pad > 0u) {
        VrenMemBlock *pre = allocBlockNode();
        if (!pre) {
            freeListInsert(p, blk);
            memUnlock();
            return NULL;
        }
        pre->offset = blk->offset;
        pre->size   = chosen_pad;
        pre->used   = false;
        pre->prev   = blk->prev;
        pre->next   = blk;
        if (blk->prev) blk->prev->next = pre;
        else           p->head         = pre;
        blk->prev   = pre;
        blk->offset = chosen_aligned_off;
        blk->size  -= chosen_pad;
        freeListInsert(p, pre);
    }

    /* Split trailing remainder if non-zero */
    if (blk->size > size) {
        VrenMemBlock *rem = allocBlockNode();
        if (rem) {
            rem->offset = blk->offset + size;
            rem->size   = blk->size - size;
            rem->used   = false;
            rem->prev   = blk;
            rem->next   = blk->next;
            if (blk->next) blk->next->prev = rem;
            blk->next = rem;
            blk->size = size;
            freeListInsert(p, rem);
        }
    }

    blk->used = true;
    p->used_bytes += blk->size;
    if (p->used_bytes > p->peak_bytes) p->peak_bytes = p->used_bytes;
    p->alloc_count++;

    void *ptr = p->base + blk->offset;
    ptrMapInsert(ptr, (uint8_t)pool, blk);
    memUnlock();
    return ptr;
}

void *vrenAlloc(uint32_t size, VrenMemPool pool) {
    return vrenAllocAligned(size, 16u, pool);
}

void vrenFree(void *ptr) {
    if (!ptr) return;
    memLock();
    uint8_t pool_id = 0;
    VrenMemBlock *blk = NULL;
    if (!ptrMapRemove(ptr, &pool_id, &blk) || !blk) {
        memUnlock();
        return;
    }

    VrenPoolState *p = &g_pools[pool_id];
    if (!blk->used) {
        memUnlock();
        return;
    }

    blk->used = false;
    p->used_bytes -= blk->size;
    if (p->alloc_count > 0) p->alloc_count--;

    /* Coalesce with next free block */
    if (blk->next && !blk->next->used) {
        VrenMemBlock *nxt = blk->next;
        freeListRemove(p, nxt);
        blk->size += nxt->size;
        blk->next  = nxt->next;
        if (nxt->next) nxt->next->prev = blk;
        freeBlockNode(nxt);
    }

    /* Coalesce with previous free block */
    if (blk->prev && !blk->prev->used) {
        VrenMemBlock *prv = blk->prev;
        freeListRemove(p, prv);
        prv->size += blk->size;
        prv->next  = blk->next;
        if (blk->next) blk->next->prev = prv;
        freeBlockNode(blk);
        blk = prv;
    }

    freeListInsert(p, blk);
    memUnlock();
}

static void executeGcItem(const VrenGcItem *it) {
    if (!it->ptr) return;
    switch ((VrenGcKind)it->kind) {
        case VREN_GC_MEM:
            vrenFree(it->ptr);
            break;
        case VREN_GC_VP:
            if (g_vren.patcher) {
                sceGxmShaderPatcherReleaseVertexProgram(g_vren.patcher, (SceGxmVertexProgram *)it->ptr);
            }
            break;
        case VREN_GC_FP:
            if (g_vren.patcher) {
                sceGxmShaderPatcherReleaseFragmentProgram(g_vren.patcher, (SceGxmFragmentProgram *)it->ptr);
            }
            break;
        case VREN_GC_UNREG:
            if (g_vren.patcher) {
                sceGxmShaderPatcherUnregisterProgram(g_vren.patcher, (SceGxmShaderPatcherId)it->ptr);
            }
            break;
        case VREN_GC_HEAP:
            free(it->ptr);
            break;
        case VREN_GC_RT:
            sceGxmDestroyRenderTarget((SceGxmRenderTarget *)it->ptr);
            break;
        default:
            break;
    }
}

static void enqueueDeferred(void *ptr, VrenGcKind kind) {
    if (!ptr) return;
    memLock();
    VrenGcSlot *slot = &g_gc_slots[g_gc_cur_slot];
    if (slot->count >= slot->cap) {
        uint32_t new_cap = slot->cap ? (slot->cap * 2u) : 64u;
        VrenGcItem *new_items = (VrenGcItem *)realloc(slot->items, new_cap * sizeof(VrenGcItem));
        if (!new_items) {
            /* Fallback: sync GPU if not inside a scene so immediate release cannot UAF */
            memUnlock();
            if (g_vren.gxm_ctx && !g_vren.in_scene) sceGxmFinish(g_vren.gxm_ctx);
            VrenGcItem imm = { ptr, (uint8_t)kind };
            executeGcItem(&imm);
            return;
        }
        slot->items = new_items;
        slot->cap   = new_cap;
    }
    slot->items[slot->count].ptr  = ptr;
    slot->items[slot->count].kind = (uint8_t)kind;
    slot->count++;
    memUnlock();
}

void vrenDeferredFree(void *ptr) {
    enqueueDeferred(ptr, VREN_GC_MEM);
}

void vrenDeferredReleaseVP(SceGxmVertexProgram *vp) {
    enqueueDeferred((void *)vp, VREN_GC_VP);
}

void vrenDeferredReleaseFP(SceGxmFragmentProgram *fp) {
    enqueueDeferred((void *)fp, VREN_GC_FP);
}

void vrenDeferredUnregisterShader(SceGxmShaderPatcherId id) {
    enqueueDeferred((void *)id, VREN_GC_UNREG);
}

void vrenDeferredHeapFree(void *ptr) {
    enqueueDeferred(ptr, VREN_GC_HEAP);
}

void vrenDeferredDestroyRT(SceGxmRenderTarget *rt) {
    enqueueDeferred((void *)rt, VREN_GC_RT);
}

void vrenGcTick(uint64_t frame_index) {
    memLock();
    g_gc_cur_slot = (uint32_t)(frame_index % VREN_GC_RING_SLOTS);
    VrenGcSlot *slot = &g_gc_slots[g_gc_cur_slot];
    uint32_t n = slot->count;
    for (uint32_t i = 0; i < n; ++i) {
        executeGcItem(&slot->items[i]);
    }
    slot->count = 0;
    memUnlock();
}

void vrenGcFlushAll(void) {
    memLock();
    for (uint32_t s = 0; s < VREN_GC_RING_SLOTS; ++s) {
        for (uint32_t i = 0; i < g_gc_slots[s].count; ++i) {
            executeGcItem(&g_gc_slots[s].items[i]);
        }
        g_gc_slots[s].count = 0;
    }
    memUnlock();
}

uint32_t vrenGcPendingCount(void) {
    memLock();
    uint32_t total = 0;
    for (uint32_t s = 0; s < VREN_GC_RING_SLOTS; ++s) {
        total += g_gc_slots[s].count;
    }
    memUnlock();
    return total;
}

void vrenScratchBeginFrame(uint64_t frame_index) {
    if (g_scratch_num_slots == 0) return;
    __atomic_store_n(&g_scratch_cur_slot, (uint32_t)(frame_index % g_scratch_num_slots), __ATOMIC_RELEASE);
    __atomic_store_n(&g_scratch_cur_offset, 0u, __ATOMIC_RELEASE);
}

void *vrenAllocScratch(uint32_t size, uint32_t alignment) {
    if (!g_scratch_base || size == 0) return NULL;
    if (alignment < 4u) alignment = 4u;
    uint32_t cur = __atomic_load_n(&g_scratch_cur_offset, __ATOMIC_RELAXED);
    for (;;) {
        uint32_t off = VREN_ALIGN_UP(cur, alignment);
        if (off < cur || off > g_scratch_per_frame || size > g_scratch_per_frame - off) {
            vrenLog("mem: scratch ring overflow (used=%u req=%u cap=%u)",
                   cur, size, g_scratch_per_frame);
            return NULL;
        }
        uint32_t next = off + size;
        if (__atomic_compare_exchange_n(&g_scratch_cur_offset, &cur, next,
                                        true, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            uint32_t slot = __atomic_load_n(&g_scratch_cur_slot, __ATOMIC_ACQUIRE);
            return g_scratch_base + (slot * g_scratch_per_frame) + off;
        }
    }
}

uint32_t vrenScratchUsed(void) {
    return __atomic_load_n(&g_scratch_cur_offset, __ATOMIC_RELAXED);
}

uint32_t vrenScratchCapacity(void) {
    return g_scratch_per_frame;
}

uint32_t vrenMemTotal(VrenMemPool pool) {
    if (pool >= VREN_MEM_POOL_COUNT) return 0;
    return g_pools[pool].size;
}

uint32_t vrenMemFree(VrenMemPool pool) {
    if (pool >= VREN_MEM_POOL_COUNT) return 0;
    memLock();
    uint32_t f = g_pools[pool].size - g_pools[pool].used_bytes;
    memUnlock();
    return f;
}

void vrenGetMemStats(VrenMemPool pool, VrenMemStats *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (pool >= VREN_MEM_POOL_COUNT) return;
    memLock();
    VrenPoolState *p = &g_pools[pool];
    out->total_bytes     = p->size;
    out->used_bytes      = p->used_bytes;
    out->free_bytes      = p->size - p->used_bytes;
    out->peak_used_bytes = p->peak_bytes;
    out->alloc_count     = p->alloc_count;
    memUnlock();
}
