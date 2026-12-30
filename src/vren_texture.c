#include "vren_internal.h"

#include <stdlib.h>
#include <string.h>

/*
 * VitaRender Texture & Sampler Manager.
 * Direct implementation over SceGxmTexture.
 * - Power-of-two textures use PowerVR SGX543 Morton Z-order swizzling
 *   (sceGxmTextureInitSwizzled) so GL_REPEAT & GL_MIRRORED_REPEAT work natively
 *   on real PS Vita hardware with optimal 2D cache locality.
 * - NPOT textures and FBO render targets use linear / linear-strided layouts.
 */

static SceGxmTextureFilter mapFilter(GLint f) {
    switch (f) {
        case GL_LINEAR:
        case GL_LINEAR_MIPMAP_NEAREST:
        case GL_LINEAR_MIPMAP_LINEAR:
            return SCE_GXM_TEXTURE_FILTER_LINEAR;
        case GL_NEAREST:
        case GL_NEAREST_MIPMAP_NEAREST:
        case GL_NEAREST_MIPMAP_LINEAR:
        default:
            return SCE_GXM_TEXTURE_FILTER_POINT;
    }
}

static SceGxmTextureAddrMode mapWrap(GLint w) {
    switch (w) {
        case GL_CLAMP_TO_EDGE:   return SCE_GXM_TEXTURE_ADDR_CLAMP;
        case GL_MIRRORED_REPEAT: return SCE_GXM_TEXTURE_ADDR_MIRROR;
        case GL_REPEAT:
        default:                 return SCE_GXM_TEXTURE_ADDR_REPEAT;
    }
}

static bool isPow2(uint32_t v) {
    return v != 0 && (v & (v - 1u)) == 0;
}

static uint32_t calcMaxMipLevels(uint32_t w, uint32_t h) {
    uint32_t m = (w > h) ? w : h;
    uint32_t levels = 1u;
    while (m > 1u) {
        m >>= 1;
        levels++;
    }
    return levels;
}

static uint32_t calcSwizzledLevelBytes(uint32_t lw, uint32_t lh, uint32_t bpp, uint32_t block_bytes) {
    if (block_bytes > 0u) {
        uint32_t bw = (lw + 3u) >> 2;
        uint32_t bh = (lh + 3u) >> 2;
        if (bw == 0u) bw = 1u;
        if (bh == 0u) bh = 1u;
        return bw * bh * block_bytes;
    }
    return lw * lh * bpp;
}

static uint32_t calcSwizzledMipOffset(uint32_t w, uint32_t h, uint32_t bpp, uint32_t block_bytes, uint32_t target_level) {
    uint32_t off = 0u;
    for (uint32_t l = 0u; l < target_level; ++l) {
        uint32_t lw = w >> l; if (lw == 0u) lw = 1u;
        uint32_t lh = h >> l; if (lh == 0u) lh = 1u;
        off += calcSwizzledLevelBytes(lw, lh, bpp, block_bytes);
    }
    return off;
}

static uint32_t calcSwizzledMipChainBytes(uint32_t w, uint32_t h, uint32_t bpp, uint32_t block_bytes) {
    uint32_t max_l = calcMaxMipLevels(w, h);
    uint32_t total = calcSwizzledMipOffset(w, h, bpp, block_bytes, max_l);
    return (total < 64u) ? 64u : total;
}

static bool ensureTextureMipChainAllocated(VrenTextureObj *t) {
    uint32_t full_bytes = calcSwizzledMipChainBytes(t->width, t->height, t->bpp, t->block_bytes);
    if (t->data && t->alloc_bytes >= full_bytes) return true;

    void *new_mem = vrenAllocAligned(full_bytes, 64u, VREN_MEM_VRAM);
    if (!new_mem) new_mem = vrenAllocAligned(full_bytes, 64u, VREN_MEM_RAM);
    if (!new_mem) {
        g_vren.st.last_error = GL_OUT_OF_MEMORY;
        return false;
    }

    uint32_t copy_bytes = 0u;
    if (t->data) {
        copy_bytes = calcSwizzledMipOffset(t->width, t->height, t->bpp, t->block_bytes,
                                           t->mip_count ? t->mip_count : 1u);
        if (copy_bytes > t->alloc_bytes) copy_bytes = t->alloc_bytes;
        if (copy_bytes > full_bytes)     copy_bytes = full_bytes;
        if (copy_bytes > 0u) memcpy(new_mem, t->data, copy_bytes);
        vrenDeferredFree(t->data);
    }
    if (full_bytes > copy_bytes) {
        memset((uint8_t *)new_mem + copy_bytes, 0, full_bytes - copy_bytes);
    }
    t->data        = new_mem;
    t->alloc_bytes = full_bytes;
    return true;
}

static int cubeFaceIndex(GLenum target) {
    if (target >= GL_TEXTURE_CUBE_MAP_POSITIVE_X && target <= GL_TEXTURE_CUBE_MAP_NEGATIVE_Z) {
        return (int)(target - GL_TEXTURE_CUBE_MAP_POSITIVE_X);
    }
    return -1;
}

static uint32_t calcCubeFaceAlign(uint32_t dim, uint32_t bpp, uint32_t block_bytes, bool mipmapped) {
    if (!mipmapped) return 4u;
    if (dim >= 32u && (bpp == 1u || block_bytes > 0u)) return 2048u;
    if (dim >= 16u && (bpp == 2u || bpp == 4u))        return 2048u;
    return 4u;
}

static uint32_t calcCubeFaceStride(uint32_t dim, uint32_t bpp, uint32_t block_bytes, bool mipmapped) {
    if (!mipmapped) {
        uint32_t lv0 = calcSwizzledLevelBytes(dim, dim, bpp, block_bytes);
        return VREN_ALIGN_UP(lv0, 4u);
    }
    uint32_t max_l = calcMaxMipLevels(dim, dim);
    uint32_t chain = calcSwizzledMipOffset(dim, dim, bpp, block_bytes, max_l);
    uint32_t align = calcCubeFaceAlign(dim, bpp, block_bytes, true);
    return VREN_ALIGN_UP(chain, align);
}

static bool ensureCubeMipChainAllocated(VrenTextureObj *t) {
    uint32_t new_stride = calcCubeFaceStride(t->width, t->bpp, t->block_bytes, true);
    uint32_t full_bytes = new_stride * 6u;
    if (full_bytes < 64u) full_bytes = 64u;
    if (t->data && t->cube_face_stride == new_stride && t->alloc_bytes >= full_bytes) return true;

    void *new_mem = vrenAllocAligned(full_bytes, 64u, VREN_MEM_VRAM);
    if (!new_mem) new_mem = vrenAllocAligned(full_bytes, 64u, VREN_MEM_RAM);
    if (!new_mem) {
        g_vren.st.last_error = GL_OUT_OF_MEMORY;
        return false;
    }
    memset(new_mem, 0, full_bytes);

    if (t->data && t->cube_face_stride > 0u) {
        uint32_t old_copy = calcSwizzledMipOffset(t->width, t->height, t->bpp, t->block_bytes,
                                                  t->mip_count ? t->mip_count : 1u);
        if (old_copy > t->cube_face_stride) old_copy = t->cube_face_stride;
        if (old_copy > new_stride)          old_copy = new_stride;
        for (uint32_t face = 0u; face < 6u; ++face) {
            memcpy((uint8_t *)new_mem + (size_t)face * new_stride,
                   (const uint8_t *)t->data + (size_t)face * t->cube_face_stride,
                   old_copy);
        }
        vrenDeferredFree(t->data);
    }
    t->data             = new_mem;
    t->alloc_bytes      = full_bytes;
    t->cube_face_stride = new_stride;
    return true;
}

void vrenTextureInitFallback(void) {
    uint32_t stride_px = 8u;
    g_vren.fallback_tex_data = vrenAllocAligned(stride_px * 4u, 16u, VREN_MEM_RAM);
    if (g_vren.fallback_tex_data) {
        memset(g_vren.fallback_tex_data, 0xFF, stride_px * 4u);
        sceGxmTextureInitLinear(&g_vren.fallback_tex, g_vren.fallback_tex_data,
                                SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR, 1, 1, 0);
        sceGxmTextureSetMinFilter(&g_vren.fallback_tex, SCE_GXM_TEXTURE_FILTER_POINT);
        sceGxmTextureSetMagFilter(&g_vren.fallback_tex, SCE_GXM_TEXTURE_FILTER_POINT);
        sceGxmTextureSetMipFilter(&g_vren.fallback_tex, SCE_GXM_TEXTURE_MIP_FILTER_DISABLED);
        sceGxmTextureSetUAddrMode(&g_vren.fallback_tex, SCE_GXM_TEXTURE_ADDR_CLAMP);
        sceGxmTextureSetVAddrMode(&g_vren.fallback_tex, SCE_GXM_TEXTURE_ADDR_CLAMP);
    }
    g_vren.fallback_cube_data = vrenAllocAligned(64u, 64u, VREN_MEM_RAM);
    if (g_vren.fallback_cube_data) {
        memset(g_vren.fallback_cube_data, 0xFF, 64u);
        sceGxmTextureInitCube(&g_vren.fallback_cube_tex, g_vren.fallback_cube_data,
                              SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR, 1, 1, 0);
        sceGxmTextureSetMinFilter(&g_vren.fallback_cube_tex, SCE_GXM_TEXTURE_FILTER_POINT);
        sceGxmTextureSetMagFilter(&g_vren.fallback_cube_tex, SCE_GXM_TEXTURE_FILTER_POINT);
        sceGxmTextureSetMipFilter(&g_vren.fallback_cube_tex, SCE_GXM_TEXTURE_MIP_FILTER_DISABLED);
        sceGxmTextureSetUAddrMode(&g_vren.fallback_cube_tex, SCE_GXM_TEXTURE_ADDR_CLAMP);
        sceGxmTextureSetVAddrMode(&g_vren.fallback_cube_tex, SCE_GXM_TEXTURE_ADDR_CLAMP);
    }
}

void vrenTextureDestroyAll(void) {
    for (int i = 1; i < VREN_MAX_TEXTURES; ++i) {
        if (g_vren.textures[i].used) {
            if (g_vren.textures[i].data) vrenFree(g_vren.textures[i].data);
            if (g_vren.textures[i].palette_data) vrenFree(g_vren.textures[i].palette_data);
        }
        memset(&g_vren.textures[i], 0, sizeof(VrenTextureObj));
    }
    if (g_vren.fallback_tex_data) {
        vrenFree(g_vren.fallback_tex_data);
        g_vren.fallback_tex_data = NULL;
    }
    if (g_vren.fallback_cube_data) {
        vrenFree(g_vren.fallback_cube_data);
        g_vren.fallback_cube_data = NULL;
    }
    g_vren.next_free_tex = 1u;
    g_vren.tex_bind_gen++;
}

static inline void invalidateCachedGxmTex(const SceGxmTexture *gxm_tex) {
    for (uint32_t u = 0; u < VREN_MAX_TEX_UNITS; ++u) {
        if (g_vren.cur_frag_tex[u] == gxm_tex) g_vren.cur_frag_tex[u] = NULL;
        if (g_vren.cur_vtx_tex[u]  == gxm_tex) g_vren.cur_vtx_tex[u]  = NULL;
    }
    g_vren.tex_bind_gen++;
}

void vrenTextureApplyParams(VrenTextureObj *t) {
    if (!t || !t->valid) return;
    SceGxmTextureFilter mag_f = mapFilter(t->mag_filter);
    SceGxmTextureFilter min_f = mapFilter(t->min_filter);
    if (t->is_paletted) {
        /* SGX543 P8/P4 paletted textures require POINT filtering in hardware */
        mag_f = min_f = SCE_GXM_TEXTURE_FILTER_POINT;
    } else if (!g_vren.in_splash && g_vren.ov.tex_filter == 1) {
        mag_f = min_f = SCE_GXM_TEXTURE_FILTER_LINEAR;
    } else if (!g_vren.in_splash && g_vren.ov.tex_filter == 2) {
        mag_f = min_f = SCE_GXM_TEXTURE_FILTER_POINT;
    }

    sceGxmTextureSetMagFilter(&t->gxm_tex, mag_f);
    if (!t->is_linear_strided) {
        sceGxmTextureSetMinFilter(&t->gxm_tex, min_f);
        bool want_mip = (t->min_filter == GL_NEAREST_MIPMAP_NEAREST ||
                         t->min_filter == GL_LINEAR_MIPMAP_NEAREST  ||
                         t->min_filter == GL_NEAREST_MIPMAP_LINEAR  ||
                         t->min_filter == GL_LINEAR_MIPMAP_LINEAR);
        bool want_trilinear = (t->min_filter == GL_NEAREST_MIPMAP_LINEAR ||
                               t->min_filter == GL_LINEAR_MIPMAP_LINEAR);
        if (want_mip && t->is_swizzled && !t->is_fbo_target && t->mip_count > 1u) {
            sceGxmTextureSetMipmapCount(&t->gxm_tex, t->mip_count);
            sceGxmTextureSetMipFilter(&t->gxm_tex,
                                      want_trilinear ? SCE_GXM_TEXTURE_MIP_FILTER_ENABLED
                                                     : SCE_GXM_TEXTURE_MIP_FILTER_DISABLED);
        } else {
            sceGxmTextureSetMipmapCount(&t->gxm_tex, 0u);
            sceGxmTextureSetMipFilter(&t->gxm_tex, SCE_GXM_TEXTURE_MIP_FILTER_DISABLED);
        }
    }

    SceGxmTextureAddrMode u_mode = mapWrap(t->wrap_s);
    SceGxmTextureAddrMode v_mode = mapWrap(t->wrap_t);
    /* Real PS Vita SGX543 hardware only supports REPEAT/MIRROR on swizzled POT 2D textures */
    if (!t->is_swizzled || t->is_fbo_target || t->is_cube) {
        u_mode = SCE_GXM_TEXTURE_ADDR_CLAMP;
        v_mode = SCE_GXM_TEXTURE_ADDR_CLAMP;
    }

    sceGxmTextureSetUAddrMode(&t->gxm_tex, u_mode);
    sceGxmTextureSetVAddrMode(&t->gxm_tex, v_mode);
    invalidateCachedGxmTex(&t->gxm_tex);
}

void vrenTextureReapplyAllParams(void) {
    for (int i = 1; i < VREN_MAX_TEXTURES; ++i) {
        if (g_vren.textures[i].used && g_vren.textures[i].valid) {
            vrenTextureApplyParams(&g_vren.textures[i]);
        }
    }
}

bool vrenTexturePrepareForFbo(VrenTextureObj *t, uint32_t *out_stride_px) {
    if (!t || !t->used || t->width == 0 || t->height == 0) return false;

    bool want_tiled = g_vren.cfg.fbo_tiled;
    uint32_t fbo_stride = want_tiled ? VREN_ALIGN_UP(t->width, SCE_GXM_TILE_SIZEX)
                                     : VREN_ALIGN_UP(t->width, 64u);
    uint32_t alloc_h    = want_tiled ? VREN_ALIGN_UP(t->height, SCE_GXM_TILE_SIZEY)
                                     : t->height;
    uint32_t needed_bytes = fbo_stride * alloc_h * 4u;

    /* Already prepared as an FBO target with matching layout, stride & data: preserve contents */
    if (t->is_fbo_target && !t->is_swizzled && t->is_tiled_fbo == want_tiled &&
        t->stride_px == fbo_stride && t->alloc_bytes >= needed_bytes && t->bpp == 4u && t->data) {
        if (out_stride_px) *out_stride_px = fbo_stride;
        return true;
    }

    /* Reallocate in CDRAM with required FBO alignment */
    if (!t->is_fbo_target || t->is_tiled_fbo != want_tiled ||
        t->stride_px != fbo_stride || t->alloc_bytes < needed_bytes || t->bpp != 4u || !t->data) {
        if (t->data) {
            vrenDeferredFree(t->data);
            t->data = NULL;
        }
        void *mem = vrenAllocAligned(needed_bytes, 256u, VREN_MEM_VRAM);
        if (!mem) mem = vrenAllocAligned(needed_bytes, 256u, VREN_MEM_RAM);
        if (!mem) {
            vrenLog("tex: FBO color target alloc failed (%ux%u, %u bytes)", t->width, t->height, needed_bytes);
            return false;
        }
        memset(mem, 0, needed_bytes);
        t->data        = mem;
        t->alloc_bytes = needed_bytes;
        t->stride_px   = fbo_stride;
        t->bpp         = 4u;
        t->block_bytes = 0u;
        t->mip_count   = 1u;
        t->gxm_fmt     = SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR;
    }

    int r = -1;
    bool using_tiled = false;
    if (want_tiled) {
        r = sceGxmTextureInitTiled(&t->gxm_tex, t->data, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR,
                                   t->width, t->height, 0);
        if (r >= 0) {
            using_tiled          = true;
            t->is_linear_strided = false;
        }
    }
    if (!using_tiled) {
        /* Fallback to linear FBO if tiled init fails or fbo_tiled is disabled */
        uint32_t lin_stride = VREN_ALIGN_UP(t->width, 64u);
        uint32_t lin_bytes  = lin_stride * t->height * 4u;
        if (t->stride_px != lin_stride || t->alloc_bytes < lin_bytes) {
            void *mem = vrenAllocAligned(lin_bytes, 256u, VREN_MEM_VRAM);
            if (!mem) mem = vrenAllocAligned(lin_bytes, 256u, VREN_MEM_RAM);
            if (!mem) return false;
            memset(mem, 0, lin_bytes);
            if (t->data) vrenDeferredFree(t->data);
            t->data        = mem;
            t->alloc_bytes = lin_bytes;
            t->stride_px   = lin_stride;
        }
        fbo_stride = lin_stride;
        if (fbo_stride == VREN_ALIGN_UP(t->width, 8u)) {
            r = sceGxmTextureInitLinear(&t->gxm_tex, t->data, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR,
                                        t->width, t->height, 0);
            t->is_linear_strided = false;
        } else {
            r = sceGxmTextureInitLinearStrided(&t->gxm_tex, t->data, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR,
                                               t->width, t->height, fbo_stride * 4u);
            t->is_linear_strided = true;
        }
    }
    if (r < 0) {
        vrenLog("tex: FBO texture init failed (%ux%u stride=%u): 0x%08X", t->width, t->height, fbo_stride, r);
        return false;
    }

    t->is_fbo_target = true;
    t->is_tiled_fbo  = using_tiled;
    t->is_swizzled   = false;
    t->valid         = true;
    vrenTextureApplyParams(t);
    if (out_stride_px) *out_stride_px = fbo_stride;
    return true;
}

static bool resolveGlTexFormat(GLint internalformat, GLenum format, GLenum type,
                               SceGxmTextureFormat *out_gxm, uint32_t *out_bpp, bool *out_rgb24_to_rgba32)
{
    *out_rgb24_to_rgba32 = false;
    if (type == GL_UNSIGNED_SHORT_5_6_5) {
        *out_gxm = SCE_GXM_TEXTURE_FORMAT_U5U6U5_RGB;
        *out_bpp = 2u;
        return true;
    }
    if (type == GL_UNSIGNED_SHORT_4_4_4_4) {
        *out_gxm = SCE_GXM_TEXTURE_FORMAT_U4U4U4U4_RGBA;
        *out_bpp = 2u;
        return true;
    }
    if (type == GL_UNSIGNED_SHORT_4_4_4_4_REV) {
        /* 16-bit ARGB4444 (D3DFMT_A4R4G4B4) natively in SGX543 hardware */
        *out_gxm = SCE_GXM_TEXTURE_FORMAT_U4U4U4U4_ARGB;
        *out_bpp = 2u;
        return true;
    }
    if (type == GL_UNSIGNED_SHORT_5_5_5_1) {
        *out_gxm = SCE_GXM_TEXTURE_FORMAT_U5U5U5U1_RGBA;
        *out_bpp = 2u;
        return true;
    }
    if (type == GL_UNSIGNED_SHORT_1_5_5_5_REV) {
        /* 16-bit ARGB1555 (D3DFMT_A1R5G5B5) natively in SGX543 hardware */
        *out_gxm = SCE_GXM_TEXTURE_FORMAT_U1U5U5U5_ARGB;
        *out_bpp = 2u;
        return true;
    }
    if (type == GL_UNSIGNED_BYTE) {
        switch (format) {
            case GL_RGBA:
            case GL_RGBA8:
                *out_gxm = SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR;
                *out_bpp = 4u;
                return true;
            case GL_BGRA_EXT:
                /* 32-bit BGRA/ARGB8888 (D3DFMT_A8R8G8B8 / X8R8G8B8) natively in hardware */
                *out_gxm = (internalformat == GL_RGB || internalformat == GL_RGB8)
                         ? SCE_GXM_TEXTURE_FORMAT_X8U8U8U8_1RGB
                         : SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ARGB;
                *out_bpp = 4u;
                return true;
            case GL_RGB:
            case GL_RGB8:
                /* Expand RGB888 to RGBA8888 for universal linear SGX543 compatibility */
                *out_gxm = SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR;
                *out_bpp = 4u;
                *out_rgb24_to_rgba32 = true;
                return true;
            case GL_ALPHA:
                *out_gxm = g_vren.alpha_tex_rgb_one
                         ? SCE_GXM_TEXTURE_FORMAT_U8_R111
                         : SCE_GXM_TEXTURE_FORMAT_U8_R000;
                *out_bpp = 1u;
                return true;
            case GL_LUMINANCE:
                *out_gxm = SCE_GXM_TEXTURE_FORMAT_U8_1RRR;
                *out_bpp = 1u;
                return true;
            case GL_LUMINANCE_ALPHA:
                /* OpenGL [L, A] bytes map directly to SGX543 U8U8_GRRR (R=G=B=L, A=A) */
                *out_gxm = SCE_GXM_TEXTURE_FORMAT_U8U8_GRRR;
                *out_bpp = 2u;
                return true;
            default:
                break;
        }
    }
    return false;
}

static VrenTextureObj *getBoundTexture(void) {
    GLuint id = g_vren.st.bound_tex[g_vren.st.active_tex_unit];
    if (id == 0 || id >= VREN_MAX_TEXTURES || !g_vren.textures[id].used) return NULL;
    return &g_vren.textures[id];
}

static VrenTextureObj *getBoundCubeTexture(void) {
    GLuint id = g_vren.st.bound_tex_cube[g_vren.st.active_tex_unit];
    if (id == 0 || id >= VREN_MAX_TEXTURES || !g_vren.textures[id].used) return NULL;
    return &g_vren.textures[id];
}

/* --- GL Texture API --- */

void glActiveTexture(GLenum texture) {
    if (texture < GL_TEXTURE0 || texture >= GL_TEXTURE0 + VREN_MAX_TEX_UNITS) {
        g_vren.st.last_error = GL_INVALID_ENUM;
        return;
    }
    g_vren.st.active_tex_unit = (uint32_t)(texture - GL_TEXTURE0);
}

void glGenTextures(GLsizei n, GLuint *textures) {
    if (n <= 0 || !textures) return;
    GLuint hint = (g_vren.next_free_tex >= 1u && g_vren.next_free_tex < VREN_MAX_TEXTURES)
                  ? g_vren.next_free_tex : 1u;
    for (GLsizei k = 0; k < n; ++k) {
        textures[k] = 0;
        GLuint found = 0u;
        for (GLuint i = hint; i < VREN_MAX_TEXTURES; ++i) {
            if (!g_vren.textures[i].used) { found = i; break; }
        }
        if (!found) {
            for (GLuint i = 1u; i < hint; ++i) {
                if (!g_vren.textures[i].used) { found = i; break; }
            }
        }
        if (found) {
            VrenTextureObj *t = &g_vren.textures[found];
            memset(t, 0, sizeof(*t));
            t->used       = true;
            t->min_filter = GL_LINEAR;
            t->mag_filter = GL_LINEAR;
            t->wrap_s     = GL_REPEAT;
            t->wrap_t     = GL_REPEAT;
            textures[k]   = found;
            hint          = (found + 1u < VREN_MAX_TEXTURES) ? (found + 1u) : 1u;
        }
    }
    g_vren.next_free_tex = hint;
}

void glDeleteTextures(GLsizei n, const GLuint *textures) {
    if (n <= 0 || !textures) return;
    vrenBatchFlushIfPending();
    for (GLsizei k = 0; k < n; ++k) {
        GLuint id = textures[k];
        if (id == 0 || id >= VREN_MAX_TEXTURES || !g_vren.textures[id].used) continue;
        if (g_vren.textures[id].data) {
            vrenDeferredFree(g_vren.textures[id].data);
        }
        if (g_vren.textures[id].palette_data) {
            vrenDeferredFree(g_vren.textures[id].palette_data);
        }
        vrenFboNotifyTexChanged(id, true);
        for (uint32_t u = 0; u < VREN_MAX_TEX_UNITS; ++u) {
            if (g_vren.st.bound_tex[u] == id)      g_vren.st.bound_tex[u] = 0;
            if (g_vren.st.bound_tex_cube[u] == id) g_vren.st.bound_tex_cube[u] = 0;
        }
        memset(&g_vren.textures[id], 0, sizeof(VrenTextureObj));
        if (g_vren.next_free_tex == 0u || id < g_vren.next_free_tex) {
            g_vren.next_free_tex = id;
        }
    }
    memset(g_vren.cur_frag_tex, 0, sizeof(g_vren.cur_frag_tex));
    memset(g_vren.cur_vtx_tex,  0, sizeof(g_vren.cur_vtx_tex));
    g_vren.tex_bind_gen++;
}

void glBindTexture(GLenum target, GLuint texture) {
    if (texture >= VREN_MAX_TEXTURES) return;
    if (target == GL_TEXTURE_2D) {
        if (g_vren.st.bound_tex[g_vren.st.active_tex_unit] != texture) {
            vrenBatchFlushIfPending();
            g_vren.st.bound_tex[g_vren.st.active_tex_unit] = texture;
            g_vren.tex_bind_gen++;
        }
    } else if (target == GL_TEXTURE_CUBE_MAP) {
        if (g_vren.st.bound_tex_cube[g_vren.st.active_tex_unit] != texture) {
            vrenBatchFlushIfPending();
            g_vren.st.bound_tex_cube[g_vren.st.active_tex_unit] = texture;
            g_vren.tex_bind_gen++;
        }
    }
}

void glTexParameteri(GLenum target, GLenum pname, GLint param) {
    VrenTextureObj *t = NULL;
    if (target == GL_TEXTURE_2D)            t = getBoundTexture();
    else if (target == GL_TEXTURE_CUBE_MAP) t = getBoundCubeTexture();
    else return;
    if (!t) return;

    switch (pname) {
        case GL_TEXTURE_MIN_FILTER:
            if (t->min_filter == param) return;
            vrenBatchFlushIfPending();
            t->min_filter = param;
            break;
        case GL_TEXTURE_MAG_FILTER:
            if (t->mag_filter == param) return;
            vrenBatchFlushIfPending();
            t->mag_filter = param;
            break;
        case GL_TEXTURE_WRAP_S:
            if (t->wrap_s == param) return;
            vrenBatchFlushIfPending();
            t->wrap_s = param;
            break;
        case GL_TEXTURE_WRAP_T:
            if (t->wrap_t == param) return;
            vrenBatchFlushIfPending();
            t->wrap_t = param;
            break;
        case GL_TEXTURE_WRAP_R:
            return;
        default: return;
    }
    if (t->valid) {
        vrenTextureApplyParams(t);
    }
}

static void copyRowsToTex(uint8_t *dst, uint32_t dst_stride_bytes,
                          const uint8_t *src, uint32_t width, uint32_t height,
                          uint32_t bpp, bool rgb24_to_rgba32, uint32_t unpack_align)
{
    uint32_t src_bpp   = rgb24_to_rgba32 ? 3u : bpp;
    uint32_t src_row   = width * src_bpp;
    uint32_t src_pitch = (unpack_align > 1u) ? VREN_ALIGN_UP(src_row, unpack_align) : src_row;

    if (!rgb24_to_rgba32 && dst_stride_bytes == src_pitch) {
        vrenFastCopy(dst, src, (size_t)dst_stride_bytes * height);
        return;
    }

    uint8x16_t a16 = vdupq_n_u8(255u);
    uint8x8_t  a8  = vdup_n_u8(255u);
    for (uint32_t y = 0; y < height; ++y) {
        const uint8_t *s = src + (size_t)y * src_pitch;
        uint8_t       *d = dst + (size_t)y * dst_stride_bytes;
        if (rgb24_to_rgba32) {
            uint32_t x = 0u;
            for (; x + 16u <= width; x += 16u) {
                uint8x16x3_t rgb = vld3q_u8(s + x * 3u);
                uint8x16x4_t rgba;
                rgba.val[0] = rgb.val[0];
                rgba.val[1] = rgb.val[1];
                rgba.val[2] = rgb.val[2];
                rgba.val[3] = a16;
                vst4q_u8(d + x * 4u, rgba);
            }
            for (; x + 8u <= width; x += 8u) {
                uint8x8x3_t rgb = vld3_u8(s + x * 3u);
                uint8x8x4_t rgba;
                rgba.val[0] = rgb.val[0];
                rgba.val[1] = rgb.val[1];
                rgba.val[2] = rgb.val[2];
                rgba.val[3] = a8;
                vst4_u8(d + x * 4u, rgba);
            }
            for (; x < width; ++x) {
                d[x * 4u + 0u] = s[x * 3u + 0u];
                d[x * 4u + 1u] = s[x * 3u + 1u];
                d[x * 4u + 2u] = s[x * 3u + 2u];
                d[x * 4u + 3u] = 255u;
            }
        } else {
            vrenFastCopy(d, s, src_row);
        }
    }
}

/* Spread lower 16 bits into even bit positions (bit 0, 2, 4, ...) */
static inline uint32_t mortonSpread16(uint32_t v) {
    v = (v | (v << 8)) & 0x00FF00FFu;
    v = (v | (v << 4)) & 0x0F0F0F0Fu;
    v = (v | (v << 2)) & 0x33333333u;
    v = (v | (v << 1)) & 0x55555555u;
    return v;
}

/*
 * Copy a rectangular sub-image (sub_w x sub_h) into a PowerVR SGX543 Morton-swizzled
 * power-of-two texture (tex_w x tex_h) at offset (dst_x, dst_y).
 * SGX543 swizzle layout: Y bits on even positions (0,2,4..), X bits on odd positions (1,3,5..),
 * with remaining upper bits of the larger dimension placed linearly above 2*log2(min(W,H)).
 */
static void copyRowsToSwizzled(uint8_t *dst, uint32_t tex_w, uint32_t tex_h,
                               uint32_t dst_x, uint32_t dst_y,
                               const uint8_t *src, uint32_t sub_w, uint32_t sub_h,
                               uint32_t bpp, bool rgb24_to_rgba32, uint32_t unpack_align)
{
    uint32_t min_dim = (tex_w < tex_h) ? tex_w : tex_h;
    uint32_t mask    = min_dim - 1u;
    uint32_t k       = 0u;
    while ((1u << k) < min_dim) k++;
    uint32_t shift2  = k * 2u;

    uint32_t stack_x[512];
    uint32_t *x_lut = (sub_w <= 512u) ? stack_x : (uint32_t *)malloc(sub_w * sizeof(uint32_t));
    if (!x_lut) return;

    if (tex_w > tex_h) {
        for (uint32_t x = 0; x < sub_w; ++x) {
            uint32_t gx = dst_x + x;
            x_lut[x] = (mortonSpread16(gx & mask) << 1) | ((gx >> k) << shift2);
        }
    } else {
        for (uint32_t x = 0; x < sub_w; ++x) {
            uint32_t gx = dst_x + x;
            x_lut[x] = mortonSpread16(gx & mask) << 1;
        }
    }

    uint32_t src_bpp   = rgb24_to_rgba32 ? 3u : bpp;
    uint32_t src_row   = sub_w * src_bpp;
    uint32_t src_pitch = (unpack_align > 1u) ? VREN_ALIGN_UP(src_row, unpack_align) : src_row;

    for (uint32_t y = 0; y < sub_h; ++y) {
        uint32_t gy    = dst_y + y;
        uint32_t y_off = mortonSpread16(gy & mask) | ((tex_h > tex_w) ? ((gy >> k) << shift2) : 0u);
        const uint8_t *s = src + (size_t)y * src_pitch;

        if (rgb24_to_rgba32) {
            uint32_t *d32 = (uint32_t *)dst;
            for (uint32_t x = 0; x < sub_w; ++x) {
                uint32_t px = (uint32_t)s[x * 3 + 0]
                            | ((uint32_t)s[x * 3 + 1] << 8)
                            | ((uint32_t)s[x * 3 + 2] << 16)
                            | 0xFF000000u;
                d32[y_off | x_lut[x]] = px;
            }
        } else if (bpp == 2u) {
            uint16_t *d16 = (uint16_t *)dst;
            if (((uintptr_t)s & 1u) == 0u) {
                const uint16_t *s16 = (const uint16_t *)s;
                for (uint32_t x = 0; x < sub_w; ++x) d16[y_off | x_lut[x]] = s16[x];
            } else {
                for (uint32_t x = 0; x < sub_w; ++x) {
                    uint16_t px;
                    memcpy(&px, s + (size_t)x * 2u, 2u);
                    d16[y_off | x_lut[x]] = px;
                }
            }
        } else if (bpp == 4u) {
            uint32_t *d32 = (uint32_t *)dst;
            if (((uintptr_t)s & 3u) == 0u) {
                const uint32_t *s32 = (const uint32_t *)s;
                for (uint32_t x = 0; x < sub_w; ++x) d32[y_off | x_lut[x]] = s32[x];
            } else {
                for (uint32_t x = 0; x < sub_w; ++x) {
                    uint32_t px;
                    memcpy(&px, s + (size_t)x * 4u, 4u);
                    d32[y_off | x_lut[x]] = px;
                }
            }
        } else {
            for (uint32_t x = 0; x < sub_w; ++x) {
                dst[y_off | x_lut[x]] = s[x];
            }
        }
    }

    if (x_lut != stack_x) free(x_lut);
}

/* Fast 4x4 block Morton swizzler for 8-bit POT textures (w,h >= 4).
 * Emits 16 contiguous bytes per 4x4 tile directly to VRAM with zero staging buffer. */
static void swizzleBlock4x4_8(uint8_t *dst, const uint8_t *src, uint32_t w, uint32_t h, uint32_t src_pitch) {
    uint32_t min_dim = (w < h) ? w : h;
    uint32_t mask    = min_dim - 1u;
    uint32_t k       = 0u;
    while ((1u << k) < min_dim) k++;
    uint32_t shift2  = k * 2u;

    uint32_t bx_count = w >> 2;
    uint32_t stack_bx[256];
    uint32_t *bx_lut = (bx_count <= 256u) ? stack_bx : (uint32_t *)malloc(bx_count * sizeof(uint32_t));
    if (!bx_lut) return;

    if (w > h) {
        for (uint32_t bx = 0; bx < bx_count; ++bx) {
            uint32_t x = bx << 2;
            bx_lut[bx] = (mortonSpread16(x & mask) << 1) | ((x >> k) << shift2);
        }
    } else {
        for (uint32_t bx = 0; bx < bx_count; ++bx) {
            uint32_t x = bx << 2;
            bx_lut[bx] = mortonSpread16(x & mask) << 1;
        }
    }

    for (uint32_t y = 0; y < h; y += 4u) {
        uint32_t y_base = mortonSpread16(y & mask) | ((h > w) ? ((y >> k) << shift2) : 0u);
        const uint8_t *r0 = src + (size_t)(y + 0u) * src_pitch;
        const uint8_t *r1 = src + (size_t)(y + 1u) * src_pitch;
        const uint8_t *r2 = src + (size_t)(y + 2u) * src_pitch;
        const uint8_t *r3 = src + (size_t)(y + 3u) * src_pitch;

        for (uint32_t bx = 0; bx < bx_count; ++bx) {
            uint32_t x = bx << 2;
            uint8_t blk[16];
            blk[0]  = r0[x + 0]; blk[1]  = r1[x + 0]; blk[2]  = r0[x + 1]; blk[3]  = r1[x + 1];
            blk[4]  = r2[x + 0]; blk[5]  = r3[x + 0]; blk[6]  = r2[x + 1]; blk[7]  = r3[x + 1];
            blk[8]  = r0[x + 2]; blk[9]  = r1[x + 2]; blk[10] = r0[x + 3]; blk[11] = r1[x + 3];
            blk[12] = r2[x + 2]; blk[13] = r3[x + 2]; blk[14] = r2[x + 3]; blk[15] = r3[x + 3];
            vst1q_u8(dst + (y_base | bx_lut[bx]), vld1q_u8(blk));
        }
    }

    if (bx_lut != stack_bx) free(bx_lut);
}

/* Fast ARM NEON 4x4 block Morton swizzler for 16-bit POT textures (w,h >= 4).
 * Unaligned-source safe via vld1_u8; bursts 32 contiguous bytes per 4x4 tile directly to VRAM. */
static void swizzleBlock4x4_16(uint8_t *dst, const uint8_t *src, uint32_t w, uint32_t h, uint32_t src_pitch) {
    uint32_t min_dim = (w < h) ? w : h;
    uint32_t mask    = min_dim - 1u;
    uint32_t k       = 0u;
    while ((1u << k) < min_dim) k++;
    uint32_t shift2  = k * 2u;

    uint32_t bx_count = w >> 2;
    uint32_t stack_bx[256];
    uint32_t *bx_lut = (bx_count <= 256u) ? stack_bx : (uint32_t *)malloc(bx_count * sizeof(uint32_t));
    if (!bx_lut) return;

    if (w > h) {
        for (uint32_t bx = 0; bx < bx_count; ++bx) {
            uint32_t x = bx << 2;
            bx_lut[bx] = (mortonSpread16(x & mask) << 1) | ((x >> k) << shift2);
        }
    } else {
        for (uint32_t bx = 0; bx < bx_count; ++bx) {
            uint32_t x = bx << 2;
            bx_lut[bx] = mortonSpread16(x & mask) << 1;
        }
    }

    uint16_t *d16 = (uint16_t *)dst;
    for (uint32_t y = 0; y < h; y += 4u) {
        uint32_t y_base = mortonSpread16(y & mask) | ((h > w) ? ((y >> k) << shift2) : 0u);
        const uint8_t *r0 = src + (size_t)(y + 0u) * src_pitch;
        const uint8_t *r1 = src + (size_t)(y + 1u) * src_pitch;
        const uint8_t *r2 = src + (size_t)(y + 2u) * src_pitch;
        const uint8_t *r3 = src + (size_t)(y + 3u) * src_pitch;

        for (uint32_t bx = 0; bx < bx_count; ++bx) {
            uint32_t off = (bx << 2) * 2u;
            uint16x4_t v0 = vreinterpret_u16_u8(vld1_u8(r0 + off));
            uint16x4_t v1 = vreinterpret_u16_u8(vld1_u8(r1 + off));
            uint16x4_t v2 = vreinterpret_u16_u8(vld1_u8(r2 + off));
            uint16x4_t v3 = vreinterpret_u16_u8(vld1_u8(r3 + off));
            uint16x4x2_t z01 = vzip_u16(v0, v1);
            uint16x4x2_t z23 = vzip_u16(v2, v3);
            uint16_t *out = d16 + (y_base | bx_lut[bx]);
            vst1q_u16(out + 0, vcombine_u16(z01.val[0], z23.val[0]));
            vst1q_u16(out + 8, vcombine_u16(z01.val[1], z23.val[1]));
        }
    }

    if (bx_lut != stack_bx) free(bx_lut);
}

/* Fast ARM NEON 4x4 block Morton swizzler for 32-bit POT textures (w,h >= 4).
 * Unaligned-source safe via vld1q_u8; bursts 64-byte cache lines directly to VRAM. */
static void swizzleBlock4x4_32(uint8_t *dst, const uint8_t *src, uint32_t w, uint32_t h, uint32_t src_pitch) {
    uint32_t min_dim = (w < h) ? w : h;
    uint32_t mask    = min_dim - 1u;
    uint32_t k       = 0u;
    while ((1u << k) < min_dim) k++;
    uint32_t shift2  = k * 2u;

    uint32_t bx_count = w >> 2;
    uint32_t stack_bx[256];
    uint32_t *bx_lut = (bx_count <= 256u) ? stack_bx : (uint32_t *)malloc(bx_count * sizeof(uint32_t));
    if (!bx_lut) return;

    if (w > h) {
        for (uint32_t bx = 0; bx < bx_count; ++bx) {
            uint32_t x = bx << 2;
            bx_lut[bx] = (mortonSpread16(x & mask) << 1) | ((x >> k) << shift2);
        }
    } else {
        for (uint32_t bx = 0; bx < bx_count; ++bx) {
            uint32_t x = bx << 2;
            bx_lut[bx] = mortonSpread16(x & mask) << 1;
        }
    }

    uint32_t *d32 = (uint32_t *)dst;
    for (uint32_t y = 0; y < h; y += 4u) {
        uint32_t y_base = mortonSpread16(y & mask) | ((h > w) ? ((y >> k) << shift2) : 0u);
        const uint8_t *r0 = src + (size_t)(y + 0u) * src_pitch;
        const uint8_t *r1 = src + (size_t)(y + 1u) * src_pitch;
        const uint8_t *r2 = src + (size_t)(y + 2u) * src_pitch;
        const uint8_t *r3 = src + (size_t)(y + 3u) * src_pitch;

        for (uint32_t bx = 0; bx < bx_count; ++bx) {
            uint32_t off = (bx << 2) * 4u;
            uint32x4_t q0 = vreinterpretq_u32_u8(vld1q_u8(r0 + off));
            uint32x4_t q1 = vreinterpretq_u32_u8(vld1q_u8(r1 + off));
            uint32x4_t q2 = vreinterpretq_u32_u8(vld1q_u8(r2 + off));
            uint32x4_t q3 = vreinterpretq_u32_u8(vld1q_u8(r3 + off));
            uint32x4x2_t z01 = vzipq_u32(q0, q1);
            uint32x4x2_t z23 = vzipq_u32(q2, q3);
            uint32_t *out = d32 + (y_base | bx_lut[bx]);
            vst1q_u32(out +  0, z01.val[0]);
            vst1q_u32(out +  4, z23.val[0]);
            vst1q_u32(out +  8, z01.val[1]);
            vst1q_u32(out + 12, z23.val[1]);
        }
    }

    if (bx_lut != stack_bx) free(bx_lut);
}

static inline uint32x4_t load4Rgb24AsRgba32(const uint8_t *p) {
    uint32_t px[4];
    px[0] = (uint32_t)p[0] | ((uint32_t)p[1]  << 8) | ((uint32_t)p[2]  << 16) | 0xFF000000u;
    px[1] = (uint32_t)p[3] | ((uint32_t)p[4]  << 8) | ((uint32_t)p[5]  << 16) | 0xFF000000u;
    px[2] = (uint32_t)p[6] | ((uint32_t)p[7]  << 8) | ((uint32_t)p[8]  << 16) | 0xFF000000u;
    px[3] = (uint32_t)p[9] | ((uint32_t)p[10] << 8) | ((uint32_t)p[11] << 16) | 0xFF000000u;
    return vld1q_u32(px);
}

/* Fast ARM NEON 4x4 block Morton swizzler for RGB888 -> RGBA8888 POT textures (w,h >= 4). */
static void swizzleBlock4x4_RGB24(uint8_t *dst, const uint8_t *src, uint32_t w, uint32_t h, uint32_t src_pitch) {
    uint32_t min_dim = (w < h) ? w : h;
    uint32_t mask    = min_dim - 1u;
    uint32_t k       = 0u;
    while ((1u << k) < min_dim) k++;
    uint32_t shift2  = k * 2u;

    uint32_t bx_count = w >> 2;
    uint32_t stack_bx[256];
    uint32_t *bx_lut = (bx_count <= 256u) ? stack_bx : (uint32_t *)malloc(bx_count * sizeof(uint32_t));
    if (!bx_lut) return;

    if (w > h) {
        for (uint32_t bx = 0; bx < bx_count; ++bx) {
            uint32_t x = bx << 2;
            bx_lut[bx] = (mortonSpread16(x & mask) << 1) | ((x >> k) << shift2);
        }
    } else {
        for (uint32_t bx = 0; bx < bx_count; ++bx) {
            uint32_t x = bx << 2;
            bx_lut[bx] = mortonSpread16(x & mask) << 1;
        }
    }

    uint32_t *d32 = (uint32_t *)dst;
    for (uint32_t y = 0; y < h; y += 4u) {
        uint32_t y_base = mortonSpread16(y & mask) | ((h > w) ? ((y >> k) << shift2) : 0u);
        const uint8_t *r0 = src + (size_t)(y + 0u) * src_pitch;
        const uint8_t *r1 = src + (size_t)(y + 1u) * src_pitch;
        const uint8_t *r2 = src + (size_t)(y + 2u) * src_pitch;
        const uint8_t *r3 = src + (size_t)(y + 3u) * src_pitch;

        for (uint32_t bx = 0; bx < bx_count; ++bx) {
            uint32_t off = (bx << 2) * 3u;
            uint32x4_t q0 = load4Rgb24AsRgba32(r0 + off);
            uint32x4_t q1 = load4Rgb24AsRgba32(r1 + off);
            uint32x4_t q2 = load4Rgb24AsRgba32(r2 + off);
            uint32x4_t q3 = load4Rgb24AsRgba32(r3 + off);
            uint32x4x2_t z01 = vzipq_u32(q0, q1);
            uint32x4x2_t z23 = vzipq_u32(q2, q3);
            uint32_t *out = d32 + (y_base | bx_lut[bx]);
            vst1q_u32(out +  0, z01.val[0]);
            vst1q_u32(out +  4, z23.val[0]);
            vst1q_u32(out +  8, z01.val[1]);
            vst1q_u32(out + 12, z23.val[1]);
        }
    }

    if (bx_lut != stack_bx) free(bx_lut);
}

static void swizzlePotFullLevel(uint8_t *dst, const uint8_t *src, uint32_t w, uint32_t h,
                                uint32_t bpp, bool rgb24, uint32_t align)
{
    uint32_t src_row   = w * (rgb24 ? 3u : bpp);
    uint32_t src_pitch = (align > 1u) ? VREN_ALIGN_UP(src_row, align) : src_row;
    if (w >= 4u && h >= 4u) {
        if (rgb24)         { swizzleBlock4x4_RGB24(dst, src, w, h, src_pitch); return; }
        else if (bpp == 4u){ swizzleBlock4x4_32(dst, src, w, h, src_pitch);    return; }
        else if (bpp == 2u){ swizzleBlock4x4_16(dst, src, w, h, src_pitch);    return; }
        else if (bpp == 1u){ swizzleBlock4x4_8(dst, src, w, h, src_pitch);     return; }
    }
    uint32_t tex_bytes = w * h * bpp;
    if (tex_bytes <= 64u) {
        uint8_t tiny[64];
        copyRowsToSwizzled(tiny, w, h, 0u, 0u, src, w, h, bpp, rgb24, align);
        memcpy(dst, tiny, tex_bytes);
    } else {
        copyRowsToSwizzled(dst, w, h, 0u, 0u, src, w, h, bpp, rgb24, align);
    }
}

void glTexImage2D(GLenum target, GLint level, GLint internalformat,
                  GLsizei width, GLsizei height, GLint border,
                  GLenum format, GLenum type, const GLvoid *pixels)
{
    (void)border;
    vrenBatchFlushIfPending();
    int cube_face = cubeFaceIndex(target);
    if ((target != GL_TEXTURE_2D && cube_face < 0) || level < 0) return;
    if (width <= 0 || height <= 0 || width > 4096 || height > 4096) {
        g_vren.st.last_error = GL_INVALID_VALUE;
        return;
    }

    VrenTextureObj *t = (cube_face >= 0) ? getBoundCubeTexture() : getBoundTexture();
    if (!t) return;

    SceGxmTextureFormat gxm_fmt;
    uint32_t bpp = 4u;
    bool rgb24 = false;
    if (!resolveGlTexFormat(internalformat, format, type, &gxm_fmt, &bpp, &rgb24)) {
        vrenLog("tex: unsupported glTexImage2D format=0x%04X type=0x%04X", format, type);
        g_vren.st.last_error = GL_INVALID_ENUM;
        return;
    }

    uint32_t w = (uint32_t)width;
    uint32_t h = (uint32_t)height;

    /* Native hardware cubemap upload (sceGxmTextureInitCube, POT square faces) */
    if (cube_face >= 0) {
        if (w != h || !isPow2(w)) {
            g_vren.st.last_error = GL_INVALID_VALUE;
            return;
        }
        if (level == 0) {
            bool need_alloc = (!t->is_cube || !t->data || t->width != w || t->height != h ||
                               t->gxm_fmt != gxm_fmt || t->bpp != bpp || t->block_bytes != 0u);
            if (need_alloc) {
                uint32_t fstride = calcCubeFaceStride(w, bpp, 0u, false);
                uint32_t total   = fstride * 6u;
                if (total < 64u) total = 64u;
                if (t->data) {
                    vrenDeferredFree(t->data);
                    t->data = NULL;
                }
                void *gpu_mem = vrenAllocAligned(total, 64u, VREN_MEM_VRAM);
                if (!gpu_mem) gpu_mem = vrenAllocAligned(total, 64u, VREN_MEM_RAM);
                if (!gpu_mem) {
                    g_vren.st.last_error = GL_OUT_OF_MEMORY;
                    t->valid = false;
                    return;
                }
                memset(gpu_mem, 0, total);
                t->data              = gpu_mem;
                t->alloc_bytes       = total;
                t->cube_face_stride  = fstride;
                t->width             = w;
                t->height            = h;
                t->stride_px         = w;
                t->bpp               = bpp;
                t->block_bytes       = 0u;
                t->mip_count         = 1u;
                t->gxm_fmt           = gxm_fmt;
                t->is_fbo_target     = false;
                t->is_tiled_fbo      = false;
                t->is_linear_strided = false;
                t->is_swizzled       = true;
                t->is_cube           = true;
            }
            uint8_t *dst = (uint8_t *)t->data + (size_t)cube_face * t->cube_face_stride;
            if (pixels) {
                swizzlePotFullLevel(dst, (const uint8_t *)pixels, w, h, bpp, rgb24, (uint32_t)g_vren.st.unpack_align);
            } else {
                memset(dst, 0, w * h * bpp);
            }
            __sync_synchronize();
            int r = sceGxmTextureInitCube(&t->gxm_tex, t->data, t->gxm_fmt, t->width, t->height,
                                          (t->mip_count > 1u) ? t->mip_count : 0u);
            if (r < 0) {
                vrenLog("tex: sceGxmTextureInitCube(%ux%u fmt=0x%08X) failed: 0x%08X", w, h, gxm_fmt, r);
                g_vren.st.last_error = GL_INVALID_OPERATION;
                t->valid = false;
                return;
            }
            t->valid = true;
            g_vren.frame_tex_uploads++;
            vrenTextureApplyParams(t);
            return;
        }
        /* Cube mip level > 0 */
        if (!t->valid || !t->is_cube || t->block_bytes != 0u || t->bpp != bpp) return;
        uint32_t max_l = calcMaxMipLevels(t->width, t->height);
        if ((uint32_t)level >= max_l) return;
        uint32_t edim = t->width >> (uint32_t)level; if (edim == 0u) edim = 1u;
        if (w != edim || h != edim) return;
        if (!ensureCubeMipChainAllocated(t)) return;

        uint32_t off = calcSwizzledMipOffset(t->width, t->height, t->bpp, 0u, (uint32_t)level);
        uint8_t *dst = (uint8_t *)t->data + (size_t)cube_face * t->cube_face_stride + off;
        if (pixels) {
            swizzlePotFullLevel(dst, (const uint8_t *)pixels, w, h, bpp, rgb24, (uint32_t)g_vren.st.unpack_align);
        } else {
            memset(dst, 0, w * h * bpp);
        }
        if ((uint32_t)(level + 1) > t->mip_count) t->mip_count = (uint32_t)(level + 1);
        __sync_synchronize();
        if (sceGxmTextureInitCube(&t->gxm_tex, t->data, t->gxm_fmt, t->width, t->height, t->mip_count) < 0) {
            t->mip_count = 1u;
            sceGxmTextureInitCube(&t->gxm_tex, t->data, t->gxm_fmt, t->width, t->height, 0);
        }
        vrenTextureApplyParams(t);
        return;
    }

    /* Mipmap level > 0 upload into POT swizzled mip chain */
    if (level > 0) {
        if (!t->valid || !t->is_swizzled || t->is_fbo_target || t->block_bytes != 0u || t->bpp != bpp) {
            return;
        }
        uint32_t max_l = calcMaxMipLevels(t->width, t->height);
        if ((uint32_t)level >= max_l) return;
        uint32_t ew = t->width  >> (uint32_t)level; if (ew == 0u) ew = 1u;
        uint32_t eh = t->height >> (uint32_t)level; if (eh == 0u) eh = 1u;
        if (w != ew || h != eh) return;

        if (!ensureTextureMipChainAllocated(t)) return;

        uint32_t off = calcSwizzledMipOffset(t->width, t->height, t->bpp, 0u, (uint32_t)level);
        uint8_t *dst = (uint8_t *)t->data + off;
        if (pixels) {
            swizzlePotFullLevel(dst, (const uint8_t *)pixels, w, h, bpp, rgb24, (uint32_t)g_vren.st.unpack_align);
        } else {
            memset(dst, 0, w * h * bpp);
        }

        if ((uint32_t)(level + 1) > t->mip_count) {
            t->mip_count = (uint32_t)(level + 1);
        }
        __sync_synchronize();
        if (sceGxmTextureInitSwizzled(&t->gxm_tex, t->data, t->gxm_fmt, t->width, t->height, t->mip_count) < 0) {
            t->mip_count = 1u;
            sceGxmTextureInitSwizzled(&t->gxm_tex, t->data, t->gxm_fmt, t->width, t->height, 0);
        }
        vrenTextureApplyParams(t);
        return;
    }

    bool use_swizzle   = isPow2(w) && isPow2(h);
    uint32_t stride_px = use_swizzle ? w : VREN_ALIGN_UP(w, 8u);
    uint32_t alloc_bytes = stride_px * h * bpp;
    if (alloc_bytes < 64u) alloc_bytes = 64u;

    if (t->data) {
        vrenDeferredFree(t->data);
        t->data = NULL;
    }
    if (t->palette_data) {
        vrenDeferredFree(t->palette_data);
        t->palette_data = NULL;
    }
    t->is_paletted = false;

    /* Prefer CDRAM (VRAM) for textures; spill cleanly to GPU-mapped RAM if VRAM is full */
    void *gpu_mem = vrenAllocAligned(alloc_bytes, 64u, VREN_MEM_VRAM);
    if (!gpu_mem) {
        gpu_mem = vrenAllocAligned(alloc_bytes, 64u, VREN_MEM_RAM);
    }
    if (!gpu_mem) {
        g_vren.st.last_error = GL_OUT_OF_MEMORY;
        t->valid = false;
        return;
    }

    if (pixels) {
        if (use_swizzle) {
            swizzlePotFullLevel((uint8_t *)gpu_mem, (const uint8_t *)pixels,
                                w, h, bpp, rgb24, (uint32_t)g_vren.st.unpack_align);
        } else {
            copyRowsToTex((uint8_t *)gpu_mem, stride_px * bpp,
                          (const uint8_t *)pixels, w, h, bpp, rgb24, (uint32_t)g_vren.st.unpack_align);
        }
    } else {
        memset(gpu_mem, 0, alloc_bytes);
    }
    __sync_synchronize();

    int r = use_swizzle
          ? sceGxmTextureInitSwizzled(&t->gxm_tex, gpu_mem, gxm_fmt, w, h, 0)
          : sceGxmTextureInitLinear(&t->gxm_tex, gpu_mem, gxm_fmt, w, h, 0);
    if (r < 0) {
        vrenLog("tex: sceGxmTextureInit%s(%ux%u fmt=0x%08X) failed: 0x%08X",
                use_swizzle ? "Swizzled" : "Linear", w, h, gxm_fmt, r);
        vrenFree(gpu_mem);
        g_vren.st.last_error = GL_INVALID_OPERATION;
        t->valid = false;
        return;
    }

    t->data              = gpu_mem;
    t->alloc_bytes       = alloc_bytes;
    t->width             = w;
    t->height            = h;
    t->stride_px         = stride_px;
    t->bpp               = bpp;
    t->block_bytes       = 0u;
    t->mip_count         = 1u;
    t->gxm_fmt           = gxm_fmt;
    t->is_fbo_target     = false;
    t->is_tiled_fbo      = false;
    t->is_linear_strided = false;
    t->is_swizzled       = use_swizzle;
    t->is_cube           = false;
    t->cube_face_stride  = 0u;
    t->valid             = true;
    g_vren.frame_tex_uploads++;

    vrenFboNotifyTexChanged(g_vren.st.bound_tex[g_vren.st.active_tex_unit], false);
    vrenTextureApplyParams(t);
}

void glTexSubImage2D(GLenum target, GLint level, GLint xoffset, GLint yoffset,
                     GLsizei width, GLsizei height, GLenum format, GLenum type,
                     const GLvoid *pixels)
{
    if (target != GL_TEXTURE_2D || level != 0 || !pixels || width <= 0 || height <= 0) return;
    vrenBatchFlushIfPending();
    VrenTextureObj *t = getBoundTexture();
    if (!t || !t->valid || !t->data) return;
    if (xoffset < 0 || yoffset < 0 ||
        (uint32_t)(xoffset + width) > t->width ||
        (uint32_t)(yoffset + height) > t->height) {
        g_vren.st.last_error = GL_INVALID_VALUE;
        return;
    }

    SceGxmTextureFormat gxm_fmt;
    uint32_t bpp = 4u;
    bool rgb24 = false;
    if (!resolveGlTexFormat(GL_RGBA, format, type, &gxm_fmt, &bpp, &rgb24) || bpp != t->bpp) {
        return;
    }

    uint32_t eff_align = (uint32_t)g_vren.st.unpack_align;
    uint8_t *rb_tmp    = NULL;
    if (bpp == 4u) {
        bool tex_bgra = (t->gxm_fmt == SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ARGB ||
                         t->gxm_fmt == SCE_GXM_TEXTURE_FORMAT_X8U8U8U8_1RGB);
        bool src_bgra = (format == GL_BGRA_EXT);
        if (!rgb24 && tex_bgra != src_bgra) {
            uint32_t w = (uint32_t)width, h = (uint32_t)height;
            uint32_t src_row   = w * 4u;
            uint32_t src_pitch = (eff_align > 1u) ? VREN_ALIGN_UP(src_row, eff_align) : src_row;
            rb_tmp = (uint8_t *)malloc((size_t)w * (size_t)h * 4u);
            if (rb_tmp) {
                for (uint32_t ry = 0u; ry < h; ++ry) {
                    const uint8_t *sr = (const uint8_t *)pixels + (size_t)ry * src_pitch;
                    uint8_t       *dr = rb_tmp + (size_t)ry * w * 4u;
                    uint32_t rx = 0u;
                    for (; rx + 8u <= w; rx += 8u) {
                        uint8x8x4_t p = vld4_u8(sr + rx * 4u);
                        uint8x8_t tr  = p.val[0];
                        p.val[0]      = p.val[2];
                        p.val[2]      = tr;
                        vst4_u8(dr + rx * 4u, p);
                    }
                    for (; rx < w; ++rx) {
                        dr[rx * 4u + 0u] = sr[rx * 4u + 2u];
                        dr[rx * 4u + 1u] = sr[rx * 4u + 1u];
                        dr[rx * 4u + 2u] = sr[rx * 4u + 0u];
                        dr[rx * 4u + 3u] = sr[rx * 4u + 3u];
                    }
                }
                pixels    = rb_tmp;
                eff_align = 1u;
            }
        }
    }

    bool is_full_update = (xoffset == 0 && yoffset == 0 &&
                           (uint32_t)width == t->width && (uint32_t)height == t->height);
    bool will_demote_pot = (t->is_swizzled && !t->is_fbo_target && t->mip_count <= 1u &&
                            !rgb24 && is_full_update && (t->width & 7u) == 0u &&
                            (bpp == 2u || bpp == 4u));

    /* Protect deferred SGX543 TBDR draws from mid-frame/in-flight CPU texture overwrites */
    if (!will_demote_pot && !t->is_fbo_target && !t->is_cube && t->mip_count <= 1u && t->alloc_bytes > 0u) {
        if (t->last_used_frame != g_vren.frame_index) {
            t->cow_this_frame = 0u;
        }
        bool in_open_scene = (g_vren.in_scene && t->last_used_scene == g_vren.scene_serial);
        bool in_flight     = in_open_scene ||
                             (t->last_used_frame != 0u &&
                              (g_vren.frame_index - t->last_used_frame) < g_vren.num_buffers);
        bool want_cow = (is_full_update && in_flight && t->cow_this_frame < 8u) ||
                        (!is_full_update && in_open_scene && t->alloc_bytes <= (256u << 10) && t->cow_this_frame < 4u);
        if (want_cow) {
            uint32_t min_headroom = t->alloc_bytes * 2u + (2u << 20);
            void *new_mem = NULL;
            if (vrenMemFree(VREN_MEM_VRAM) > min_headroom) {
                new_mem = vrenAllocAligned(t->alloc_bytes, 64u, VREN_MEM_VRAM);
            }
            if (!new_mem && vrenMemFree(VREN_MEM_RAM) > min_headroom) {
                new_mem = vrenAllocAligned(t->alloc_bytes, 64u, VREN_MEM_RAM);
            }
            if (new_mem) {
                if (!is_full_update) {
                    vrenFastCopy(new_mem, t->data, t->alloc_bytes);
                }
                if (sceGxmTextureSetData(&t->gxm_tex, new_mem) == 0) {
                    vrenDeferredFree(t->data);
                    t->data            = new_mem;
                    t->cow_this_frame++;
                    t->last_used_scene = 0u;
                    invalidateCachedGxmTex(&t->gxm_tex);
                } else {
                    vrenFree(new_mem);
                }
            }
        }
    }

    if (t->is_swizzled) {
        uint32_t align = eff_align;
        /* Full-texture dynamic update on a single-level 8-px aligned POT texture: demote once to
         * linear layout into a fresh GPU buffer (defer-freeing the old swizzled buffer so in-flight
         * draws in the same frame cannot sample linear bytes as Morton-swizzled). */
        if (!t->is_fbo_target && t->mip_count <= 1u && !rgb24 && xoffset == 0 && yoffset == 0 &&
            (uint32_t)width == t->width && (uint32_t)height == t->height &&
            (t->width & 7u) == 0u && (bpp == 2u || bpp == 4u)) {
            uint32_t lin_bytes = t->width * t->height * bpp;
            if (lin_bytes < 64u) lin_bytes = 64u;
            void *new_mem = vrenAllocAligned(lin_bytes, 64u, VREN_MEM_VRAM);
            if (!new_mem) new_mem = vrenAllocAligned(lin_bytes, 64u, VREN_MEM_RAM);
            SceGxmTexture new_tex;
            if (new_mem && sceGxmTextureInitLinear(&new_tex, new_mem, t->gxm_fmt, t->width, t->height, 0) == 0) {
                copyRowsToTex((uint8_t *)new_mem, t->width * bpp, (const uint8_t *)pixels,
                              (uint32_t)width, (uint32_t)height, bpp, false, align);
                vrenDeferredFree(t->data);
                t->data              = new_mem;
                t->alloc_bytes       = lin_bytes;
                t->gxm_tex           = new_tex;
                t->is_swizzled       = false;
                t->is_linear_strided = false;
                t->stride_px         = t->width;
                vrenTextureApplyParams(t);
            } else {
                if (new_mem) vrenFree(new_mem);
                swizzlePotFullLevel((uint8_t *)t->data, (const uint8_t *)pixels, t->width, t->height, bpp, false, align);
            }
        } else if (xoffset == 0 && yoffset == 0 &&
                   (uint32_t)width == t->width && (uint32_t)height == t->height) {
            swizzlePotFullLevel((uint8_t *)t->data, (const uint8_t *)pixels, t->width, t->height, bpp, rgb24, align);
        } else {
            copyRowsToSwizzled((uint8_t *)t->data, t->width, t->height,
                               (uint32_t)xoffset, (uint32_t)yoffset,
                               (const uint8_t *)pixels, (uint32_t)width, (uint32_t)height,
                               bpp, rgb24, align);
        }
    } else if (t->is_tiled_fbo && t->bpp == 4u) {
        uint32_t align     = eff_align;
        uint32_t src_bpp   = rgb24 ? 3u : 4u;
        uint32_t src_row   = (uint32_t)width * src_bpp;
        uint32_t src_pitch = (align > 1u) ? VREN_ALIGN_UP(src_row, align) : src_row;
        uint32_t tiles_x   = t->stride_px >> 5;
        uint32_t *dst32    = (uint32_t *)t->data;
        const uint8_t *s8  = (const uint8_t *)pixels;
        for (uint32_t row = 0u; row < (uint32_t)height; ++row) {
            uint32_t dy = (uint32_t)yoffset + row;
            uint32_t ty_base = (dy >> 5) * tiles_x;
            uint32_t ly = (dy & 31u) << 5;
            const uint8_t *srow = s8 + (size_t)row * src_pitch;
            for (uint32_t col = 0u; col < (uint32_t)width; ++col) {
                uint32_t dx = (uint32_t)xoffset + col;
                uint32_t idx = ((ty_base + (dx >> 5)) << 10) | ly | (dx & 31u);
                if (rgb24) {
                    const uint8_t *p = srow + col * 3u;
                    dst32[idx] = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | 0xFF000000u;
                } else {
                    uint32_t px;
                    memcpy(&px, srow + col * 4u, 4u);
                    dst32[idx] = px;
                }
            }
        }
    } else {
        uint32_t dst_stride = t->stride_px * t->bpp;
        uint8_t *dst = (uint8_t *)t->data + (size_t)yoffset * dst_stride + (size_t)xoffset * t->bpp;
        copyRowsToTex(dst, dst_stride, (const uint8_t *)pixels,
                      (uint32_t)width, (uint32_t)height, bpp, rgb24, eff_align);
    }
    free(rb_tmp);
    __sync_synchronize();
}

static uint32_t nextPow2(uint32_t v) {
    if (v <= 1u) return 1u;
    v--;
    v |= v >> 1;
    v |= v >> 2;
    v |= v >> 4;
    v |= v >> 8;
    v |= v >> 16;
    return v + 1u;
}

/* Swizzle linear 4x4 BC1/BC2/BC3/ETC1 blocks (bw x bh) directly into SGX543 Morton order (pbw x pbh)
 * using 2x2 block NEON bursts (32B / 64B contiguous writes, zero staging allocation). */
static void swizzleBlocksBC(uint8_t *dst, uint32_t pbw, uint32_t pbh,
                            const uint8_t *src, uint32_t bw, uint32_t bh, uint32_t block_bytes)
{
    uint32_t min_dim = (pbw < pbh) ? pbw : pbh;
    uint32_t mask    = min_dim - 1u;
    uint32_t k       = 0u;
    while ((1u << k) < min_dim) k++;
    uint32_t shift2  = k * 2u;

    uint32_t stack_x[512];
    uint32_t *x_lut = (bw <= 512u) ? stack_x : (uint32_t *)malloc(bw * sizeof(uint32_t));
    if (!x_lut) return;

    if (pbw > pbh) {
        for (uint32_t bx = 0; bx < bw; ++bx) {
            x_lut[bx] = (mortonSpread16(bx & mask) << 1) | ((bx >> k) << shift2);
        }
    } else {
        for (uint32_t bx = 0; bx < bw; ++bx) {
            x_lut[bx] = mortonSpread16(bx & mask) << 1;
        }
    }

    if (block_bytes == 8u) {
        uint32_t by = 0u;
        for (; by + 2u <= bh; by += 2u) {
            uint32_t y_off0 = mortonSpread16(by & mask) | ((pbh > pbw) ? ((by >> k) << shift2) : 0u);
            const uint8_t *srow0 = src + (size_t)by * bw * 8u;
            const uint8_t *srow1 = srow0 + (size_t)bw * 8u;
            uint32_t bx = 0u;
            for (; bx + 2u <= bw; bx += 2u) {
                uint8_t *out = dst + (size_t)(y_off0 | x_lut[bx]) * 8u;
                uint8x8_t b00 = vld1_u8(srow0 + (size_t)bx * 8u);
                uint8x8_t b01 = vld1_u8(srow1 + (size_t)bx * 8u);
                uint8x8_t b10 = vld1_u8(srow0 + (size_t)(bx + 1u) * 8u);
                uint8x8_t b11 = vld1_u8(srow1 + (size_t)(bx + 1u) * 8u);
                vst1q_u8(out +  0u, vcombine_u8(b00, b01));
                vst1q_u8(out + 16u, vcombine_u8(b10, b11));
            }
            if (bx < bw) {
                uint8_t *out = dst + (size_t)(y_off0 | x_lut[bx]) * 8u;
                uint8x8_t b00 = vld1_u8(srow0 + (size_t)bx * 8u);
                uint8x8_t b01 = vld1_u8(srow1 + (size_t)bx * 8u);
                vst1q_u8(out, vcombine_u8(b00, b01));
            }
        }
        for (; by < bh; ++by) {
            uint32_t y_off = mortonSpread16(by & mask) | ((pbh > pbw) ? ((by >> k) << shift2) : 0u);
            const uint8_t *srow = src + (size_t)by * bw * 8u;
            for (uint32_t bx = 0; bx < bw; ++bx) {
                vst1_u8(dst + (size_t)(y_off | x_lut[bx]) * 8u, vld1_u8(srow + (size_t)bx * 8u));
            }
        }
    } else {
        uint32_t by = 0u;
        for (; by + 2u <= bh; by += 2u) {
            uint32_t y_off0 = mortonSpread16(by & mask) | ((pbh > pbw) ? ((by >> k) << shift2) : 0u);
            const uint8_t *srow0 = src + (size_t)by * bw * 16u;
            const uint8_t *srow1 = srow0 + (size_t)bw * 16u;
            uint32_t bx = 0u;
            for (; bx + 2u <= bw; bx += 2u) {
                uint8_t *out = dst + (size_t)(y_off0 | x_lut[bx]) * 16u;
                uint8x16_t b00 = vld1q_u8(srow0 + (size_t)bx * 16u);
                uint8x16_t b01 = vld1q_u8(srow1 + (size_t)bx * 16u);
                uint8x16_t b10 = vld1q_u8(srow0 + (size_t)(bx + 1u) * 16u);
                uint8x16_t b11 = vld1q_u8(srow1 + (size_t)(bx + 1u) * 16u);
                vst1q_u8(out +  0u, b00);
                vst1q_u8(out + 16u, b01);
                vst1q_u8(out + 32u, b10);
                vst1q_u8(out + 48u, b11);
            }
            if (bx < bw) {
                uint8_t *out = dst + (size_t)(y_off0 | x_lut[bx]) * 16u;
                vst1q_u8(out +  0u, vld1q_u8(srow0 + (size_t)bx * 16u));
                vst1q_u8(out + 16u, vld1q_u8(srow1 + (size_t)bx * 16u));
            }
        }
        for (; by < bh; ++by) {
            uint32_t y_off = mortonSpread16(by & mask) | ((pbh > pbw) ? ((by >> k) << shift2) : 0u);
            const uint8_t *srow = src + (size_t)by * bw * 16u;
            for (uint32_t bx = 0; bx < bw; ++bx) {
                vst1q_u8(dst + (size_t)(y_off | x_lut[bx]) * 16u, vld1q_u8(srow + (size_t)bx * 16u));
            }
        }
    }

    if (x_lut != stack_x) free(x_lut);
}

static uint32_t calcPvrtcLevelBytes(uint32_t w, uint32_t h, bool is_2bpp) {
    if (is_2bpp) {
        uint32_t bw = (w > 16u) ? w : 16u;
        uint32_t bh = (h > 8u)  ? h : 8u;
        return (bw * bh) >> 2;
    } else {
        uint32_t bw = (w > 8u) ? w : 8u;
        uint32_t bh = (h > 8u) ? h : 8u;
        return (bw * bh) >> 1;
    }
}

static uint32_t palEntryToAbgr32(uint32_t sub, const uint8_t *p) {
    if (sub == 0u) {
        return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | 0xFF000000u;
    }
    if (sub == 1u) {
        uint32_t v;
        memcpy(&v, p, 4u);
        return v;
    }
    uint16_t v16;
    memcpy(&v16, p, 2u);
    if (sub == 2u) {
        uint32_t r = ((v16 >> 11) & 0x1Fu); r = (r << 3) | (r >> 2);
        uint32_t g = ((v16 >>  5) & 0x3Fu); g = (g << 2) | (g >> 4);
        uint32_t b = ( v16        & 0x1Fu); b = (b << 3) | (b >> 2);
        return r | (g << 8) | (b << 16) | 0xFF000000u;
    }
    if (sub == 3u) {
        uint32_t r = ((v16 >> 12) & 0xFu) * 17u;
        uint32_t g = ((v16 >>  8) & 0xFu) * 17u;
        uint32_t b = ((v16 >>  4) & 0xFu) * 17u;
        uint32_t a = ( v16        & 0xFu) * 17u;
        return r | (g << 8) | (b << 16) | (a << 24);
    }
    uint32_t r = ((v16 >> 11) & 0x1Fu); r = (r << 3) | (r >> 2);
    uint32_t g = ((v16 >>  6) & 0x1Fu); g = (g << 3) | (g >> 2);
    uint32_t b = ((v16 >>  1) & 0x1Fu); b = (b << 3) | (b >> 2);
    uint32_t a = (v16 & 1u) ? 255u : 0u;
    return r | (g << 8) | (b << 16) | (a << 24);
}

static bool uploadPaletted8Hw(VrenTextureObj *t, uint32_t w, uint32_t h, uint32_t num_levels,
                              const uint8_t *indices, const uint32_t *palette_abgr256)
{
    if (!t || w == 0u || h == 0u || w > 4096u || h > 4096u || !palette_abgr256) return false;
    bool use_swizzle = isPow2(w) && isPow2(h);
    uint32_t max_l = use_swizzle ? calcMaxMipLevels(w, h) : 1u;
    if (num_levels < 1u) num_levels = 1u;
    if (num_levels > max_l) num_levels = max_l;

    uint32_t stride_px   = use_swizzle ? w : VREN_ALIGN_UP(w, 8u);
    uint32_t alloc_bytes = (use_swizzle && num_levels > 1u)
                         ? calcSwizzledMipChainBytes(w, h, 1u, 0u)
                         : (stride_px * h);
    if (alloc_bytes < 64u) alloc_bytes = 64u;

    void *gpu_mem = vrenAllocAligned(alloc_bytes, 64u, VREN_MEM_VRAM);
    if (!gpu_mem) gpu_mem = vrenAllocAligned(alloc_bytes, 64u, VREN_MEM_RAM);
    void *pal_mem = vrenAllocAligned(1024u, 64u, VREN_MEM_VRAM);
    if (!pal_mem) pal_mem = vrenAllocAligned(1024u, 64u, VREN_MEM_RAM);
    if (!gpu_mem || !pal_mem) {
        if (gpu_mem) vrenFree(gpu_mem);
        if (pal_mem) vrenFree(pal_mem);
        g_vren.st.last_error = GL_OUT_OF_MEMORY;
        return false;
    }

    memcpy(pal_mem, palette_abgr256, 1024u);

    if (indices) {
        if (use_swizzle) {
            const uint8_t *src = indices;
            for (uint32_t l = 0u; l < num_levels; ++l) {
                uint32_t lw  = w >> l; if (lw == 0u) lw = 1u;
                uint32_t lh  = h >> l; if (lh == 0u) lh = 1u;
                uint32_t off = calcSwizzledMipOffset(w, h, 1u, 0u, l);
                copyRowsToSwizzled((uint8_t *)gpu_mem + off, lw, lh, 0u, 0u,
                                   src, lw, lh, 1u, false, 1u);
                src += lw * lh;
            }
        } else {
            copyRowsToTex((uint8_t *)gpu_mem, stride_px, indices, w, h, 1u, false, 1u);
        }
    } else {
        memset(gpu_mem, 0, alloc_bytes);
    }
    __sync_synchronize();

    SceGxmTexture new_tex;
    uint32_t mip_arg = (use_swizzle && num_levels > 1u) ? num_levels : 0u;
    int r = use_swizzle
          ? sceGxmTextureInitSwizzled(&new_tex, gpu_mem, SCE_GXM_TEXTURE_FORMAT_P8_ABGR, w, h, mip_arg)
          : sceGxmTextureInitLinear(&new_tex, gpu_mem, SCE_GXM_TEXTURE_FORMAT_P8_ABGR, w, h, 0);
    if (r < 0 || sceGxmTextureSetPalette(&new_tex, pal_mem) < 0) {
        vrenFree(gpu_mem);
        vrenFree(pal_mem);
        g_vren.st.last_error = GL_INVALID_OPERATION;
        return false;
    }

    if (t->data)         vrenDeferredFree(t->data);
    if (t->palette_data) vrenDeferredFree(t->palette_data);

    t->gxm_tex           = new_tex;
    t->data              = gpu_mem;
    t->palette_data      = pal_mem;
    t->alloc_bytes       = alloc_bytes;
    t->width             = w;
    t->height            = h;
    t->stride_px         = stride_px;
    t->bpp               = 1u;
    t->block_bytes       = 0u;
    t->mip_count         = num_levels;
    t->gxm_fmt           = SCE_GXM_TEXTURE_FORMAT_P8_ABGR;
    t->is_fbo_target     = false;
    t->is_tiled_fbo      = false;
    t->is_linear_strided = false;
    t->is_swizzled       = use_swizzle;
    t->is_cube           = false;
    t->is_paletted       = true;
    t->cube_face_stride  = 0u;
    t->valid             = true;
    vrenTextureApplyParams(t);
    invalidateCachedGxmTex(&t->gxm_tex);
    return true;
}

static bool uploadPalettedCompressedTex(GLenum internalformat, GLint level,
                                        uint32_t w, uint32_t h,
                                        uint32_t imageSize, const uint8_t *data)
{
    if (level > 0 || level < -12) {
        g_vren.st.last_error = GL_INVALID_VALUE;
        return true;
    }
    bool is_8bit = (internalformat >= GL_PALETTE8_RGB8_OES);
    uint32_t idx_bits = is_8bit ? 8u : 4u;
    uint32_t pal_entries = is_8bit ? 256u : 16u;
    uint32_t sub = (uint32_t)(internalformat - (is_8bit ? GL_PALETTE8_RGB8_OES : GL_PALETTE4_RGB8_OES));

    uint32_t entry_bytes = 2u;
    GLenum out_fmt  = GL_RGBA;
    GLenum out_type = GL_UNSIGNED_BYTE;
    uint32_t out_bpp = 4u;
    switch (sub) {
        case 0: entry_bytes = 3u; out_fmt = GL_RGBA; out_type = GL_UNSIGNED_BYTE;          out_bpp = 4u; break;
        case 1: entry_bytes = 4u; out_fmt = GL_RGBA; out_type = GL_UNSIGNED_BYTE;          out_bpp = 4u; break;
        case 2: entry_bytes = 2u; out_fmt = GL_RGB;  out_type = GL_UNSIGNED_SHORT_5_6_5;   out_bpp = 2u; break;
        case 3: entry_bytes = 2u; out_fmt = GL_RGBA; out_type = GL_UNSIGNED_SHORT_4_4_4_4; out_bpp = 2u; break;
        case 4: entry_bytes = 2u; out_fmt = GL_RGBA; out_type = GL_UNSIGNED_SHORT_5_5_5_1; out_bpp = 2u; break;
        default:
            g_vren.st.last_error = GL_INVALID_ENUM;
            return true;
    }

    uint32_t num_levels = (uint32_t)(1 - level);
    uint32_t pal_bytes  = pal_entries * entry_bytes;
    uint32_t need = pal_bytes;
    for (uint32_t l = 0u; l < num_levels; ++l) {
        uint32_t lw = w >> l; if (lw == 0u) lw = 1u;
        uint32_t lh = h >> l; if (lh == 0u) lh = 1u;
        uint32_t px = lw * lh;
        need += is_8bit ? px : ((px + 1u) >> 1);
    }
    if (!data || imageSize < need) {
        g_vren.st.last_error = GL_INVALID_VALUE;
        return true;
    }

    /* Native SGX543 hardware P8_ABGR path (1 bpp + 1 KiB palette -> 75% VRAM savings) */
    if (is_8bit) {
        VrenTextureObj *t = getBoundTexture();
        if (!t) return true;
        uint32_t pal_abgr[256];
        for (uint32_t i = 0u; i < 256u; ++i) {
            pal_abgr[i] = palEntryToAbgr32(sub, data + i * entry_bytes);
        }
        if (uploadPaletted8Hw(t, w, h, num_levels, data + pal_bytes, pal_abgr)) {
            return true;
        }
    }

    uint32_t lut32[256];
    uint16_t lut16[256];
    if (out_bpp == 4u) {
        if (entry_bytes == 3u) {
            for (uint32_t i = 0u; i < pal_entries; ++i) {
                const uint8_t *p = data + i * 3u;
                lut32[i] = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | 0xFF000000u;
            }
        } else {
            memcpy(lut32, data, pal_entries * 4u);
        }
    } else {
        memcpy(lut16, data, pal_entries * 2u);
    }

    uint8_t *decoded = (uint8_t *)malloc((size_t)w * (size_t)h * out_bpp);
    if (!decoded) {
        g_vren.st.last_error = GL_OUT_OF_MEMORY;
        return true;
    }

    GLint saved_unpack = g_vren.st.unpack_align;
    g_vren.st.unpack_align = 1;

    const uint8_t *src = data + pal_bytes;
    for (uint32_t l = 0u; l < num_levels; ++l) {
        uint32_t lw = w >> l; if (lw == 0u) lw = 1u;
        uint32_t lh = h >> l; if (lh == 0u) lh = 1u;
        uint32_t px = lw * lh;
        if (out_bpp == 4u) {
            uint32_t *d32 = (uint32_t *)decoded;
            if (idx_bits == 8u) {
                for (uint32_t i = 0u; i < px; ++i) d32[i] = lut32[src[i]];
                src += px;
            } else {
                for (uint32_t i = 0u; i < px; ++i) {
                    uint8_t b = src[i >> 1];
                    uint32_t idx = (i & 1u) ? (b & 0x0Fu) : ((b >> 4) & 0x0Fu);
                    d32[i] = lut32[idx];
                }
                src += (px + 1u) >> 1;
            }
        } else {
            uint16_t *d16 = (uint16_t *)decoded;
            if (idx_bits == 8u) {
                for (uint32_t i = 0u; i < px; ++i) d16[i] = lut16[src[i]];
                src += px;
            } else {
                for (uint32_t i = 0u; i < px; ++i) {
                    uint8_t b = src[i >> 1];
                    uint32_t idx = (i & 1u) ? (b & 0x0Fu) : ((b >> 4) & 0x0Fu);
                    d16[i] = lut16[idx];
                }
                src += (px + 1u) >> 1;
            }
        }
        glTexImage2D(GL_TEXTURE_2D, (GLint)l, (GLint)out_fmt, (GLsizei)lw, (GLsizei)lh, 0, out_fmt, out_type, decoded);
    }

    g_vren.st.unpack_align = saved_unpack;
    free(decoded);
    return true;
}

void glCompressedTexImage2D(GLenum target, GLint level, GLenum internalformat,
                            GLsizei width, GLsizei height, GLint border,
                            GLsizei imageSize, const GLvoid *data)
{
    (void)border;
    vrenBatchFlushIfPending();
    int cube_face = cubeFaceIndex(target);
    if (target != GL_TEXTURE_2D && cube_face < 0) return;
    if (width <= 0 || height <= 0 || width > 4096 || height > 4096 || imageSize < 0) {
        g_vren.st.last_error = GL_INVALID_VALUE;
        return;
    }

    /* OES_compressed_paletted_texture (PALETTE4 / PALETTE8; level <= 0 encodes mip count) */
    if (internalformat >= GL_PALETTE4_RGB8_OES && internalformat <= GL_PALETTE8_RGB5_A1_OES) {
        if (target != GL_TEXTURE_2D) {
            g_vren.st.last_error = GL_INVALID_ENUM;
            return;
        }
        uploadPalettedCompressedTex(internalformat, level, (uint32_t)width, (uint32_t)height,
                                    (uint32_t)imageSize, (const uint8_t *)data);
        return;
    }

    if (level < 0) {
        g_vren.st.last_error = GL_INVALID_VALUE;
        return;
    }

    VrenTextureObj *t = (cube_face >= 0) ? getBoundCubeTexture() : getBoundTexture();
    if (!t) return;

    /* Native SGX543 hardware PVRTC 2bpp / 4bpp path (data is already Morton-interleaved by spec) */
    if (internalformat >= GL_COMPRESSED_RGB_PVRTC_4BPPV1_IMG &&
        internalformat <= GL_COMPRESSED_RGBA_PVRTC_2BPPV1_IMG) {
        if (target != GL_TEXTURE_2D) {
            g_vren.st.last_error = GL_INVALID_ENUM;
            return;
        }
        uint32_t w = (uint32_t)width;
        uint32_t h = (uint32_t)height;
        bool is_2bpp = (internalformat == GL_COMPRESSED_RGB_PVRTC_2BPPV1_IMG ||
                        internalformat == GL_COMPRESSED_RGBA_PVRTC_2BPPV1_IMG);
        SceGxmTextureFormat pvrt_fmt;
        switch (internalformat) {
            case GL_COMPRESSED_RGB_PVRTC_4BPPV1_IMG:  pvrt_fmt = SCE_GXM_TEXTURE_FORMAT_PVRT4BPP_1BGR; break;
            case GL_COMPRESSED_RGBA_PVRTC_4BPPV1_IMG: pvrt_fmt = SCE_GXM_TEXTURE_FORMAT_PVRT4BPP_ABGR; break;
            case GL_COMPRESSED_RGB_PVRTC_2BPPV1_IMG:  pvrt_fmt = SCE_GXM_TEXTURE_FORMAT_PVRT2BPP_1BGR; break;
            default:                                  pvrt_fmt = SCE_GXM_TEXTURE_FORMAT_PVRT2BPP_ABGR; break;
        }
        if (!isPow2(w) || !isPow2(h)) {
            g_vren.st.last_error = GL_INVALID_VALUE;
            return;
        }
        uint32_t lvl_bytes = calcPvrtcLevelBytes(w, h, is_2bpp);
        if (data && (uint32_t)imageSize < lvl_bytes) {
            g_vren.st.last_error = GL_INVALID_VALUE;
            return;
        }

        if (level == 0) {
            uint32_t alloc_bytes = (lvl_bytes < 64u) ? 64u : lvl_bytes;
            if (t->data) {
                vrenDeferredFree(t->data);
                t->data = NULL;
            }
            void *gpu_mem = vrenAllocAligned(alloc_bytes, 64u, VREN_MEM_VRAM);
            if (!gpu_mem) gpu_mem = vrenAllocAligned(alloc_bytes, 64u, VREN_MEM_RAM);
            if (!gpu_mem) {
                g_vren.st.last_error = GL_OUT_OF_MEMORY;
                t->valid = false;
                return;
            }
            if (data) memcpy(gpu_mem, data, lvl_bytes);
            else      memset(gpu_mem, 0, alloc_bytes);
            __sync_synchronize();

            int r = sceGxmTextureInitSwizzled(&t->gxm_tex, gpu_mem, pvrt_fmt, w, h, 0);
            if (r < 0) {
                vrenLog("tex: PVRTC sceGxmTextureInitSwizzled(%ux%u fmt=0x%08X) failed: 0x%08X", w, h, pvrt_fmt, r);
                vrenFree(gpu_mem);
                g_vren.st.last_error = GL_INVALID_OPERATION;
                t->valid = false;
                return;
            }
            t->data              = gpu_mem;
            t->alloc_bytes       = alloc_bytes;
            t->width             = w;
            t->height            = h;
            t->stride_px         = w;
            t->bpp               = 0u;
            t->block_bytes       = 0u;
            t->mip_count         = 1u;
            t->gxm_fmt           = pvrt_fmt;
            t->is_fbo_target     = false;
            t->is_tiled_fbo      = false;
            t->is_linear_strided = false;
            t->is_swizzled       = true;
            t->is_cube           = false;
            t->cube_face_stride  = 0u;
            t->valid             = true;
            g_vren.frame_tex_uploads++;
            vrenFboNotifyTexChanged(g_vren.st.bound_tex[g_vren.st.active_tex_unit], false);
            vrenTextureApplyParams(t);
            return;
        }

        /* PVRTC mipmap level > 0 upload */
        if (!t->valid || !t->is_swizzled || t->gxm_fmt != pvrt_fmt) return;
        uint32_t max_l = calcMaxMipLevels(t->width, t->height);
        if ((uint32_t)level >= max_l) return;
        uint32_t ew = t->width  >> (uint32_t)level; if (ew == 0u) ew = 1u;
        uint32_t eh = t->height >> (uint32_t)level; if (eh == 0u) eh = 1u;
        if (w != ew || h != eh) return;

        uint32_t total = 0u, dst_off = 0u;
        for (uint32_t l = 0u; l < max_l; ++l) {
            if (l == (uint32_t)level) dst_off = total;
            uint32_t lw = t->width  >> l; if (lw == 0u) lw = 1u;
            uint32_t lh = t->height >> l; if (lh == 0u) lh = 1u;
            total += calcPvrtcLevelBytes(lw, lh, is_2bpp);
        }
        if (t->alloc_bytes < total) {
            void *new_mem = vrenAllocAligned(total, 64u, VREN_MEM_VRAM);
            if (!new_mem) new_mem = vrenAllocAligned(total, 64u, VREN_MEM_RAM);
            if (!new_mem) return;
            uint32_t lv0_sz = calcPvrtcLevelBytes(t->width, t->height, is_2bpp);
            memcpy(new_mem, t->data, lv0_sz);
            if (total > lv0_sz) memset((uint8_t *)new_mem + lv0_sz, 0, total - lv0_sz);
            vrenDeferredFree(t->data);
            t->data        = new_mem;
            t->alloc_bytes = total;
        }
        if (data) memcpy((uint8_t *)t->data + dst_off, data, lvl_bytes);
        else      memset((uint8_t *)t->data + dst_off, 0, lvl_bytes);
        if ((uint32_t)(level + 1) > t->mip_count) t->mip_count = (uint32_t)(level + 1);
        __sync_synchronize();
        if (sceGxmTextureInitSwizzled(&t->gxm_tex, t->data, t->gxm_fmt, t->width, t->height, t->mip_count) < 0) {
            t->mip_count = 1u;
            sceGxmTextureInitSwizzled(&t->gxm_tex, t->data, t->gxm_fmt, t->width, t->height, 0);
        }
        vrenTextureApplyParams(t);
        return;
    }

    SceGxmTextureFormat gxm_fmt;
    uint32_t block_bytes = 0u;
    switch (internalformat) {
        case GL_COMPRESSED_RGB_S3TC_DXT1_EXT:
            gxm_fmt     = SCE_GXM_TEXTURE_FORMAT_UBC1_1BGR;
            block_bytes = 8u;
            break;
        case GL_COMPRESSED_RGBA_S3TC_DXT1_EXT:
            gxm_fmt     = SCE_GXM_TEXTURE_FORMAT_UBC1_ABGR;
            block_bytes = 8u;
            break;
        case GL_COMPRESSED_RGBA_S3TC_DXT3_EXT:
            gxm_fmt     = SCE_GXM_TEXTURE_FORMAT_UBC2_ABGR;
            block_bytes = 16u;
            break;
        case GL_COMPRESSED_RGBA_S3TC_DXT5_EXT:
            gxm_fmt     = SCE_GXM_TEXTURE_FORMAT_UBC3_ABGR;
            block_bytes = 16u;
            break;
        case GL_ETC1_RGB8_OES:
            gxm_fmt     = SCE_GXM_TEXTURE_FORMAT_ETC1_1BGR;
            block_bytes = 8u;
            break;
        default:
            vrenLog("tex: unsupported glCompressedTexImage2D internalformat=0x%04X", internalformat);
            g_vren.st.last_error = GL_INVALID_ENUM;
            return;
    }

    uint32_t w  = (uint32_t)width;
    uint32_t h  = (uint32_t)height;
    uint32_t bw = (w + 3u) >> 2; if (bw == 0u) bw = 1u;
    uint32_t bh = (h + 3u) >> 2; if (bh == 0u) bh = 1u;
    uint32_t min_src_bytes = bw * bh * block_bytes;
    if (data && (uint32_t)imageSize < min_src_bytes) {
        g_vren.st.last_error = GL_INVALID_VALUE;
        return;
    }

    /* Native hardware compressed cubemap upload (POT square BC1/BC2/BC3 faces) */
    if (cube_face >= 0) {
        if (w != h || !isPow2(w)) {
            g_vren.st.last_error = GL_INVALID_VALUE;
            return;
        }
        if (level == 0) {
            bool need_alloc = (!t->is_cube || !t->data || t->width != w || t->height != h ||
                               t->gxm_fmt != gxm_fmt || t->block_bytes != block_bytes);
            if (need_alloc) {
                uint32_t fstride = calcCubeFaceStride(w, 0u, block_bytes, false);
                uint32_t total   = fstride * 6u;
                if (total < 64u) total = 64u;
                if (t->data) {
                    vrenDeferredFree(t->data);
                    t->data = NULL;
                }
                void *gpu_mem = vrenAllocAligned(total, 64u, VREN_MEM_VRAM);
                if (!gpu_mem) gpu_mem = vrenAllocAligned(total, 64u, VREN_MEM_RAM);
                if (!gpu_mem) {
                    g_vren.st.last_error = GL_OUT_OF_MEMORY;
                    t->valid = false;
                    return;
                }
                memset(gpu_mem, 0, total);
                t->data              = gpu_mem;
                t->alloc_bytes       = total;
                t->cube_face_stride  = fstride;
                t->width             = w;
                t->height            = h;
                t->stride_px         = bw * 4u;
                t->bpp               = 0u;
                t->block_bytes       = block_bytes;
                t->mip_count         = 1u;
                t->gxm_fmt           = gxm_fmt;
                t->is_fbo_target     = false;
                t->is_tiled_fbo      = false;
                t->is_linear_strided = false;
                t->is_swizzled       = true;
                t->is_cube           = true;
            }
            uint8_t *dst = (uint8_t *)t->data + (size_t)cube_face * t->cube_face_stride;
            if (data) {
                if (bw == 1u && bh == 1u) memcpy(dst, data, block_bytes);
                else swizzleBlocksBC(dst, bw, bh, (const uint8_t *)data, bw, bh, block_bytes);
            } else {
                memset(dst, 0, min_src_bytes);
            }
            __sync_synchronize();
            int r = sceGxmTextureInitCube(&t->gxm_tex, t->data, t->gxm_fmt, t->width, t->height,
                                          (t->mip_count > 1u) ? t->mip_count : 0u);
            if (r < 0) {
                vrenLog("tex: compressed sceGxmTextureInitCube(%ux%u fmt=0x%08X) failed: 0x%08X", w, h, gxm_fmt, r);
                g_vren.st.last_error = GL_INVALID_OPERATION;
                t->valid = false;
                return;
            }
            t->valid = true;
            g_vren.frame_tex_uploads++;
            vrenTextureApplyParams(t);
            return;
        }
        /* Compressed cube mip level > 0 */
        if (!t->valid || !t->is_cube || t->block_bytes != block_bytes) return;
        uint32_t max_l = calcMaxMipLevels(t->width, t->height);
        if ((uint32_t)level >= max_l) return;
        uint32_t edim = t->width >> (uint32_t)level; if (edim == 0u) edim = 1u;
        if (w != edim || h != edim) return;
        if (!ensureCubeMipChainAllocated(t)) return;

        uint32_t off = calcSwizzledMipOffset(t->width, t->height, 0u, block_bytes, (uint32_t)level);
        uint8_t *dst = (uint8_t *)t->data + (size_t)cube_face * t->cube_face_stride + off;
        if (data) {
            if (bw == 1u && bh == 1u) memcpy(dst, data, block_bytes);
            else swizzleBlocksBC(dst, bw, bh, (const uint8_t *)data, bw, bh, block_bytes);
        } else {
            memset(dst, 0, min_src_bytes);
        }
        if ((uint32_t)(level + 1) > t->mip_count) t->mip_count = (uint32_t)(level + 1);
        __sync_synchronize();
        if (sceGxmTextureInitCube(&t->gxm_tex, t->data, t->gxm_fmt, t->width, t->height, t->mip_count) < 0) {
            t->mip_count = 1u;
            sceGxmTextureInitCube(&t->gxm_tex, t->data, t->gxm_fmt, t->width, t->height, 0);
        }
        vrenTextureApplyParams(t);
        return;
    }

    /* Mipmap level > 0 upload into POT swizzled BC1/BC2/BC3 mip chain */
    if (level > 0) {
        if (!t->valid || !t->is_swizzled || t->is_fbo_target || t->block_bytes != block_bytes) {
            return;
        }
        uint32_t max_l = calcMaxMipLevels(t->width, t->height);
        if ((uint32_t)level >= max_l) return;
        uint32_t ew = t->width  >> (uint32_t)level; if (ew == 0u) ew = 1u;
        uint32_t eh = t->height >> (uint32_t)level; if (eh == 0u) eh = 1u;
        if (w != ew || h != eh) return;

        if (!ensureTextureMipChainAllocated(t)) return;

        uint32_t off = calcSwizzledMipOffset(t->width, t->height, 0u, block_bytes, (uint32_t)level);
        uint8_t *dst = (uint8_t *)t->data + off;
        if (data) {
            if (bw == 1u && bh == 1u) {
                memcpy(dst, data, block_bytes);
            } else {
                swizzleBlocksBC(dst, bw, bh, (const uint8_t *)data, bw, bh, block_bytes);
            }
        } else {
            memset(dst, 0, min_src_bytes);
        }

        if ((uint32_t)(level + 1) > t->mip_count) {
            t->mip_count = (uint32_t)(level + 1);
        }
        __sync_synchronize();
        if (sceGxmTextureInitSwizzled(&t->gxm_tex, t->data, t->gxm_fmt, t->width, t->height, t->mip_count) < 0) {
            t->mip_count = 1u;
            sceGxmTextureInitSwizzled(&t->gxm_tex, t->data, t->gxm_fmt, t->width, t->height, 0);
        }
        vrenTextureApplyParams(t);
        return;
    }

    bool pot = isPow2(w) && isPow2(h) && w >= 4u && h >= 4u;
    uint32_t pbw = pot ? bw : nextPow2(bw);
    uint32_t pbh = pot ? bh : nextPow2(bh);
    uint32_t alloc_bytes = pbw * pbh * block_bytes;
    if (alloc_bytes < 64u) alloc_bytes = 64u;

    if (t->data) {
        vrenDeferredFree(t->data);
        t->data = NULL;
    }
    if (t->palette_data) {
        vrenDeferredFree(t->palette_data);
        t->palette_data = NULL;
    }
    t->is_paletted = false;

    void *gpu_mem = vrenAllocAligned(alloc_bytes, 64u, VREN_MEM_VRAM);
    if (!gpu_mem) {
        gpu_mem = vrenAllocAligned(alloc_bytes, 64u, VREN_MEM_RAM);
    }
    if (!gpu_mem) {
        g_vren.st.last_error = GL_OUT_OF_MEMORY;
        t->valid = false;
        return;
    }

    if (data) {
        if (!pot) memset(gpu_mem, 0, alloc_bytes);
        swizzleBlocksBC((uint8_t *)gpu_mem, pbw, pbh, (const uint8_t *)data, bw, bh, block_bytes);
    } else {
        memset(gpu_mem, 0, alloc_bytes);
    }
    __sync_synchronize();

    int r = pot
          ? sceGxmTextureInitSwizzled(&t->gxm_tex, gpu_mem, gxm_fmt, w, h, 0)
          : sceGxmTextureInitSwizzledArbitrary(&t->gxm_tex, gpu_mem, gxm_fmt, w, h, 0);
    if (r < 0) {
        vrenLog("tex: compressed sceGxmTextureInit%s(%ux%u fmt=0x%08X) failed: 0x%08X",
                pot ? "Swizzled" : "SwizzledArbitrary", w, h, gxm_fmt, r);
        vrenFree(gpu_mem);
        g_vren.st.last_error = GL_INVALID_OPERATION;
        t->valid = false;
        return;
    }

    t->data              = gpu_mem;
    t->alloc_bytes       = alloc_bytes;
    t->width             = w;
    t->height            = h;
    t->stride_px         = pbw * 4u;
    t->bpp               = 0u;
    t->block_bytes       = block_bytes;
    t->mip_count         = 1u;
    t->gxm_fmt           = gxm_fmt;
    t->is_fbo_target     = false;
    t->is_tiled_fbo      = false;
    t->is_linear_strided = false;
    t->is_swizzled       = pot; /* Only POT swizzled textures support REPEAT/MIRROR on SGX543 */
    t->is_cube           = false;
    t->cube_face_stride  = 0u;
    t->valid             = true;
    g_vren.frame_tex_uploads++;

    vrenFboNotifyTexChanged(g_vren.st.bound_tex[g_vren.st.active_tex_unit], false);
    vrenTextureApplyParams(t);
}

/* Deswizzle a POT swizzled texture level (w x h) into a linear staging buffer */
static void deswizzleLevel(uint8_t *dst_lin, const uint8_t *src_swiz, uint32_t w, uint32_t h, uint32_t bpp) {
    uint32_t min_dim = (w < h) ? w : h;
    uint32_t mask    = min_dim - 1u;
    uint32_t k       = 0u;
    while ((1u << k) < min_dim) k++;
    uint32_t shift2  = k * 2u;

    uint32_t stack_x[512];
    uint32_t *x_lut = (w <= 512u) ? stack_x : (uint32_t *)malloc(w * sizeof(uint32_t));
    if (!x_lut) return;

    if (w > h) {
        for (uint32_t x = 0u; x < w; ++x)
            x_lut[x] = (mortonSpread16(x & mask) << 1) | ((x >> k) << shift2);
    } else {
        for (uint32_t x = 0u; x < w; ++x)
            x_lut[x] = mortonSpread16(x & mask) << 1;
    }

    for (uint32_t y = 0u; y < h; ++y) {
        uint32_t y_off = mortonSpread16(y & mask) | ((h > w) ? ((y >> k) << shift2) : 0u);
        if (bpp == 4u) {
            const uint32_t *s32 = (const uint32_t *)src_swiz;
            uint32_t       *d32 = (uint32_t *)(dst_lin + (size_t)y * w * 4u);
            for (uint32_t x = 0u; x < w; ++x) d32[x] = s32[y_off | x_lut[x]];
        } else if (bpp == 2u) {
            const uint16_t *s16 = (const uint16_t *)src_swiz;
            uint16_t       *d16 = (uint16_t *)(dst_lin + (size_t)y * w * 2u);
            for (uint32_t x = 0u; x < w; ++x) d16[x] = s16[y_off | x_lut[x]];
        } else {
            uint8_t *d8 = dst_lin + (size_t)y * w;
            for (uint32_t x = 0u; x < w; ++x) d8[x] = src_swiz[y_off | x_lut[x]];
        }
    }
    if (x_lut != stack_x) free(x_lut);
}

/* 2x2 box-filter downsample from (sw x sh) linear buffer to (dw x dh) linear buffer */
static void downsample2x2(uint8_t *dst, const uint8_t *src, uint32_t sw, uint32_t sh,
                          uint32_t dw, uint32_t dh, uint32_t bpp, SceGxmTextureFormat fmt)
{
    for (uint32_t y = 0u; y < dh; ++y) {
        uint32_t sy0 = (y * 2u < sh) ? (y * 2u) : (sh - 1u);
        uint32_t sy1 = (sy0 + 1u < sh) ? (sy0 + 1u) : sy0;
        for (uint32_t x = 0u; x < dw; ++x) {
            uint32_t sx0 = (x * 2u < sw) ? (x * 2u) : (sw - 1u);
            uint32_t sx1 = (sx0 + 1u < sw) ? (sx0 + 1u) : sx0;
            if (bpp == 4u) {
                const uint8_t *p00 = src + ((size_t)sy0 * sw + sx0) * 4u;
                const uint8_t *p10 = src + ((size_t)sy0 * sw + sx1) * 4u;
                const uint8_t *p01 = src + ((size_t)sy1 * sw + sx0) * 4u;
                const uint8_t *p11 = src + ((size_t)sy1 * sw + sx1) * 4u;
                uint8_t *o = dst + ((size_t)y * dw + x) * 4u;
                o[0] = (uint8_t)((p00[0] + p10[0] + p01[0] + p11[0] + 2u) >> 2);
                o[1] = (uint8_t)((p00[1] + p10[1] + p01[1] + p11[1] + 2u) >> 2);
                o[2] = (uint8_t)((p00[2] + p10[2] + p01[2] + p11[2] + 2u) >> 2);
                o[3] = (uint8_t)((p00[3] + p10[3] + p01[3] + p11[3] + 2u) >> 2);
            } else if (bpp == 2u) {
                const uint16_t *s16 = (const uint16_t *)src;
                uint16_t c00 = s16[(size_t)sy0 * sw + sx0];
                uint16_t c10 = s16[(size_t)sy0 * sw + sx1];
                uint16_t c01 = s16[(size_t)sy1 * sw + sx0];
                uint16_t c11 = s16[(size_t)sy1 * sw + sx1];
                uint16_t out16 = 0u;
                if (fmt == SCE_GXM_TEXTURE_FORMAT_U5U6U5_RGB) {
                    uint32_t r = (((c00 >> 11) & 31u) + ((c10 >> 11) & 31u) + ((c01 >> 11) & 31u) + ((c11 >> 11) & 31u) + 2u) >> 2;
                    uint32_t g = (((c00 >>  5) & 63u) + ((c10 >>  5) & 63u) + ((c01 >>  5) & 63u) + ((c11 >>  5) & 63u) + 2u) >> 2;
                    uint32_t b = (( c00        & 31u) + ( c10        & 31u) + ( c01        & 31u) + ( c11        & 31u) + 2u) >> 2;
                    out16 = (uint16_t)((r << 11) | (g << 5) | b);
                } else if (fmt == SCE_GXM_TEXTURE_FORMAT_U4U4U4U4_RGBA ||
                           fmt == SCE_GXM_TEXTURE_FORMAT_U4U4U4U4_ARGB) {
                    uint32_t a = (((c00 >> 12) & 15u) + ((c10 >> 12) & 15u) + ((c01 >> 12) & 15u) + ((c11 >> 12) & 15u) + 2u) >> 2;
                    uint32_t b = (((c00 >>  8) & 15u) + ((c10 >>  8) & 15u) + ((c01 >>  8) & 15u) + ((c11 >>  8) & 15u) + 2u) >> 2;
                    uint32_t g = (((c00 >>  4) & 15u) + ((c10 >>  4) & 15u) + ((c01 >>  4) & 15u) + ((c11 >>  4) & 15u) + 2u) >> 2;
                    uint32_t r = (( c00        & 15u) + ( c10        & 15u) + ( c01        & 15u) + ( c11        & 15u) + 2u) >> 2;
                    out16 = (uint16_t)((a << 12) | (b << 8) | (g << 4) | r);
                } else if (fmt == SCE_GXM_TEXTURE_FORMAT_U1U5U5U5_ARGB) {
                    uint32_t a = ((((c00 >> 15) & 1u) + ((c10 >> 15) & 1u) + ((c01 >> 15) & 1u) + ((c11 >> 15) & 1u)) >= 2u) ? 1u : 0u;
                    uint32_t r = (((c00 >> 10) & 31u) + ((c10 >> 10) & 31u) + ((c01 >> 10) & 31u) + ((c11 >> 10) & 31u) + 2u) >> 2;
                    uint32_t g = (((c00 >>  5) & 31u) + ((c10 >>  5) & 31u) + ((c01 >>  5) & 31u) + ((c11 >>  5) & 31u) + 2u) >> 2;
                    uint32_t b = (( c00        & 31u) + ( c10        & 31u) + ( c01        & 31u) + ( c11        & 31u) + 2u) >> 2;
                    out16 = (uint16_t)((a << 15) | (r << 10) | (g << 5) | b);
                } else if (fmt == SCE_GXM_TEXTURE_FORMAT_U8U8_GRRR) {
                    uint32_t l = ((c00 & 0xFFu) + (c10 & 0xFFu) + (c01 & 0xFFu) + (c11 & 0xFFu) + 2u) >> 2;
                    uint32_t a = (((c00 >> 8) & 0xFFu) + ((c10 >> 8) & 0xFFu) + ((c01 >> 8) & 0xFFu) + ((c11 >> 8) & 0xFFu) + 2u) >> 2;
                    out16 = (uint16_t)(l | (a << 8));
                } else { /* U5U5U5U1_RGBA */
                    uint32_t r = (((c00 >> 11) & 31u) + ((c10 >> 11) & 31u) + ((c01 >> 11) & 31u) + ((c11 >> 11) & 31u) + 2u) >> 2;
                    uint32_t g = (((c00 >>  6) & 31u) + ((c10 >>  6) & 31u) + ((c01 >>  6) & 31u) + ((c11 >>  6) & 31u) + 2u) >> 2;
                    uint32_t b = (((c00 >>  1) & 31u) + ((c10 >>  1) & 31u) + ((c01 >>  1) & 31u) + ((c11 >>  1) & 31u) + 2u) >> 2;
                    uint32_t a = (((c00 & 1u) + (c10 & 1u) + (c01 & 1u) + (c11 & 1u)) >= 2u) ? 1u : 0u;
                    out16 = (uint16_t)((r << 11) | (g << 6) | (b << 1) | a);
                }
                ((uint16_t *)dst)[(size_t)y * dw + x] = out16;
            } else {
                uint32_t v = src[(size_t)sy0 * sw + sx0] + src[(size_t)sy0 * sw + sx1]
                           + src[(size_t)sy1 * sw + sx0] + src[(size_t)sy1 * sw + sx1];
                dst[(size_t)y * dw + x] = (uint8_t)((v + 2u) >> 2);
            }
        }
    }
}

void glGenerateMipmap(GLenum target) {
    vrenBatchFlushIfPending();
    if (target == GL_TEXTURE_CUBE_MAP) {
        VrenTextureObj *t = getBoundCubeTexture();
        if (!t || !t->valid || !t->is_cube || t->bpp == 0u || !t->data) return;
        uint32_t max_l = calcMaxMipLevels(t->width, t->height);
        if (max_l <= 1u) return;
        if (!ensureCubeMipChainAllocated(t)) return;

        uint32_t lv0_bytes = t->width * t->height * t->bpp;
        uint8_t *buf_a = (uint8_t *)malloc(lv0_bytes);
        uint8_t *buf_b = (uint8_t *)malloc((lv0_bytes >> 1) + 64u);
        if (!buf_a || !buf_b) { free(buf_a); free(buf_b); return; }

        for (uint32_t face = 0u; face < 6u; ++face) {
            uint8_t *face_base = (uint8_t *)t->data + (size_t)face * t->cube_face_stride;
            deswizzleLevel(buf_a, face_base, t->width, t->height, t->bpp);
            uint32_t sw = t->width, sh = t->height, off = lv0_bytes;
            uint8_t *cur_src = buf_a, *cur_dst = buf_b;
            for (uint32_t l = 1u; l < max_l; ++l) {
                uint32_t dw = sw >> 1; if (dw == 0u) dw = 1u;
                uint32_t dh = sh >> 1; if (dh == 0u) dh = 1u;
                downsample2x2(cur_dst, cur_src, sw, sh, dw, dh, t->bpp, t->gxm_fmt);
                uint8_t *dst_gpu = face_base + off;
                if (t->bpp == 2u && dw >= 4u)      swizzleBlock4x4_16(dst_gpu, cur_dst, dw, dh, dw * 2u);
                else if (t->bpp == 4u && dw >= 4u) swizzleBlock4x4_32(dst_gpu, cur_dst, dw, dh, dw * 4u);
                else copyRowsToSwizzled(dst_gpu, dw, dh, 0u, 0u, cur_dst, dw, dh, t->bpp, false, 1u);
                off += dw * dh * t->bpp;
                sw = dw; sh = dh;
                uint8_t *tmp = cur_src; cur_src = cur_dst; cur_dst = tmp;
            }
        }
        free(buf_a); free(buf_b);
        t->mip_count = max_l;
        __sync_synchronize();
        if (sceGxmTextureInitCube(&t->gxm_tex, t->data, t->gxm_fmt, t->width, t->height, t->mip_count) < 0) {
            t->mip_count = 1u;
            sceGxmTextureInitCube(&t->gxm_tex, t->data, t->gxm_fmt, t->width, t->height, 0);
        }
        vrenTextureApplyParams(t);
        return;
    }
    if (target != GL_TEXTURE_2D) return;
    VrenTextureObj *t = getBoundTexture();
    if (!t || !t->valid || !t->is_swizzled || t->is_fbo_target || t->bpp == 0u || !t->data) return;

    uint32_t max_l = calcMaxMipLevels(t->width, t->height);
    if (max_l <= 1u) return;

    if (!ensureTextureMipChainAllocated(t)) return;

    uint32_t lv0_bytes = t->width * t->height * t->bpp;
    uint8_t *buf_a = (uint8_t *)malloc(lv0_bytes);
    uint8_t *buf_b = (uint8_t *)malloc((lv0_bytes >> 1) + 64u);
    if (!buf_a || !buf_b) {
        free(buf_a);
        free(buf_b);
        return;
    }

    deswizzleLevel(buf_a, (const uint8_t *)t->data, t->width, t->height, t->bpp);

    uint32_t sw = t->width;
    uint32_t sh = t->height;
    uint32_t off = lv0_bytes;
    uint8_t *cur_src = buf_a;
    uint8_t *cur_dst = buf_b;

    for (uint32_t l = 1u; l < max_l; ++l) {
        uint32_t dw = sw >> 1; if (dw == 0u) dw = 1u;
        uint32_t dh = sh >> 1; if (dh == 0u) dh = 1u;
        downsample2x2(cur_dst, cur_src, sw, sh, dw, dh, t->bpp, t->gxm_fmt);

        uint8_t *dst_gpu = (uint8_t *)t->data + off;
        if (t->bpp == 2u && dw >= 4u && dh >= 4u) {
            swizzleBlock4x4_16(dst_gpu, cur_dst, dw, dh, dw * 2u);
        } else if (t->bpp == 4u && dw >= 4u && dh >= 4u) {
            swizzleBlock4x4_32(dst_gpu, cur_dst, dw, dh, dw * 4u);
        } else {
            copyRowsToSwizzled(dst_gpu, dw, dh, 0u, 0u, cur_dst, dw, dh, t->bpp, false, 1u);
        }

        off += dw * dh * t->bpp;
        sw = dw;
        sh = dh;
        uint8_t *tmp = cur_src;
        cur_src = cur_dst;
        cur_dst = tmp;
    }

    free(buf_a);
    free(buf_b);

    t->mip_count = max_l;
    __sync_synchronize();
    if (sceGxmTextureInitSwizzled(&t->gxm_tex, t->data, t->gxm_fmt, t->width, t->height, t->mip_count) < 0) {
        t->mip_count = 1u;
        sceGxmTextureInitSwizzled(&t->gxm_tex, t->data, t->gxm_fmt, t->width, t->height, 0);
    }
    vrenTextureApplyParams(t);
}

SceGxmTexture *vrenGetGxmTexture(uint32_t target) {
    VrenTextureObj *t = (target == GL_TEXTURE_CUBE_MAP) ? getBoundCubeTexture()
                      : (target == GL_TEXTURE_2D)       ? getBoundTexture() : NULL;
    if (!t || !t->valid) return NULL;
    return &t->gxm_tex;
}

void vrenTexImagePaletted8(uint32_t target, uint32_t width, uint32_t height,
                           const uint8_t *indices, const uint32_t *palette_abgr256)
{
    if (target != GL_TEXTURE_2D || !palette_abgr256) return;
    vrenBatchFlushIfPending();
    VrenTextureObj *t = getBoundTexture();
    if (!t) return;
    uploadPaletted8Hw(t, width, height, 1u, indices, palette_abgr256);
}

void vrenTexSetPalette8(uint32_t target, const uint32_t *palette_abgr256) {
    if (target != GL_TEXTURE_2D || !palette_abgr256) return;
    vrenBatchFlushIfPending();
    VrenTextureObj *t = getBoundTexture();
    if (!t || !t->valid || !t->is_paletted) return;

    void *pal_mem = vrenAllocAligned(1024u, 64u, VREN_MEM_VRAM);
    if (!pal_mem) pal_mem = vrenAllocAligned(1024u, 64u, VREN_MEM_RAM);
    if (!pal_mem) {
        g_vren.st.last_error = GL_OUT_OF_MEMORY;
        return;
    }
    memcpy(pal_mem, palette_abgr256, 1024u);
    __sync_synchronize();
    if (sceGxmTextureSetPalette(&t->gxm_tex, pal_mem) == 0) {
        if (t->palette_data) vrenDeferredFree(t->palette_data);
        t->palette_data = pal_mem;
        invalidateCachedGxmTex(&t->gxm_tex);
    } else {
        vrenFree(pal_mem);
    }
}

void *vrenGetTexDataPointer(uint32_t target) {
    VrenTextureObj *t = (target == GL_TEXTURE_CUBE_MAP) ? getBoundCubeTexture()
                      : (target == GL_TEXTURE_2D)       ? getBoundTexture() : NULL;
    if (!t || !t->valid) return NULL;
    return t->data;
}
