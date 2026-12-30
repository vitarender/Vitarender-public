#ifndef VREN_INTERNAL_H
#define VREN_INTERNAL_H

#include "vitarender.h"
#include "vren_gl.h"

#include <arm_neon.h>
#include <string.h>
#include <psp2/ctrl.h>
#include <psp2/touch.h>
#include <psp2/display.h>
#include <psp2/gxm.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/modulemgr.h>
#include <psp2/kernel/clib.h>
#include <psp2/shacccg.h>

#define VREN_MAX_DISPLAY_BUFFERS  3
#define VREN_GC_RING_SLOTS        6
#define VREN_MAX_BUFFERS          2048
#define VREN_MAX_TEXTURES         4096
#define VREN_MAX_TEX_UNITS        16
#define VREN_MAX_RBOS             64
#define VREN_MAX_FBOS             64
#define VREN_MAX_SHADERS          256
#define VREN_MAX_PROGRAMS         256
#define VREN_MAX_ATTRIBS          16
#define VREN_MAX_UNIFORMS         64
#define VREN_MAX_SAMPLERS         16
#define VREN_MAX_VP_CACHE         32
#define VREN_MAX_FP_CACHE         64

#define VREN_ALIGN_UP(v, a) (((v) + ((a) - 1u)) & ~((a) - 1u))

/* Display queue callback payload */
typedef struct VrenDisplayPayload {
    void    *address;
    uint32_t pitch;
    uint32_t width;
    uint32_t height;
    int      wait_vblank;
} VrenDisplayPayload;

/* GPU buffer object (VBO / IBO) */
typedef struct VrenBufferObj {
    bool      used;
    bool      external;
    void     *data;
    uint32_t  size;
    GLenum    usage;
    uint32_t  last_used_scene;
    uint64_t  last_used_frame;
    uint8_t   cow_this_frame;
} VrenBufferObj;

/* GPU texture object */
typedef struct VrenTextureObj {
    bool                 used;
    bool                 valid;
    bool                 is_fbo_target;
    bool                 is_tiled_fbo;
    bool                 is_linear_strided;
    bool                 is_swizzled;
    bool                 is_cube;
    bool                 is_paletted;
    void                *data;
    void                *palette_data;
    uint32_t             alloc_bytes;
    uint32_t             cube_face_stride;
    uint32_t             width;
    uint32_t             height;
    uint32_t             stride_px;
    uint32_t             bpp;         /* Uncompressed bytes/pixel (0 for block-compressed) */
    uint32_t             block_bytes; /* BC1=8, BC2/BC3=16 (0 for uncompressed)            */
    uint32_t             mip_count;   /* Uploaded mip levels (1 = base level only)         */
    SceGxmTextureFormat  gxm_fmt;
    SceGxmTexture        gxm_tex;
    GLint                min_filter;
    GLint                mag_filter;
    GLint                wrap_s;
    GLint                wrap_t;
    uint32_t             last_used_scene;
    uint64_t             last_used_frame;
    uint8_t              cow_this_frame;
} VrenTextureObj;

/* Renderbuffer object (depth/stencil) */
typedef struct VrenRenderbufferObj {
    bool                      used;
    bool                      valid;
    bool                      clear_on_next_load;
    bool                      stencil_written;
    void                     *data;
    uint32_t                  width;
    uint32_t                  height;
    uint32_t                  stride_samples;
    SceGxmMultisampleMode     msaa_mode;
    SceGxmDepthStencilSurface ds_surface;
} VrenRenderbufferObj;

/* Framebuffer object */
typedef struct VrenFramebufferObj {
    bool                  used;
    GLuint                color_tex;
    GLuint                depth_rbo;
    uint32_t              width;
    uint32_t              height;
    SceGxmMultisampleMode msaa_mode;
    SceGxmRenderTarget   *rt;
    SceGxmColorSurface    color_surface;
    SceGxmDepthStencilSurface aux_ds_surface;
    bool                  need_aux_ds;
    bool                  rt_valid;
    bool                  dirty;
} VrenFramebufferObj;

/* Compiled shader object */
typedef struct VrenShaderObj {
    bool                  used;
    GLenum                type;          /* GL_VERTEX_SHADER / GL_FRAGMENT_SHADER */
    char                 *source;        /* Cg source string (owned, optional)    */
    uint32_t              source_len;
    void                 *gxp_data;      /* 16-byte aligned SceGxmProgram binary  */
    uint32_t              gxp_size;
    SceGxmShaderPatcherId patcher_id;
    bool                  compiled;
    bool                  delete_pending;
    char                  info_log[512];
} VrenShaderObj;

/* Pipeline state dirty bitmask (avoids redundant sceGxmSet* calls per draw) */
#define VREN_DIRTY_VIEWPORT (1u << 0)
#define VREN_DIRTY_SCISSOR  (1u << 1)
#define VREN_DIRTY_DEPTH    (1u << 2)
#define VREN_DIRTY_CULL     (1u << 3)
#define VREN_DIRTY_POLY     (1u << 4)
#define VREN_DIRTY_BIAS     (1u << 5)
#define VREN_DIRTY_STENCIL  (1u << 6)
#define VREN_DIRTY_ALL      0x7Fu

/* Cached uniform metadata */
typedef struct VrenUniformSlot {
    const SceGxmProgramParameter *param;
    char     name[64];
    bool     is_vertex;
    bool     is_sampler;
    bool     is_cube;
    bool     direct_f32;    /* True when param maps to contiguous F32 bytes at byte_offset */
    uint32_t byte_offset;   /* Direct byte offset inside v_ubuf_shadow / f_ubuf_shadow     */
    uint32_t component_count;
    uint32_t array_size;
    uint32_t total_floats;
    int      sampler_unit;  /* Bound GL texture unit for sampler uniforms                  */
    uint32_t res_index;     /* Hardware resource index for samplers                        */
} VrenUniformSlot;

/* Cached patched vertex program variant (keyed by attribute layout) */
typedef struct VrenPatchedVP {
    bool                 valid;
    uint64_t             layout_hash;
    SceGxmVertexProgram *program;
} VrenPatchedVP;

/* Cached patched fragment program variant (keyed by blend info + vertex program + msaa) */
typedef struct VrenPatchedFP {
    bool                   valid;
    uint32_t               blend_key;
    uint8_t                msaa_mode;
    const SceGxmProgram   *vp_gxp;
    SceGxmFragmentProgram *program;
} VrenPatchedFP;

/* Attribute explicit binding (glBindAttribLocation) */
typedef struct VrenAttribBind {
    bool     bound;
    uint32_t index;
    char     name[64];
} VrenAttribBind;

/* Pre-reflected vertex shader input attribute (computed once at glLinkProgram) */
typedef struct VrenReflectedAttrib {
    uint32_t loc;
    uint16_t reg_index;
} VrenReflectedAttrib;

/* Linked shader program */
typedef struct VrenProgramObj {
    bool                 used;
    bool                 linked;
    bool                 v_ubuf_dirty;
    bool                 f_ubuf_dirty;
    GLuint               vs_id;
    GLuint               fs_id;
    uint8_t             *v_ubuf_shadow;
    uint32_t             v_ubuf_size;
    uint8_t             *f_ubuf_shadow;
    uint32_t             f_ubuf_size;
    VrenAttribBind       attrib_binds[VREN_MAX_ATTRIBS];
    VrenReflectedAttrib  reflected_attrs[VREN_MAX_ATTRIBS];
    uint32_t             reflected_attr_count;
    VrenUniformSlot      uniforms[VREN_MAX_UNIFORMS];
    uint32_t             uniform_count;
    uint8_t              sampler_slots[VREN_MAX_SAMPLERS];
    uint32_t             sampler_count;
    VrenPatchedVP        vp_cache[VREN_MAX_VP_CACHE];
    VrenPatchedFP        fp_cache[VREN_MAX_FP_CACHE];
    int                  last_vp_idx;
    int                  last_fp_idx;
    int                  next_vp_evict;
    int                  next_fp_evict;
    char                 info_log[512];
} VrenProgramObj;

/* Vertex attribute pointer state */
typedef struct VrenAttribState {
    bool        enabled;
    GLint       size;
    GLenum      type;
    GLboolean   normalized;
    GLsizei     stride;
    uint32_t    eff_stride;
    uint8_t     gxm_fmt;
    const void *pointer;
    GLuint      vbo_id;
} VrenAttribState;

/* Pipeline state */
typedef struct VrenState {
    GLenum    last_error;

    /* Viewport & scissor */
    GLint     vp_x, vp_y;
    GLsizei   vp_w, vp_h;
    float     depth_near, depth_far;
    bool      scissor_enabled;
    GLint     sc_x, sc_y;
    GLsizei   sc_w, sc_h;

    /* Clear values */
    float     clear_color[4];
    float     clear_depth;
    int       clear_stencil;

    /* Depth / stencil / cull / polygon / color mask */
    bool      depth_test;
    GLenum    depth_func;
    bool      depth_mask;
    bool      stencil_test;
    GLenum    stencil_func;
    GLint     stencil_ref;
    GLuint    stencil_mask;
    GLuint    stencil_wmask;
    GLenum    stencil_sfail;
    GLenum    stencil_dpfail;
    GLenum    stencil_dppass;
    bool      cull_enabled;
    GLenum    cull_mode;
    GLenum    front_face;
    GLenum    polygon_mode;
    float     line_width;
    float     point_size;
    bool      poly_offset_enabled;
    float     poly_offset_factor;
    float     poly_offset_units;
    uint8_t   color_mask; /* SceGxmColorMask bitmask */

    /* Blending */
    bool      blend_enabled;
    GLenum    blend_src_rgb, blend_dst_rgb;
    GLenum    blend_src_a,   blend_dst_a;
    GLenum    blend_eq_rgb,  blend_eq_a;

    /* Bindings */
    GLuint         bound_vbo;
    GLuint         bound_ibo;
    GLuint         bound_fbo;
    GLuint         bound_rbo;
    uint32_t       active_tex_unit;
    GLuint         bound_tex[VREN_MAX_TEX_UNITS];
    GLuint         bound_tex_cube[VREN_MAX_TEX_UNITS];
    GLuint         active_program;
    VrenAttribState attribs[VREN_MAX_ATTRIBS];
    uint16_t       client_attr_mask;

    GLint     unpack_align;
    GLint     pack_align;
    uint32_t  dirty_mask;
    bool      blend_dirty;
    bool      attrib_layout_dirty;
    uint32_t  attrib_ptr_gen;
    uint32_t  attrib_fmt_gen;
    SceGxmBlendInfo cached_blend;
    uint32_t  cached_blend_key;
} VrenState;

/* Global runtime context */
typedef struct VrenRuntime {
    bool                  initialized;
    VrenConfig             cfg;

    /* SceGxm objects */
    SceGxmContext        *gxm_ctx;
    void                 *gxm_host_mem;
    SceUID                vdm_ring_uid;
    SceUID                vertex_ring_uid;
    SceUID                fragment_ring_uid;
    SceUID                usse_ring_uid;
    void                 *vdm_ring_mem;
    void                 *vertex_ring_mem;
    void                 *fragment_ring_mem;
    void                 *usse_ring_mem;
    unsigned int          usse_ring_offset;

    SceGxmShaderPatcher  *patcher;
    void                 *patcher_buf_mem;

    SceGxmRenderTarget   *main_rt;
    uint32_t              fb_width;
    uint32_t              fb_height;
    uint32_t              fb_stride;
    uint32_t              num_buffers;
    uint32_t              front_buf;
    uint32_t              back_buf;
    SceUID                fb_uid[VREN_MAX_DISPLAY_BUFFERS];
    void                 *fb_data[VREN_MAX_DISPLAY_BUFFERS];
    SceGxmColorSurface    fb_surface[VREN_MAX_DISPLAY_BUFFERS];
    SceGxmSyncObject     *fb_sync[VREN_MAX_DISPLAY_BUFFERS];

    SceUID                depth_uid;
    void                 *depth_data;
    bool                  depth_from_pool;
    SceGxmDepthStencilSurface depth_surface;
    VrenMsaaMode          app_default_msaa;

    /* Pre-built sequential 16-bit index buffers for zero-copy glDrawArrays & 2D quad batches */
    uint16_t             *seq_idx_u16;
    uint16_t             *seq_quad_idx_u16;

    /* Fallback 1x1 white textures for unbound samplers */
    SceGxmTexture         fallback_tex;
    void                 *fallback_tex_data;
    SceGxmTexture         fallback_cube_tex;
    void                 *fallback_cube_data;

    /* Frame / scene tracking */
    bool                  in_scene;
    bool                  drew_in_scene;
    bool                  in_splash;
    bool                  scene_has_ds;
    bool                  heartbeat_sent_in_frame;
    bool                  fbo_depth_store_off;
    bool                  scissor_mask_valid;
    bool                  scissor_mask_active;
    bool                  scissor_bit_dirty;
    int                   scissor_mask_rect[4];
    GLuint                scene_fbo;
    uint32_t              scene_serial;
    uint32_t              main_fb_scenes_in_frame;
    void                 *fbo_aux_ds_data;
    uint32_t              fbo_aux_ds_w;
    uint32_t              fbo_aux_ds_h;
    float                 scene_bg_depth;
    uint8_t               scene_bg_stencil;
    uint64_t              frame_index;
    uint32_t              frame_draws;
    uint32_t              frame_tris;
    uint32_t              frame_fbo_switches;
    uint32_t              frame_prog_switches;
    GLuint                last_draw_prog;
    uint32_t              frame_vbo_draws;
    uint32_t              frame_client_draws;
    uint32_t              frame_ubuf_bytes;
    uint32_t              frame_vp_misses;
    uint32_t              frame_fp_misses;
    uint32_t              frame_tex_uploads;

    /* Live SceGxmContext binding cache (reset per scene / glClear) */
    SceGxmVertexProgram   *cur_vp;
    SceGxmFragmentProgram *cur_fp;
    GLuint                 cur_v_ubuf_prog;
    GLuint                 cur_f_ubuf_prog;
    GLuint                 cur_sampler_prog;
    uint32_t               cur_sampler_gen;
    uint32_t               tex_bind_gen;
    const SceGxmTexture   *cur_frag_tex[VREN_MAX_TEX_UNITS];
    const SceGxmTexture   *cur_vtx_tex[VREN_MAX_TEX_UNITS];
    const void            *cur_stream_ptr[SCE_GXM_MAX_VERTEX_STREAMS];
    uint32_t               cur_poly_mode;
    uint32_t               cur_point_line_w;

    /* Fast-path VP/FP draw caches (skip layout hashing & variant lookup when unchanged) */
    bool                   cached_vp_valid;
    GLuint                 cached_vp_prog;
    uint8_t                cached_vp_idx_src;
    SceGxmVertexProgram   *cached_vp;
    uint32_t               cached_stream_count;
    GLuint                 cached_stream_vbo[SCE_GXM_MAX_VERTEX_STREAMS];
    uint32_t               cached_stream_stride[SCE_GXM_MAX_VERTEX_STREAMS];
    uintptr_t              cached_stream_base_off[SCE_GXM_MAX_VERTEX_STREAMS];

    /* Fast-path client-array VP cache (DrawPrimitiveUP / DrawIndexedPrimitiveUP) */
    bool                   cached_cli_vp_valid;
    GLuint                 cached_cli_vp_prog;
    uint8_t                cached_cli_vp_idx_src;
    uint32_t               cached_cli_fmt_gen;
    SceGxmVertexProgram   *cached_cli_vp;
    uint32_t               cached_cli_stream_count;
    uint32_t               cached_cli_stream_stride[SCE_GXM_MAX_VERTEX_STREAMS];
    uint8_t                cached_cli_stream_lead_loc[SCE_GXM_MAX_VERTEX_STREAMS];
    uint8_t                cached_cli_attr_count;
    uint8_t                cached_cli_attr_loc[SCE_GXM_MAX_VERTEX_ATTRIBUTES];
    uint8_t                cached_cli_attr_stream[SCE_GXM_MAX_VERTEX_ATTRIBUTES];
    uint16_t               cached_cli_attr_off[SCE_GXM_MAX_VERTEX_ATTRIBUTES];

    SceGxmFragmentProgram *cached_fp;
    GLuint                 cached_fp_prog;
    uint8_t                cached_fp_msaa;

    /* Overlay, 4-tab in-game menu & Dev Tools */
    struct {
        bool     ready;
        bool     menu_open;
        int      hud_mode;        /* 0=Off, 1=Compact, 2=Full, 3=FPS Only         */
        int      hud_corner;      /* 0=TL, 1=TR, 2=BL, 3=BR                       */
        bool     hud_show_graph;  /* Compact sparkline toggle                     */
        bool     hud_show_cpu;    /* Show CPU stats in HUD                        */
        bool     hud_show_gpu;    /* Show GPU/Temp in HUD                         */
        bool     hud_show_mem;    /* Show VRAM/RAM in HUD                         */
        int      vsync_mode;      /* 0=VSync60, 1=Uncapped, 2=Lock30              */
        bool     vsync_user_set;  /* True if user/config explicitly overrode VSync*/
        int      clock_preset;    /* 0=AppDefault, 1=Balanced, 2=Max              */
        int      tex_filter;      /* 0=AppDefault, 1=ForceLinear, 2=ForceNearest  */
        int      msaa_override;   /* 0=AppDefault, 1=Off(1x), 2=2x, 3=4x          */
        bool     msaa_pending;    /* Apply live MSAA switch between frames        */
        bool     splash_enabled;     /* 3s intro splash on boot                      */
        bool     splash_sound;       /* Play procedural studio chime during splash   */
        bool     touch_shot_enabled; /* Tap performance HUD to save JPG screenshot   */
        int      shot_delay;         /* >0: countdown frames before JPG capture      */
        uint32_t game_theme_rgb;     /* Per-game default accent 0xRRGGBB             */
        int      ui_theme;        /* 0=Game Default, 1..7=built-in theme preset   */
        bool     wireframe;       /* Dev: Force triangle wireframe                */
        int      cull_override;   /* Dev: 0=AppDefault, 1=NoCull, 2=FlipFrontBack */
        bool     depth_disable;   /* Dev: Force depth test OFF                    */
        bool     force_opaque;    /* Dev: Force alpha blend OFF                   */
        bool     null_gpu;        /* Dev: Skip sceGxmDraw (isolate CPU vs GPU)    */
        bool     dump_next_frame; /* Dev: Armed 1-frame draw-call trace dump      */
        bool     dump_active;     /* Dev: Currently recording draw trace          */
        SceUID   dump_fd;
        bool     take_screenshot; /* Dev: Armed framebuffer BMP capture           */
        bool     live_log_enabled;/* Continuous crash-safe support log writing    */
        uint32_t render_w;        /* Reported internal game render width (0=fb)   */
        uint32_t render_h;        /* Reported internal game render height (0=fb)  */
        char     title_id[16];
    } ov;

    /* Internal clear pipeline */
    GLuint                clear_prog;
    GLint                 clear_u_color;
    GLint                 clear_u_depth;
    uint16_t              clear_pos_reg;
    void                 *clear_vtx_gpu;
    void                 *clear_idx_gpu;
    bool                  clear_ready;

    /* Optional client-array small-draw auto-batcher (default disabled) */
    bool                  batch_enabled;
    bool                  alpha_tex_rgb_one;
    bool                  common_dialog_active;
    void                (*ffp_flush_fn)(void);
    bool                  ffp_batch_pending;
    bool                  batch_layout_valid;
    uint8_t               batch_idx_kind; /* 0=custom, 1=seq_idx_u16, 2=seq_quad_idx_u16 */
    uint32_t              batch_idx_count;
    uint32_t              batch_vtx_count;
    uint32_t              batch_stride;
    GLuint                batch_prog;
    uint16_t              batch_attr_mask;
    uint32_t              batch_ptr_gen;
    uint32_t              batch_fmt_gen;
    uintptr_t             batch_min_ptr;
    uint8_t               batch_attr_size[VREN_MAX_ATTRIBS];
    uint16_t              batch_attr_off[VREN_MAX_ATTRIBS];
    GLenum                batch_attr_type[VREN_MAX_ATTRIBS];
    GLboolean             batch_attr_norm[VREN_MAX_ATTRIBS];
    SceGxmVertexProgram  *batch_vp;
    GLuint                batch_vp_prog;
    uint32_t              batch_vp_stride;
    uint16_t              batch_vp_mask;
    uint64_t              batch_vp_hash;
    uint8_t              *batch_verts;
    uint16_t             *batch_indices;

    /* Compiler & disk .gxp shader cache state */
    bool                  shacccg_ready;
    SceUID                shacccg_modid;
    bool                  skip_shader_disk_cache;
    bool                  use_common_shader_cache;
    bool                  shader_cache_dir_ready;
    uint32_t              shader_cache_hits;
    uint32_t              shader_cache_misses;

    /* O(1) free-slot hints for GL object tables */
    GLuint                 next_free_buf;
    GLuint                 next_free_tex;
    GLuint                 next_free_rbo;
    GLuint                 next_free_fbo;

    /* Object tables */
    VrenBufferObj          buffers[VREN_MAX_BUFFERS];
    VrenTextureObj         textures[VREN_MAX_TEXTURES];
    VrenRenderbufferObj    rbos[VREN_MAX_RBOS];
    VrenFramebufferObj     fbos[VREN_MAX_FBOS];
    VrenShaderObj          shaders[VREN_MAX_SHADERS];
    VrenProgramObj         programs[VREN_MAX_PROGRAMS];

    /* GL pipeline state */
    VrenState              st;
} VrenRuntime;

extern VrenRuntime g_vren;

/*
 * PS Vita OS system modules (libSceGxm) use ARM AAPCS-VFP (hard-float) ABI
 * for floating-point parameters even when user code is built with vitasdk-softfp.
 */
#ifndef __ARM_PCS_VFP
typedef void (__attribute__((pcs("aapcs-vfp"))) *VrenFnGxmSetViewport)(
    SceGxmContext *, float, float, float, float, float, float);
typedef void (__attribute__((pcs("aapcs-vfp"))) *VrenFnGxmSetBgDepth)(
    SceGxmDepthStencilSurface *, float);

static inline void vrenGxmSetViewportVfp(SceGxmContext *ctx,
                                        float x_off, float x_scale,
                                        float y_off, float y_scale,
                                        float z_off, float z_scale) {
    VrenFnGxmSetViewport fn = (VrenFnGxmSetViewport)(void *)sceGxmSetViewport;
    fn(ctx, x_off, x_scale, y_off, y_scale, z_off, z_scale);
}

static inline void vrenGxmSetBgDepthVfp(SceGxmDepthStencilSurface *ds, float depth) {
    VrenFnGxmSetBgDepth fn = (VrenFnGxmSetBgDepth)(void *)sceGxmDepthStencilSurfaceSetBackgroundDepth;
    fn(ds, depth);
}
#else
static inline void vrenGxmSetViewportVfp(SceGxmContext *ctx,
                                        float x_off, float x_scale,
                                        float y_off, float y_scale,
                                        float z_off, float z_scale) {
    sceGxmSetViewport(ctx, x_off, x_scale, y_off, y_scale, z_off, z_scale);
}

static inline void vrenGxmSetBgDepthVfp(SceGxmDepthStencilSurface *ds, float depth) {
    sceGxmDepthStencilSurfaceSetBackgroundDepth(ds, depth);
}
#endif

/* Internal module hooks */
void vrenLogInit(const char *path);
void vrenLogShutdown(void);

bool vrenMemInit(const VrenConfig *cfg);
void vrenMemShutdown(void);
void vrenMemGetUsseBase(VrenMemPool pool, void **base, uint32_t *size, unsigned int *offset);
void vrenScratchBeginFrame(uint64_t frame_index);
void vrenGcTick(uint64_t frame_index);
void vrenGcFlushAll(void);
uint32_t vrenGcPendingCount(void);
void vrenDeferredReleaseVP(SceGxmVertexProgram *vp);
void vrenDeferredReleaseFP(SceGxmFragmentProgram *fp);
void vrenDeferredUnregisterShader(SceGxmShaderPatcherId id);
void vrenDeferredHeapFree(void *ptr);
void vrenDeferredDestroyRT(SceGxmRenderTarget *rt);

bool vrenGxmInit(const VrenConfig *cfg);
void vrenGxmShutdown(void);
bool vrenGxmApplyMsaaMode(VrenMsaaMode mode);
void vrenGxmEnsureScene(void);
void vrenGxmEndCurrentScene(void);
void vrenGxmGetActiveTargetSize(uint32_t *out_w, uint32_t *out_h, bool *out_is_fbo);

bool vrenShaderInitInternalClear(void);
void vrenShaderDestroyAll(void);
bool vrenCompileCgToGxp(const char *src, uint32_t src_len, GLenum stage,
                       void **out_gxp, uint32_t *out_size,
                       char *log_buf, uint32_t log_cap);

void vrenTextureInitFallback(void);
void vrenTextureDestroyAll(void);
void vrenTextureApplyParams(VrenTextureObj *t);
void vrenTextureReapplyAllParams(void);
bool vrenTexturePrepareForFbo(VrenTextureObj *t, uint32_t *out_stride_px);

void vrenFboDestroyAll(void);
void vrenFboInvalidateAll(void);
void vrenFboNotifyTexChanged(GLuint tex_id, bool deleted);
void vrenFboNotifyRboChanged(GLuint rbo_id, bool deleted);
bool vrenFboEnsureReady(VrenFramebufferObj *fbo);
SceGxmDepthStencilSurface *vrenFboAcquireAuxDs(uint32_t w, uint32_t h, SceGxmDepthStencilSurface *out_ds);

void  vrenOverlayInit(void);
void  vrenOverlayShutdown(void);
bool  vrenOverlayUpdate(void);
void  vrenOverlayDraw(void);
void  vrenOverlayRender(void);
void  vrenOverlayGetThemeRgb(float *r, float *g, float *b);
void  vrenOverlayOnDraw(GLenum mode, uint32_t idx_count, uint32_t tris);
void  vrenOverlayBeginUi(void);
void  vrenOverlayDrawRect(float x, float y, float w, float h, float r, float g, float b, float a);
void  vrenOverlayDrawLine(float x0, float y0, float x1, float y1, float thick, float r, float g, float b, float a);
float vrenOverlayMeasureText(float scale, const char *text);
void  vrenOverlayDrawText(float x, float y, float scale, float r, float g, float b, float a, const char *text);
void  vrenOverlayEndUi(void);

/* Input interceptor internal hooks */
void  vrenInputSetRealCtrlPeek(int (*fn)(int, SceCtrlData *, int));
void  vrenInputSetRealTouchPeek(int (*fn)(SceUInt32, SceTouchData *, SceUInt32));
void  vrenInputSetMenuOpen(bool open);
void  vrenInputConsumeTouch(int frames);
void  vrenInputTickGrace(void);
int   vrenInputPollReal(SceCtrlData *out);
int   vrenInputPollTouchFront(SceTouchData *out);
bool  vrenIsTouchBlocked(void);

/* Self-contained Baseline JPEG screenshot encoder */
bool  vrenWriteJpegRgba(const char *path, const uint8_t *rgba,
                        uint32_t width, uint32_t height, uint32_t stride_px, int quality);

void vrenSplashRun(void);

static inline int vrenBgCpuAffinity(int fallback_mask) {
    return vrenHasCore3() ? (int)VREN_CPU_MASK_CORE3 : fallback_mask;
}

void vrenStateReset(uint32_t fb_w, uint32_t fb_h);
void vrenStateApplyToGxm(void);
void vrenGxmInvalidateBindings(void);
void vrenBatchShutdown(void);
SceGxmBlendInfo vrenStateBuildBlendInfo(void);

static inline void vrenBatchFlushIfPending(void) {
    if (__builtin_expect(g_vren.ffp_batch_pending, 0)) {
        if (g_vren.ffp_flush_fn) g_vren.ffp_flush_fn();
    }
    if (__builtin_expect(g_vren.batch_idx_count != 0u, 0)) {
        vrenFlushBatch();
    }
}

/* Fast 64-byte NEON burst copy for uncached GPU / framebuffer transfers */
static inline void vrenFastCopy(void *dst_p, const void *src_p, size_t bytes) {
    uint8_t       *dst = (uint8_t *)dst_p;
    const uint8_t *src = (const uint8_t *)src_p;
    while (bytes >= 64u) {
        __builtin_prefetch(src + 128, 0, 0);
        uint8x16_t q0 = vld1q_u8(src +  0);
        uint8x16_t q1 = vld1q_u8(src + 16);
        uint8x16_t q2 = vld1q_u8(src + 32);
        uint8x16_t q3 = vld1q_u8(src + 48);
        vst1q_u8(dst +  0, q0);
        vst1q_u8(dst + 16, q1);
        vst1q_u8(dst + 32, q2);
        vst1q_u8(dst + 48, q3);
        src += 64;
        dst += 64;
        bytes -= 64u;
    }
    while (bytes >= 16u) {
        vst1q_u8(dst, vld1q_u8(src));
        src += 16;
        dst += 16;
        bytes -= 16u;
    }
    if (bytes > 0u) {
        memcpy(dst, src, bytes);
    }
}

#endif /* VREN_INTERNAL_H */
