#include "vren_internal.h"

#include <stdlib.h>
#include <string.h>
#include <psp2/appmgr.h>
#include <psp2/common_dialog.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>

VrenRuntime g_vren;

static int g_core3_state = -1; /* -1 = unprobed, 0 = absent, 1 = available */

static int core3ProbeFn(SceSize args, void *argp) {
    (void)args;
    (void)argp;
    return 0;
}

bool vrenHasCore3(void) {
    int st = g_core3_state;
    if (st >= 0) return st != 0;
    SceUID t = sceKernelCreateThread("c3_probe", core3ProbeFn,
                                     0x10000100, 0x1000, 0,
                                     (int)VREN_CPU_MASK_CORE3, NULL);
    if (t >= 0) {
        sceKernelDeleteThread(t);
        g_core3_state = 1;
    } else {
        g_core3_state = 0;
    }
    return g_core3_state != 0;
}

/* Display queue callback executed by SceGxm display thread */
static void vrenDisplayCallback(const void *callback_data) {
    const VrenDisplayPayload *p = (const VrenDisplayPayload *)callback_data;
    SceDisplayFrameBuf fb;
    memset(&fb, 0, sizeof(fb));
    fb.size        = sizeof(fb);
    fb.base        = p->address;
    fb.pitch       = p->pitch;
    fb.pixelformat = SCE_DISPLAY_PIXELFORMAT_A8B8G8R8;
    fb.width       = p->width;
    fb.height      = p->height;
    sceDisplaySetFrameBuf(&fb, SCE_DISPLAY_SETBUF_NEXTFRAME);
    if (p->wait_vblank >= 1) {
        sceDisplayWaitVblankStart();
        if (p->wait_vblank >= 2) {
            sceDisplayWaitVblankStart();
        }
    }
}

/* Shader patcher host callbacks */
static void *vrenPatcherHostAlloc(void *user_data, SceSize size) {
    (void)user_data;
    return malloc(size);
}
static void vrenPatcherHostFree(void *user_data, void *mem) {
    (void)user_data;
    free(mem);
}

static bool allocGxmRing(const char *name, uint32_t size, bool map_f_usse,
                         SceUID *out_uid, void **out_mem, unsigned int *out_usse_off) {
    size = VREN_ALIGN_UP(size, 4096u);
    SceUID uid = sceKernelAllocMemBlock(name, SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, (int)size, NULL);
    if (uid < 0) {
        vrenLog("gxm: alloc ring %s (%u bytes) failed: 0x%08X", name, size, uid);
        return false;
    }
    void *base = NULL;
    sceKernelGetMemBlockBase(uid, &base);
    int r = map_f_usse
            ? sceGxmMapFragmentUsseMemory(base, size, out_usse_off)
            : sceGxmMapMemory(base, size, SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE);
    if (r < 0) {
        vrenLog("gxm: map ring %s failed: 0x%08X", name, r);
        sceKernelFreeMemBlock(uid);
        return false;
    }
    *out_uid = uid;
    *out_mem = base;
    return true;
}

static SceGxmMultisampleMode toGxmMsaa(VrenMsaaMode m) {
    switch (m) {
        case VREN_MSAA_2X: return SCE_GXM_MULTISAMPLE_2X;
        case VREN_MSAA_4X: return SCE_GXM_MULTISAMPLE_4X;
        default:          return SCE_GXM_MULTISAMPLE_NONE;
    }
}

void vrenDefaultConfig(VrenConfig *cfg) {
    if (!cfg) return;
    memset(cfg, 0, sizeof(*cfg));
    cfg->width                  = 960u;
    cfg->height                 = 544u;
    cfg->display_buffers        = 3u;
    cfg->msaa                   = VREN_MSAA_NONE;
    cfg->wait_vblank            = true;
    cfg->scratch_size_per_frame = 4u << 20;
    cfg->param_buffer_size      = SCE_GXM_DEFAULT_PARAMETER_BUFFER_SIZE;
    cfg->vdm_ring_size          = 512u * 1024u;
    cfg->vertex_ring_size       = 4u << 20;
    cfg->fragment_ring_size     = 1u << 20;
    cfg->usse_ring_size         = 64u * 1024u;
    cfg->patcher_buffer_size    = 256u * 1024u;
    cfg->patcher_v_usse_size    = 2u << 20;
    cfg->patcher_f_usse_size    = 2u << 20;
    cfg->fbo_scenes_per_frame   = 8u;
    cfg->show_splash            = true;
    cfg->enable_overlay         = true;
    cfg->theme_color_rgb        = 0x38B6FFu;
    cfg->enable_shader_cache    = true;
    cfg->fbo_msaa               = true;
    cfg->enable_auto_batch      = false;
    cfg->fbo_tiled              = true;
}

bool vrenGxmInit(const VrenConfig *cfg) {
    g_vren.fb_width    = cfg->width  ? cfg->width  : 960u;
    g_vren.fb_height   = cfg->height ? cfg->height : 544u;
    g_vren.fb_stride   = VREN_ALIGN_UP(g_vren.fb_width, 64u);
    g_vren.num_buffers = (cfg->display_buffers >= 2 && cfg->display_buffers <= VREN_MAX_DISPLAY_BUFFERS)
                        ? cfg->display_buffers : 3u;

    /* 1. Initialize SceGxm library */
    SceGxmInitializeParams init_p;
    memset(&init_p, 0, sizeof(init_p));
    init_p.flags                        = SCE_GXM_INITIALIZE_FLAG_DEFAULT;
    init_p.displayQueueMaxPendingCount  = g_vren.num_buffers - 1u;
    init_p.displayQueueCallback         = vrenDisplayCallback;
    init_p.displayQueueCallbackDataSize = sizeof(VrenDisplayPayload);
    init_p.parameterBufferSize          = cfg->param_buffer_size ? cfg->param_buffer_size : SCE_GXM_DEFAULT_PARAMETER_BUFFER_SIZE;

    int r = sceGxmInitialize(&init_p);
    if (r < 0) {
        vrenLog("gxm: sceGxmInitialize failed: 0x%08X", r);
        return false;
    }

    /* 2. Initialize GPU memory pools (after sceGxmInitialize so sceGxmMapMemory works) */
    if (!vrenMemInit(cfg)) {
        vrenLog("gxm: vrenMemInit failed");
        sceGxmTerminate();
        return false;
    }

    /* 3. Allocate ring buffers and create immediate SceGxmContext */
    uint32_t vdm_sz  = cfg->vdm_ring_size      ? cfg->vdm_ring_size      : (512u * 1024u);
    uint32_t vtx_sz  = cfg->vertex_ring_size   ? cfg->vertex_ring_size   : (4u << 20);
    uint32_t frg_sz  = cfg->fragment_ring_size ? cfg->fragment_ring_size : (1u << 20);
    uint32_t usse_sz = cfg->usse_ring_size     ? cfg->usse_ring_size     : (64u * 1024u);

    if (!allocGxmRing("VREN_VDM",   vdm_sz,  false, &g_vren.vdm_ring_uid,      &g_vren.vdm_ring_mem,      NULL) ||
        !allocGxmRing("VREN_VTX",   vtx_sz,  false, &g_vren.vertex_ring_uid,   &g_vren.vertex_ring_mem,   NULL) ||
        !allocGxmRing("VREN_FRG",   frg_sz,  false, &g_vren.fragment_ring_uid, &g_vren.fragment_ring_mem, NULL) ||
        !allocGxmRing("VREN_FUSSE", usse_sz, true,  &g_vren.usse_ring_uid,     &g_vren.usse_ring_mem,     &g_vren.usse_ring_offset)) {
        return false;
    }

    g_vren.gxm_host_mem = malloc(SCE_GXM_MINIMUM_CONTEXT_HOST_MEM_SIZE * 2u);
    if (!g_vren.gxm_host_mem) return false;

    SceGxmContextParams ctx_p;
    memset(&ctx_p, 0, sizeof(ctx_p));
    ctx_p.hostMem                       = g_vren.gxm_host_mem;
    ctx_p.hostMemSize                   = SCE_GXM_MINIMUM_CONTEXT_HOST_MEM_SIZE * 2u;
    ctx_p.vdmRingBufferMem              = g_vren.vdm_ring_mem;
    ctx_p.vdmRingBufferMemSize          = vdm_sz;
    ctx_p.vertexRingBufferMem           = g_vren.vertex_ring_mem;
    ctx_p.vertexRingBufferMemSize       = vtx_sz;
    ctx_p.fragmentRingBufferMem         = g_vren.fragment_ring_mem;
    ctx_p.fragmentRingBufferMemSize     = frg_sz;
    ctx_p.fragmentUsseRingBufferMem     = g_vren.usse_ring_mem;
    ctx_p.fragmentUsseRingBufferMemSize = usse_sz;
    ctx_p.fragmentUsseRingBufferOffset  = g_vren.usse_ring_offset;

    r = sceGxmCreateContext(&ctx_p, &g_vren.gxm_ctx);
    if (r < 0) {
        vrenLog("gxm: sceGxmCreateContext failed: 0x%08X", r);
        return false;
    }

    /* 4. Create main render target */
    SceGxmMultisampleMode msaa = toGxmMsaa(cfg->msaa);
    SceGxmRenderTargetParams rt_p;
    memset(&rt_p, 0, sizeof(rt_p));
    rt_p.flags                = 0;
    rt_p.width                = (uint16_t)g_vren.fb_width;
    rt_p.height               = (uint16_t)g_vren.fb_height;
    rt_p.scenesPerFrame       = 4;
    rt_p.multisampleMode      = (uint16_t)msaa;
    rt_p.multisampleLocations = 0;
    rt_p.driverMemBlock       = (SceUID)-1;

    r = sceGxmCreateRenderTarget(&rt_p, &g_vren.main_rt);
    if (r < 0) {
        vrenLog("gxm: sceGxmCreateRenderTarget failed: 0x%08X", r);
        return false;
    }

    /* 5. Allocate display color buffers in CDRAM */
    uint32_t fb_bytes = VREN_ALIGN_UP(g_vren.fb_stride * g_vren.fb_height * 4u, 256u << 10);
    SceGxmColorSurfaceScaleMode scale_mode = (msaa != SCE_GXM_MULTISAMPLE_NONE)
                                             ? SCE_GXM_COLOR_SURFACE_SCALE_MSAA_DOWNSCALE
                                             : SCE_GXM_COLOR_SURFACE_SCALE_NONE;
    for (uint32_t i = 0; i < g_vren.num_buffers; ++i) {
        g_vren.fb_uid[i] = sceKernelAllocMemBlock("VREN_FB", SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, (int)fb_bytes, NULL);
        if (g_vren.fb_uid[i] < 0) {
            vrenLog("gxm: alloc display fb[%u] failed: 0x%08X", i, g_vren.fb_uid[i]);
            return false;
        }
        sceKernelGetMemBlockBase(g_vren.fb_uid[i], &g_vren.fb_data[i]);
        r = sceGxmMapMemory(g_vren.fb_data[i], fb_bytes, SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE);
        if (r < 0) {
            vrenLog("gxm: map display fb[%u] failed: 0x%08X", i, r);
            return false;
        }
        memset(g_vren.fb_data[i], 0, g_vren.fb_stride * g_vren.fb_height * 4u);

        r = sceGxmColorSurfaceInit(&g_vren.fb_surface[i],
                                   SCE_GXM_COLOR_FORMAT_U8U8U8U8_ABGR,
                                   SCE_GXM_COLOR_SURFACE_LINEAR,
                                   scale_mode,
                                   SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT,
                                   g_vren.fb_width, g_vren.fb_height, g_vren.fb_stride,
                                   g_vren.fb_data[i]);
        if (r < 0) {
            vrenLog("gxm: sceGxmColorSurfaceInit[%u] failed: 0x%08X", i, r);
            return false;
        }

        r = sceGxmSyncObjectCreate(&g_vren.fb_sync[i]);
        if (r < 0) {
            vrenLog("gxm: sceGxmSyncObjectCreate[%u] failed: 0x%08X", i, r);
            return false;
        }
    }

    /* 6. Allocate tiled depth/stencil buffer (S8D24) in CDRAM */
    uint32_t aligned_w = VREN_ALIGN_UP(g_vren.fb_width,  SCE_GXM_TILE_SIZEX);
    uint32_t aligned_h = VREN_ALIGN_UP(g_vren.fb_height, SCE_GXM_TILE_SIZEY);
    uint32_t sample_w  = aligned_w;
    uint32_t sample_h  = aligned_h;
    if (msaa == SCE_GXM_MULTISAMPLE_4X) {
        sample_w *= 2u;
        sample_h *= 2u;
    } else if (msaa == SCE_GXM_MULTISAMPLE_2X) {
        /* 2x MSAA is 1x2 vertical samples: strideInSamples stays aligned_w */
        sample_h *= 2u;
    }
    uint32_t depth_bytes = VREN_ALIGN_UP(sample_w * sample_h * 4u, 256u << 10);
    g_vren.depth_from_pool = false;
    g_vren.app_default_msaa = cfg->msaa;
    g_vren.depth_uid = sceKernelAllocMemBlock("VREN_DEPTH", SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, (int)depth_bytes, NULL);
    if (g_vren.depth_uid < 0) {
        vrenLog("gxm: alloc depth buffer failed: 0x%08X", g_vren.depth_uid);
        return false;
    }
    sceKernelGetMemBlockBase(g_vren.depth_uid, &g_vren.depth_data);
    r = sceGxmMapMemory(g_vren.depth_data, depth_bytes, SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE);
    if (r < 0) {
        vrenLog("gxm: map depth buffer failed: 0x%08X", r);
        return false;
    }
    r = sceGxmDepthStencilSurfaceInit(&g_vren.depth_surface,
                                      SCE_GXM_DEPTH_STENCIL_FORMAT_S8D24,
                                      SCE_GXM_DEPTH_STENCIL_SURFACE_TILED,
                                      sample_w,
                                      g_vren.depth_data, NULL);
    if (r < 0) {
        vrenLog("gxm: sceGxmDepthStencilSurfaceInit failed: 0x%08X", r);
        return false;
    }
    sceGxmDepthStencilSurfaceSetForceLoadMode(&g_vren.depth_surface, SCE_GXM_DEPTH_STENCIL_FORCE_LOAD_DISABLED);
    sceGxmDepthStencilSurfaceSetForceStoreMode(&g_vren.depth_surface, SCE_GXM_DEPTH_STENCIL_FORCE_STORE_DISABLED);
    vrenGxmSetBgDepthVfp(&g_vren.depth_surface, 1.0f);
    sceGxmDepthStencilSurfaceSetBackgroundStencil(&g_vren.depth_surface, 0);

    /* 7. Create shader patcher backed by our dedicated USSE & RAM pools */
    uint32_t pbuf_sz = cfg->patcher_buffer_size ? cfg->patcher_buffer_size : (256u * 1024u);
    g_vren.patcher_buf_mem = vrenAllocAligned(pbuf_sz, 4096u, VREN_MEM_RAM);
    if (!g_vren.patcher_buf_mem) {
        vrenLog("gxm: failed to alloc shader patcher buffer");
        return false;
    }

    void *v_usse_base = NULL, *f_usse_base = NULL;
    uint32_t v_usse_sz = 0, f_usse_sz = 0;
    unsigned int v_usse_off = 0, f_usse_off = 0;
    vrenMemGetUsseBase(VREN_MEM_USSE_V, &v_usse_base, &v_usse_sz, &v_usse_off);
    vrenMemGetUsseBase(VREN_MEM_USSE_F, &f_usse_base, &f_usse_sz, &f_usse_off);

    SceGxmShaderPatcherParams sp_p;
    memset(&sp_p, 0, sizeof(sp_p));
    sp_p.hostAllocCallback  = vrenPatcherHostAlloc;
    sp_p.hostFreeCallback   = vrenPatcherHostFree;
    sp_p.bufferMem          = g_vren.patcher_buf_mem;
    sp_p.bufferMemSize      = pbuf_sz;
    sp_p.vertexUsseMem      = v_usse_base;
    sp_p.vertexUsseMemSize  = v_usse_sz;
    sp_p.vertexUsseOffset   = v_usse_off;
    sp_p.fragmentUsseMem    = f_usse_base;
    sp_p.fragmentUsseMemSize = f_usse_sz;
    sp_p.fragmentUsseOffset  = f_usse_off;

    r = sceGxmShaderPatcherCreate(&sp_p, &g_vren.patcher);
    if (r < 0) {
        vrenLog("gxm: sceGxmShaderPatcherCreate failed: 0x%08X", r);
        return false;
    }

    g_vren.front_buf = g_vren.num_buffers - 1u;
    g_vren.back_buf  = 0u;
    g_vren.in_scene  = false;
    g_vren.scene_fbo = 0u;
    g_vren.frame_index  = 0;
    g_vren.frame_draws  = 0;
    g_vren.tex_bind_gen = 1u;

    /* Pre-built sequential 16-bit index buffers for zero-copy glDrawArrays & 2D quad batches */
    g_vren.seq_idx_u16 = (uint16_t *)vrenAllocAligned(65535u * sizeof(uint16_t), 16u, VREN_MEM_RAM);
    if (g_vren.seq_idx_u16) {
        for (uint32_t i = 0; i < 65535u; ++i) g_vren.seq_idx_u16[i] = (uint16_t)i;
    }
    g_vren.seq_quad_idx_u16 = (uint16_t *)vrenAllocAligned(1024u * 6u * sizeof(uint16_t), 16u, VREN_MEM_RAM);
    if (g_vren.seq_quad_idx_u16) {
        for (uint32_t q = 0; q < 1024u; ++q) {
            uint16_t  v = (uint16_t)(q * 4u);
            uint16_t *o = g_vren.seq_quad_idx_u16 + q * 6u;
            o[0] = v;                  o[1] = (uint16_t)(v + 1u); o[2] = (uint16_t)(v + 2u);
            o[3] = (uint16_t)(v + 2u); o[4] = (uint16_t)(v + 1u); o[5] = (uint16_t)(v + 3u);
        }
    }
    vrenTextureInitFallback();

    vrenLog("gxm: initialized %ux%u (%u buffers, msaa=%d)",
           g_vren.fb_width, g_vren.fb_height, g_vren.num_buffers, (int)cfg->msaa);
    return true;
}

bool vrenGxmApplyMsaaMode(VrenMsaaMode mode) {
    if (!g_vren.gxm_ctx || g_vren.in_scene) return false;
    if ((unsigned)mode > (unsigned)VREN_MSAA_4X) return false;
    if (mode == g_vren.cfg.msaa) return true;

    sceGxmFinish(g_vren.gxm_ctx);
    sceGxmDisplayQueueFinish();

    SceGxmMultisampleMode msaa = toGxmMsaa(mode);
    uint32_t aligned_w = VREN_ALIGN_UP(g_vren.fb_width,  SCE_GXM_TILE_SIZEX);
    uint32_t aligned_h = VREN_ALIGN_UP(g_vren.fb_height, SCE_GXM_TILE_SIZEY);
    uint32_t sample_w  = aligned_w;
    uint32_t sample_h  = aligned_h;
    if (msaa == SCE_GXM_MULTISAMPLE_4X) {
        sample_w *= 2u;
        sample_h *= 2u;
    } else if (msaa == SCE_GXM_MULTISAMPLE_2X) {
        sample_h *= 2u;
    }
    uint32_t raw_bytes   = sample_w * sample_h * 4u;
    uint32_t depth_bytes = VREN_ALIGN_UP(raw_bytes, 256u << 10);

    /* Try CDRAM memblock first; fall back seamlessly to VREN_MEM_VRAM pool */
    SceUID new_uid      = -1;
    void  *new_depth    = NULL;
    bool   new_from_pool = false;

    new_uid = sceKernelAllocMemBlock("VREN_DEPTH", SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, (int)depth_bytes, NULL);
    if (new_uid >= 0) {
        sceKernelGetMemBlockBase(new_uid, &new_depth);
        if (!new_depth || sceGxmMapMemory(new_depth, depth_bytes, SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE) < 0) {
            sceKernelFreeMemBlock(new_uid);
            new_uid   = -1;
            new_depth = NULL;
        }
    }
    if (!new_depth) {
        new_depth = vrenAllocAligned(raw_bytes, 64u, VREN_MEM_VRAM);
        if (!new_depth) {
            vrenLog("gxm: live MSAA=%d failed (out of CDRAM/VRAM for %u KiB depth)", (int)mode, raw_bytes >> 10);
            return false;
        }
        new_from_pool = true;
    }

    SceGxmRenderTargetParams rt_p;
    memset(&rt_p, 0, sizeof(rt_p));
    rt_p.flags                = 0;
    rt_p.width                = (uint16_t)g_vren.fb_width;
    rt_p.height               = (uint16_t)g_vren.fb_height;
    rt_p.scenesPerFrame       = 4;
    rt_p.multisampleMode      = (uint16_t)msaa;
    rt_p.multisampleLocations = 0;
    rt_p.driverMemBlock       = (SceUID)-1;

    SceGxmRenderTarget *new_rt = NULL;
    int r = sceGxmCreateRenderTarget(&rt_p, &new_rt);
    if (r < 0 || !new_rt) {
        vrenLog("gxm: live MSAA=%d CreateRenderTarget failed: 0x%08X", (int)mode, r);
        if (new_from_pool) {
            vrenFree(new_depth);
        } else {
            sceGxmUnmapMemory(new_depth);
            sceKernelFreeMemBlock(new_uid);
        }
        return false;
    }

    SceGxmDepthStencilSurface new_ds;
    r = sceGxmDepthStencilSurfaceInit(&new_ds,
                                      SCE_GXM_DEPTH_STENCIL_FORMAT_S8D24,
                                      SCE_GXM_DEPTH_STENCIL_SURFACE_TILED,
                                      sample_w, new_depth, NULL);
    if (r < 0) {
        vrenLog("gxm: live MSAA=%d DepthStencilSurfaceInit failed: 0x%08X", (int)mode, r);
        sceGxmDestroyRenderTarget(new_rt);
        if (new_from_pool) {
            vrenFree(new_depth);
        } else {
            sceGxmUnmapMemory(new_depth);
            sceKernelFreeMemBlock(new_uid);
        }
        return false;
    }

    sceGxmDepthStencilSurfaceSetForceLoadMode(&new_ds, SCE_GXM_DEPTH_STENCIL_FORCE_LOAD_DISABLED);
    sceGxmDepthStencilSurfaceSetForceStoreMode(&new_ds, SCE_GXM_DEPTH_STENCIL_FORCE_STORE_DISABLED);
    vrenGxmSetBgDepthVfp(&new_ds, g_vren.st.clear_depth);
    sceGxmDepthStencilSurfaceSetBackgroundStencil(&new_ds, (unsigned char)(g_vren.st.clear_stencil & 0xFF));

    /* Swap in the new render target & depth buffer and release the old ones */
    if (g_vren.main_rt) sceGxmDestroyRenderTarget(g_vren.main_rt);
    g_vren.main_rt = new_rt;

    if (g_vren.depth_data) {
        if (g_vren.depth_from_pool) {
            vrenFree(g_vren.depth_data);
        } else {
            sceGxmUnmapMemory(g_vren.depth_data);
            if (g_vren.depth_uid >= 0) sceKernelFreeMemBlock(g_vren.depth_uid);
        }
    }
    g_vren.depth_uid       = new_uid;
    g_vren.depth_data      = new_depth;
    g_vren.depth_from_pool = new_from_pool;
    g_vren.depth_surface   = new_ds;

    SceGxmColorSurfaceScaleMode scale_mode = (msaa != SCE_GXM_MULTISAMPLE_NONE)
                                             ? SCE_GXM_COLOR_SURFACE_SCALE_MSAA_DOWNSCALE
                                             : SCE_GXM_COLOR_SURFACE_SCALE_NONE;
    for (uint32_t i = 0; i < g_vren.num_buffers; ++i) {
        sceGxmColorSurfaceInit(&g_vren.fb_surface[i],
                               SCE_GXM_COLOR_FORMAT_U8U8U8U8_ABGR,
                               SCE_GXM_COLOR_SURFACE_LINEAR,
                               scale_mode,
                               SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT,
                               g_vren.fb_width, g_vren.fb_height, g_vren.fb_stride,
                               g_vren.fb_data[i]);
    }

    g_vren.cfg.msaa       = mode;
    g_vren.cached_fp      = NULL;
    g_vren.st.dirty_mask  = VREN_DIRTY_ALL;
    vrenFboInvalidateAll();
    vrenGxmInvalidateBindings();

    vrenLog("gxm: live MSAA switched -> %d (depth=%ux%u, pool=%d)",
            (int)mode, sample_w, sample_h, new_from_pool ? 1 : 0);
    return true;
}

bool vrenSetMsaaMode(VrenMsaaMode mode) {
    if (!g_vren.initialized || (unsigned)mode > (unsigned)VREN_MSAA_4X) return false;
    g_vren.ov.msaa_override = (int)mode + 1;
    if (g_vren.in_scene) {
        g_vren.ov.msaa_pending = true;
        return true;
    }
    return vrenGxmApplyMsaaMode(mode);
}

VrenMsaaMode vrenGetMsaaMode(void) {
    return g_vren.cfg.msaa;
}

void vrenGxmGetActiveTargetSize(uint32_t *out_w, uint32_t *out_h, bool *out_is_fbo) {
    GLuint fid = g_vren.st.bound_fbo;
    if (fid != 0 && fid < VREN_MAX_FBOS && g_vren.fbos[fid].used && g_vren.fbos[fid].rt_valid) {
        if (out_w)      *out_w      = g_vren.fbos[fid].width;
        if (out_h)      *out_h      = g_vren.fbos[fid].height;
        if (out_is_fbo) *out_is_fbo = true;
        return;
    }
    if (out_w)      *out_w      = g_vren.fb_width;
    if (out_h)      *out_h      = g_vren.fb_height;
    if (out_is_fbo) *out_is_fbo = false;
}

void vrenGxmEndCurrentScene(void) {
    vrenBatchFlushIfPending();
    if (!g_vren.in_scene || !g_vren.gxm_ctx) return;
    if (g_vren.scene_fbo == 0 && !g_vren.heartbeat_sent_in_frame) {
        sceGxmPadHeartbeat(&g_vren.fb_surface[g_vren.back_buf], g_vren.fb_sync[g_vren.back_buf]);
        g_vren.heartbeat_sent_in_frame = true;
    }
    sceGxmEndScene(g_vren.gxm_ctx, NULL, NULL);
    g_vren.in_scene            = false;
    g_vren.scene_has_ds        = false;
    g_vren.drew_in_scene       = false;
    g_vren.scissor_mask_valid  = false;
    g_vren.scissor_mask_active = false;
    g_vren.scissor_bit_dirty   = false;
}

void vrenSetFboDepthStore(bool enable) {
    g_vren.fbo_depth_store_off = !enable;
}

static bool fboHasUnalignedScissor(uint32_t rt_w, uint32_t rt_h) {
    if (!g_vren.st.scissor_enabled) return false;
    int x0 = g_vren.st.sc_x;
    int y0 = g_vren.st.sc_y;
    int x1 = x0 + g_vren.st.sc_w;
    int y1 = y0 + g_vren.st.sc_h;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > (int)rt_w) x1 = (int)rt_w;
    if (y1 > (int)rt_h) y1 = (int)rt_h;
    if (x1 <= x0 || y1 <= y0) return false;
    return (((uint32_t)x0 & 31u) != 0u) ||
           (((uint32_t)y0 & 31u) != 0u) ||
           (((uint32_t)x1 & 31u) != 0u && (uint32_t)x1 < rt_w) ||
           (((uint32_t)y1 & 31u) != 0u && (uint32_t)y1 < rt_h);
}

void vrenGxmEnsureScene(void) {
    if (g_vren.in_scene) {
        if (g_vren.scene_fbo == g_vren.st.bound_fbo) return;
        vrenGxmEndCurrentScene();
        g_vren.frame_fbo_switches++;
    }

    GLuint fid = g_vren.st.bound_fbo;
    int r = 0;
    bool has_ds = false;
    if (fid != 0) {
        if (fid >= VREN_MAX_FBOS || !g_vren.fbos[fid].used || !vrenFboEnsureReady(&g_vren.fbos[fid])) {
            g_vren.st.last_error = GL_INVALID_FRAMEBUFFER_OPERATION;
            return;
        }
        VrenFramebufferObj *f = &g_vren.fbos[fid];
        SceGxmDepthStencilSurface *ds = NULL;
        if (f->depth_rbo != 0 && f->depth_rbo < VREN_MAX_RBOS && g_vren.rbos[f->depth_rbo].valid) {
            VrenRenderbufferObj *rb = &g_vren.rbos[f->depth_rbo];
            ds = &rb->ds_surface;
            sceGxmDepthStencilSurfaceSetForceStoreMode(ds,
                g_vren.fbo_depth_store_off ? SCE_GXM_DEPTH_STENCIL_FORCE_STORE_DISABLED
                                           : SCE_GXM_DEPTH_STENCIL_FORCE_STORE_ENABLED);
            if (rb->clear_on_next_load) {
                sceGxmDepthStencilSurfaceSetForceLoadMode(ds, SCE_GXM_DEPTH_STENCIL_FORCE_LOAD_DISABLED);
                vrenGxmSetBgDepthVfp(ds, g_vren.st.clear_depth);
                sceGxmDepthStencilSurfaceSetBackgroundStencil(ds, (unsigned char)(g_vren.st.clear_stencil & 0xFF));
                rb->clear_on_next_load = false;
            } else {
                sceGxmDepthStencilSurfaceSetForceLoadMode(ds, SCE_GXM_DEPTH_STENCIL_FORCE_LOAD_ENABLED);
            }
        } else if (f->msaa_mode == SCE_GXM_MULTISAMPLE_NONE &&
                   (f->need_aux_ds || fboHasUnalignedScissor(f->width, f->height))) {
            f->need_aux_ds = true;
            ds = vrenFboAcquireAuxDs(f->width, f->height, &f->aux_ds_surface);
            if (ds) {
                vrenGxmSetBgDepthVfp(ds, g_vren.st.clear_depth);
                sceGxmDepthStencilSurfaceSetBackgroundStencil(ds, (unsigned char)(g_vren.st.clear_stencil & 0xFF));
            }
        }
        r = sceGxmBeginScene(g_vren.gxm_ctx, 0, f->rt, NULL, NULL, NULL, &f->color_surface, ds);
        g_vren.scene_fbo = fid;
        has_ds = (ds != NULL);
    } else {
        vrenGxmSetBgDepthVfp(&g_vren.depth_surface, g_vren.st.clear_depth);
        sceGxmDepthStencilSurfaceSetBackgroundStencil(&g_vren.depth_surface, (unsigned char)(g_vren.st.clear_stencil & 0xFF));
        r = sceGxmBeginScene(g_vren.gxm_ctx, 0, g_vren.main_rt, NULL, NULL,
                             g_vren.fb_sync[g_vren.back_buf],
                             &g_vren.fb_surface[g_vren.back_buf],
                             &g_vren.depth_surface);
        g_vren.scene_fbo = 0;
        has_ds = true;
    }
    if (r < 0) {
        vrenLog("gxm: sceGxmBeginScene(fbo=%u) failed: 0x%08X", g_vren.scene_fbo, r);
        return;
    }
    if (++g_vren.scene_serial == 0u) g_vren.scene_serial = 1u;
    if (g_vren.scene_fbo == 0) g_vren.main_fb_scenes_in_frame++;
    g_vren.scene_bg_depth      = g_vren.st.clear_depth;
    g_vren.scene_bg_stencil    = (uint8_t)(g_vren.st.clear_stencil & 0xFF);
    g_vren.in_scene            = true;
    g_vren.scene_has_ds        = has_ds;
    g_vren.drew_in_scene       = false;
    g_vren.scissor_mask_valid  = false;
    g_vren.scissor_mask_active = false;
    g_vren.scissor_bit_dirty   = false;
    g_vren.st.dirty_mask       = VREN_DIRTY_ALL;
    vrenGxmInvalidateBindings();
}

void vrenGxmShutdown(void) {
    if (!g_vren.gxm_ctx) return;

    vrenBatchShutdown();
    if (g_vren.in_scene) {
        sceGxmEndScene(g_vren.gxm_ctx, NULL, NULL);
        g_vren.in_scene = false;
    }
    sceGxmFinish(g_vren.gxm_ctx);
    sceGxmDisplayQueueFinish();

    /* Flush any deferred VP/FP/RT/shader releases while patcher and GXM are still alive */
    vrenGcFlushAll();

    vrenOverlayShutdown();
    vrenShaderDestroyAll();
    vrenFboDestroyAll();
    vrenTextureDestroyAll();
    if (g_vren.seq_idx_u16) {
        vrenFree(g_vren.seq_idx_u16);
        g_vren.seq_idx_u16 = NULL;
    }
    if (g_vren.seq_quad_idx_u16) {
        vrenFree(g_vren.seq_quad_idx_u16);
        g_vren.seq_quad_idx_u16 = NULL;
    }

    if (g_vren.patcher) {
        sceGxmShaderPatcherDestroy(g_vren.patcher);
        g_vren.patcher = NULL;
    }
    if (g_vren.patcher_buf_mem) {
        vrenFree(g_vren.patcher_buf_mem);
        g_vren.patcher_buf_mem = NULL;
    }

    if (g_vren.depth_data) {
        if (g_vren.depth_from_pool) {
            vrenFree(g_vren.depth_data);
        } else {
            sceGxmUnmapMemory(g_vren.depth_data);
        }
        g_vren.depth_data      = NULL;
        g_vren.depth_from_pool = false;
    }
    if (g_vren.depth_uid >= 0) {
        sceKernelFreeMemBlock(g_vren.depth_uid);
        g_vren.depth_uid = -1;
    }

    for (uint32_t i = 0; i < g_vren.num_buffers; ++i) {
        if (g_vren.fb_sync[i]) {
            sceGxmSyncObjectDestroy(g_vren.fb_sync[i]);
            g_vren.fb_sync[i] = NULL;
        }
        if (g_vren.fb_data[i]) {
            sceGxmUnmapMemory(g_vren.fb_data[i]);
            g_vren.fb_data[i] = NULL;
        }
        if (g_vren.fb_uid[i] >= 0) {
            sceKernelFreeMemBlock(g_vren.fb_uid[i]);
            g_vren.fb_uid[i] = -1;
        }
    }

    if (g_vren.main_rt) {
        sceGxmDestroyRenderTarget(g_vren.main_rt);
        g_vren.main_rt = NULL;
    }

    sceGxmDestroyContext(g_vren.gxm_ctx);
    g_vren.gxm_ctx = NULL;
    free(g_vren.gxm_host_mem);
    g_vren.gxm_host_mem = NULL;

    if (g_vren.usse_ring_mem)     sceGxmUnmapFragmentUsseMemory(g_vren.usse_ring_mem);
    if (g_vren.fragment_ring_mem) sceGxmUnmapMemory(g_vren.fragment_ring_mem);
    if (g_vren.vertex_ring_mem)   sceGxmUnmapMemory(g_vren.vertex_ring_mem);
    if (g_vren.vdm_ring_mem)      sceGxmUnmapMemory(g_vren.vdm_ring_mem);

    if (g_vren.usse_ring_uid >= 0)     sceKernelFreeMemBlock(g_vren.usse_ring_uid);
    if (g_vren.fragment_ring_uid >= 0) sceKernelFreeMemBlock(g_vren.fragment_ring_uid);
    if (g_vren.vertex_ring_uid >= 0)   sceKernelFreeMemBlock(g_vren.vertex_ring_uid);
    if (g_vren.vdm_ring_uid >= 0)      sceKernelFreeMemBlock(g_vren.vdm_ring_uid);

    vrenMemShutdown();
    sceGxmTerminate();
}

/* Public lifecycle & frame API */
bool vrenInit(const VrenConfig *user_cfg) {
    if (g_vren.initialized) return true;
    memset(&g_vren, 0, sizeof(g_vren));
    g_vren.vdm_ring_uid      = -1;
    g_vren.vertex_ring_uid   = -1;
    g_vren.fragment_ring_uid = -1;
    g_vren.usse_ring_uid     = -1;
    g_vren.depth_uid         = -1;
    g_vren.shacccg_modid     = -1;
    for (uint32_t i = 0; i < VREN_MAX_DISPLAY_BUFFERS; ++i) g_vren.fb_uid[i] = -1;

    VrenConfig cfg;
    if (user_cfg) cfg = *user_cfg;
    else          vrenDefaultConfig(&cfg);
    g_vren.cfg = cfg;
    g_vren.batch_enabled = cfg.enable_auto_batch;
    g_vren.alpha_tex_rgb_one = cfg.es1_alpha_textures;
    (void)vrenHasCore3();

    /* Resolve app title ID early so persistent disk .gxp shader cache uses <TITLEID> immediately */
    if (sceAppMgrAppParamGetString(0, 12, g_vren.ov.title_id, sizeof(g_vren.ov.title_id)) < 0 ||
        !g_vren.ov.title_id[0]) {
        strncpy(g_vren.ov.title_id, "DEFAULT", sizeof(g_vren.ov.title_id) - 1u);
    }

    vrenLogInit(cfg.log_path);
    vrenLog("VitaRender v%d.%d.%d starting (core3=%d)...",
            VREN_VERSION_MAJOR, VREN_VERSION_MINOR, VREN_VERSION_PATCH,
            vrenHasCore3() ? 1 : 0);

    if (!vrenGxmInit(&cfg)) {
        vrenLog("VitaRender init failed");
        vrenShutdown();
        return false;
    }

    vrenStateReset(g_vren.fb_width, g_vren.fb_height);

    /* Initialize SceShaccCg runtime compiler */
    if (!vrenInitShaderCompiler(cfg.shacccg_path)) {
        vrenLog("warn: runtime Cg compiler not ready (precompiled GXP only)");
    } else {
        vrenShaderInitInternalClear();
    }

    vrenScratchBeginFrame(0);
    g_vren.initialized = true;

    /* Load per-game overlay settings & init built-in UI renderer only if enabled */
    if (cfg.enable_overlay) {
        vrenOverlayInit();
    } else {
        g_vren.ov.splash_enabled = true;
        g_vren.ov.splash_sound   = true;
        g_vren.ov.game_theme_rgb = cfg.theme_color_rgb ? (cfg.theme_color_rgb & 0xFFFFFFu) : 0x38B6FFu;
    }

    /* Play built-in 3-second 3D VitaRender intro splash if enabled */
    if (cfg.show_splash && g_vren.ov.splash_enabled && g_vren.shacccg_ready) {
        vrenSplashRun();
    }

    vrenLog("VitaRender ready (VRAM free=%u KiB, RAM free=%u KiB)",
           vrenMemFree(VREN_MEM_VRAM) / 1024u, vrenMemFree(VREN_MEM_RAM) / 1024u);
    return true;
}

void vrenShutdown(void) {
    if (!g_vren.initialized && !g_vren.gxm_ctx) return;
    vrenLog("VitaRender shutting down after %llu frames", (unsigned long long)g_vren.frame_index);
    vrenGxmShutdown();
    g_vren.initialized = false;
    vrenLogShutdown();
}

bool vrenIsInitialized(void) {
    return g_vren.initialized;
}

void vrenSetWaitVblank(bool enable) {
    g_vren.cfg.wait_vblank = enable;
    if (!g_vren.ov.vsync_user_set) {
        g_vren.ov.vsync_mode = enable ? 0 : 1;
    }
}

void vrenSwapBuffersEx(bool wait_vblank, bool update_common_dialog) {
    if (!g_vren.initialized) return;

    vrenBatchFlushIfPending();
    if (g_vren.in_scene && g_vren.scene_fbo != 0) {
        vrenGxmEndCurrentScene();
    }

    /* Update telemetry and menu input before opening a scene so idle HUD=Off frames skip empty scenes */
    bool ov_need_draw = false;
    if (!g_vren.in_splash && g_vren.cfg.enable_overlay && g_vren.ov.ready) {
        ov_need_draw = vrenOverlayUpdate();
    }

    GLuint prev_fbo = g_vren.st.bound_fbo;
    if (g_vren.in_scene || ov_need_draw || g_vren.main_fb_scenes_in_frame == 0u) {
        g_vren.st.bound_fbo = 0;
        vrenGxmEnsureScene();
        if (!g_vren.in_scene) {
            g_vren.st.bound_fbo = prev_fbo;
            return;
        }
        if (ov_need_draw) {
            vrenOverlayDraw();
        }
        vrenBatchFlushIfPending();
        if (!g_vren.heartbeat_sent_in_frame) {
            sceGxmPadHeartbeat(&g_vren.fb_surface[g_vren.back_buf], g_vren.fb_sync[g_vren.back_buf]);
            g_vren.heartbeat_sent_in_frame = true;
        }
        sceGxmEndScene(g_vren.gxm_ctx, NULL, NULL);
        g_vren.in_scene            = false;
        g_vren.scene_has_ds        = false;
        g_vren.drew_in_scene       = false;
        g_vren.scissor_mask_valid  = false;
        g_vren.scissor_mask_active = false;
        g_vren.scissor_bit_dirty   = false;
        g_vren.st.bound_fbo        = prev_fbo;
    }

    if (update_common_dialog || g_vren.common_dialog_active) {
        SceCommonDialogUpdateParam up;
        memset(&up, 0, sizeof(up));
        up.renderTarget.colorFormat    = SCE_GXM_COLOR_FORMAT_U8U8U8U8_ABGR;
        up.renderTarget.surfaceType    = SCE_GXM_COLOR_SURFACE_LINEAR;
        up.renderTarget.width          = g_vren.fb_width;
        up.renderTarget.height         = g_vren.fb_height;
        up.renderTarget.strideInPixels = g_vren.fb_stride;
        up.renderTarget.colorSurfaceData = g_vren.fb_data[g_vren.back_buf];
        up.renderTarget.depthSurfaceData = g_vren.depth_data;
        up.displaySyncObject           = g_vren.fb_sync[g_vren.back_buf];
        sceCommonDialogUpdate(&up);
    }

    int wait_vb = (wait_vblank && g_vren.cfg.wait_vblank) ? 1 : 0;
    if (!g_vren.in_splash && g_vren.cfg.enable_overlay && g_vren.ov.ready) {
        if (!wait_vblank && !g_vren.ov.vsync_user_set) {
            wait_vb = 0;
        } else if (g_vren.ov.vsync_mode == 1) {
            wait_vb = 0; /* Uncapped  */
        } else if (g_vren.ov.vsync_mode == 2) {
            wait_vb = 2; /* Lock 30   */
        } else {
            wait_vb = 1; /* V-Sync 60 */
        }
    }

    /* Enforce strict 30.0 FPS pacing (33,333 us) in Lock30 mode on both Vita HW & Vita3K */
    if (wait_vb == 2) {
        static SceUInt64 s_last_lock30_us = 0;
        SceUInt64 now = sceKernelGetProcessTimeWide();
        if (s_last_lock30_us != 0) {
            SceUInt64 elapsed = now - s_last_lock30_us;
            if (elapsed < 33333u) {
                sceKernelDelayThread((SceUInt)(33333u - elapsed));
                now = sceKernelGetProcessTimeWide();
            }
        }
        s_last_lock30_us = now;
    }

    VrenDisplayPayload payload;
    payload.address     = g_vren.fb_data[g_vren.back_buf];
    payload.pitch       = g_vren.fb_stride;
    payload.width       = g_vren.fb_width;
    payload.height      = g_vren.fb_height;
    payload.wait_vblank = wait_vb;

    sceGxmDisplayQueueAddEntry(g_vren.fb_sync[g_vren.front_buf],
                               g_vren.fb_sync[g_vren.back_buf],
                               &payload);

    g_vren.front_buf = g_vren.back_buf;
    g_vren.back_buf  = (g_vren.back_buf + 1u) % g_vren.num_buffers;
    g_vren.frame_index++;
    g_vren.main_fb_scenes_in_frame = 0u;
    g_vren.heartbeat_sent_in_frame = false;
    g_vren.frame_draws         = 0;
    g_vren.frame_tris          = 0;
    g_vren.frame_fbo_switches  = 0;
    g_vren.frame_prog_switches = 0;
    g_vren.last_draw_prog      = 0;
    g_vren.frame_vbo_draws     = 0;
    g_vren.frame_client_draws  = 0;
    g_vren.frame_ubuf_bytes    = 0;
    g_vren.frame_vp_misses     = 0;
    g_vren.frame_fp_misses     = 0;
    g_vren.frame_tex_uploads   = 0;

    vrenScratchBeginFrame(g_vren.frame_index);
    vrenGcTick(g_vren.frame_index);

    if (g_vren.ov.msaa_pending) {
        g_vren.ov.msaa_pending = false;
        VrenMsaaMode want = (g_vren.ov.msaa_override == 0)
                            ? g_vren.app_default_msaa
                            : (VrenMsaaMode)(g_vren.ov.msaa_override - 1);
        if (!vrenGxmApplyMsaaMode(want)) {
            g_vren.ov.msaa_override = (int)g_vren.cfg.msaa + 1;
        }
    }
}

void vrenSwapBuffers(bool wait_vblank) {
    vrenSwapBuffersEx(wait_vblank, false);
}

void vrenSetEs1AlphaTextures(bool enable) {
    g_vren.alpha_tex_rgb_one = enable;
}

void vrenSetCommonDialogActive(bool active) {
    g_vren.common_dialog_active = active;
}

void vrenFinish(void) {
    if (g_vren.gxm_ctx) {
        sceGxmFinish(g_vren.gxm_ctx);
    }
}

uint64_t vrenGetFrameIndex(void) {
    return g_vren.frame_index;
}

void vrenGetFrameStats(VrenFrameStats *out) {
    if (!out) return;
    out->frame_index        = g_vren.frame_index;
    out->draw_calls         = g_vren.frame_draws;
    out->triangles          = g_vren.frame_tris;
    out->scratch_used_bytes = vrenScratchUsed();
    out->gc_pending_count   = vrenGcPendingCount();
}

SceGxmContext *vrenGetGxmContext(void) {
    return g_vren.gxm_ctx;
}

SceGxmShaderPatcher *vrenGetShaderPatcher(void) {
    return g_vren.patcher;
}

uint32_t vrenGetWidth(void) {
    return g_vren.fb_width;
}

uint32_t vrenGetHeight(void) {
    return g_vren.fb_height;
}
