#ifndef VITARENDER_H
#define VITARENDER_H

/*
 * VitaRender - Independent SceGxm graphics runtime & OpenGL ES 2.0 layer
 * for PlayStation Vita (PowerVR SGX543MP4+).
 *
 * Released into the public domain under The Unlicense (see LICENSE).
 */

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <psp2/gxm.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VREN_VERSION_MAJOR 0
#define VREN_VERSION_MINOR 1
#define VREN_VERSION_PATCH 0

/* Memory pool domains */
typedef enum VrenMemPool {
    VREN_MEM_VRAM   = 0, /* CDRAM (GPU-local, fast for render targets & textures) */
    VREN_MEM_RAM    = 1, /* Uncached LPDDR mapped to GPU (buffers, textures)      */
    VREN_MEM_SLOW   = 2, /* Cached LPDDR (CPU-side staging / fallback)            */
    VREN_MEM_USSE_V = 3, /* Vertex USSE shader code pool                          */
    VREN_MEM_USSE_F = 4, /* Fragment USSE shader code pool                        */
    VREN_MEM_POOL_COUNT
} VrenMemPool;

/* Multisample anti-aliasing modes */
typedef enum VrenMsaaMode {
    VREN_MSAA_NONE = 0,
    VREN_MSAA_2X   = 1,
    VREN_MSAA_4X   = 2
} VrenMsaaMode;

/* Initialization configuration */
typedef struct VrenConfig {
    uint32_t width;                   /* Display width (default 960)                    */
    uint32_t height;                  /* Display height (default 544)                   */
    uint32_t display_buffers;         /* 2 = double buffering, 3 = triple buffering     */
    VrenMsaaMode msaa;                 /* Multisampling mode                             */
    bool wait_vblank;                 /* Wait for VBlank on swap (default true)         */

    /* Memory budgets (0 = automatic default) */
    uint32_t ram_pool_size;           /* Uncached GPU-mapped LPDDR pool bytes           */
    uint32_t cdram_pool_size;         /* CDRAM GPU pool bytes                           */
    uint32_t ram_reserve_bytes;       /* Main RAM left free outside VitaRender (if auto)   */
    uint32_t cdram_reserve_bytes;     /* CDRAM left free outside VitaRender (if auto)      */
    uint32_t scratch_size_per_frame;  /* Per-frame scratch ring buffer bytes            */
    uint32_t param_buffer_size;       /* SceGxm parameter buffer size (default 16 MiB)  */
    uint32_t vdm_ring_size;           /* VDM ring buffer size                           */
    uint32_t vertex_ring_size;        /* Vertex ring buffer size                        */
    uint32_t fragment_ring_size;      /* Fragment ring buffer size                      */
    uint32_t usse_ring_size;          /* Fragment USSE ring buffer size                 */
    uint32_t patcher_buffer_size;     /* Shader patcher buffer pool size                */
    uint32_t patcher_v_usse_size;     /* Shader patcher vertex USSE pool size           */
    uint32_t patcher_f_usse_size;     /* Shader patcher fragment USSE pool size         */
    uint32_t fbo_scenes_per_frame;    /* SceGxm scenesPerFrame for FBOs (default 8)     */

    /* Optional runtime Cg compiler module path (NULL = auto ur0:data/libshacccg.suprx) */
    const char *shacccg_path;
    const char *log_path;             /* Optional log file path (NULL=default, ""=off)  */

    /* Built-in VitaRender splash & in-game overlay/options menu */
    bool show_splash;                 /* Play 3s 3D VitaRender intro at startup (true)  */
    bool enable_overlay;              /* Enable L+R+SELECT menu & stats HUD (true)      */
    uint32_t theme_color_rgb;         /* Default UI/splash accent 0xRRGGBB (0=Vita Blue)*/

    /* Shader cache & offscreen scene FBO MSAA */
    bool enable_shader_cache;         /* Persistent disk .gxp shader cache (default true) */
    bool fbo_msaa;                    /* Apply active MSAA mode to 3D scene FBOs (true)   */
    bool enable_auto_batch;           /* Coalesce consecutive client glDrawArrays (false) */
    bool fbo_tiled;                   /* Use TILED layout for FBO color targets (true)    */
    bool es1_alpha_textures;          /* Map GL_ALPHA to U8_R111 (1,1,1,A) for ES 1.1     */
} VrenConfig;

/* Pool usage telemetry */
typedef struct VrenMemStats {
    uint32_t total_bytes;
    uint32_t used_bytes;
    uint32_t free_bytes;
    uint32_t peak_used_bytes;
    uint32_t alloc_count;
} VrenMemStats;

/* Runtime diagnostics */
typedef struct VrenFrameStats {
    uint64_t frame_index;
    uint32_t draw_calls;
    uint32_t triangles;
    uint32_t scratch_used_bytes;
    uint32_t gc_pending_count;
} VrenFrameStats;

/* Fill a VrenConfig struct with sane defaults for PS Vita (960x544, triple buffered) */
void vrenDefaultConfig(VrenConfig *cfg);

/* Lifecycle */
bool vrenInit(const VrenConfig *cfg);
void vrenShutdown(void);
bool vrenIsInitialized(void);

/* 4th Cortex-A9 core detection (available when CapUnlocker is installed) */
#define VREN_CPU_MASK_CORE3 0x00080000u
bool vrenHasCore3(void);

/* Frame presentation & synchronization */
void vrenSwapBuffers(bool wait_vblank);
void vrenSwapBuffersEx(bool wait_vblank, bool update_common_dialog);
void vrenSetWaitVblank(bool enable);
void vrenSetVsyncMode(int mode);      /* 0 = VSync 60, 1 = Uncapped, 2 = Lock 30       */
void vrenSetOverlayHudMode(int mode); /* 0 = Off, 1 = Compact, 2 = Plus, 3 = Full, 4 = FPS */
void vrenSetRenderResolution(uint32_t width, uint32_t height); /* Game internal render res for HUD (0 = display fb) */
bool vrenSetMsaaMode(VrenMsaaMode mode); /* Live-switch hardware MSAA (None / 2x / 4x) */
VrenMsaaMode vrenGetMsaaMode(void);
void vrenFinish(void);
uint64_t vrenGetFrameIndex(void);
void vrenGetFrameStats(VrenFrameStats *out);

/* GPU memory management */
void *vrenAlloc(uint32_t size, VrenMemPool pool);
void *vrenAllocAligned(uint32_t size, uint32_t alignment, VrenMemPool pool);
void  vrenFree(void *ptr);
void  vrenDeferredFree(void *ptr); /* Freed safely after GPU finishes in-flight frames */
void  vrenGcFlushAll(void);        /* Immediately execute all queued deferred frees (after vrenFinish/glFinish) */
uint32_t vrenGcPendingCount(void); /* Number of deferred-free items waiting for GPU completion */

/* High-speed per-frame bump allocator in GPU-mapped RAM (reset automatically on swap) */
void *vrenAllocScratch(uint32_t size, uint32_t alignment);
uint32_t vrenScratchUsed(void);
uint32_t vrenScratchCapacity(void);

/* Zero-copy external GPU buffer binding (caller owns memory lifetime via vrenAlloc/vrenFree) */
void vrenBufferDataExternal(uint32_t target, void *gpu_ptr, uint32_t size);

/* Indexed draw with hardware basevertex offset (avoids rebinding vertex attributes per sub-mesh) */
void vrenDrawElementsBaseVertex(uint32_t mode, int32_t count, uint32_t type,
                                const void *indices, uint32_t basevertex);

/* Rebind Stream-0 VBO across all enabled attributes without invalidating patched VP cache */
void vrenRebindStream0Vbo(uint32_t vbo);

/* Optional automatic coalescing of consecutive client-array glDrawArrays calls
 * (triangles / strips / fans sharing identical GL state & interleaved layout). */
void vrenSetAutoBatching(bool enable);
void vrenFlushBatch(void);

/* Toggle hardware U8_R111 (1,1,1,A) swizzle for GL_ALPHA textures (ES 1.1 GL_MODULATE).
 * Default false uses standard ES 2.0 U8_R000 (0,0,0,A). Affects subsequent glTexImage2D. */
void vrenSetEs1AlphaTextures(bool enable);

/* Hardware 8-bit paletted textures (SCE_GXM_TEXTURE_FORMAT_P8_ABGR, 1 bpp + 1 KiB palette).
 * Palette entries are 32-bit ABGR (0xAABBGGRR). Enforces POINT filtering on SGX543. */
void vrenTexImagePaletted8(uint32_t target, uint32_t width, uint32_t height,
                           const uint8_t *indices, const uint32_t *palette_abgr256);
void vrenTexSetPalette8(uint32_t target, const uint32_t *palette_abgr256);

/* Keep SceCommonDialog rendering active during plain vrenSwapBuffers() (used by vren_ime). */
void vrenSetCommonDialogActive(bool active);

/* Memory inspection */
uint32_t vrenMemTotal(VrenMemPool pool);
uint32_t vrenMemFree(VrenMemPool pool);
void     vrenGetMemStats(VrenMemPool pool, VrenMemStats *out);

/* Low-level GXM interop (for video decoders, native overlays, custom passes) */
SceGxmContext       *vrenGetGxmContext(void);
SceGxmShaderPatcher *vrenGetShaderPatcher(void);
SceGxmTexture       *vrenGetGxmTexture(uint32_t target);
void                *vrenGetTexDataPointer(uint32_t target);
uint32_t             vrenGetWidth(void);
uint32_t             vrenGetHeight(void);

/* Hint whether subsequent FBO depth-stencil scenes need CDRAM force-store on EndScene
 * (disable when depth is cleared every frame without mid-frame FBO reload to save ~2 MB/frame). */
void                 vrenSetFboDepthStore(bool enable);

/* Runtime Cg compiler control */
bool vrenInitShaderCompiler(const char *module_path);
bool vrenIsShaderCompilerReady(void);

/* Built-in In-Game Menu (L + R + SELECT) & Automatic Input Blocking */
typedef void     (*VrenItemCallback)(void *user);
typedef uint32_t (*VrenMemCallback)(void);

/* Optional: report unused bytes inside a game's pre-allocated virtual heap/window
 * so the Performance HUD shows live RAM usage instead of only static reservation. */
void vrenSetExtraFreeRamCallback(VrenMemCallback fn);

typedef enum VrenMenuTab {
    VREN_TAB_CHEATS       = 0, /* Per-game registered cheats / trainer toggles   */
    VREN_TAB_PERFORMANCE  = 1, /* HUD overlays, sparkline, telemetry options     */
    VREN_TAB_GAME_OPTIONS = 2, /* Target FPS, clocks, per-game resolution/audio  */
    VREN_TAB_TOOLS        = 3, /* Safe user tools (Save Logs.txt) / Dev Tools    */
    VREN_TAB_DEV_TOOLS    = 3  /* Legacy alias for Tab 4                         */
} VrenMenuTab;

typedef enum VrenThemePreset {
    VREN_THEME_GAME_DEFAULT = 0, /* Use game's configured theme_color_rgb          */
    VREN_THEME_BLUE         = 1, /* Vita / Sonic Blue  (#38B6FF)                   */
    VREN_THEME_CRIMSON      = 2, /* Crimson Red        (#FF3B5C)                   */
    VREN_THEME_GOLD         = 3, /* Studio Gold        (#F5B942)                   */
    VREN_THEME_VIOLET       = 4, /* Electric Violet    (#A86BFF)                   */
    VREN_THEME_EMERALD      = 5, /* Emerald Green      (#2EE69A)                   */
    VREN_THEME_AMBER        = 6, /* Sunset Amber       (#FF8A2B)                   */
    VREN_THEME_PLATINUM     = 7, /* Platinum White     (#E6EEF8)                   */
    VREN_THEME_COUNT
} VrenThemePreset;

/* Set per-game default UI & splash accent color (0xRRGGBB, e.g. 0x38B6FF for Sonic Blue) */
void vrenSetThemeColor(uint32_t rgb);
void vrenSetThemePreset(VrenThemePreset preset);

bool vrenIsMenuOpen(void);
bool vrenIsInputBlocked(void);

/* Tab 1: Per-game Cheats registration */
void vrenRegisterCheatSection(const char *title);
void vrenRegisterCheatBool(const char *label, bool *val, VrenItemCallback on_change, void *user);
void vrenRegisterCheatInt(const char *label, int *val, int min_v, int max_v, int step,
                          const char *const *enum_labels, VrenItemCallback on_change, void *user);
void vrenRegisterCheatAction(const char *label, VrenItemCallback on_trigger, void *user);

/* Tab 3: Per-game Options registration (shown alongside Display & System categories) */
void vrenRegisterGameOptionSection(const char *title);
void vrenRegisterGameOptionBool(const char *label, bool *val, VrenItemCallback on_change, void *user);
void vrenRegisterGameOptionInt(const char *label, int *val, int min_v, int max_v, int step,
                               const char *const *enum_labels, VrenItemCallback on_change, void *user);
void vrenRegisterGameOptionAction(const char *label, VrenItemCallback on_trigger, void *user);

/* Tab 4: Per-game Dev Tools registration */
void vrenRegisterDevSection(const char *title);
void vrenRegisterDevBool(const char *label, bool *val, VrenItemCallback on_change, void *user);
void vrenRegisterDevAction(const char *label, VrenItemCallback on_trigger, void *user);

/* Mark the most recently registered item as requiring a game restart (opens Restart modal on change) */
void vrenMarkLastItemRequiresRestart(void);

/* Manually display the "Restart Required" modal dialog from any custom option callback */
void vrenNotifyRestartRequired(const char *option_name);

/* Display a brief toast banner in the overlay (callable from custom cheat/option callbacks) */
void vrenSetOverlayToast(const char *msg);

/* Register optional per-game callback(s) invoked when the user confirms
 * Reset to Defaults (Triangle) inside the in-game menu (up to 8 listeners).
 * vrenSetResetDefaultsCallback adds/updates a listener (or clears all if fn == NULL). */
void vrenSetResetDefaultsCallback(VrenItemCallback fn, void *user);
void vrenAddResetDefaultsCallback(VrenItemCallback fn, void *user);

void vrenClearMenuItems(void);

/* Safe numeric support event log (exported via Tools -> Save Logs.txt) */
void vrenReportEvent(uint16_t code, uint32_t a, uint32_t b);
bool vrenSaveSupportLog(char *out_path, size_t out_cap);

/* Logging */
void vrenLog(const char *fmt, ...);

#ifdef __cplusplus
}
#endif

#endif /* VITARENDER_H */
