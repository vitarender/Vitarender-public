/* VitaRenderDX: RAM LRU read cache + transparent single-file 64 KiB block VLZ4 I/O. */
#include "vren_dx_iocache.h"
#include "vren_lz4.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>

#define IOC_VLZ4_BLOCK_SIZE  65536u
#define IOC_VLZ4_RAW_FLAG    0x80000000u
#define IOC_VLZ4_CHUNK_BLKS  16u
#define IOC_VLZ4_TBL_CACHE_N 4u
#define IOC_MAX_ENTS         128u
#define IOC_MAX_HANDLES      64u

static const char *const k_default_exts[] = { ".pak", ".afs", ".pac", NULL };

typedef struct {
    uint8_t  magic[4];
    uint32_t orig_size;
    uint32_t block_size;
    uint32_t num_blocks;
} Vlz4FileHdr;

typedef struct {
    uint32_t comp_off;
    uint32_t comp_size;
} Vlz4FileBlk;

typedef struct {
    uint64_t     path_hash;
    uint32_t     orig_size;
    uint32_t     block_size;
    uint32_t     num_blocks;
    Vlz4FileBlk *blocks;
    int          cached;
} Vlz4FileState;

typedef struct {
    uint32_t       handle;
    int            fd;
    uint64_t       path_hash;
    uint64_t       pos;
    Vlz4FileState *vz;
    int            active;
} IoHandle;

typedef struct {
    uint64_t path_hash;
    uint64_t file_off;
    uint32_t size;
    uint32_t buf_off;
    uint32_t gen;
    int      valid;
} IoEnt;

struct VrenDxVfsFile {
    int            fd;
    uint32_t       raw_size;
    Vlz4FileState *vz;
};

static VrenDxIoCacheConfig g_cfg;
static int                 g_cfg_ready;
static Vlz4FileState       g_tbl_cache[IOC_VLZ4_TBL_CACHE_N];
static uint8_t            *g_io_buf;
static uint32_t            g_io_cap;
static uint8_t            *g_blk_buf;
static uint64_t            g_last_ph;
static uint32_t            g_last_blk = 0xFFFFFFFFu;
static uint64_t            g_not_ph[8];
static uint32_t            g_not_next;

static SceUID   g_pool_uid = -1;
static uint8_t *g_pool_mem;
static uint32_t g_pool_bytes;
static uint32_t g_pool_head;
static uint32_t g_pool_gen;
static IoEnt    g_ents[IOC_MAX_ENTS];
static IoHandle g_handles[IOC_MAX_HANDLES];
static uint32_t g_hits, g_misses;
static uint64_t g_saved_bytes;

static SceKernelLwMutexWork g_ioc_mtx;
static volatile int         g_ioc_mtx_state; /* 0=uninit, 1=creating, 2=ready */

static void iocLock(void) {
    int st = __atomic_load_n(&g_ioc_mtx_state, __ATOMIC_ACQUIRE);
    if (st != 2) {
        int expected = 0;
        if (__atomic_compare_exchange_n(&g_ioc_mtx_state, &expected, 1, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            if (sceKernelCreateLwMutex(&g_ioc_mtx, "vren_dx_ioc",
                                       SCE_KERNEL_MUTEX_ATTR_RECURSIVE, 0, NULL) >= 0) {
                __atomic_store_n(&g_ioc_mtx_state, 2, __ATOMIC_RELEASE);
                st = 2;
            } else {
                __atomic_store_n(&g_ioc_mtx_state, 0, __ATOMIC_RELEASE);
            }
        } else {
            while ((st = __atomic_load_n(&g_ioc_mtx_state, __ATOMIC_ACQUIRE)) == 1) {
                sceKernelDelayThread(50);
            }
        }
    }
    if (st == 2) sceKernelLockLwMutex(&g_ioc_mtx, 1, NULL);
}

static void iocUnlock(void) {
    if (__atomic_load_n(&g_ioc_mtx_state, __ATOMIC_ACQUIRE) == 2) {
        sceKernelUnlockLwMutex(&g_ioc_mtx, 1);
    }
}

static recomp_func_t g_orig_createfilea;
static recomp_func_t g_orig_readfile;
static recomp_func_t g_orig_setfilepointer;
static recomp_func_t g_orig_getfilesize;
static recomp_func_t g_orig_closehandle;

void vrenDxIoCacheDefaultConfig(VrenDxIoCacheConfig *cfg) {
    if (!cfg) return;
    memset(cfg, 0, sizeof(*cfg));
    cfg->pool_bytes     = 20u << 20;
    cfg->min_read_bytes = 4096u;
    cfg->max_read_bytes = 5u << 20;
    cfg->extensions     = k_default_exts;
}

static void ensureConfig(void) {
    if (!g_cfg_ready) {
        vrenDxIoCacheDefaultConfig(&g_cfg);
        g_cfg_ready = 1;
    }
}

void vrenDxIoCacheInit(const VrenDxIoCacheConfig *cfg) {
    iocLock();
    if (cfg) g_cfg = *cfg;
    else     vrenDxIoCacheDefaultConfig(&g_cfg);
    if (!g_cfg.extensions) g_cfg.extensions = k_default_exts;
    g_cfg_ready = 1;

    if (g_pool_mem || g_cfg.pool_bytes == 0u) {
        iocUnlock();
        return;
    }
    uint32_t aligned = (g_cfg.pool_bytes + 4095u) & ~4095u;
    SceUID blk = sceKernelAllocMemBlock("vren_dx_iocache", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW,
                                        aligned, NULL);
    if (blk < 0) {
        iocUnlock();
        return;
    }
    void *base = NULL;
    if (sceKernelGetMemBlockBase(blk, &base) < 0 || !base) {
        sceKernelFreeMemBlock(blk);
        iocUnlock();
        return;
    }
    g_pool_uid   = blk;
    g_pool_mem   = (uint8_t *)base;
    g_pool_bytes = aligned;
    g_pool_head  = 0u;
    iocUnlock();
}

void vrenDxIoCacheShutdown(void) {
    iocLock();
    for (uint32_t i = 0u; i < IOC_MAX_HANDLES; ++i) {
        if (g_handles[i].active && g_handles[i].vz && !g_handles[i].vz->cached) {
            free(g_handles[i].vz->blocks);
            free(g_handles[i].vz);
        }
        memset(&g_handles[i], 0, sizeof(g_handles[i]));
    }
    for (uint32_t i = 0u; i < IOC_VLZ4_TBL_CACHE_N; ++i) {
        free(g_tbl_cache[i].blocks);
        memset(&g_tbl_cache[i], 0, sizeof(g_tbl_cache[i]));
    }
    free(g_io_buf);
    free(g_blk_buf);
    g_io_buf   = NULL;
    g_io_cap   = 0u;
    g_blk_buf  = NULL;
    g_last_ph  = 0ULL;
    g_last_blk = 0xFFFFFFFFu;
    memset(g_not_ph, 0, sizeof(g_not_ph));
    g_not_next = 0u;
    memset(g_ents, 0, sizeof(g_ents));
    if (g_pool_uid >= 0) {
        sceKernelFreeMemBlock(g_pool_uid);
        g_pool_uid = -1;
    }
    g_pool_mem   = NULL;
    g_pool_bytes = 0u;
    g_pool_head  = 0u;
    g_pool_gen   = 0u;
    iocUnlock();
}

void vrenDxIoCacheGetStats(uint32_t *out_hits, uint32_t *out_misses, uint64_t *out_saved_bytes) {
    if (out_hits)        *out_hits        = g_hits;
    if (out_misses)      *out_misses      = g_misses;
    if (out_saved_bytes) *out_saved_bytes = g_saved_bytes;
}

static int readExactFd(int fd, void *buf, uint32_t n) {
    uint8_t *p = (uint8_t *)buf;
    uint32_t got = 0u;
    while (got < n) {
        ssize_t r = read(fd, p + got, n - got);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return 0;
        got += (uint32_t)r;
    }
    return 1;
}

static uint64_t hashPath(const char *name) {
    uint64_t h = 14695981039346656037ULL;
    for (const unsigned char *p = (const unsigned char *)name; *p; ++p) {
        unsigned char c = (unsigned char)tolower(*p);
        if (c == '\\') c = '/';
        h = (h ^ (uint64_t)c) * 1099511628211ULL;
    }
    return h;
}

static int isTrackedPath(const char *name) {
    ensureConfig();
    if (!name || !g_cfg.extensions) return 0;
    const char *dot = strrchr(name, '.');
    if (!dot) return 0;
    for (int i = 0; g_cfg.extensions[i]; ++i) {
        if (strcasecmp(dot, g_cfg.extensions[i]) == 0) return 1;
    }
    return 0;
}

static Vlz4FileState *vlz4ProbeFd(int fd, uint64_t ph) {
    if (fd < 0) return NULL;
    for (uint32_t i = 0u; i < 8u; ++i) {
        if (g_not_ph[i] && g_not_ph[i] == ph) return NULL;
    }
    for (uint32_t i = 0u; i < IOC_VLZ4_TBL_CACHE_N; ++i) {
        if (g_tbl_cache[i].blocks && g_tbl_cache[i].path_hash == ph) return &g_tbl_cache[i];
    }

    Vlz4FileHdr hdr;
    if (lseek(fd, 0, SEEK_SET) != 0) return NULL;
    if (!readExactFd(fd, &hdr, sizeof(hdr))) {
        lseek(fd, 0, SEEK_SET);
        return NULL;
    }
    if (memcmp(hdr.magic, "VLZ4", 4u) != 0 ||
        hdr.block_size != IOC_VLZ4_BLOCK_SIZE ||
        hdr.num_blocks == 0u || hdr.num_blocks > 65536u) {
        if (ph) g_not_ph[g_not_next++ & 7u] = ph;
        lseek(fd, 0, SEEK_SET);
        return NULL;
    }

    size_t tbl_bytes = (size_t)hdr.num_blocks * sizeof(Vlz4FileBlk);
    Vlz4FileBlk *blocks = (Vlz4FileBlk *)malloc(tbl_bytes);
    if (!blocks) {
        lseek(fd, 0, SEEK_SET);
        return NULL;
    }
    if (!readExactFd(fd, blocks, (uint32_t)tbl_bytes)) {
        free(blocks);
        lseek(fd, 0, SEEK_SET);
        return NULL;
    }

    /* Keep large block tables (>= 8 MiB uncompressed) resident */
    if (hdr.num_blocks >= 128u) {
        for (uint32_t i = 0u; i < IOC_VLZ4_TBL_CACHE_N; ++i) {
            if (!g_tbl_cache[i].blocks) {
                Vlz4FileState *s = &g_tbl_cache[i];
                s->path_hash  = ph;
                s->orig_size  = hdr.orig_size;
                s->block_size = hdr.block_size;
                s->num_blocks = hdr.num_blocks;
                s->blocks     = blocks;
                s->cached     = 1;
                return s;
            }
        }
    }

    Vlz4FileState *s = (Vlz4FileState *)malloc(sizeof(*s));
    if (!s) {
        free(blocks);
        return NULL;
    }
    s->path_hash  = ph;
    s->orig_size  = hdr.orig_size;
    s->block_size = hdr.block_size;
    s->num_blocks = hdr.num_blocks;
    s->blocks     = blocks;
    s->cached     = 0;
    return s;
}

static void vlz4FreeState(Vlz4FileState *s) {
    if (!s || s->cached) return;
    free(s->blocks);
    free(s);
}

static uint32_t vlz4ReadFd(int fd, const Vlz4FileState *vz, uint64_t pos, uint8_t *dst, uint32_t n) {
    if (!vz || !dst || !n || pos >= vz->orig_size) return 0u;
    if (pos + n > vz->orig_size) n = (uint32_t)(vz->orig_size - pos);

    uint32_t bs = vz->block_size;
    uint32_t b0 = (uint32_t)(pos / bs);
    uint32_t b1 = (uint32_t)((pos + n - 1u) / bs);

    if (!g_blk_buf) {
        g_blk_buf = (uint8_t *)malloc(IOC_VLZ4_BLOCK_SIZE);
        if (!g_blk_buf) return 0u;
    }

    if (b0 == b1 && g_last_ph == vz->path_hash && g_last_blk == b0) {
        uint32_t off = (uint32_t)(pos - (uint64_t)b0 * bs);
        memcpy(dst, g_blk_buf + off, n);
        return n;
    }

    uint32_t got = 0u;
    for (uint32_t cb0 = b0; cb0 <= b1; ) {
        uint32_t cb1 = cb0 + IOC_VLZ4_CHUNK_BLKS - 1u;
        if (cb1 > b1) cb1 = b1;

        uint32_t c_start = vz->blocks[cb0].comp_off;
        uint32_t c_end   = vz->blocks[cb1].comp_off + (vz->blocks[cb1].comp_size & ~IOC_VLZ4_RAW_FLAG);
        uint32_t c_bytes = c_end - c_start;

        if (c_bytes > g_io_cap) {
            uint32_t new_cap = (c_bytes < (1u << 20)) ? (1u << 20) : ((c_bytes + 65535u) & ~65535u);
            uint8_t *nb = (uint8_t *)realloc(g_io_buf, new_cap);
            if (!nb) return got;
            g_io_buf = nb;
            g_io_cap = new_cap;
        }

        if (lseek(fd, (off_t)c_start, SEEK_SET) != (off_t)c_start) return got;
        if (!readExactFd(fd, g_io_buf, c_bytes)) return got;

        for (uint32_t b = cb0; b <= cb1; ++b) {
            const uint8_t *src = g_io_buf + (vz->blocks[b].comp_off - c_start);
            uint32_t raw_flag  = vz->blocks[b].comp_size & IOC_VLZ4_RAW_FLAG;
            uint32_t csz       = vz->blocks[b].comp_size & ~IOC_VLZ4_RAW_FLAG;
            uint32_t b_orig    = ((uint64_t)(b + 1u) * bs <= vz->orig_size)
                                 ? bs : (uint32_t)(vz->orig_size - (uint64_t)b * bs);
            uint32_t slice_off = (b == b0) ? (uint32_t)(pos - (uint64_t)b * bs) : 0u;
            uint32_t avail     = b_orig - slice_off;
            uint32_t take      = (n - got < avail) ? (n - got) : avail;

            if (slice_off == 0u && take == b_orig) {
                if (raw_flag) {
                    memcpy(dst + got, src, b_orig);
                } else if (vrenLz4DecompressBlock(src, csz, dst + got, b_orig) != (int)b_orig) {
                    return got;
                }
            } else {
                if (raw_flag) {
                    memcpy(g_blk_buf, src, b_orig);
                } else if (vrenLz4DecompressBlock(src, csz, g_blk_buf, b_orig) != (int)b_orig) {
                    g_last_blk = 0xFFFFFFFFu;
                    return got;
                }
                g_last_ph  = vz->path_hash;
                g_last_blk = b;
                memcpy(dst + got, g_blk_buf + slice_off, take);
            }
            got += take;
        }
        cb0 = cb1 + 1u;
    }
    return got;
}

static void bindOrigShims(void) {
    if (g_orig_readfile) return;
    for (const win32hle_shim *s = win32hle_kernel32_ext; s->name; ++s) {
        if (strcmp(s->name, "CreateFileA") == 0)         g_orig_createfilea    = s->fn;
        else if (strcmp(s->name, "ReadFile") == 0)       g_orig_readfile       = s->fn;
        else if (strcmp(s->name, "SetFilePointer") == 0) g_orig_setfilepointer = s->fn;
        else if (strcmp(s->name, "GetFileSize") == 0)    g_orig_getfilesize    = s->fn;
        else if (strcmp(s->name, "CloseHandle") == 0)    g_orig_closehandle    = s->fn;
    }
    if (!g_orig_createfilea || !g_orig_readfile || !g_orig_setfilepointer ||
        !g_orig_getfilesize || !g_orig_closehandle) {
        hle_fatal("vren_dx_iocache: missing win32hle_kernel32_ext file shims");
    }
}

static IoHandle *findHandle(uint32_t h) {
    for (uint32_t i = 0u; i < IOC_MAX_HANDLES; ++i) {
        if (g_handles[i].active && g_handles[i].handle == h) return &g_handles[i];
    }
    return NULL;
}

static void trackHandle(uint32_t h, int fd, uint64_t ph, Vlz4FileState *vz) {
    int free_idx = -1;
    for (uint32_t i = 0u; i < IOC_MAX_HANDLES; ++i) {
        if (g_handles[i].active && g_handles[i].handle == h) {
            vlz4FreeState(g_handles[i].vz);
            g_handles[i].fd        = fd;
            g_handles[i].path_hash = ph;
            g_handles[i].pos       = 0ULL;
            g_handles[i].vz        = vz;
            return;
        }
        if (!g_handles[i].active && free_idx < 0) free_idx = (int)i;
    }
    if (free_idx >= 0) {
        g_handles[free_idx].handle    = h;
        g_handles[free_idx].fd        = fd;
        g_handles[free_idx].path_hash = ph;
        g_handles[free_idx].pos       = 0ULL;
        g_handles[free_idx].vz        = vz;
        g_handles[free_idx].active    = 1;
    } else {
        vlz4FreeState(vz);
    }
}

static void dropHandle(uint32_t h) {
    for (uint32_t i = 0u; i < IOC_MAX_HANDLES; ++i) {
        if (g_handles[i].active && g_handles[i].handle == h) {
            vlz4FreeState(g_handles[i].vz);
            g_handles[i].vz     = NULL;
            g_handles[i].active = 0;
        }
    }
}

static void cacheInsert(uint64_t ph, uint64_t off, uint32_t size, const uint8_t *data) {
    if (!g_pool_mem || size < g_cfg.min_read_bytes || size > g_cfg.max_read_bytes) return;
    uint32_t sz_al = (size + 63u) & ~63u;
    if (sz_al > g_pool_bytes) return;
    if (g_pool_head + sz_al > g_pool_bytes) g_pool_head = 0u;
    uint32_t dst_off = g_pool_head;
    uint32_t dst_end = dst_off + sz_al;

    int slot = -1;
    uint32_t oldest_gen = 0xFFFFFFFFu;
    int oldest_idx = 0;
    for (uint32_t i = 0u; i < IOC_MAX_ENTS; ++i) {
        IoEnt *e = &g_ents[i];
        if (e->valid) {
            uint32_t e_end = e->buf_off + ((e->size + 63u) & ~63u);
            if (!(e_end <= dst_off || e->buf_off >= dst_end)) e->valid = 0;
            else if (e->path_hash == ph && e->file_off == off && e->size == size) e->valid = 0;
        }
        if (!e->valid && slot < 0) slot = (int)i;
        if (e->valid && e->gen < oldest_gen) {
            oldest_gen = e->gen;
            oldest_idx = (int)i;
        }
    }
    if (slot < 0) slot = oldest_idx;

    memcpy(g_pool_mem + dst_off, data, size);
    g_ents[slot].path_hash = ph;
    g_ents[slot].file_off  = off;
    g_ents[slot].size      = size;
    g_ents[slot].buf_off   = dst_off;
    g_ents[slot].gen       = ++g_pool_gen;
    g_ents[slot].valid     = 1;
    g_pool_head = dst_end;
}

static void k_CreateFileA(void) {
    ensureConfig();
    bindOrigShims();
    const char *name = ASTR(0);
    uint32_t access  = A32(1);
    uint32_t disp    = A32(4);
    uint32_t mark    = 0u;
    int redirected   = 0;
    char redir_path[260];

    if (name && !(access & 0x40000000u) && disp == 3u &&
        g_cfg.redirect_open &&
        g_cfg.redirect_open(name, redir_path, (uint32_t)sizeof(redir_path), g_cfg.user_data)) {
        mark = hle_scratch_mark();
        uint32_t sp = hle_scratch((uint32_t)strlen(redir_path) + 1u);
        if (sp) {
            strcpy((char *)hle_ptr(sp), redir_path);
            MEM32(g_esp + 4u) = sp;
            name       = redir_path;
            redirected = 1;
        } else {
            hle_scratch_release(mark);
        }
    }

    iocLock();
    int track   = !(access & 0x40000000u) && disp == 3u && isTrackedPath(name);
    uint64_t ph = track ? hashPath(name) : 0ULL;
    iocUnlock();
    g_orig_createfilea();
    if (redirected) hle_scratch_release(mark);

    if (track && g_eax != 0xFFFFFFFFu) {
        int fd = hle_file_fd(g_eax);
        iocLock();
        Vlz4FileState *vz = vlz4ProbeFd(fd, ph);
        if (vz || g_pool_mem) trackHandle(g_eax, fd, ph, vz);
        iocUnlock();
    }
}

static void k_GetFileSize(void) {
    bindOrigShims();
    uint32_t h = A32(0), hi_va = A32(1);
    iocLock();
    IoHandle *ih   = findHandle(h);
    bool     has_vz = (ih && ih->vz != NULL);
    uint32_t vz_sz  = has_vz ? ih->vz->orig_size : 0u;
    iocUnlock();
    if (has_vz) {
        if (hi_va) MEM32(hi_va) = 0u;
        hle_set_last_error(0u);
        RET(vz_sz, 2);
    }
    g_orig_getfilesize();
}

static void k_SetFilePointer(void) {
    bindOrigShims();
    uint32_t h      = A32(0);
    int64_t  dist   = (int32_t)A32(1);
    uint32_t hi_va  = A32(2);
    uint32_t method = A32(3);
    iocLock();
    IoHandle *ih   = findHandle(h);
    bool     is_tr = (ih != NULL);
    if (ih && ih->vz) {
        if (hi_va) dist = (int64_t)(((uint64_t)MEM32(hi_va) << 32) | A32(1));
        int64_t np = (method == 0u) ? dist
                   : (method == 1u) ? ((int64_t)ih->pos + dist)
                   : ((int64_t)ih->vz->orig_size + dist);
        if (np < 0) {
            iocUnlock();
            hle_set_last_error(131u);
            RET(0xFFFFFFFFu, 4);
        }
        ih->pos = (uint64_t)np;
        uint64_t cur_pos = ih->pos;
        iocUnlock();
        if (hi_va) MEM32(hi_va) = (uint32_t)(cur_pos >> 32);
        hle_set_last_error(0u);
        RET((uint32_t)cur_pos, 4);
    }
    iocUnlock();

    g_orig_setfilepointer();
    if (is_tr && g_eax != 0xFFFFFFFFu) {
        uint64_t hi = hi_va ? (uint64_t)MEM32(hi_va) : 0ULL;
        iocLock();
        ih = findHandle(h);
        if (ih) ih->pos = (uint64_t)g_eax | (hi << 32);
        iocUnlock();
    }
}

static void k_CloseHandle(void) {
    bindOrigShims();
    iocLock();
    dropHandle(A32(0));
    iocUnlock();
    g_orig_closehandle();
}

static void k_ReadFile(void) {
    ensureConfig();
    bindOrigShims();
    uint32_t h     = A32(0);
    uint8_t *buf   = (uint8_t *)APTR(1);
    uint32_t n     = A32(2);
    uint32_t pr_va = A32(3);
    uint32_t ovl   = A32(4);

    iocLock();
    IoHandle *ih = findHandle(h);

    if (ih && g_pool_mem && buf && pr_va && !ovl &&
        n >= g_cfg.min_read_bytes && n <= g_cfg.max_read_bytes) {
        uint64_t ph  = ih->path_hash;
        uint64_t off = ih->pos;
        for (uint32_t i = 0u; i < IOC_MAX_ENTS; ++i) {
            IoEnt *e = &g_ents[i];
            if (e->valid && e->path_hash == ph && e->file_off == off && e->size == n) {
                memcpy(buf, g_pool_mem + e->buf_off, n);
                e->gen = ++g_pool_gen;
                bool need_seek = (ih->vz == NULL);
                ih->pos += n;
                g_hits++;
                g_saved_bytes += n;
                iocUnlock();
                if (need_seek) {
                    uint32_t saved_esp = g_esp, saved_eax = g_eax;
                    PUSH32(g_esp, 1u);
                    PUSH32(g_esp, 0u);
                    PUSH32(g_esp, n);
                    PUSH32(g_esp, h);
                    PUSH32(g_esp, 0u);
                    g_orig_setfilepointer();
                    g_esp = saved_esp;
                    g_eax = saved_eax;
                }
                MEM32(pr_va) = n;
                if (g_cfg.on_read) g_cfg.on_read(0ULL, n, true, g_cfg.user_data);
                RET(1, 5);
            }
        }
    }

    if (ih && ih->vz) {
        uint64_t req_pos = ih->pos;
        uint64_t t0      = g_cfg.on_read ? sceKernelGetProcessTimeWide() : 0ULL;
        uint32_t got     = (buf && !ovl) ? vlz4ReadFd(ih->fd, ih->vz, req_pos, buf, n) : 0u;
        uint64_t dt      = g_cfg.on_read ? (sceKernelGetProcessTimeWide() - t0) : 0ULL;
        if (got == n && buf && !ovl && n >= g_cfg.min_read_bytes && n <= g_cfg.max_read_bytes) {
            cacheInsert(ih->path_hash, req_pos, n, buf);
            g_misses++;
        }
        ih->pos += got;
        iocUnlock();
        if (g_cfg.on_read) g_cfg.on_read(dt, got, false, g_cfg.user_data);
        if (pr_va) MEM32(pr_va) = got;
        RET(1, 5);
    }

    bool     tracked = (ih != NULL);
    uint64_t req_pos = ih ? ih->pos : 0ULL;
    iocUnlock();

    uint64_t t0 = g_cfg.on_read ? sceKernelGetProcessTimeWide() : 0ULL;
    g_orig_readfile();
    if (g_cfg.on_read) {
        uint32_t got = (g_eax != 0u && pr_va && !ovl) ? MEM32(pr_va) : 0u;
        g_cfg.on_read(sceKernelGetProcessTimeWide() - t0, got, false, g_cfg.user_data);
    }

    if (tracked) {
        iocLock();
        ih = findHandle(h);
        if (ih) {
            if (g_eax != 0u && pr_va && !ovl) {
                uint32_t got = MEM32(pr_va);
                if (got == n && buf && n >= g_cfg.min_read_bytes && n <= g_cfg.max_read_bytes) {
                    cacheInsert(ih->path_hash, req_pos, n, buf);
                    g_misses++;
                }
                ih->pos += got;
            } else {
                ih->active = 0;
            }
        }
        iocUnlock();
    }
}

VrenDxVfsFile *vrenDxVfsOpen(const char *host_path) {
    if (!host_path || !*host_path) return NULL;
    int fd = open(host_path, O_RDONLY);
    if (fd < 0) return NULL;
    VrenDxVfsFile *vf = (VrenDxVfsFile *)calloc(1, sizeof(*vf));
    if (!vf) {
        close(fd);
        return NULL;
    }
    vf->fd = fd;
    iocLock();
    vf->vz = vlz4ProbeFd(fd, hashPath(host_path));
    if (!vf->vz) {
        off_t sz = lseek(fd, 0, SEEK_END);
        vf->raw_size = (sz > 0) ? (uint32_t)sz : 0u;
        lseek(fd, 0, SEEK_SET);
    }
    iocUnlock();
    return vf;
}

bool vrenDxVfsReadAt(VrenDxVfsFile *f, uint64_t offset, void *dst, uint32_t len) {
    if (!f || !dst || len == 0u) return false;
    iocLock();
    bool ok = false;
    if (f->vz) {
        ok = (vlz4ReadFd(f->fd, f->vz, offset, (uint8_t *)dst, len) == len);
    } else if (lseek(f->fd, (off_t)offset, SEEK_SET) == (off_t)offset) {
        ok = (readExactFd(f->fd, dst, len) != 0);
    }
    iocUnlock();
    return ok;
}

uint32_t vrenDxVfsSize(const VrenDxVfsFile *f) {
    if (!f) return 0u;
    return f->vz ? f->vz->orig_size : f->raw_size;
}

void vrenDxVfsClose(VrenDxVfsFile *f) {
    if (!f) return;
    iocLock();
    vlz4FreeState(f->vz);
    iocUnlock();
    if (f->fd >= 0) close(f->fd);
    free(f);
}

const win32hle_shim vren_dx_iocache_shims[] = {
    { "CreateFileA",    k_CreateFileA },
    { "ReadFile",       k_ReadFile },
    { "SetFilePointer", k_SetFilePointer },
    { "GetFileSize",    k_GetFileSize },
    { "CloseHandle",    k_CloseHandle },
    { NULL, NULL }
};
