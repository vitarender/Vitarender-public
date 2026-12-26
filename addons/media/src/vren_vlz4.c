/* VitaRenderMedia: Seekable block-LZ4 (.vlz4) archive + mods/ overlay implementation. */
#include "vren_vlz4.h"
#include "vren_lz4.h"

#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/threadmgr.h>

#define VLZ4_RAW_FLAG      0x80000000u
#define VLZ4_MAX_MODPKS    4u
#define VLZ4_MOD_FD_CACHE  4u

typedef struct __attribute__((packed)) {
    uint8_t  magic[4];
    uint32_t version;
    uint32_t block_size;
    uint32_t num_files;
    uint32_t num_blocks;
    uint32_t str_bytes;
    uint32_t reserved[2];
} Vlz4Hdr;

typedef struct __attribute__((packed)) {
    uint64_t path_hash;
    uint32_t name_off;
    uint32_t orig_size;
    uint32_t first_block;
    uint32_t num_blocks;
} Vlz4FileRec;

typedef struct __attribute__((packed)) {
    uint64_t comp_off;
    uint32_t comp_size; /* bit 31 = uncompressed */
} Vlz4BlkRec;

typedef struct {
    int          mounted;
    SceUID       fd;
    uint32_t     nfiles;
    uint32_t     nblocks;
    uint32_t     bsize;
    Vlz4FileRec *files;
    Vlz4BlkRec  *blocks;
    char        *strs;
    uint32_t    *ht;
    uint32_t     ht_mask;
    uint32_t     cache_blk;
    uint8_t     *cache_buf;
    uint8_t     *comp_buf;
} Vlz4Pack;

typedef struct {
    char    *host_path;
    char    *rel_low;
    char    *base_orig;
    uint64_t rel_hash;
    uint64_t base_hash;
    uint32_t size;
    int      is_flat;
} Vlz4ModFile;

typedef struct {
    uint32_t mod_idx;
    SceUID   fd;
    uint32_t lru_tick;
} Vlz4ModFdSlot;

struct VrenVlz4 {
    SceKernelLwMutexWork lock;
    Vlz4Pack             base;
    Vlz4Pack             mod_packs[VLZ4_MAX_MODPKS];
    uint32_t             nmod_packs;
    Vlz4ModFile         *mods;
    uint32_t             nmods;
    uint32_t             mods_cap;
    Vlz4ModFdSlot        mod_fds[VLZ4_MOD_FD_CACHE];
    uint32_t             mod_fd_tick;
};

static uint64_t fnv1aPath(const char *s) {
    uint64_t h = 14695981039346656037ULL;
    while (*s) {
        uint8_t c = (uint8_t)*s++;
        if (c == '\\') c = '/';
        else if (c >= 'A' && c <= 'Z') c = (uint8_t)(c - 'A' + 'a');
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h;
}

static void normRelPath(const char *in, char *out, size_t cap) {
    if (!in || cap == 0u) {
        if (cap) out[0] = '\0';
        return;
    }
    while (*in == '/' || *in == '\\' || (*in == '.' && (in[1] == '/' || in[1] == '\\'))) {
        if (*in == '.') in += 2;
        else            in++;
    }
    size_t n = 0;
    while (*in && n + 1u < cap) {
        char c = *in++;
        if (c == '\\') c = '/';
        if (c == '/' && n > 0 && out[n - 1u] == '/') continue;
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        out[n++] = c;
    }
    while (n > 0 && out[n - 1u] == '/') n--;
    out[n] = '\0';
}

static void packClose(Vlz4Pack *p) {
    if (p->fd >= 0) sceIoClose(p->fd);
    free(p->files);
    free(p->blocks);
    free(p->strs);
    free(p->ht);
    free(p->cache_buf);
    free(p->comp_buf);
    memset(p, 0, sizeof(*p));
    p->fd        = -1;
    p->cache_blk = 0xFFFFFFFFu;
}

static bool packOpen(Vlz4Pack *p, const char *path) {
    packClose(p);
    p->fd = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (p->fd < 0) return false;

    Vlz4Hdr hdr;
    if (sceIoPread(p->fd, &hdr, sizeof(hdr), 0) != (int)sizeof(hdr)) {
        packClose(p);
        return false;
    }
    bool magic_ok = (memcmp(hdr.magic, "VLZ4", 4) == 0);
    if (!magic_ok || hdr.version != 1u || hdr.block_size == 0u || hdr.block_size > (1u << 20) || hdr.num_files == 0u) {
        packClose(p);
        return false;
    }

    size_t f_sz = (size_t)hdr.num_files  * sizeof(Vlz4FileRec);
    size_t b_sz = (size_t)hdr.num_blocks * sizeof(Vlz4BlkRec);
    size_t s_sz = (size_t)hdr.str_bytes;

    p->files     = (Vlz4FileRec *)malloc(f_sz);
    p->blocks    = (Vlz4BlkRec  *)malloc(b_sz ? b_sz : 1u);
    p->strs      = (char        *)malloc(s_sz + 1u);
    p->cache_buf = (uint8_t     *)malloc(hdr.block_size);
    p->comp_buf  = (uint8_t     *)malloc(hdr.block_size + 256u);
    if (!p->files || !p->blocks || !p->strs || !p->cache_buf || !p->comp_buf) {
        packClose(p);
        return false;
    }

    SceOff off = (SceOff)sizeof(hdr);
    if (sceIoPread(p->fd, p->files, f_sz, off) != (int)f_sz) { packClose(p); return false; }
    off += (SceOff)f_sz;
    if (b_sz && sceIoPread(p->fd, p->blocks, b_sz, off) != (int)b_sz) { packClose(p); return false; }
    off += (SceOff)b_sz;
    if (s_sz && sceIoPread(p->fd, p->strs, s_sz, off) != (int)s_sz) { packClose(p); return false; }
    p->strs[s_sz] = '\0';

    uint32_t ht_sz = 16u;
    while (ht_sz < hdr.num_files * 2u) ht_sz <<= 1;
    p->ht = (uint32_t *)malloc((size_t)ht_sz * sizeof(uint32_t));
    if (!p->ht) { packClose(p); return false; }
    for (uint32_t i = 0; i < ht_sz; ++i) p->ht[i] = 0xFFFFFFFFu;
    p->ht_mask = ht_sz - 1u;

    for (uint32_t i = 0; i < hdr.num_files; ++i) {
        uint32_t slot = (uint32_t)p->files[i].path_hash & p->ht_mask;
        while (p->ht[slot] != 0xFFFFFFFFu) slot = (slot + 1u) & p->ht_mask;
        p->ht[slot] = i;
    }

    p->nfiles    = hdr.num_files;
    p->nblocks   = hdr.num_blocks;
    p->bsize     = hdr.block_size;
    p->cache_blk = 0xFFFFFFFFu;
    p->mounted   = 1;
    return true;
}

static int packLookup(const Vlz4Pack *p, const char *norm_rel, uint64_t h) {
    if (!p->mounted || !p->ht) return -1;
    uint32_t slot = (uint32_t)h & p->ht_mask;
    for (;;) {
        uint32_t idx = p->ht[slot];
        if (idx == 0xFFFFFFFFu) return -1;
        if (p->files[idx].path_hash == h) {
            const char *name = p->strs + p->files[idx].name_off;
            char tmp[260];
            normRelPath(name, tmp, sizeof(tmp));
            if (strcmp(tmp, norm_rel) == 0) return (int)idx;
        }
        slot = (slot + 1u) & p->ht_mask;
    }
}

static int32_t packReadFile(Vlz4Pack *p, uint32_t fidx, uint64_t offset, void *dst, uint32_t len) {
    if (!p->mounted || fidx >= p->nfiles) return -1;
    const Vlz4FileRec *f = &p->files[fidx];
    if (offset >= f->orig_size) return 0;
    uint32_t avail = (uint32_t)(f->orig_size - offset);
    if (len > avail) len = avail;
    if (len == 0u) return 0;

    uint8_t *out  = (uint8_t *)dst;
    uint32_t done = 0u;
    while (done < len) {
        uint64_t cur   = offset + done;
        uint32_t b_rel = (uint32_t)(cur / p->bsize);
        uint32_t b_off = (uint32_t)(cur % p->bsize);
        if (b_rel >= f->num_blocks) break;

        uint32_t gblk = f->first_block + b_rel;
        if (gblk >= p->nblocks) break;

        uint32_t exp_uncomp = p->bsize;
        uint64_t blk_start  = (uint64_t)b_rel * p->bsize;
        if (blk_start + exp_uncomp > f->orig_size) {
            exp_uncomp = (uint32_t)(f->orig_size - blk_start);
        }

        if (p->cache_blk != gblk) {
            const Vlz4BlkRec *b = &p->blocks[gblk];
            uint32_t csize = b->comp_size & ~VLZ4_RAW_FLAG;
            if (b->comp_size & VLZ4_RAW_FLAG) {
                if (csize > p->bsize || sceIoPread(p->fd, p->cache_buf, csize, (SceOff)b->comp_off) != (int)csize) {
                    return (done > 0u) ? (int32_t)done : -1;
                }
            } else {
                if (csize > p->bsize + 256u || sceIoPread(p->fd, p->comp_buf, csize, (SceOff)b->comp_off) != (int)csize) {
                    return (done > 0u) ? (int32_t)done : -1;
                }
                int dec = vrenLz4DecompressBlock(p->comp_buf, csize, p->cache_buf, exp_uncomp);
                if (dec < 0) return (done > 0u) ? (int32_t)done : -1;
            }
            p->cache_blk = gblk;
        }

        uint32_t take = exp_uncomp - b_off;
        if (take > len - done) take = len - done;
        memcpy(out + done, p->cache_buf + b_off, take);
        done += take;
    }
    return (int32_t)done;
}

static void addModFile(VrenVlz4 *v, const char *host_path, const char *rel_path, const char *base_name,
                       uint32_t size, int is_flat)
{
    if (v->nmods >= v->mods_cap) {
        uint32_t ncap = v->mods_cap ? (v->mods_cap * 2u) : 64u;
        Vlz4ModFile *nm = (Vlz4ModFile *)realloc(v->mods, (size_t)ncap * sizeof(Vlz4ModFile));
        if (!nm) return;
        v->mods     = nm;
        v->mods_cap = ncap;
    }
    char norm[260];
    normRelPath(rel_path, norm, sizeof(norm));
    Vlz4ModFile *m = &v->mods[v->nmods++];
    m->host_path = strdup(host_path);
    m->rel_low   = strdup(norm);
    m->base_orig = strdup(base_name);
    m->rel_hash  = fnv1aPath(norm);
    m->base_hash = fnv1aPath(base_name);
    m->size      = size;
    m->is_flat   = is_flat;
}

static void scanModsRecursive(VrenVlz4 *v, const char *host_dir, const char *rel_prefix) {
    DIR *d = opendir(host_dir);
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.' && (de->d_name[1] == '\0' || (de->d_name[1] == '.' && de->d_name[2] == '\0'))) {
            continue;
        }
        char hpath[512], rpath[260];
        snprintf(hpath, sizeof(hpath), "%s/%s", host_dir, de->d_name);
        if (rel_prefix[0]) snprintf(rpath, sizeof(rpath), "%s/%s", rel_prefix, de->d_name);
        else               snprintf(rpath, sizeof(rpath), "%s", de->d_name);

        SceIoStat st;
        if (sceIoGetstat(hpath, &st) < 0) continue;
        if (SCE_S_ISDIR(st.st_mode)) {
            scanModsRecursive(v, hpath, rpath);
        } else {
            size_t nlen = strlen(de->d_name);
            if (!rel_prefix[0] && nlen > 5u && strcasecmp(de->d_name + nlen - 5u, ".vlz4") == 0 &&
                v->nmod_packs < VLZ4_MAX_MODPKS) {
                if (packOpen(&v->mod_packs[v->nmod_packs], hpath)) {
                    v->nmod_packs++;
                    continue;
                }
            }
            addModFile(v, hpath, rpath, de->d_name, (uint32_t)st.st_size, rel_prefix[0] == '\0' ? 1 : 0);
        }
    }
    closedir(d);
}

VrenVlz4 *vrenVlz4Create(void) {
    VrenVlz4 *v = (VrenVlz4 *)calloc(1, sizeof(VrenVlz4));
    if (!v) return NULL;
    sceKernelCreateLwMutex(&v->lock, "vren_vlz4", SCE_KERNEL_MUTEX_ATTR_RECURSIVE, 0, NULL);
    v->base.fd        = -1;
    v->base.cache_blk = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < VLZ4_MAX_MODPKS; ++i) {
        v->mod_packs[i].fd        = -1;
        v->mod_packs[i].cache_blk = 0xFFFFFFFFu;
    }
    for (uint32_t i = 0; i < VLZ4_MOD_FD_CACHE; ++i) {
        v->mod_fds[i].mod_idx  = 0xFFFFFFFFu;
        v->mod_fds[i].fd       = -1;
        v->mod_fds[i].lru_tick = 0u;
    }
    return v;
}

void vrenVlz4Destroy(VrenVlz4 *v) {
    if (!v) return;
    for (uint32_t i = 0; i < VLZ4_MOD_FD_CACHE; ++i) {
        if (v->mod_fds[i].fd >= 0) {
            sceIoClose(v->mod_fds[i].fd);
            v->mod_fds[i].fd = -1;
        }
    }
    packClose(&v->base);
    for (uint32_t i = 0; i < VLZ4_MAX_MODPKS; ++i) packClose(&v->mod_packs[i]);
    for (uint32_t i = 0; i < v->nmods; ++i) {
        free(v->mods[i].host_path);
        free(v->mods[i].rel_low);
        free(v->mods[i].base_orig);
    }
    free(v->mods);
    sceKernelDeleteLwMutex(&v->lock);
    free(v);
}

bool vrenVlz4Mount(VrenVlz4 *v, const char *path) {
    if (!v || !path) return false;
    sceKernelLockLwMutex(&v->lock, 1, NULL);
    bool ok = packOpen(&v->base, path);
    sceKernelUnlockLwMutex(&v->lock, 1);
    return ok;
}

void vrenVlz4MountModsDir(VrenVlz4 *v, const char *mods_dir) {
    if (!v || !mods_dir || !*mods_dir) return;
    sceKernelLockLwMutex(&v->lock, 1, NULL);
    scanModsRecursive(v, mods_dir, "");
    sceKernelUnlockLwMutex(&v->lock, 1);
}

bool vrenVlz4Find(const VrenVlz4 *v, const char *rel_path, VrenVlz4Entry *out) {
    if (!v || !rel_path || !*rel_path) return false;
    char norm[260];
    normRelPath(rel_path, norm, sizeof(norm));
    if (!norm[0]) return false;

    uint64_t h = fnv1aPath(norm);
    const char *slash = strrchr(norm, '/');
    const char *base  = slash ? (slash + 1) : norm;
    uint64_t bh       = fnv1aPath(base);

    /* 1. Highest priority: loose files in mods/ (exact relative path, then flat basename) */
    for (uint32_t i = 0; i < v->nmods; ++i) {
        if (v->mods[i].rel_hash == h && strcmp(v->mods[i].rel_low, norm) == 0) {
            if (out) { out->source_kind = 1u; out->pack_index = 0u; out->index = i; out->size = v->mods[i].size; }
            return true;
        }
    }
    for (uint32_t i = 0; i < v->nmods; ++i) {
        if (v->mods[i].is_flat && v->mods[i].base_hash == bh && strcasecmp(v->mods[i].base_orig, base) == 0) {
            if (out) { out->source_kind = 1u; out->pack_index = 0u; out->index = i; out->size = v->mods[i].size; }
            return true;
        }
    }

    /* 2. Mod .vlz4 overlay packs */
    for (uint32_t m = 0; m < v->nmod_packs; ++m) {
        int idx = packLookup(&v->mod_packs[m], norm, h);
        if (idx >= 0) {
            if (out) {
                out->source_kind = 2u;
                out->pack_index  = (uint8_t)m;
                out->index       = (uint32_t)idx;
                out->size        = v->mod_packs[m].files[idx].orig_size;
            }
            return true;
        }
    }

    /* 3. Base .vlz4 archive */
    int idx = packLookup(&v->base, norm, h);
    if (idx >= 0) {
        if (out) {
            out->source_kind = 0u;
            out->pack_index  = 0u;
            out->index       = (uint32_t)idx;
            out->size        = v->base.files[idx].orig_size;
        }
        return true;
    }
    return false;
}

int32_t vrenVlz4Read(VrenVlz4 *v, const VrenVlz4Entry *entry, uint64_t offset, void *dst, uint32_t len) {
    if (!v || !entry || !dst || len == 0u) return 0;
    if (entry->source_kind == 1u) {
        if (entry->index >= v->nmods) return -1;
        sceKernelLockLwMutex(&v->lock, 1, NULL);
        SceUID fd = -1;
        for (uint32_t i = 0; i < VLZ4_MOD_FD_CACHE; ++i) {
            if (v->mod_fds[i].fd >= 0 && v->mod_fds[i].mod_idx == entry->index) {
                v->mod_fds[i].lru_tick = ++v->mod_fd_tick;
                fd = v->mod_fds[i].fd;
                break;
            }
        }
        if (fd < 0) {
            fd = sceIoOpen(v->mods[entry->index].host_path, SCE_O_RDONLY, 0);
            if (fd < 0) {
                sceKernelUnlockLwMutex(&v->lock, 1);
                return -1;
            }
            uint32_t victim = 0u;
            for (uint32_t i = 0; i < VLZ4_MOD_FD_CACHE; ++i) {
                if (v->mod_fds[i].fd < 0) {
                    victim = i;
                    break;
                }
                if (v->mod_fds[i].lru_tick < v->mod_fds[victim].lru_tick) {
                    victim = i;
                }
            }
            if (v->mod_fds[victim].fd >= 0) {
                sceIoClose(v->mod_fds[victim].fd);
            }
            v->mod_fds[victim].mod_idx  = entry->index;
            v->mod_fds[victim].fd       = fd;
            v->mod_fds[victim].lru_tick = ++v->mod_fd_tick;
        }
        int r = sceIoPread(fd, dst, len, (SceOff)offset);
        sceKernelUnlockLwMutex(&v->lock, 1);
        return (int32_t)r;
    }
    sceKernelLockLwMutex(&v->lock, 1, NULL);
    int32_t r = -1;
    if (entry->source_kind == 2u && entry->pack_index < v->nmod_packs) {
        r = packReadFile(&v->mod_packs[entry->pack_index], entry->index, offset, dst, len);
    } else if (entry->source_kind == 0u) {
        r = packReadFile(&v->base, entry->index, offset, dst, len);
    }
    sceKernelUnlockLwMutex(&v->lock, 1);
    return r;
}

bool vrenVlz4IsDir(const VrenVlz4 *v, const char *rel_dir) {
    if (!v || !v->base.mounted) return false;
    char norm[260];
    normRelPath(rel_dir ? rel_dir : "", norm, sizeof(norm));
    if (!norm[0]) return true;
    size_t nlen = strlen(norm);

    for (uint32_t i = 0; i < v->base.nfiles; ++i) {
        char tmp[260];
        normRelPath(v->base.strs + v->base.files[i].name_off, tmp, sizeof(tmp));
        if (strncmp(tmp, norm, nlen) == 0 && tmp[nlen] == '/') return true;
    }
    return false;
}

void vrenVlz4EnumDir(const VrenVlz4 *v, const char *rel_dir, VrenVlz4EnumCb cb, void *user) {
    if (!v || !v->base.mounted || !cb) return;
    char norm[260];
    normRelPath(rel_dir ? rel_dir : "", norm, sizeof(norm));
    size_t nlen = strlen(norm);

    char seen_dirs[128][64];
    uint32_t nseen = 0u;

    for (uint32_t i = 0; i < v->base.nfiles; ++i) {
        const char *orig = v->base.strs + v->base.files[i].name_off;
        char tmp[260];
        normRelPath(orig, tmp, sizeof(tmp));

        const char *rest_norm = tmp;
        const char *rest_orig = orig;
        if (nlen > 0u) {
            if (strncmp(tmp, norm, nlen) != 0 || tmp[nlen] != '/') continue;
            rest_norm = tmp + nlen + 1u;
            /* Advance original string past matching directory prefix */
            size_t slashes = 1u;
            for (size_t k = 0; k < nlen; ++k) if (norm[k] == '/') slashes++;
            while (*rest_orig && slashes > 0u) {
                if (*rest_orig == '/' || *rest_orig == '\\') slashes--;
                rest_orig++;
            }
        }

        const char *sl = strchr(rest_norm, '/');
        if (!sl) {
            cb(rest_orig, false, v->base.files[i].orig_size, user);
        } else {
            size_t dlen = (size_t)(sl - rest_norm);
            if (dlen == 0u || dlen >= 64u) continue;
            bool dup = false;
            for (uint32_t k = 0; k < nseen; ++k) {
                if (strlen(seen_dirs[k]) == dlen && memcmp(seen_dirs[k], rest_norm, dlen) == 0) {
                    dup = true;
                    break;
                }
            }
            if (!dup && nseen < 128u) {
                memcpy(seen_dirs[nseen], rest_norm, dlen);
                seen_dirs[nseen][dlen] = '\0';
                nseen++;
                char dorig[64];
                memcpy(dorig, rest_orig, dlen);
                dorig[dlen] = '\0';
                cb(dorig, true, 0u, user);
            }
        }
    }
}

uint32_t vrenVlz4FileCount(const VrenVlz4 *v) {
    return (v && v->base.mounted) ? v->base.nfiles : 0u;
}
