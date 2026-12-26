#include "vren_internal.h"

#include <string.h>

/*
 * VitaRender Phase 1 Framebuffer (FBO) & Renderbuffer (RBO) Manager + glReadPixels.
 * Direct implementation over SceGxmRenderTarget, SceGxmColorSurface,
 * and SceGxmDepthStencilSurface.
 */

static void releaseFboResources(VrenFramebufferObj *f, bool defer) {
    if (f->rt) {
        if (defer) {
            vrenDeferredDestroyRT(f->rt);
        } else {
            sceGxmFinish(g_vren.gxm_ctx);
            sceGxmDestroyRenderTarget(f->rt);
        }
        f->rt = NULL;
    }
    f->rt_valid = false;
    f->dirty    = true;
}

void vrenFboDestroyAll(void) {
    for (int i = 1; i < VREN_MAX_FBOS; ++i) {
        if (g_vren.fbos[i].used) {
            releaseFboResources(&g_vren.fbos[i], false);
            memset(&g_vren.fbos[i], 0, sizeof(VrenFramebufferObj));
        }
    }
    for (int i = 1; i < VREN_MAX_RBOS; ++i) {
        if (g_vren.rbos[i].used) {
            if (g_vren.rbos[i].data) vrenFree(g_vren.rbos[i].data);
            memset(&g_vren.rbos[i], 0, sizeof(VrenRenderbufferObj));
        }
    }
    if (g_vren.fbo_aux_ds_data) {
        vrenFree(g_vren.fbo_aux_ds_data);
        g_vren.fbo_aux_ds_data = NULL;
    }
    g_vren.fbo_aux_ds_w  = 0u;
    g_vren.fbo_aux_ds_h  = 0u;
    g_vren.next_free_fbo = 1u;
    g_vren.next_free_rbo = 1u;
}

SceGxmDepthStencilSurface *vrenFboAcquireAuxDs(uint32_t w, uint32_t h, SceGxmDepthStencilSurface *out_ds) {
    if (!out_ds || w == 0u || h == 0u) return NULL;
    uint32_t aw = VREN_ALIGN_UP(w, SCE_GXM_TILE_SIZEX);
    uint32_t ah = VREN_ALIGN_UP(h, SCE_GXM_TILE_SIZEY);
    if (!g_vren.fbo_aux_ds_data || aw > g_vren.fbo_aux_ds_w || ah > g_vren.fbo_aux_ds_h) {
        uint32_t nw = (aw > g_vren.fbo_aux_ds_w) ? aw : g_vren.fbo_aux_ds_w;
        uint32_t nh = (ah > g_vren.fbo_aux_ds_h) ? ah : g_vren.fbo_aux_ds_h;
        uint32_t bytes = nw * nh * 4u;
        void *mem = vrenAllocAligned(bytes, 256u, VREN_MEM_VRAM);
        if (!mem) mem = vrenAllocAligned(bytes, 256u, VREN_MEM_RAM);
        if (!mem) return NULL;
        if (g_vren.fbo_aux_ds_data) {
            vrenDeferredFree(g_vren.fbo_aux_ds_data);
        }
        g_vren.fbo_aux_ds_data = mem;
        g_vren.fbo_aux_ds_w    = nw;
        g_vren.fbo_aux_ds_h    = nh;
    }
    if (sceGxmDepthStencilSurfaceInit(out_ds,
                                      SCE_GXM_DEPTH_STENCIL_FORMAT_S8D24,
                                      SCE_GXM_DEPTH_STENCIL_SURFACE_TILED,
                                      g_vren.fbo_aux_ds_w,
                                      g_vren.fbo_aux_ds_data,
                                      NULL) < 0) {
        return NULL;
    }
    sceGxmDepthStencilSurfaceSetForceLoadMode(out_ds, SCE_GXM_DEPTH_STENCIL_FORCE_LOAD_DISABLED);
    sceGxmDepthStencilSurfaceSetForceStoreMode(out_ds, SCE_GXM_DEPTH_STENCIL_FORCE_STORE_DISABLED);
    vrenGxmSetBgDepthVfp(out_ds, 1.0f);
    sceGxmDepthStencilSurfaceSetBackgroundStencil(out_ds, 0);
    return out_ds;
}

void vrenFboInvalidateAll(void) {
    for (int i = 1; i < VREN_MAX_FBOS; ++i) {
        if (g_vren.fbos[i].used) {
            g_vren.fbos[i].dirty = true;
        }
    }
}

void vrenFboNotifyTexChanged(GLuint tex_id, bool deleted) {
    if (tex_id == 0) return;
    for (int i = 1; i < VREN_MAX_FBOS; ++i) {
        VrenFramebufferObj *f = &g_vren.fbos[i];
        if (!f->used || f->color_tex != tex_id) continue;
        if (g_vren.in_scene && g_vren.scene_fbo == (GLuint)i) {
            vrenGxmEndCurrentScene();
        }
        if (deleted) {
            f->color_tex = 0;
            f->rt_valid  = false;
        }
        f->dirty = true;
    }
}

void vrenFboNotifyRboChanged(GLuint rbo_id, bool deleted) {
    if (rbo_id == 0) return;
    for (int i = 1; i < VREN_MAX_FBOS; ++i) {
        VrenFramebufferObj *f = &g_vren.fbos[i];
        if (!f->used || f->depth_rbo != rbo_id) continue;
        if (g_vren.in_scene && g_vren.scene_fbo == (GLuint)i) {
            vrenGxmEndCurrentScene();
        }
        if (deleted) {
            f->depth_rbo = 0;
        }
        f->dirty = true;
    }
}

static bool ensureRboMsaa(VrenRenderbufferObj *rb, SceGxmMultisampleMode msaa) {
    if (!rb || !rb->used || rb->width == 0 || rb->height == 0) return false;
    if (rb->valid && rb->msaa_mode == msaa && rb->data) return true;

    uint32_t aligned_w = VREN_ALIGN_UP(rb->width,  SCE_GXM_TILE_SIZEX);
    uint32_t aligned_h = VREN_ALIGN_UP(rb->height, SCE_GXM_TILE_SIZEY);
    uint32_t sample_w  = aligned_w;
    uint32_t sample_h  = aligned_h;
    if (msaa == SCE_GXM_MULTISAMPLE_4X) {
        sample_w *= 2u;
        sample_h *= 2u;
    } else if (msaa == SCE_GXM_MULTISAMPLE_2X) {
        /* 2x MSAA is 1x2 vertical samples: strideInSamples stays aligned_w */
        sample_h *= 2u;
    }
    uint32_t bytes = sample_w * sample_h * 4u;

    void *mem = vrenAllocAligned(bytes, 256u, VREN_MEM_VRAM);
    if (!mem) mem = vrenAllocAligned(bytes, 256u, VREN_MEM_RAM);
    if (!mem) {
        vrenLog("rbo: MSAA=%d depth alloc failed (%ux%u, %u KiB)", (int)msaa, rb->width, rb->height, bytes >> 10);
        return false;
    }

    SceGxmDepthStencilSurface new_ds;
    int r = sceGxmDepthStencilSurfaceInit(&new_ds,
                                          SCE_GXM_DEPTH_STENCIL_FORMAT_S8D24,
                                          SCE_GXM_DEPTH_STENCIL_SURFACE_TILED,
                                          sample_w, mem, NULL);
    if (r < 0) {
        vrenLog("rbo: MSAA=%d DepthStencilSurfaceInit failed: 0x%08X", (int)msaa, r);
        vrenFree(mem);
        return false;
    }

    sceGxmDepthStencilSurfaceSetForceLoadMode(&new_ds, SCE_GXM_DEPTH_STENCIL_FORCE_LOAD_DISABLED);
    sceGxmDepthStencilSurfaceSetForceStoreMode(&new_ds, SCE_GXM_DEPTH_STENCIL_FORCE_STORE_ENABLED);
    vrenGxmSetBgDepthVfp(&new_ds, 1.0f);
    sceGxmDepthStencilSurfaceSetBackgroundStencil(&new_ds, 0);

    if (rb->data) vrenDeferredFree(rb->data);
    rb->ds_surface         = new_ds;
    rb->data               = mem;
    rb->stride_samples     = sample_w;
    rb->msaa_mode          = msaa;
    rb->clear_on_next_load = true;
    rb->stencil_written    = false;
    rb->valid              = true;
    return true;
}

bool vrenFboEnsureReady(VrenFramebufferObj *f) {
    if (!f || !f->used) return false;
    if (f->rt_valid && !f->dirty) return true;

    if (f->color_tex == 0 || f->color_tex >= VREN_MAX_TEXTURES || !g_vren.textures[f->color_tex].used) {
        return false;
    }
    VrenTextureObj *tex = &g_vren.textures[f->color_tex];
    if (tex->width == 0 || tex->height == 0) return false;

    uint32_t stride_px = 0;
    if (!vrenTexturePrepareForFbo(tex, &stride_px)) {
        return false;
    }

    /* Optional hardware MSAA on 3D scene FBOs (depth-attached & >= 256x144).
     * SGX543 TBDR resolves MSAA color on-chip directly into the 1x linear color texture
     * with zero extra color VRAM; only the attached depth RBO scales to 2x/4x samples. */
    SceGxmMultisampleMode want_msaa = SCE_GXM_MULTISAMPLE_NONE;
    if (f->depth_rbo != 0 && f->depth_rbo < VREN_MAX_RBOS && g_vren.rbos[f->depth_rbo].used) {
        VrenRenderbufferObj *rb = &g_vren.rbos[f->depth_rbo];
        if (g_vren.cfg.fbo_msaa && g_vren.cfg.msaa != VREN_MSAA_NONE &&
            tex->width >= 256u && tex->height >= 144u) {
            SceGxmMultisampleMode req = (g_vren.cfg.msaa == VREN_MSAA_4X)
                                        ? SCE_GXM_MULTISAMPLE_4X
                                        : SCE_GXM_MULTISAMPLE_2X;
            if (ensureRboMsaa(rb, req)) {
                want_msaa = req;
            } else {
                /* Graceful OOM fallback to 1x if VRAM/RAM cannot fit 2x/4x depth */
                ensureRboMsaa(rb, SCE_GXM_MULTISAMPLE_NONE);
            }
        } else {
            ensureRboMsaa(rb, SCE_GXM_MULTISAMPLE_NONE);
        }
    }

    /* Rebuild render target if dimensions or MSAA mode changed */
    bool rt_created = (!f->rt || f->width != tex->width || f->height != tex->height || f->msaa_mode != want_msaa);
    if (rt_created) {
        if (f->rt) {
            vrenDeferredDestroyRT(f->rt);
            f->rt = NULL;
        }
        SceGxmRenderTargetParams rtp;
        memset(&rtp, 0, sizeof(rtp));
        rtp.flags                = 0;
        rtp.width                = (uint16_t)tex->width;
        rtp.height               = (uint16_t)tex->height;
        rtp.scenesPerFrame       = g_vren.cfg.fbo_scenes_per_frame ? (uint16_t)g_vren.cfg.fbo_scenes_per_frame : 8u;
        rtp.multisampleMode      = (uint16_t)want_msaa;
        rtp.multisampleLocations = 0;
        rtp.driverMemBlock       = (SceUID)-1;

        int r = sceGxmCreateRenderTarget(&rtp, &f->rt);
        if (r < 0) {
            vrenLog("fbo: sceGxmCreateRenderTarget(%ux%u msaa=%d) failed: 0x%08X",
                    tex->width, tex->height, (int)want_msaa, r);
            f->rt_valid = false;
            return false;
        }
    }

    SceGxmColorSurfaceScaleMode scale_mode = (want_msaa != SCE_GXM_MULTISAMPLE_NONE)
                                             ? SCE_GXM_COLOR_SURFACE_SCALE_MSAA_DOWNSCALE
                                             : SCE_GXM_COLOR_SURFACE_SCALE_NONE;
    SceGxmColorSurfaceType surf_type = tex->is_tiled_fbo
                                       ? SCE_GXM_COLOR_SURFACE_TILED
                                       : SCE_GXM_COLOR_SURFACE_LINEAR;
    int r = sceGxmColorSurfaceInit(&f->color_surface,
                                   SCE_GXM_COLOR_FORMAT_U8U8U8U8_ABGR,
                                   surf_type,
                                   scale_mode,
                                   SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT,
                                   tex->width, tex->height, stride_px,
                                   tex->data);
    if (r < 0) {
        vrenLog("fbo: sceGxmColorSurfaceInit(%ux%u stride=%u msaa=%d) failed: 0x%08X",
               tex->width, tex->height, stride_px, (int)want_msaa, r);
        f->rt_valid = false;
        return false;
    }

    f->width     = tex->width;
    f->height    = tex->height;
    f->msaa_mode = want_msaa;
    f->rt_valid  = true;
    f->dirty     = false;
    if (rt_created) {
        vrenLog("fbo: ready %ux%u (stride=%u, tex=%u, rbo=%u, msaa=%d)",
               f->width, f->height, stride_px, f->color_tex, f->depth_rbo, (int)want_msaa);
    }
    return true;
}

/* --- Renderbuffer API --- */

void glGenRenderbuffers(GLsizei n, GLuint *renderbuffers) {
    if (n <= 0 || !renderbuffers) return;
    GLuint hint = (g_vren.next_free_rbo >= 1u && g_vren.next_free_rbo < VREN_MAX_RBOS)
                  ? g_vren.next_free_rbo : 1u;
    for (GLsizei k = 0; k < n; ++k) {
        renderbuffers[k] = 0;
        GLuint found = 0u;
        for (GLuint i = hint; i < VREN_MAX_RBOS; ++i) {
            if (!g_vren.rbos[i].used) { found = i; break; }
        }
        if (!found) {
            for (GLuint i = 1u; i < hint; ++i) {
                if (!g_vren.rbos[i].used) { found = i; break; }
            }
        }
        if (found) {
            memset(&g_vren.rbos[found], 0, sizeof(VrenRenderbufferObj));
            g_vren.rbos[found].used = true;
            renderbuffers[k]        = found;
            hint                    = (found + 1u < VREN_MAX_RBOS) ? (found + 1u) : 1u;
        }
    }
    g_vren.next_free_rbo = hint;
}

void glDeleteRenderbuffers(GLsizei n, const GLuint *renderbuffers) {
    if (n <= 0 || !renderbuffers) return;
    for (GLsizei k = 0; k < n; ++k) {
        GLuint id = renderbuffers[k];
        if (id == 0 || id >= VREN_MAX_RBOS || !g_vren.rbos[id].used) continue;
        if (g_vren.rbos[id].data) {
            vrenDeferredFree(g_vren.rbos[id].data);
        }
        vrenFboNotifyRboChanged(id, true);
        if (g_vren.st.bound_rbo == id) g_vren.st.bound_rbo = 0;
        memset(&g_vren.rbos[id], 0, sizeof(VrenRenderbufferObj));
        if (g_vren.next_free_rbo == 0u || id < g_vren.next_free_rbo) {
            g_vren.next_free_rbo = id;
        }
    }
}

void glBindRenderbuffer(GLenum target, GLuint renderbuffer) {
    if (target != GL_RENDERBUFFER || renderbuffer >= VREN_MAX_RBOS) return;
    g_vren.st.bound_rbo = renderbuffer;
}

void glRenderbufferStorage(GLenum target, GLenum internalformat, GLsizei width, GLsizei height) {
    (void)internalformat;
    if (target != GL_RENDERBUFFER || width <= 0 || height <= 0) return;
    GLuint id = g_vren.st.bound_rbo;
    if (id == 0 || id >= VREN_MAX_RBOS || !g_vren.rbos[id].used) return;

    VrenRenderbufferObj *rb = &g_vren.rbos[id];
    if (rb->data) {
        vrenDeferredFree(rb->data);
        rb->data  = NULL;
        rb->valid = false;
    }

    uint32_t aligned_w = VREN_ALIGN_UP((uint32_t)width,  SCE_GXM_TILE_SIZEX);
    uint32_t aligned_h = VREN_ALIGN_UP((uint32_t)height, SCE_GXM_TILE_SIZEY);
    uint32_t bytes     = aligned_w * aligned_h * 4u; /* S8D24 = 4 bytes/sample */

    void *mem = vrenAllocAligned(bytes, 256u, VREN_MEM_VRAM);
    if (!mem) mem = vrenAllocAligned(bytes, 256u, VREN_MEM_RAM);
    if (!mem) {
        vrenLog("rbo: depth alloc failed (%ux%u, %u bytes)", width, height, bytes);
        g_vren.st.last_error = GL_OUT_OF_MEMORY;
        return;
    }

    int r = sceGxmDepthStencilSurfaceInit(&rb->ds_surface,
                                          SCE_GXM_DEPTH_STENCIL_FORMAT_S8D24,
                                          SCE_GXM_DEPTH_STENCIL_SURFACE_TILED,
                                          aligned_w,
                                          mem, NULL);
    if (r < 0) {
        vrenLog("rbo: sceGxmDepthStencilSurfaceInit failed: 0x%08X", r);
        vrenFree(mem);
        return;
    }

    sceGxmDepthStencilSurfaceSetForceLoadMode(&rb->ds_surface, SCE_GXM_DEPTH_STENCIL_FORCE_LOAD_DISABLED);
    sceGxmDepthStencilSurfaceSetForceStoreMode(&rb->ds_surface, SCE_GXM_DEPTH_STENCIL_FORCE_STORE_ENABLED);
    vrenGxmSetBgDepthVfp(&rb->ds_surface, 1.0f);
    sceGxmDepthStencilSurfaceSetBackgroundStencil(&rb->ds_surface, 0);

    rb->data               = mem;
    rb->width              = (uint32_t)width;
    rb->height             = (uint32_t)height;
    rb->stride_samples     = aligned_w;
    rb->msaa_mode          = SCE_GXM_MULTISAMPLE_NONE;
    rb->clear_on_next_load = true;
    rb->stencil_written    = false;
    rb->valid              = true;
    vrenFboNotifyRboChanged(id, false);
}

/* --- Framebuffer API --- */

void glGenFramebuffers(GLsizei n, GLuint *framebuffers) {
    if (n <= 0 || !framebuffers) return;
    GLuint hint = (g_vren.next_free_fbo >= 1u && g_vren.next_free_fbo < VREN_MAX_FBOS)
                  ? g_vren.next_free_fbo : 1u;
    for (GLsizei k = 0; k < n; ++k) {
        framebuffers[k] = 0;
        GLuint found = 0u;
        for (GLuint i = hint; i < VREN_MAX_FBOS; ++i) {
            if (!g_vren.fbos[i].used) { found = i; break; }
        }
        if (!found) {
            for (GLuint i = 1u; i < hint; ++i) {
                if (!g_vren.fbos[i].used) { found = i; break; }
            }
        }
        if (found) {
            memset(&g_vren.fbos[found], 0, sizeof(VrenFramebufferObj));
            g_vren.fbos[found].used  = true;
            g_vren.fbos[found].dirty = true;
            framebuffers[k]          = found;
            hint                     = (found + 1u < VREN_MAX_FBOS) ? (found + 1u) : 1u;
        }
    }
    g_vren.next_free_fbo = hint;
}

void glDeleteFramebuffers(GLsizei n, const GLuint *framebuffers) {
    if (n <= 0 || !framebuffers) return;
    for (GLsizei k = 0; k < n; ++k) {
        GLuint id = framebuffers[k];
        if (id == 0 || id >= VREN_MAX_FBOS || !g_vren.fbos[id].used) continue;
        if (g_vren.st.bound_fbo == id) {
            vrenGxmEndCurrentScene();
            g_vren.st.bound_fbo = 0;
            g_vren.st.dirty_mask = VREN_DIRTY_ALL;
        }
        releaseFboResources(&g_vren.fbos[id], true);
        memset(&g_vren.fbos[id], 0, sizeof(VrenFramebufferObj));
        if (g_vren.next_free_fbo == 0u || id < g_vren.next_free_fbo) {
            g_vren.next_free_fbo = id;
        }
    }
}

void glBindFramebuffer(GLenum target, GLuint framebuffer) {
    if (target != GL_FRAMEBUFFER || framebuffer >= VREN_MAX_FBOS) return;
    if (g_vren.st.bound_fbo == framebuffer) return;

    vrenBatchFlushIfPending();
    /* Switching render target requires finishing the active GXM scene */
    if (g_vren.in_scene) {
        vrenGxmEndCurrentScene();
        g_vren.frame_fbo_switches++;
    }
    g_vren.st.bound_fbo   = framebuffer;
    g_vren.st.dirty_mask  = VREN_DIRTY_ALL;
}

void glFramebufferTexture2D(GLenum target, GLenum attachment, GLenum textarget, GLuint texture, GLint level) {
    (void)textarget;
    (void)level;
    if (target != GL_FRAMEBUFFER || attachment != GL_COLOR_ATTACHMENT0) return;
    GLuint fid = g_vren.st.bound_fbo;
    if (fid == 0 || fid >= VREN_MAX_FBOS || !g_vren.fbos[fid].used) return;
    if (g_vren.fbos[fid].color_tex == texture) return;

    vrenBatchFlushIfPending();
    if (g_vren.in_scene && g_vren.scene_fbo == fid) {
        vrenGxmEndCurrentScene();
    }
    g_vren.fbos[fid].color_tex = texture;
    if (texture == 0) g_vren.fbos[fid].rt_valid = false;
    g_vren.fbos[fid].dirty     = true;
}

void glFramebufferRenderbuffer(GLenum target, GLenum attachment, GLenum renderbuffertarget, GLuint renderbuffer) {
    (void)renderbuffertarget;
    if (target != GL_FRAMEBUFFER) return;
    if (attachment != GL_DEPTH_ATTACHMENT &&
        attachment != GL_STENCIL_ATTACHMENT &&
        attachment != GL_DEPTH_STENCIL_ATTACHMENT) {
        return;
    }
    GLuint fid = g_vren.st.bound_fbo;
    if (fid == 0 || fid >= VREN_MAX_FBOS || !g_vren.fbos[fid].used) return;
    if (g_vren.fbos[fid].depth_rbo == renderbuffer) return;

    vrenBatchFlushIfPending();
    if (g_vren.in_scene && g_vren.scene_fbo == fid) {
        vrenGxmEndCurrentScene();
    }
    g_vren.fbos[fid].depth_rbo = renderbuffer;
    g_vren.fbos[fid].dirty     = true;
}

GLenum glCheckFramebufferStatus(GLenum target) {
    if (target != GL_FRAMEBUFFER) return 0;
    GLuint fid = g_vren.st.bound_fbo;
    if (fid == 0) return GL_FRAMEBUFFER_COMPLETE;
    if (fid >= VREN_MAX_FBOS || !g_vren.fbos[fid].used) return GL_FRAMEBUFFER_INCOMPLETE_MISSING_ATTACHMENT;
    return vrenFboEnsureReady(&g_vren.fbos[fid])
           ? GL_FRAMEBUFFER_COMPLETE
           : GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT;
}

void glReadPixels(GLint x, GLint y, GLsizei width, GLsizei height, GLenum format, GLenum type, GLvoid *pixels) {
    if (!pixels || width <= 0 || height <= 0 || format != GL_RGBA || type != GL_UNSIGNED_BYTE) return;

    vrenGxmEndCurrentScene();
    sceGxmFinish(g_vren.gxm_ctx);

    const uint8_t *src_base = NULL;
    uint32_t fb_w = 0, fb_h = 0, stride_px = 0;
    bool flip_y = false;
    bool is_tiled = false;

    GLuint fid = g_vren.st.bound_fbo;
    if (fid != 0) {
        if (fid >= VREN_MAX_FBOS || !g_vren.fbos[fid].used || !vrenFboEnsureReady(&g_vren.fbos[fid])) {
            g_vren.st.last_error = GL_INVALID_FRAMEBUFFER_OPERATION;
            return;
        }
        VrenFramebufferObj *f = &g_vren.fbos[fid];
        VrenTextureObj *t = &g_vren.textures[f->color_tex];
        src_base  = (const uint8_t *)t->data;
        fb_w      = t->width;
        fb_h      = t->height;
        stride_px = t->stride_px;
        flip_y    = false; /* FBO row 0 is already GL bottom row (NDC -1) */
        is_tiled  = t->is_tiled_fbo;
    } else {
        src_base  = (const uint8_t *)g_vren.fb_data[g_vren.back_buf];
        fb_w      = g_vren.fb_width;
        fb_h      = g_vren.fb_height;
        stride_px = g_vren.fb_stride;
        flip_y    = true;  /* Display FB row 0 is top of screen */
    }

    if (!src_base) return;

    uint8_t *dst = (uint8_t *)pixels;
    size_t alignment = (size_t)g_vren.st.pack_align;
    size_t row_bytes = (size_t)width * 4u;
    size_t row_stride = (row_bytes + alignment - 1u) & ~(alignment - 1u);
    if (is_tiled) {
        const uint32_t *src32 = (const uint32_t *)src_base;
        uint32_t tiles_x = stride_px >> 5;
        for (GLsizei row = 0; row < height; ++row) {
            int sy = y + row;
            if (sy < 0 || sy >= (int)fb_h) continue;
            uint32_t mem_y = (uint32_t)(flip_y ? ((int)fb_h - 1 - sy) : sy);
            uint32_t ty = mem_y >> 5;
            uint32_t ly = (mem_y & 31u) << 5;
            int sx0 = (x < 0) ? 0 : x;
            int sx1 = ((x + width) > (int)fb_w) ? (int)fb_w : (x + width);
            if (sx1 <= sx0) continue;
            uint8_t *dst_row = dst + (size_t)row * row_stride + (size_t)(sx0 - x) * 4u;
            int sx = sx0;
            while (sx < sx1) {
                uint32_t tx = (uint32_t)sx >> 5;
                uint32_t lx = (uint32_t)sx & 31u;
                int chunk = 32 - (int)lx;
                if (sx + chunk > sx1) chunk = sx1 - sx;
                uint32_t idx = ((ty * tiles_x + tx) << 10) | ly | lx;
                vrenFastCopy(dst_row + (size_t)(sx - sx0) * 4u, &src32[idx], (size_t)chunk * 4u);
                sx += chunk;
            }
        }
    } else {
        for (GLsizei row = 0; row < height; ++row) {
            int sy = y + row;
            if (sy < 0 || sy >= (int)fb_h) continue;
            int mem_y = flip_y ? ((int)fb_h - 1 - sy) : sy;
            int sx0 = (x < 0) ? 0 : x;
            int sx1 = ((x + width) > (int)fb_w) ? (int)fb_w : (x + width);
            if (sx1 <= sx0) continue;
            vrenFastCopy(dst + (size_t)row * row_stride + (size_t)(sx0 - x) * 4u,
                         src_base + ((size_t)mem_y * (size_t)stride_px + (size_t)sx0) * 4u,
                         (size_t)(sx1 - sx0) * 4u);
        }
    }
}
