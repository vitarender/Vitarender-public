/* VitaRenderGxmOverlay: Standalone 3.0s splash card & L+R+SELECT telemetry/options overlay
 * rendered directly over an external SceGxmContext (pure C11, public domain / The Unlicense). */
#include "vren_gxm_overlay.h"

#include <math.h>
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <psp2/appmgr.h>
#include <psp2/audioout.h>
#include <psp2/ctrl.h>
#include <psp2/gxm.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/modulemgr.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/power.h>
#include <psp2/rtc.h>
#include <psp2/shacccg.h>
#include <psp2/touch.h>

#include "vren_font_atlas.h"
#include "vren_splash_logo.h"
#include "vren_splash_audio.h"

/* Built-in Baseline JPEG encoder (src/vren_jpeg.c) */
extern bool vrenWriteJpegRgba(const char *path, const uint8_t *rgba,
                              uint32_t width, uint32_t height, uint32_t stride_px, int quality);

#define GXM_OV_SCREEN_W      960.0f
#define GXM_OV_SCREEN_H      544.0f
#define GXM_OV_SPLASH_US     3000000ULL
#define GXM_OV_HIST_N        60
#define GXM_OV_MAX_VERTS     12288u
#define GXM_OV_RING_SLOTS    3u
#define GXM_OV_MAX_ITEMS     32
#define GXM_OV_MAX_RESET_CBS 8
#define GXM_OV_THEME_COUNT   8
#define GXM_OV_NUM_TABS      4
#define GXM_OV_EV_RING_CAP   64u
#define GXM_OV_LLOG_RING_SZ  4096u
#define GXM_OV_LLOG_MAX_B    (128u * 1024u)

typedef struct GxmOvEvEntry {
    uint32_t t_ms;
    uint16_t code;
    uint16_t pad;
    uint32_t a;
    uint32_t b;
} GxmOvEvEntry;

#ifndef __ARM_PCS_VFP
typedef void (__attribute__((pcs("aapcs-vfp"))) *GxmOvSetViewportFn)(
    SceGxmContext *, float, float, float, float, float, float);
static inline void gxmOvSetViewport(SceGxmContext *ctx,
                                    float xo, float xs, float yo, float ys, float zo, float zs) {
    ((GxmOvSetViewportFn)(void *)sceGxmSetViewport)(ctx, xo, xs, yo, ys, zo, zs);
}
#else
static inline void gxmOvSetViewport(SceGxmContext *ctx,
                                    float xo, float xs, float yo, float ys, float zo, float zs) {
    sceGxmSetViewport(ctx, xo, xs, yo, ys, zo, zs);
}
#endif

typedef struct GxmOvVert {
    float   x, y;
    float   u, v;
    uint8_t r, g, b, a;
} GxmOvVert;

typedef enum GxmOvItemKind {
    GXM_OV_SECTION = 0,
    GXM_OV_BOOL    = 1,
    GXM_OV_INT     = 2,
    GXM_OV_ACTION  = 3
} GxmOvItemKind;

typedef struct GxmOvItem {
    GxmOvItemKind          kind;
    char                   label[48];
    bool                  *bool_val;
    int                   *int_val;
    int                    min_v;
    int                    max_v;
    int                    step;
    const char *const     *enum_labels;
    VrenGxmOverlayCallback cb;
    void                  *user;
} GxmOvItem;

typedef struct GxmOvResetCb {
    VrenGxmOverlayCallback fn;
    void                  *user;
} GxmOvResetCb;

typedef struct GxmOvSettings {
    int hud_mode;       /* 0 Off, 1 Compact, 2 Compact Plus, 3 Full, 4 FPS Only */
    int hud_pos;        /* 0 TL, 1 TR, 2 BL, 3 BR */
    int hud_show_graph;
    int hud_show_cpu;
    int hud_show_gpu;
    int hud_show_mem;
    int touch_shot;     /* Tap Performance HUD to save JPG screenshot */
    int live_log;       /* Crash-safe continuous background log writer */
    int clock_preset;   /* 0 App Default, 1 Balanced (333/166), 2 Max (444/222) */
    int vsync_mode;     /* 0 Game Default, 1 V-Sync 60, 2 Lock 30, 3 Uncapped */
    int splash_on;
    int splash_sfx;
    int ui_theme;       /* 0 Game Default, 1..7 presets */
} GxmOvSettings;

typedef struct GxmOvGpuMem {
    SceUID   uid;
    void    *ptr;
    uint32_t size;
} GxmOvGpuMem;

static const uint32_t k_theme_rgb[GXM_OV_THEME_COUNT] = {
    0x38B6FFu, /* Game Default (overridden by cfg.theme_color_rgb) */
    0x38B6FFu, /* Vita Blue       */
    0xFF3B5Cu, /* Crimson         */
    0xF5B942u, /* Gold            */
    0xA86BFFu, /* Violet          */
    0x2EE69Au, /* Emerald         */
    0xFF8A2Bu, /* Amber           */
    0xE6EEF8u  /* Platinum        */
};
static const char *const k_theme_names[GXM_OV_THEME_COUNT] = {
    "Game Default", "Vita Blue", "Crimson", "Gold",
    "Violet", "Emerald", "Amber", "Platinum"
};
static const char *const k_hud_modes[5] = { "Off", "Compact", "Compact Plus", "Full Telemetry", "FPS Only" };
static const char *const k_hud_pos[4]   = { "Top-Left", "Top-Right", "Bottom-Left", "Bottom-Right" };
static const char *const k_clocks[3]    = { "App Default", "Balanced (333/166)", "Max (444/222)" };
static const char *const k_vsyncs[4]    = { "App Default", "V-Sync 60", "Lock 30", "Uncapped" };
static const char *const k_tab_names[4] = { "Cheats", "Performance", "Game Options", "Tools" };

enum {
    PERF_HUD_MODE = 0,
    PERF_HUD_CORNER,
    PERF_SHOW_GRAPH,
    PERF_SHOW_CPU,
    PERF_SHOW_GPU,
    PERF_SHOW_MEM,
    PERF_TOUCH_SHOT,
    PERF_TAKE_SHOT,
    PERF_UI_THEME,
    PERF_RESET_MINMAX,
    PERF_COUNT
};

enum {
    GOPT_SEC_DISPLAY = 0,
    GOPT_VSYNC,
    GOPT_SEC_SYSTEM,
    GOPT_CLOCKS,
    GOPT_SPLASH,
    GOPT_SPLASH_SOUND,
    GOPT_BUILTIN_COUNT
};

enum {
    TOOL_SAVE_LOG = 0,
    TOOL_TAKE_SHOT,
    TOOL_RESET_MINMAX,
    TOOL_COUNT
};

static struct {
    bool                 inited;
    bool                 gpu_ready;
    bool                 shacc_ready;
    VrenGxmOverlayConfig cfg;
    uint32_t             fb_w;
    uint32_t             fb_h;
    char                 title_id[16];
    char                 game_title[64];
    char                 ini_path[192];
    uint32_t             default_rgb;
    GxmOvSettings        set;

    /* Menu & input state */
    bool                 menu_open;
    bool                 reset_modal;
    int                  reset_sel;
    bool                 combo_prev;
    uint32_t             prev_btns;
    int                  grace_frames;
    int                  touch_block_frames;
    int                  tab;
    int                  cursor[GXM_OV_NUM_TABS];
    int                  scroll[GXM_OV_NUM_TABS];
    char                 toast[128];
    int                  toast_frames;
    uint32_t             toast_seq;

    /* Crash-safe live log writer & event ring */
    GxmOvEvEntry         ev_ring[GXM_OV_EV_RING_CAP];
    volatile uint32_t    ev_count;
    uint8_t              fps_hist[30];
    uint32_t             fps_hist_n;
    uint32_t             fps_hist_tick;
    char                 llog_path[160];
    char                 llog_ring[GXM_OV_LLOG_RING_SZ];
    uint32_t             llog_head;
    uint32_t             llog_tail;
    uint32_t             llog_written;
    SceKernelLwMutexWork llog_mtx;
    bool                 llog_mtx_ready;
    SceUID               llog_thr;
    volatile int         llog_stop;

    /* Touch HUD screenshot state */
    bool                 hud_rect_valid;
    float                hud_x, hud_y, hud_w, hud_h;
    bool                 touch_prev;
    int                  shot_delay;
    int                  shot_flash_frames;
    volatile int         shot_busy;
    volatile int         shot_toast_ready;
    char                 shot_toast_msg[128];
    uint32_t             shot_seq_sec;
    uint32_t             shot_seq_idx;
    uint64_t             frame_counter;

    /* Registered game items */
    GxmOvItem            cheats[GXM_OV_MAX_ITEMS];
    int                  n_cheats;
    GxmOvItem            opts[GXM_OV_MAX_ITEMS];
    int                  n_opts;
    GxmOvResetCb         reset_cbs[GXM_OV_MAX_RESET_CBS];
    int                  n_reset_cbs;

    /* Telemetry */
    float                ft_hist[GXM_OV_HIST_N];
    int                  ft_pos;
    uint64_t             boot_us;
    uint64_t             last_us;
    uint64_t             stat_ts_us;
    uint32_t             stat_frames;
    float                fps, fps_min, fps_max;
    float                win_fps_min, win_fps_max;
    float                ms_avg, ms_max, ms_win_max;
    bool                 has_sysinfo;
    SceUInt64            prev_idle[4];
    float                cpu_pct[4];
    int                  arm_mhz, gpu_mhz, bus_mhz;
    int                  boot_arm_mhz, boot_bus_mhz, boot_gpu_mhz, boot_xbar_mhz;
    int                  bat_pct, bat_temp, bat_chg, bat_volt_mv, bat_rem_mah, bat_min;
    float                bat_watts;
    VrenGxmOverlayStats  host_stats;

    /* Raw SceGxm UI resources */
    GxmOvGpuMem          font_mem;
    SceGxmTexture        font_tex;
    GxmOvGpuMem          vbuf_mem[GXM_OV_RING_SLOTS];
    GxmOvGpuMem          ibuf_mem;
    uint32_t             ring_idx;

    void                *ui_vs_gxp;
    void                *ui_fs_gxp;
    SceGxmShaderPatcherId ui_vs_id;
    SceGxmShaderPatcherId ui_fs_id;
    SceGxmVertexProgram  *ui_vp;
    SceGxmFragmentProgram *ui_fp;
    const SceGxmProgramParameter *ui_u_inv;

    /* CPU staging for current frame UI quads */
    GxmOvVert            verts[GXM_OV_MAX_VERTS];
    uint32_t             nverts;
} g_ov;

static inline float clamp01(float x) {
    return x < 0.0f ? 0.0f : (x > 1.0f ? 1.0f : x);
}

static inline int clampi(int v, int lo, int hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static inline uint8_t f2u8(float v) {
    if (v <= 0.0f) return 0u;
    if (v >= 1.0f) return 255u;
    return (uint8_t)(v * 255.0f + 0.5f);
}

static void coreLoadColor(float pct, float *r, float *g, float *b) {
    if (pct >= 85.0f)      { *r = 1.00f; *g = 0.36f; *b = 0.36f; }
    else if (pct >= 50.0f) { *r = 1.00f; *g = 0.84f; *b = 0.28f; }
    else                   { *r = 0.34f; *g = 0.94f; *b = 0.52f; }
}

/* --- GPU Memory Helpers --- */

static bool gpuAlloc(GxmOvGpuMem *m, const char *name, uint32_t size) {
    memset(m, 0, sizeof(*m));
    m->uid = -1;
    uint32_t aligned = (size + 4095u) & ~4095u;
    SceUID uid = sceKernelAllocMemBlock(name, SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, (int)aligned, NULL);
    if (uid < 0) return false;
    void *base = NULL;
    if (sceKernelGetMemBlockBase(uid, &base) < 0 || !base) {
        sceKernelFreeMemBlock(uid);
        return false;
    }
    if (sceGxmMapMemory(base, aligned, SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE) < 0) {
        sceKernelFreeMemBlock(uid);
        return false;
    }
    m->uid  = uid;
    m->ptr  = base;
    m->size = aligned;
    return true;
}

static void gpuFree(GxmOvGpuMem *m) {
    if (m->ptr) {
        sceGxmUnmapMemory(m->ptr);
        m->ptr = NULL;
    }
    if (m->uid >= 0) {
        sceKernelFreeMemBlock(m->uid);
        m->uid = -1;
    }
    m->size = 0u;
}

/* --- SceShaccCg Runtime Compilation --- */

static SceShaccCgSourceFile g_shacc_file;

static void *ovShaccMalloc(unsigned int size) { return malloc(size); }
static void  ovShaccFree(void *p)             { free(p); }

static SceShaccCgSourceFile *ovShaccOpen(const char *fileName,
                                         const SceShaccCgSourceLocation *from,
                                         const SceShaccCgCompileOptions *opts,
                                         const char **err)
{
    (void)fileName; (void)from; (void)opts; (void)err;
    return &g_shacc_file;
}

static void ovShaccRelease(const SceShaccCgSourceFile *file, const SceShaccCgCompileOptions *opts) {
    (void)file; (void)opts;
}

static bool ovIsShaccLoaded(void) {
    SceUID ids[128];
    SceSize count = 128;
    if (sceKernelGetModuleList(0xFF, ids, &count) < 0) return false;
    for (SceSize i = 0; i < count; ++i) {
        SceKernelModuleInfo info;
        memset(&info, 0, sizeof(info));
        info.size = sizeof(info);
        if (sceKernelGetModuleInfo(ids[i], &info) >= 0 && strcmp(info.module_name, "SceShaccCg") == 0)
            return true;
    }
    return false;
}

static bool ensureShaccReady(void) {
    if (g_ov.shacc_ready) return true;
    if (!ovIsShaccLoaded()) {
        const char *cands[3] = {
            "ur0:data/libshacccg.suprx",
            "ux0:data/libshacccg.suprx",
            "app0:module/libshacccg.suprx"
        };
        SceUID mod = -1;
        for (int i = 0; i < 3; ++i) {
            mod = sceKernelLoadStartModule(cands[i], 0, NULL, 0, NULL, NULL);
            if (mod >= 0 || mod == (SceUID)0x8002D013) break;
        }
        if (mod < 0 && mod != (SceUID)0x8002D013) return false;
    }
    (void)sceShaccCgSetDefaultAllocator(ovShaccMalloc, ovShaccFree);
    g_ov.shacc_ready = true;
    return true;
}

static void hashGxmOvShader(const char *src, uint32_t src_len, bool is_vs,
                            uint64_t *out_h1, uint64_t *out_h2)
{
    uint64_t st = is_vs ? 1ULL : 2ULL;
    uint64_t h1 = 14695981039346656037ULL ^ st;
    uint64_t h2 = 0x9E3779B97F4A7C15ULL   ^ ((uint64_t)src_len << 32) ^ st;
    static const uint8_t k_tag[] = "VREN_GXP_V2";
    for (size_t i = 0; i < sizeof(k_tag) - 1u; ++i) {
        h1 ^= k_tag[i];
        h1 *= 1099511628211ULL;
        h2 ^= (uint64_t)k_tag[i] + 0x9E3779B97F4A7C15ULL + (h2 << 6) + (h2 >> 2);
    }
    const uint8_t *p = (const uint8_t *)src;
    for (uint32_t i = 0; i < src_len; ++i) {
        uint8_t b = p[i];
        h1 ^= b;
        h1 *= 1099511628211ULL;
        h2 = (h2 ^ b) * 0x100000001B3ULL;
        h2 ^= (h2 >> 31);
    }
    *out_h1 = h1;
    *out_h2 = h2;
}

static void *loadCachedCommonGxp(const char *path) {
    SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (fd < 0) return NULL;
    SceOff sz = sceIoLseek(fd, 0, SCE_SEEK_END);
    if (sz < 64 || sz > (SceOff)(2u << 20)) {
        sceIoClose(fd);
        sceIoRemove(path);
        return NULL;
    }
    sceIoLseek(fd, 0, SCE_SEEK_SET);
    void *buf = memalign(16, (size_t)sz);
    if (!buf) {
        sceIoClose(fd);
        return NULL;
    }
    int rd = sceIoRead(fd, buf, (SceSize)sz);
    sceIoClose(fd);
    if (rd != (int)sz || sceGxmProgramCheck((const SceGxmProgram *)buf) != 0) {
        free(buf);
        sceIoRemove(path);
        return NULL;
    }
    return buf;
}

static void saveCachedCommonGxp(const char *path, const void *gxp_buf, uint32_t gxp_sz) {
    if (!path || !path[0] || !gxp_buf || gxp_sz < 64u || gxp_sz > (2u << 20)) return;
    char tmp_path[192];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", path);
    SceUID fd = sceIoOpen(tmp_path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    if (fd < 0) return;
    int wr = sceIoWrite(fd, gxp_buf, gxp_sz);
    sceIoClose(fd);
    if (wr == (int)gxp_sz) {
        sceIoRemove(path);
        if (sceIoRename(tmp_path, path) < 0) sceIoRemove(tmp_path);
    } else {
        sceIoRemove(tmp_path);
    }
}

static void *compileCg(const char *src, bool is_vs) {
    if (!src) return NULL;
    uint32_t src_len = (uint32_t)strlen(src);
    if (src_len == 0u) return NULL;

    /* Shared persistent disk .gxp cache in ux0:data/vitarender/cache/COMMON/ */
    static bool s_cache_dir_ready = false;
    if (!s_cache_dir_ready) {
        sceIoMkdir("ux0:data", 0777);
        sceIoMkdir("ux0:data/vitarender", 0777);
        sceIoMkdir("ux0:data/vitarender/cache", 0777);
        sceIoMkdir("ux0:data/vitarender/cache/COMMON", 0777);
        s_cache_dir_ready = true;
    }
    uint64_t h1 = 0, h2 = 0;
    hashGxmOvShader(src, src_len, is_vs, &h1, &h2);
    char cache_path[160];
    snprintf(cache_path, sizeof(cache_path),
             "ux0:data/vitarender/cache/COMMON/gxmov_%016llx%016llx_%c.gxp",
             (unsigned long long)h1, (unsigned long long)h2, is_vs ? 'v' : 'f');
    void *cached = loadCachedCommonGxp(cache_path);
    if (cached) return cached;

    if (!ensureShaccReady()) return NULL;
    g_shacc_file.fileName = "<vren_gxm_ov>";
    g_shacc_file.text     = src;
    g_shacc_file.size     = src_len;

    SceShaccCgCallbackList cbs;
    sceShaccCgInitializeCallbackList(&cbs, SCE_SHACCCG_TRIVIAL);
    cbs.openFile    = ovShaccOpen;
    cbs.releaseFile = ovShaccRelease;

    SceShaccCgCompileOptions opts;
    memset(&opts, 0, sizeof(opts));
    sceShaccCgInitializeCompileOptions(&opts);
    opts.mainSourceFile    = g_shacc_file.fileName;
    opts.targetProfile     = is_vs ? SCE_SHACCCG_PROFILE_VP : SCE_SHACCCG_PROFILE_FP;
    opts.entryFunctionName = "main";
    opts.locale            = SCE_SHACCCG_ENGLISH;
    opts.optimizationLevel = 3;
    opts.useFastmath       = is_vs ? 0 : 1;
    opts.useFastprecision  = is_vs ? 0 : 1;
    opts.useFastint        = is_vs ? 0 : 1;

    const SceShaccCgCompileOutput *out = sceShaccCgCompileProgram(&opts, &cbs, 0);
    if (!out || !out->programData || out->programSize == 0u) {
        if (out) sceShaccCgDestroyCompileOutput(out);
        return NULL;
    }
    uint32_t gxp_sz = out->programSize;
    void *gxp = memalign(16, gxp_sz);
    if (gxp) memcpy(gxp, out->programData, gxp_sz);
    sceShaccCgDestroyCompileOutput(out);
    if (!gxp) return NULL;
    if (sceGxmProgramCheck((const SceGxmProgram *)gxp) != 0) {
        free(gxp);
        return NULL;
    }
    saveCachedCommonGxp(cache_path, gxp, gxp_sz);
    return gxp;
}

/* --- Settings & Persistence --- */

static void setDefaultSettings(GxmOvSettings *s) {
    s->hud_mode       = 0;
    s->hud_pos        = 0;
    s->hud_show_graph = 1;
    s->hud_show_cpu   = 1;
    s->hud_show_gpu   = 1;
    s->hud_show_mem   = 1;
    s->touch_shot     = 1;
    s->live_log       = 0;
    s->clock_preset   = 0;
    s->vsync_mode     = 0;
    s->splash_on      = 1;
    s->splash_sfx     = 1;
    s->ui_theme       = 0;
}

static void themeRgb(float *r, float *g, float *b) {
    int idx = clampi(g_ov.set.ui_theme, 0, GXM_OV_THEME_COUNT - 1);
    uint32_t c = (idx == 0) ? g_ov.default_rgb : k_theme_rgb[idx];
    *r = (float)((c >> 16) & 0xFFu) / 255.0f;
    *g = (float)((c >>  8) & 0xFFu) / 255.0f;
    *b = (float)((c >>  0) & 0xFFu) / 255.0f;
}

static void applyClocks(int preset) {
    if (preset == 1) {
        scePowerSetArmClockFrequency(333);
        scePowerSetBusClockFrequency(166);
        scePowerSetGpuClockFrequency(166);
        scePowerSetGpuXbarClockFrequency(111);
    } else if (preset == 2) {
        scePowerSetArmClockFrequency(444);
        scePowerSetBusClockFrequency(222);
        scePowerSetGpuClockFrequency(222);
        scePowerSetGpuXbarClockFrequency(166);
    } else if (g_ov.boot_arm_mhz > 0) {
        scePowerSetArmClockFrequency(g_ov.boot_arm_mhz);
        if (g_ov.boot_bus_mhz  > 0) scePowerSetBusClockFrequency(g_ov.boot_bus_mhz);
        if (g_ov.boot_gpu_mhz  > 0) scePowerSetGpuClockFrequency(g_ov.boot_gpu_mhz);
        if (g_ov.boot_xbar_mhz > 0) scePowerSetGpuXbarClockFrequency(g_ov.boot_xbar_mhz);
    }
}

static void applyVsync(int mode) {
    if (!g_ov.cfg.set_vsync) return;
    int host_mode = -1;
    if (mode == 1) host_mode = 1;
    else if (mode == 2) host_mode = 2;
    else if (mode == 3) host_mode = 0;
    g_ov.cfg.set_vsync(host_mode, g_ov.cfg.user_data);
}

static void loadIni(void) {
    if (!g_ov.ini_path[0]) return;
    FILE *f = fopen(g_ov.ini_path, "r");
    if (!f) return;
    char line[128];
    while (fgets(line, sizeof(line), f)) {
        char k[64];
        int v = 0;
        if (sscanf(line, "%63[^=]=%d", k, &v) == 2) {
            if      (strcmp(k, "hud_mode")   == 0) g_ov.set.hud_mode       = clampi(v, 0, 4);
            else if (strcmp(k, "hud_pos")    == 0) g_ov.set.hud_pos        = clampi(v, 0, 3);
            else if (strcmp(k, "hud_graph")  == 0) g_ov.set.hud_show_graph = v ? 1 : 0;
            else if (strcmp(k, "hud_cpu")    == 0) g_ov.set.hud_show_cpu   = v ? 1 : 0;
            else if (strcmp(k, "hud_gpu")    == 0) g_ov.set.hud_show_gpu   = v ? 1 : 0;
            else if (strcmp(k, "hud_mem")    == 0) g_ov.set.hud_show_mem   = v ? 1 : 0;
            else if (strcmp(k, "touch_shot") == 0) g_ov.set.touch_shot     = v ? 1 : 0;
            else if (strcmp(k, "live_log")   == 0) g_ov.set.live_log       = v ? 1 : 0;
            else if (strcmp(k, "clock")      == 0) g_ov.set.clock_preset   = clampi(v, 0, 2);
            else if (strcmp(k, "vsync")      == 0) g_ov.set.vsync_mode     = clampi(v, 0, 3);
            else if (strcmp(k, "splash")     == 0) g_ov.set.splash_on      = v ? 1 : 0;
            else if (strcmp(k, "splash_sfx") == 0) g_ov.set.splash_sfx     = v ? 1 : 0;
            else if (strcmp(k, "ui_theme")   == 0) g_ov.set.ui_theme       = clampi(v, 0, GXM_OV_THEME_COUNT - 1);
        }
    }
    fclose(f);
}

static void saveIni(void) {
    if (!g_ov.ini_path[0]) return;
    sceIoMkdir("ux0:data", 0777);
    sceIoMkdir("ux0:data/vitarender", 0777);
    FILE *f = fopen(g_ov.ini_path, "w");
    if (!f) return;
    fprintf(f,
            "hud_mode=%d\nhud_pos=%d\nhud_graph=%d\nhud_cpu=%d\nhud_gpu=%d\nhud_mem=%d\n"
            "touch_shot=%d\nlive_log=%d\nclock=%d\nvsync=%d\nsplash=%d\nsplash_sfx=%d\nui_theme=%d\n",
            g_ov.set.hud_mode, g_ov.set.hud_pos, g_ov.set.hud_show_graph, g_ov.set.hud_show_cpu,
            g_ov.set.hud_show_gpu, g_ov.set.hud_show_mem, g_ov.set.touch_shot, g_ov.set.live_log,
            g_ov.set.clock_preset, g_ov.set.vsync_mode,
            g_ov.set.splash_on, g_ov.set.splash_sfx, g_ov.set.ui_theme);
    fclose(f);
}

static void liveLogEnqueue(const char *s, size_t len);
static bool liveLogStart(void);
static void liveLogStop(void);

void vrenGxmOverlaySetToast(const char *msg) {
    snprintf(g_ov.toast, sizeof(g_ov.toast), "%s", msg ? msg : "");
    g_ov.toast_frames = 140;
    g_ov.toast_seq++;
}

static void resetDefaults(void) {
    if (g_ov.set.live_log) {
        g_ov.set.live_log = 0;
        liveLogStop();
    }
    setDefaultSettings(&g_ov.set);
    applyClocks(g_ov.set.clock_preset);
    applyVsync(g_ov.set.vsync_mode);
    saveIni();
    for (int i = 0; i < g_ov.n_reset_cbs; ++i) {
        if (g_ov.reset_cbs[i].fn) g_ov.reset_cbs[i].fn(g_ov.reset_cbs[i].user);
    }
    vrenGxmOverlaySetToast("Settings reset to defaults");
}

/* --- Async JPEG Screenshot Capture (Touch HUD & Menu Action) --- */

typedef struct GxmOvShotJob {
    uint8_t *pixels;
    uint32_t width;
    uint32_t height;
    char     path[192];
    char     short_label[112];
} GxmOvShotJob;

static int screenshotWorkerThread(SceSize args, void *argp) {
    (void)args;
    GxmOvShotJob *job = *(GxmOvShotJob **)argp;
    bool ok = false;
    if (job && job->pixels) {
        ok = vrenWriteJpegRgba(job->path, job->pixels, job->width, job->height, job->width, 88);
    }
    if (job) {
        if (ok) snprintf(g_ov.shot_toast_msg, sizeof(g_ov.shot_toast_msg), "Saved -> %s", job->short_label);
        else    snprintf(g_ov.shot_toast_msg, sizeof(g_ov.shot_toast_msg), "Screenshot save failed");
        g_ov.shot_toast_ready = 1;
        free(job->pixels);
        free(job);
    }
    g_ov.shot_busy = 0;
    return sceKernelExitDeleteThread(0);
}

static void captureScreenshotJpg(void) {
    if (g_ov.shot_busy) return;
    if (!g_ov.cfg.get_backbuffer_rgba) {
        vrenGxmOverlaySetToast("Screenshot callback not connected");
        return;
    }

    uint32_t w = 0u, h = 0u, stride = 0u;
    const uint8_t *fb = (const uint8_t *)g_ov.cfg.get_backbuffer_rgba(&w, &h, &stride, g_ov.cfg.user_data);
    if (!fb || w == 0u || h == 0u) {
        vrenGxmOverlaySetToast("Screenshot buffer unavailable");
        return;
    }
    if (stride < w) stride = w;

    sceIoMkdir("ux0:data", 0777);
    sceIoMkdir("ux0:data/vitarender", 0777);
    sceIoMkdir("ux0:data/vitarender/screenshot", 0777);
    char game_dir[128];
    snprintf(game_dir, sizeof(game_dir), "ux0:data/vitarender/screenshot/%s", g_ov.title_id);
    sceIoMkdir(game_dir, 0777);

    SceDateTime dt;
    memset(&dt, 0, sizeof(dt));
    char fname[64];
    if (sceRtcGetCurrentClockLocalTime(&dt) >= 0 && dt.year >= 2000) {
        uint32_t sec_key = (uint32_t)dt.hour * 3600u + (uint32_t)dt.minute * 60u + (uint32_t)dt.second;
        if (sec_key == g_ov.shot_seq_sec) {
            g_ov.shot_seq_idx++;
            snprintf(fname, sizeof(fname), "%s_%04u%02u%02u_%02u%02u%02u_%02u.jpg",
                     g_ov.title_id, dt.year, dt.month, dt.day, dt.hour, dt.minute, dt.second, g_ov.shot_seq_idx);
        } else {
            g_ov.shot_seq_sec = sec_key;
            g_ov.shot_seq_idx = 0u;
            snprintf(fname, sizeof(fname), "%s_%04u%02u%02u_%02u%02u%02u.jpg",
                     g_ov.title_id, dt.year, dt.month, dt.day, dt.hour, dt.minute, dt.second);
        }
    } else {
        snprintf(fname, sizeof(fname), "%s_%06llu.jpg", g_ov.title_id, (unsigned long long)g_ov.frame_counter);
    }

    char full_path[192], short_lbl[112];
    snprintf(full_path, sizeof(full_path), "%s/%s", game_dir, fname);
    snprintf(short_lbl, sizeof(short_lbl), "screenshot/%s/%s", g_ov.title_id, fname);

    GxmOvShotJob *job = (GxmOvShotJob *)calloc(1, sizeof(GxmOvShotJob));
    uint8_t *copy     = job ? (uint8_t *)malloc((size_t)w * (size_t)h * 4u) : NULL;
    if (job && copy) {
        for (uint32_t y = 0u; y < h; ++y) {
            memcpy(copy + (size_t)y * w * 4u, fb + (size_t)y * stride * 4u, (size_t)w * 4u);
        }
        job->pixels = copy;
        job->width  = w;
        job->height = h;
        snprintf(job->path, sizeof(job->path), "%s", full_path);
        snprintf(job->short_label, sizeof(job->short_label), "%s", short_lbl);

        g_ov.shot_busy = 1;
        int fb_aff = SCE_KERNEL_CPU_MASK_USER_1 | SCE_KERNEL_CPU_MASK_USER_2;
        SceUID thid = sceKernelCreateThread("VREN_JPG", screenshotWorkerThread,
                                            0x10000100, 0x10000, 0, 0x00080000, NULL);
        if (thid < 0) {
            thid = sceKernelCreateThread("VREN_JPG", screenshotWorkerThread,
                                         0x10000100, 0x10000, 0, fb_aff, NULL);
        }
        if (thid >= 0) {
            if (sceKernelStartThread(thid, sizeof(job), &job) >= 0) {
                g_ov.shot_flash_frames = 6;
                return;
            }
            sceKernelDeleteThread(thid);
        }
        g_ov.shot_busy = 0;
        free(copy);
        free(job);
    } else {
        free(copy);
        free(job);
    }

    bool ok = vrenWriteJpegRgba(full_path, fb, w, h, stride, 88);
    g_ov.shot_flash_frames = 6;
    if (ok) {
        char msg[128];
        snprintf(msg, sizeof(msg), "Saved -> %s", short_lbl);
        vrenGxmOverlaySetToast(msg);
    } else {
        vrenGxmOverlaySetToast("Screenshot save failed");
    }
}

static void pollHudTouchScreenshot(void) {
    if (g_ov.touch_block_frames > 0) g_ov.touch_block_frames--;
    if (!g_ov.set.touch_shot || g_ov.menu_open || g_ov.set.hud_mode == 0 || !g_ov.hud_rect_valid) {
        g_ov.touch_prev = false;
        return;
    }

    SceTouchData td;
    memset(&td, 0, sizeof(td));
    if (sceTouchPeek(SCE_TOUCH_PORT_FRONT, &td, 1) < 0) return;

    bool touching = (td.reportNum > 0u);
    if (touching && !g_ov.touch_prev) {
        float tx = (float)td.report[0].x * (GXM_OV_SCREEN_W / 1920.0f);
        float ty = (float)td.report[0].y * (GXM_OV_SCREEN_H / 1088.0f);
        const float pad = 8.0f;
        if (tx >= g_ov.hud_x - pad && tx <= g_ov.hud_x + g_ov.hud_w + pad &&
            ty >= g_ov.hud_y - pad && ty <= g_ov.hud_y + g_ov.hud_h + pad) {
            g_ov.touch_block_frames = 8;
            if (g_ov.cfg.consume_touch) g_ov.cfg.consume_touch(8, g_ov.cfg.user_data);
            captureScreenshotJpg();
        }
    }
    g_ov.touch_prev = touching;
}

/* --- Crash-Safe Background Live Log Writer & Support Log Snapshot --- */

static void liveLogDrainToDisk(void) {
    if (!g_ov.llog_path[0] || !g_ov.llog_mtx_ready) return;
    char tmp[1024];
    uint32_t total = 0u;
    sceKernelLockLwMutex(&g_ov.llog_mtx, 1, NULL);
    while (g_ov.llog_tail != g_ov.llog_head && total < sizeof(tmp)) {
        uint32_t avail = (g_ov.llog_head - g_ov.llog_tail) & (GXM_OV_LLOG_RING_SZ - 1u);
        uint32_t cont  = GXM_OV_LLOG_RING_SZ - g_ov.llog_tail;
        uint32_t take  = avail < cont ? avail : cont;
        if (take > sizeof(tmp) - total) take = sizeof(tmp) - total;
        memcpy(tmp + total, g_ov.llog_ring + g_ov.llog_tail, take);
        g_ov.llog_tail = (g_ov.llog_tail + take) & (GXM_OV_LLOG_RING_SZ - 1u);
        total += take;
    }
    sceKernelUnlockLwMutex(&g_ov.llog_mtx, 1);
    if (total == 0u) return;

    int flags = SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND;
    if (g_ov.llog_written + total > GXM_OV_LLOG_MAX_B) {
        flags = SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC;
        g_ov.llog_written = 0u;
    }
    SceUID fd = sceIoOpen(g_ov.llog_path, flags, 0777);
    if (fd >= 0) {
        sceIoWrite(fd, tmp, total);
        sceIoClose(fd);
        g_ov.llog_written += total;
    }
}

static int liveLogWorkerThread(SceSize args, void *argp) {
    (void)args; (void)argp;
    while (!g_ov.llog_stop) {
        liveLogDrainToDisk();
        sceKernelDelayThread(500000);
    }
    liveLogDrainToDisk();
    return 0;
}

static void liveLogEnqueue(const char *s, size_t len) {
    if (!g_ov.set.live_log || !g_ov.llog_mtx_ready || !s || len == 0u) return;
    if (len >= GXM_OV_LLOG_RING_SZ) len = GXM_OV_LLOG_RING_SZ - 1u;
    sceKernelLockLwMutex(&g_ov.llog_mtx, 1, NULL);
    uint32_t used    = (g_ov.llog_head - g_ov.llog_tail) & (GXM_OV_LLOG_RING_SZ - 1u);
    uint32_t free_sp = GXM_OV_LLOG_RING_SZ - 1u - used;
    if (len <= free_sp) {
        uint32_t cont = GXM_OV_LLOG_RING_SZ - g_ov.llog_head;
        if (len <= cont) {
            memcpy(g_ov.llog_ring + g_ov.llog_head, s, len);
        } else {
            memcpy(g_ov.llog_ring + g_ov.llog_head, s, cont);
            memcpy(g_ov.llog_ring, s + cont, len - cont);
        }
        g_ov.llog_head = (g_ov.llog_head + (uint32_t)len) & (GXM_OV_LLOG_RING_SZ - 1u);
    }
    sceKernelUnlockLwMutex(&g_ov.llog_mtx, 1);
}

bool vrenGxmOverlaySaveSupportLog(char *out_path, size_t out_cap) {
    sceIoMkdir("ux0:data", 0777);
    sceIoMkdir("ux0:data/vitarender", 0777);
    sceIoMkdir("ux0:data/vitarender/logs", 0777);

    const char *tid = g_ov.title_id[0] ? g_ov.title_id : "APP";
    char full_path[160];
    snprintf(full_path, sizeof(full_path), "ux0:data/vitarender/logs/%s_logs.txt", tid);
    if (out_path && out_cap > 0u) snprintf(out_path, out_cap, "%s", full_path);

    SceUID fd = sceIoOpen(full_path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    if (fd < 0) return false;

    uint64_t now = sceKernelGetProcessTimeWide();
    if (g_ov.boot_us == 0ULL) g_ov.boot_us = now;
    uint32_t up_s = (uint32_t)((now - g_ov.boot_us) / 1000000ULL);
    float cavg = (g_ov.cpu_pct[0] + g_ov.cpu_pct[1] + g_ov.cpu_pct[2] + g_ov.cpu_pct[3]) * 0.25f;
    float cpk  = g_ov.cpu_pct[0];
    for (int c = 1; c < 4; ++c) if (g_ov.cpu_pct[c] > cpk) cpk = g_ov.cpu_pct[c];
    uint32_t vt = g_ov.host_stats.sys_vram_tot_mb ? g_ov.host_stats.sys_vram_tot_mb : 128u;
    uint32_t rt = g_ov.host_stats.sys_ram_tot_mb  ? g_ov.host_stats.sys_ram_tot_mb  : 365u;

    char buf[2048];
    int n = snprintf(
        buf, sizeof(buf),
        "# Log (GXM)\n"
        "ID: %s (%s)\n"
        "T: %us\n"
        "MODE: %ux%u v%d\n"
        "FPS: %.1f (%.1f..%.1f) ms=%.1f\n"
        "CPU: %.0f%%/%.0f%% [%.0f %.0f %.0f %.0f]\n"
        "CLK: %d/%d/%d\n"
        "BAT: %d%% %dC %.2fW\n"
        "MEM: V=%.0f/%uM R=%.0f/%uM tex=%.1fM buf=%.1fM\n"
        "CNT: d=%u s=%u vp=%u fp=%u\n",
        tid, g_ov.game_title, (unsigned)up_s,
        (unsigned)g_ov.fb_w, (unsigned)g_ov.fb_h, g_ov.set.vsync_mode,
        g_ov.fps, g_ov.fps_min, g_ov.fps_max, g_ov.ms_avg,
        cavg, cpk, g_ov.cpu_pct[0], g_ov.cpu_pct[1], g_ov.cpu_pct[2], g_ov.cpu_pct[3],
        g_ov.arm_mhz, g_ov.gpu_mhz, g_ov.bus_mhz,
        g_ov.bat_pct, g_ov.bat_temp, (g_ov.bat_watts > 0.0f) ? g_ov.bat_watts : 0.0f,
        g_ov.host_stats.vram_used_mb, (unsigned)vt,
        g_ov.host_stats.ram_used_mb, (unsigned)rt,
        g_ov.host_stats.tex_mb, g_ov.host_stats.buf_mb,
        (unsigned)g_ov.host_stats.frame_draws, (unsigned)g_ov.host_stats.frame_scenes,
        (unsigned)g_ov.host_stats.vp_count, (unsigned)g_ov.host_stats.fp_count);
    if (n > 0) {
        if ((size_t)n >= sizeof(buf)) n = (int)sizeof(buf) - 1;
        sceIoWrite(fd, buf, (SceSize)n);
    }

    uint32_t hn = g_ov.fps_hist_n;
    if (hn > 0u) {
        uint32_t show  = (hn < 30u) ? hn : 30u;
        uint32_t start = (hn > 30u) ? (hn - 30u) : 0u;
        int p = snprintf(buf, sizeof(buf), "H30:");
        for (uint32_t i = 0u; i < show && p + 6 < (int)sizeof(buf); ++i) {
            p += snprintf(buf + p, sizeof(buf) - (size_t)p, " %u", (unsigned)g_ov.fps_hist[(start + i) % 30u]);
        }
        if (p + 2 < (int)sizeof(buf)) { buf[p++] = '\n'; buf[p] = '\0'; }
        sceIoWrite(fd, buf, (SceSize)p);
    }

    uint32_t ec       = __atomic_load_n(&g_ov.ev_count, __ATOMIC_ACQUIRE);
    uint32_t show_ev  = (ec < GXM_OV_EV_RING_CAP) ? ec : GXM_OV_EV_RING_CAP;
    uint32_t ev_start = (ec > GXM_OV_EV_RING_CAP) ? (ec - GXM_OV_EV_RING_CAP) : 0u;
    int ep = snprintf(buf, sizeof(buf), "EV(%u):\n", (unsigned)show_ev);
    for (uint32_t i = 0u; i < show_ev && ep + 48 < (int)sizeof(buf); ++i) {
        const GxmOvEvEntry *ev = &g_ov.ev_ring[(ev_start + i) & (GXM_OV_EV_RING_CAP - 1u)];
        ep += snprintf(buf + ep, sizeof(buf) - (size_t)ep, "%u.%u %04X %u %u\n",
                       (unsigned)(ev->t_ms / 1000u), (unsigned)((ev->t_ms % 1000u) / 100u),
                       (unsigned)ev->code, (unsigned)ev->a, (unsigned)ev->b);
    }
    if (ep > 0) sceIoWrite(fd, buf, (SceSize)ep);

    sceIoClose(fd);
    return true;
}

static bool liveLogStart(void) {
    if (g_ov.llog_thr >= 0) return true;
    if (!vrenGxmOverlaySaveSupportLog(g_ov.llog_path, sizeof(g_ov.llog_path))) return false;
    g_ov.llog_written = 512u;
    g_ov.llog_head = g_ov.llog_tail = 0u;
    g_ov.llog_stop = 0;
    if (!g_ov.llog_mtx_ready) {
        sceKernelCreateLwMutex(&g_ov.llog_mtx, "vren_gxm_llog", 0, 0, NULL);
        g_ov.llog_mtx_ready = true;
    }
    int fb_aff = SCE_KERNEL_CPU_MASK_USER_1 | SCE_KERNEL_CPU_MASK_USER_2;
    g_ov.llog_thr = sceKernelCreateThread("VREN_LOG", liveLogWorkerThread,
                                          0x10000100, 0x4000, 0, 0x00080000, NULL);
    if (g_ov.llog_thr < 0) {
        g_ov.llog_thr = sceKernelCreateThread("VREN_LOG", liveLogWorkerThread,
                                              0x10000100, 0x4000, 0, fb_aff, NULL);
    }
    if (g_ov.llog_thr >= 0) {
        sceKernelStartThread(g_ov.llog_thr, 0, NULL);
    }
    return true;
}

static void liveLogStop(void) {
    if (g_ov.llog_thr >= 0) {
        g_ov.llog_stop = 1;
        sceKernelWaitThreadEnd(g_ov.llog_thr, NULL, NULL);
        sceKernelDeleteThread(g_ov.llog_thr);
        g_ov.llog_thr = -1;
    }
    liveLogDrainToDisk();
}

void vrenGxmOverlayReportEvent(uint16_t code, uint32_t a, uint32_t b) {
    uint64_t now = sceKernelGetProcessTimeWide();
    if (g_ov.boot_us == 0ULL) g_ov.boot_us = now;
    uint32_t t_ms = (uint32_t)((now - g_ov.boot_us) / 1000ULL);
    uint32_t slot = __atomic_fetch_add(&g_ov.ev_count, 1u, __ATOMIC_RELAXED) & (GXM_OV_EV_RING_CAP - 1u);
    g_ov.ev_ring[slot].t_ms = t_ms;
    g_ov.ev_ring[slot].code = code;
    g_ov.ev_ring[slot].pad  = 0u;
    g_ov.ev_ring[slot].a    = a;
    g_ov.ev_ring[slot].b    = b;
    if (g_ov.set.live_log && g_ov.llog_mtx_ready) {
        char line[64];
        int n = snprintf(line, sizeof(line), "EV %u.%u %04X %u %u\n",
                         (unsigned)(t_ms / 1000u), (unsigned)((t_ms % 1000u) / 100u),
                         (unsigned)code, (unsigned)a, (unsigned)b);
        if (n > 0) liveLogEnqueue(line, (size_t)n);
    }
}

/* --- UI Pipeline Setup --- */

static const char k_ui_vs_src[] =
    "uniform float4 u_inv_size;\n"
    "void main(\n"
    "  float2 a_pos : POSITION,\n"
    "  float2 a_uv  : TEXCOORD0,\n"
    "  float4 a_col : COLOR,\n"
    "  float4 out v_pos : POSITION,\n"
    "  half2  out v_uv  : TEXCOORD0,\n"
    "  half4  out v_col : COLOR)\n"
    "{\n"
    "  v_pos = float4(a_pos.x * u_inv_size.x - 1.0f, 1.0f - a_pos.y * u_inv_size.y, 0.0f, 1.0f);\n"
    "  v_uv  = (half2)a_uv;\n"
    "  v_col = (half4)a_col;\n"
    "}\n";

static const char k_ui_fs_src[] =
    "uniform sampler2D u_tex;\n"
    "half4 main(half2 v_uv : TEXCOORD0, half4 v_col : COLOR) : COLOR {\n"
    "  half a = (half)tex2D(u_tex, float2(v_uv)).a;\n"
    "  return half4(v_col.rgb, v_col.a * a);\n"
    "}\n";

static bool initUiGpu(void) {
    if (g_ov.gpu_ready) return true;
    SceGxmShaderPatcher *patcher = g_ov.cfg.patcher;
    if (!patcher || !g_ov.cfg.gxm_ctx) return false;

    uint32_t font_bytes = (uint32_t)VREN_FONT_ATLAS_W * (uint32_t)VREN_FONT_ATLAS_H;
    if (!gpuAlloc(&g_ov.font_mem, "vren_ov_font", font_bytes)) return false;
    uint8_t *fp = (uint8_t *)g_ov.font_mem.ptr;
    for (uint32_t i = 0u; i < font_bytes; i += 2u) {
        uint8_t b = k_vren_font_nibble[i >> 1];
        fp[i + 0u] = (uint8_t)((b & 0x0Fu) * 17u);
        fp[i + 1u] = (uint8_t)((b >> 4) * 17u);
    }
    if (sceGxmTextureInitLinear(&g_ov.font_tex, g_ov.font_mem.ptr,
                                SCE_GXM_TEXTURE_FORMAT_U8_R000,
                                VREN_FONT_ATLAS_W, VREN_FONT_ATLAS_H, 0) < 0) {
        gpuFree(&g_ov.font_mem);
        return false;
    }
    sceGxmTextureSetMinFilter(&g_ov.font_tex, SCE_GXM_TEXTURE_FILTER_LINEAR);
    sceGxmTextureSetMagFilter(&g_ov.font_tex, SCE_GXM_TEXTURE_FILTER_LINEAR);
    sceGxmTextureSetUAddrMode(&g_ov.font_tex, SCE_GXM_TEXTURE_ADDR_CLAMP);
    sceGxmTextureSetVAddrMode(&g_ov.font_tex, SCE_GXM_TEXTURE_ADDR_CLAMP);

    for (uint32_t i = 0u; i < GXM_OV_RING_SLOTS; ++i) {
        if (!gpuAlloc(&g_ov.vbuf_mem[i], "vren_ov_vb", GXM_OV_MAX_VERTS * (uint32_t)sizeof(GxmOvVert))) {
            return false;
        }
    }
    if (!gpuAlloc(&g_ov.ibuf_mem, "vren_ov_ib", GXM_OV_MAX_VERTS * (uint32_t)sizeof(uint16_t))) {
        return false;
    }
    uint16_t *idx = (uint16_t *)g_ov.ibuf_mem.ptr;
    for (uint32_t i = 0u; i < GXM_OV_MAX_VERTS; ++i) idx[i] = (uint16_t)i;

    g_ov.ui_vs_gxp = compileCg(k_ui_vs_src, true);
    g_ov.ui_fs_gxp = compileCg(k_ui_fs_src, false);
    if (!g_ov.ui_vs_gxp || !g_ov.ui_fs_gxp) return false;

    const SceGxmProgram *vprog = (const SceGxmProgram *)g_ov.ui_vs_gxp;
    const SceGxmProgram *fprog = (const SceGxmProgram *)g_ov.ui_fs_gxp;
    if (sceGxmShaderPatcherRegisterProgram(patcher, vprog, &g_ov.ui_vs_id) < 0 ||
        sceGxmShaderPatcherRegisterProgram(patcher, fprog, &g_ov.ui_fs_id) < 0) {
        return false;
    }

    const SceGxmProgramParameter *p_pos = sceGxmProgramFindParameterByName(vprog, "a_pos");
    const SceGxmProgramParameter *p_uv  = sceGxmProgramFindParameterByName(vprog, "a_uv");
    const SceGxmProgramParameter *p_col = sceGxmProgramFindParameterByName(vprog, "a_col");
    g_ov.ui_u_inv = sceGxmProgramFindParameterByName(vprog, "u_inv_size");
    if (!p_pos || !p_uv || !p_col) return false;

    SceGxmVertexAttribute attrs[3];
    attrs[0].streamIndex    = 0u;
    attrs[0].offset         = (uint16_t)offsetof(GxmOvVert, x);
    attrs[0].format         = SCE_GXM_ATTRIBUTE_FORMAT_F32;
    attrs[0].componentCount = 2u;
    attrs[0].regIndex       = sceGxmProgramParameterGetResourceIndex(p_pos);

    attrs[1].streamIndex    = 0u;
    attrs[1].offset         = (uint16_t)offsetof(GxmOvVert, u);
    attrs[1].format         = SCE_GXM_ATTRIBUTE_FORMAT_F32;
    attrs[1].componentCount = 2u;
    attrs[1].regIndex       = sceGxmProgramParameterGetResourceIndex(p_uv);

    attrs[2].streamIndex    = 0u;
    attrs[2].offset         = (uint16_t)offsetof(GxmOvVert, r);
    attrs[2].format         = SCE_GXM_ATTRIBUTE_FORMAT_U8N;
    attrs[2].componentCount = 4u;
    attrs[2].regIndex       = sceGxmProgramParameterGetResourceIndex(p_col);

    SceGxmVertexStream stream;
    stream.stride      = (uint16_t)sizeof(GxmOvVert);
    stream.indexSource = SCE_GXM_INDEX_SOURCE_INDEX_16BIT;

    if (sceGxmShaderPatcherCreateVertexProgram(patcher, g_ov.ui_vs_id, attrs, 3, &stream, 1, &g_ov.ui_vp) < 0) {
        return false;
    }

    SceGxmBlendInfo bi;
    memset(&bi, 0, sizeof(bi));
    bi.colorMask = SCE_GXM_COLOR_MASK_ALL;
    bi.colorFunc = SCE_GXM_BLEND_FUNC_ADD;
    bi.alphaFunc = SCE_GXM_BLEND_FUNC_ADD;
    bi.colorSrc  = SCE_GXM_BLEND_FACTOR_SRC_ALPHA;
    bi.colorDst  = SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    bi.alphaSrc  = SCE_GXM_BLEND_FACTOR_ONE;
    bi.alphaDst  = SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;

    if (sceGxmShaderPatcherCreateFragmentProgram(patcher, g_ov.ui_fs_id,
                                                 SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
                                                 g_ov.cfg.msaa_mode, &bi, vprog, &g_ov.ui_fp) < 0) {
        return false;
    }

    g_ov.gpu_ready = true;
    return true;
}

/* --- 2D Quad, Line & Text Helpers --- */

static void pushQuad(float x0, float y0, float x1, float y1,
                     float u0, float v0, float u1, float v1,
                     float r, float g, float b, float a)
{
    if (g_ov.nverts + 6u > GXM_OV_MAX_VERTS) return;
    uint8_t cr = f2u8(r), cg = f2u8(g), cb = f2u8(b), ca = f2u8(a);
    GxmOvVert v[4] = {
        { x0, y0, u0, v0, cr, cg, cb, ca },
        { x1, y0, u1, v0, cr, cg, cb, ca },
        { x1, y1, u1, v1, cr, cg, cb, ca },
        { x0, y1, u0, v1, cr, cg, cb, ca }
    };
    GxmOvVert *dst = &g_ov.verts[g_ov.nverts];
    dst[0] = v[0]; dst[1] = v[1]; dst[2] = v[2];
    dst[3] = v[0]; dst[4] = v[2]; dst[5] = v[3];
    g_ov.nverts += 6u;
}

static void drawRect(float x, float y, float w, float h, float r, float g, float b, float a) {
    const float wu = 1.5f / (float)VREN_FONT_ATLAS_W;
    const float wv = 1.5f / (float)VREN_FONT_ATLAS_H;
    pushQuad(x, y, x + w, y + h, wu, wv, wu, wv, r, g, b, a);
}

static void drawLine(float x0, float y0, float x1, float y1, float thick,
                     float r, float g, float b, float a)
{
    if (g_ov.nverts + 6u > GXM_OV_MAX_VERTS) return;
    float dx = x1 - x0, dy = y1 - y0;
    float len = sqrtf(dx * dx + dy * dy);
    if (len < 0.01f) return;
    float nx = -dy / len * (thick * 0.5f);
    float ny =  dx / len * (thick * 0.5f);
    const float wu = 1.5f / (float)VREN_FONT_ATLAS_W;
    const float wv = 1.5f / (float)VREN_FONT_ATLAS_H;
    uint8_t cr = f2u8(r), cg = f2u8(g), cb = f2u8(b), ca = f2u8(a);
    GxmOvVert v0 = { x0 + nx, y0 + ny, wu, wv, cr, cg, cb, ca };
    GxmOvVert v1 = { x1 + nx, y1 + ny, wu, wv, cr, cg, cb, ca };
    GxmOvVert v2 = { x1 - nx, y1 - ny, wu, wv, cr, cg, cb, ca };
    GxmOvVert v3 = { x0 - nx, y0 - ny, wu, wv, cr, cg, cb, ca };
    GxmOvVert *dst = &g_ov.verts[g_ov.nverts];
    dst[0] = v0; dst[1] = v1; dst[2] = v2;
    dst[3] = v0; dst[4] = v2; dst[5] = v3;
    g_ov.nverts += 6u;
}

static float measureText(float scale, const char *s) {
    if (!s) return 0.0f;
    float w = 0.0f;
    for (const unsigned char *p = (const unsigned char *)s; *p; ++p) {
        int idx = (int)*p - 32;
        if (idx < 0 || idx >= (int)VREN_FONT_COUNT) idx = 0;
        w += (float)k_vren_glyphs[idx].adv * scale;
    }
    return w;
}

static void drawText(float x, float y, float scale, float r, float g, float b, float a, const char *s) {
    if (!s) return;
    const float inv_w = 1.0f / (float)VREN_FONT_ATLAS_W;
    const float inv_h = 1.0f / (float)VREN_FONT_ATLAS_H;
    float cx = x;
    for (const unsigned char *p = (const unsigned char *)s; *p; ++p) {
        int idx = (int)*p - 32;
        if (idx < 0 || idx >= (int)VREN_FONT_COUNT) idx = 0;
        const VrenGlyph *gl = &k_vren_glyphs[idx];
        if (gl->w > 0 && gl->h > 0) {
            float gx0 = cx + (float)gl->xoff * scale;
            float gy0 = y  + (float)gl->yoff * scale;
            pushQuad(gx0, gy0, gx0 + (float)gl->w * scale, gy0 + (float)gl->h * scale,
                     (float)gl->x * inv_w, (float)gl->y * inv_h,
                     (float)(gl->x + gl->w) * inv_w, (float)(gl->y + gl->h) * inv_h,
                     r, g, b, a);
        }
        cx += (float)gl->adv * scale;
    }
}

static float drawSeg(float x, float y, float sc, float r, float g, float b, const char *s) {
    drawText(x, y, sc, r, g, b, 1.0f, s);
    return x + measureText(sc, s);
}

static float drawSlotRight(float x, float y, float sc, float slot_w,
                           float r, float g, float b, const char *s)
{
    float tw = measureText(sc, s);
    float dx = (slot_w > tw) ? (slot_w - tw) : 0.0f;
    drawText(x + dx, y, sc, r, g, b, 1.0f, s);
    return x + slot_w;
}

static float drawDiv(float x, float y, float bar_h) {
    drawRect(x + 4.0f, y + 4.0f, 1.0f, bar_h - 8.0f, 0.55f, 0.58f, 0.65f, 0.45f);
    return x + 10.0f;
}

static void flushUiToGxm(void) {
    if (g_ov.nverts == 0u || !g_ov.gpu_ready) return;
    SceGxmContext *ctx = g_ov.cfg.gxm_ctx;
    uint32_t slot = g_ov.ring_idx;
    g_ov.ring_idx = (g_ov.ring_idx + 1u) % GXM_OV_RING_SLOTS;

    memcpy(g_ov.vbuf_mem[slot].ptr, g_ov.verts, g_ov.nverts * sizeof(GxmOvVert));
    __sync_synchronize();

    sceGxmSetRegionClip(ctx, SCE_GXM_REGION_CLIP_NONE, 0, 0, g_ov.fb_w - 1u, g_ov.fb_h - 1u);
    sceGxmSetViewportEnable(ctx, SCE_GXM_VIEWPORT_ENABLED);
    gxmOvSetViewport(ctx,
                     0.5f * (float)g_ov.fb_w,  0.5f * (float)g_ov.fb_w,
                     0.5f * (float)g_ov.fb_h, -0.5f * (float)g_ov.fb_h,
                     0.5f, 0.5f);
    sceGxmSetCullMode(ctx, SCE_GXM_CULL_NONE);
    sceGxmSetFrontPolygonMode(ctx, SCE_GXM_POLYGON_MODE_TRIANGLE_FILL);
    sceGxmSetBackPolygonMode(ctx, SCE_GXM_POLYGON_MODE_TRIANGLE_FILL);
    sceGxmSetFrontDepthFunc(ctx, SCE_GXM_DEPTH_FUNC_ALWAYS);
    sceGxmSetBackDepthFunc(ctx, SCE_GXM_DEPTH_FUNC_ALWAYS);
    sceGxmSetFrontDepthWriteEnable(ctx, SCE_GXM_DEPTH_WRITE_DISABLED);
    sceGxmSetBackDepthWriteEnable(ctx, SCE_GXM_DEPTH_WRITE_DISABLED);
    sceGxmSetFrontStencilFunc(ctx, SCE_GXM_STENCIL_FUNC_ALWAYS,
                              SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP,
                              0xFFu, 0x00u);
    sceGxmSetBackStencilFunc(ctx, SCE_GXM_STENCIL_FUNC_ALWAYS,
                             SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP,
                             0xFFu, 0x00u);
    sceGxmSetFrontFragmentProgramEnable(ctx, SCE_GXM_FRAGMENT_PROGRAM_ENABLED);
    sceGxmSetBackFragmentProgramEnable(ctx, SCE_GXM_FRAGMENT_PROGRAM_ENABLED);

    sceGxmSetVertexProgram(ctx, g_ov.ui_vp);
    sceGxmSetFragmentProgram(ctx, g_ov.ui_fp);
    if (g_ov.ui_u_inv) {
        void *vub = NULL;
        if (sceGxmReserveVertexDefaultUniformBuffer(ctx, &vub) == 0 && vub) {
            float inv[4] = { 2.0f / GXM_OV_SCREEN_W, 2.0f / GXM_OV_SCREEN_H, 0.0f, 0.0f };
            sceGxmSetUniformDataF(vub, g_ov.ui_u_inv, 0, 4, inv);
        }
    }
    sceGxmSetFragmentTexture(ctx, 0, &g_ov.font_tex);
    sceGxmSetVertexStream(ctx, 0, g_ov.vbuf_mem[slot].ptr);
    sceGxmDraw(ctx, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16,
               g_ov.ibuf_mem.ptr, g_ov.nverts);
    g_ov.nverts = 0u;
}

/* --- 3.0s Splash Card & QOA Boot Chime --- */

typedef struct OvSpAudio {
    volatile int go;
    volatile int stop;
} OvSpAudio;

static inline uint32_t readBe32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}
static inline uint64_t readBe64(const uint8_t *p) {
    return ((uint64_t)readBe32(p) << 32) | (uint64_t)readBe32(p + 4);
}
static inline int16_t readBe16s(const uint8_t *p) {
    return (int16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static uint32_t decodeSplashQoa(const uint8_t *src, uint32_t len, int16_t *dst, uint32_t max_frames) {
    static const int16_t k_dq[16][8] = {
        {1,-1,3,-3,5,-5,7,-7},             {5,-5,18,-18,32,-32,49,-49},
        {16,-16,53,-53,95,-95,147,-147},   {34,-34,113,-113,203,-203,315,-315},
        {63,-63,210,-210,378,-378,588,-588},{104,-104,345,-345,621,-621,966,-966},
        {158,-158,528,-528,950,-950,1477,-1477},{228,-228,760,-760,1368,-1368,2128,-2128},
        {316,-316,1053,-1053,1895,-1895,2947,-2947},{422,-422,1405,-1405,2529,-2529,3934,-3934},
        {548,-548,1828,-1828,3290,-3290,5117,-5117},{696,-696,2320,-2320,4176,-4176,6496,-6496},
        {868,-868,2893,-2893,5207,-5207,8099,-8099},{1064,-1064,3548,-3548,6386,-6386,9933,-9933},
        {1286,-1286,4288,-4288,7718,-7718,12005,-12005},{1536,-1536,5120,-5120,9216,-9216,14336,-14336}
    };
    if (len < 8u || src[0] != 'q' || src[1] != 'o' || src[2] != 'a' || src[3] != 'f') return 0u;
    uint32_t pos = 8u, out_f = 0u;
    while (pos + 8u <= len && out_f < max_frames) {
        uint64_t hdr  = readBe64(src + pos); pos += 8u;
        uint32_t ch   = (uint32_t)((hdr >> 56) & 0xFFu);
        uint32_t flen = (uint32_t)((hdr >> 16) & 0xFFFFu);
        if (ch != 2u || flen == 0u || pos + ch * 16u > len) break;
        int32_t h[2][4], w[2][4];
        for (uint32_t c = 0u; c < 2u; ++c) {
            for (int k = 0; k < 4; ++k) { h[c][k] = readBe16s(src + pos); pos += 2u; }
            for (int k = 0; k < 4; ++k) { w[c][k] = readBe16s(src + pos); pos += 2u; }
        }
        for (uint32_t s_off = 0u; s_off < flen; s_off += 20u) {
            uint32_t slen = (flen - s_off < 20u) ? (flen - s_off) : 20u;
            if (pos + 16u > len) return out_f;
            for (uint32_t c = 0u; c < 2u; ++c) {
                uint64_t sl = readBe64(src + pos); pos += 8u;
                const int16_t *dq_row = k_dq[(sl >> 60) & 0xFu];
                int32_t h0 = h[c][0], h1 = h[c][1], h2 = h[c][2], h3 = h[c][3];
                int32_t w0 = w[c][0], w1 = w[c][1], w2 = w[c][2], w3 = w[c][3];
                for (uint32_t i = 0u; i < slen; ++i) {
                    int32_t pred = (h0 * w0 + h1 * w1 + h2 * w2 + h3 * w3) >> 13;
                    int32_t dq   = dq_row[(sl >> (57u - i * 3u)) & 7u];
                    int32_t rec  = clampi(pred + dq, -32768, 32767);
                    uint32_t df  = out_f + s_off + i;
                    if (df < max_frames) dst[df * 2u + c] = (int16_t)rec;
                    int32_t delta = dq >> 4;
                    w0 += (h0 < 0) ? -delta : delta;
                    w1 += (h1 < 0) ? -delta : delta;
                    w2 += (h2 < 0) ? -delta : delta;
                    w3 += (h3 < 0) ? -delta : delta;
                    h0 = h1; h1 = h2; h2 = h3; h3 = rec;
                }
                h[c][0] = h0; h[c][1] = h1; h[c][2] = h2; h[c][3] = h3;
                w[c][0] = w0; w[c][1] = w1; w[c][2] = w2; w[c][3] = w3;
            }
        }
        out_f += flen;
    }
    return (out_f < max_frames) ? out_f : max_frames;
}

static int splashAudioThread(SceSize args, void *argp) {
    (void)args;
    OvSpAudio *st = *(OvSpAudio **)argp;
    const uint32_t chunk  = 1024u;
    const uint32_t padded = (VREN_SPLASH_AUD_FRAMES + chunk - 1u) & ~(chunk - 1u);
    const size_t   bytes  = (size_t)(padded + chunk) * 2u * sizeof(int16_t);
    int16_t *pcm = (int16_t *)memalign(64, bytes);
    if (!pcm) return 0;
    memset(pcm, 0, bytes);
    if (decodeSplashQoa(k_vren_splash_audio_qoa, VREN_SPLASH_AUD_QOA_SIZE,
                        pcm, VREN_SPLASH_AUD_FRAMES) == 0u) {
        free(pcm);
        return 0;
    }
    int port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_BGM, (int)chunk,
                                   (int)VREN_SPLASH_AUD_RATE, SCE_AUDIO_OUT_MODE_STEREO);
    uint32_t use_chunk = chunk;
    if (port >= 0) {
        sceAudioOutSetAlcMode(SCE_AUDIO_ALC_OFF);
    } else {
        port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_MAIN, (int)chunk,
                                   (int)VREN_SPLASH_AUD_RATE, SCE_AUDIO_OUT_MODE_STEREO);
        if (port < 0) {
            use_chunk = 512u;
            port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_MAIN, (int)use_chunk,
                                       (int)VREN_SPLASH_AUD_RATE, SCE_AUDIO_OUT_MODE_STEREO);
        }
    }
    if (port < 0) { free(pcm); return 0; }
    int vol = (SCE_AUDIO_VOLUME_0DB * 85) / 100;
    int vols[2] = { vol, vol };
    sceAudioOutSetVolume(port, SCE_AUDIO_VOLUME_FLAG_L_CH | SCE_AUDIO_VOLUME_FLAG_R_CH, vols);
    while (st && !st->go && !st->stop) sceKernelDelayThread(1000);
    if (!st || !st->stop) {
        for (uint32_t base = 0u; base < padded; base += use_chunk) {
            if (st && st->stop) break;
            sceAudioOutOutput(port, pcm + base * 2u);
        }
        sceAudioOutOutput(port, pcm + padded * 2u);
        sceAudioOutOutput(port, NULL);
    }
    sceAudioOutReleasePort(port);
    free(pcm);
    return 0;
}

static float spEaseOutCubic(float t) {
    float u = 1.0f - clamp01(t);
    return 1.0f - u * u * u;
}

static float spEaseOutExpo(float t) {
    float x = clamp01(t);
    return (x >= 1.0f) ? 1.0f : (1.0f - powf(2.0f, -10.0f * x));
}

static const char k_sp_bg_vs[] =
    "void main(float2 a_pos : POSITION, float4 out v_pos : POSITION, half2 out v_uv : TEXCOORD0) {\n"
    "    v_pos = float4(a_pos, 0.0f, 1.0f);\n"
    "    v_uv  = (half2)(a_pos * 0.5f + 0.5f);\n"
    "}\n";

static const char k_sp_bg_fs[] =
    "uniform float4 u_accent;\n"
    "uniform float4 u_line;\n"
    "half4 main(half2 v_uv : TEXCOORD0) : COLOR {\n"
    "    half2 d = (v_uv - half2(0.50h, 0.50h)) * half2(1.55h, 1.15h);\n"
    "    half vig = exp(-dot(d, d) * 3.0h);\n"
    "    half3 acc = (half3)u_accent.rgb;\n"
    "    half3 base = half3(0.005h, 0.006h, 0.010h)\n"
    "               + half3(0.014h, 0.018h, 0.028h) * vig\n"
    "               + acc * (vig * vig * 0.055h);\n"
    "    half dy = abs(v_uv.y - 0.395h);\n"
    "    half dx = abs(v_uv.x - 0.50h);\n"
    "    half hw = max((half)u_line.x, 0.001h);\n"
    "    half span = saturate(1.0h - max(dx - hw * 0.72h, 0.0h) / (hw * 0.30h + 0.001h));\n"
    "    half line_core = exp(-dy * 520.0h) * span;\n"
    "    half line_halo = exp(-dy * 64.0h) * span * 0.09h;\n"
    "    half3 line_c = lerp(acc, half3(1.0h, 1.0h, 1.0h), 0.30h);\n"
    "    half3 col = (base + line_c * (line_core * 0.72h + line_halo) * (half)u_line.y) * (half)u_accent.a;\n"
    "    return half4(col, 1.0h);\n"
    "}\n";

static const char k_sp_word_vs[] =
    "uniform float4 u_rect;\n"
    "void main(float2 a_pos : POSITION, float2 a_uv : TEXCOORD0,\n"
    "          float4 out v_pos : POSITION, half2 out v_uv : TEXCOORD0) {\n"
    "    float2 p = u_rect.xy + a_pos * u_rect.zw;\n"
    "    v_pos = float4(p, 0.0f, 1.0f);\n"
    "    v_uv  = (half2)a_uv;\n"
    "}\n";

static const char k_sp_word_fs[] =
    "uniform sampler2D u_tex;\n"
    "uniform float4 u_accent;\n"
    "uniform float4 u_params;\n"
    "half4 main(half2 v_uv : TEXCOORD0) : COLOR {\n"
    "    half a = (half)tex2D(u_tex, float2(v_uv)).a;\n"
    "    half is_r = smoothstep((half)u_params.x - 0.004h, (half)u_params.x + 0.004h, v_uv.x);\n"
    "    half3 vc  = lerp((half3)u_accent.rgb, half3(1.0h, 1.0h, 1.0h), 0.06h);\n"
    "    half3 col = lerp(vc, half3(0.97h, 0.98h, 1.00h), is_r);\n"
    "    half diag = (v_uv.x * 1.15h - v_uv.y * 0.25h) - (half)u_params.y;\n"
    "    half sweep = exp(-diag * diag * 44.0h) * (half)u_params.z;\n"
    "    col += half3(1.0h, 1.0h, 1.0h) * (sweep * 0.36h);\n"
    "    return half4(col, a * (half)u_accent.a);\n"
    "}\n";

static void setupSplashGxmState(SceGxmContext *ctx) {
    sceGxmSetRegionClip(ctx, SCE_GXM_REGION_CLIP_NONE, 0, 0, g_ov.fb_w - 1u, g_ov.fb_h - 1u);
    sceGxmSetViewportEnable(ctx, SCE_GXM_VIEWPORT_ENABLED);
    gxmOvSetViewport(ctx,
                     0.5f * (float)g_ov.fb_w,  0.5f * (float)g_ov.fb_w,
                     0.5f * (float)g_ov.fb_h, -0.5f * (float)g_ov.fb_h,
                     0.5f, 0.5f);
    sceGxmSetCullMode(ctx, SCE_GXM_CULL_NONE);
    sceGxmSetFrontPolygonMode(ctx, SCE_GXM_POLYGON_MODE_TRIANGLE_FILL);
    sceGxmSetBackPolygonMode(ctx, SCE_GXM_POLYGON_MODE_TRIANGLE_FILL);
    sceGxmSetFrontDepthFunc(ctx, SCE_GXM_DEPTH_FUNC_ALWAYS);
    sceGxmSetBackDepthFunc(ctx, SCE_GXM_DEPTH_FUNC_ALWAYS);
    sceGxmSetFrontDepthWriteEnable(ctx, SCE_GXM_DEPTH_WRITE_DISABLED);
    sceGxmSetBackDepthWriteEnable(ctx, SCE_GXM_DEPTH_WRITE_DISABLED);
    sceGxmSetFrontStencilFunc(ctx, SCE_GXM_STENCIL_FUNC_ALWAYS,
                              SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP,
                              0xFFu, 0x00u);
    sceGxmSetBackStencilFunc(ctx, SCE_GXM_STENCIL_FUNC_ALWAYS,
                             SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP,
                             0xFFu, 0x00u);
    sceGxmSetFrontFragmentProgramEnable(ctx, SCE_GXM_FRAGMENT_PROGRAM_ENABLED);
    sceGxmSetBackFragmentProgramEnable(ctx, SCE_GXM_FRAGMENT_PROGRAM_ENABLED);
}

void vrenGxmOverlayRunSplash(void) {
    if (!g_ov.inited || !g_ov.set.splash_on) return;
    if (!g_ov.cfg.splash_begin_frame || !g_ov.cfg.splash_end_frame) return;
    if (!initUiGpu()) return;

    SceGxmContext       *ctx     = g_ov.cfg.gxm_ctx;
    SceGxmShaderPatcher *patcher = g_ov.cfg.patcher;

    GxmOvGpuMem logo_mem = { -1, NULL, 0u };
    GxmOvGpuMem geom_mem = { -1, NULL, 0u };
    uint32_t logo_bytes = (uint32_t)VREN_SPLASH_LOGO_W * (uint32_t)VREN_SPLASH_LOGO_H;
    if (!gpuAlloc(&logo_mem, "vren_ov_logo", logo_bytes) ||
        !gpuAlloc(&geom_mem, "vren_ov_sq", 256u)) {
        gpuFree(&logo_mem);
        gpuFree(&geom_mem);
        return;
    }

    uint8_t *lp = (uint8_t *)logo_mem.ptr;
    for (uint32_t i = 0u; i < logo_bytes; i += 2u) {
        uint8_t b = k_vren_splash_logo_nibble[i >> 1];
        lp[i + 0u] = (uint8_t)((b & 0x0Fu) * 17u);
        lp[i + 1u] = (uint8_t)((b >> 4) * 17u);
    }
    SceGxmTexture logo_tex;
    if (sceGxmTextureInitLinear(&logo_tex, logo_mem.ptr, SCE_GXM_TEXTURE_FORMAT_U8_R000,
                                VREN_SPLASH_LOGO_W, VREN_SPLASH_LOGO_H, 0) < 0) {
        gpuFree(&logo_mem);
        gpuFree(&geom_mem);
        return;
    }
    sceGxmTextureSetMinFilter(&logo_tex, SCE_GXM_TEXTURE_FILTER_LINEAR);
    sceGxmTextureSetMagFilter(&logo_tex, SCE_GXM_TEXTURE_FILTER_LINEAR);
    sceGxmTextureSetUAddrMode(&logo_tex, SCE_GXM_TEXTURE_ADDR_CLAMP);
    sceGxmTextureSetVAddrMode(&logo_tex, SCE_GXM_TEXTURE_ADDR_CLAMP);

    /* Offset 0: full-screen bg quad (6 verts x 8 B = 48 B);
     * Offset 64: unit [0..1]x[0..1] wordmark quad (6 verts x 16 B = 96 B). */
    static const float k_bg_quad[12] = {
        -1.0f, -1.0f,  1.0f, -1.0f,  1.0f,  1.0f,
        -1.0f, -1.0f,  1.0f,  1.0f, -1.0f,  1.0f
    };
    static const float k_word_quad[24] = {
        0.0f, 0.0f,  0.0f, 1.0f,
        1.0f, 0.0f,  1.0f, 1.0f,
        1.0f, 1.0f,  1.0f, 0.0f,
        0.0f, 0.0f,  0.0f, 1.0f,
        1.0f, 1.0f,  1.0f, 0.0f,
        0.0f, 1.0f,  0.0f, 0.0f
    };
    uint8_t *bg_vtx_ptr   = (uint8_t *)geom_mem.ptr;
    uint8_t *word_vtx_ptr = bg_vtx_ptr + 64u;
    memcpy(bg_vtx_ptr,   k_bg_quad,   sizeof(k_bg_quad));
    memcpy(word_vtx_ptr, k_word_quad, sizeof(k_word_quad));
    __sync_synchronize();

    /* Start decoding boot chime in parallel with Cg shader compilation */
    OvSpAudio ast = { 0, 0 };
    SceUID ath = -1;
    if (g_ov.set.splash_sfx) {
        ath = sceKernelCreateThread("VREN_SFX", splashAudioThread, 0x40, 0x10000, 0,
                                    SCE_KERNEL_CPU_MASK_USER_1, NULL);
        if (ath >= 0) {
            OvSpAudio *ptr = &ast;
            if (sceKernelStartThread(ath, sizeof(ptr), &ptr) < 0) {
                sceKernelDeleteThread(ath);
                ath = -1;
            }
        }
    }

    void *bg_vs_gxp = compileCg(k_sp_bg_vs, true);
    void *bg_fs_gxp = compileCg(k_sp_bg_fs, false);
    void *wd_vs_gxp = compileCg(k_sp_word_vs, true);
    void *wd_fs_gxp = compileCg(k_sp_word_fs, false);

    SceGxmShaderPatcherId bg_vs_id = NULL, bg_fs_id = NULL;
    SceGxmShaderPatcherId wd_vs_id = NULL, wd_fs_id = NULL;
    SceGxmVertexProgram   *bg_vp   = NULL, *wd_vp   = NULL;
    SceGxmFragmentProgram *bg_fp   = NULL, *wd_fp   = NULL;

    bool ok = bg_vs_gxp && bg_fs_gxp && wd_vs_gxp && wd_fs_gxp &&
              sceGxmShaderPatcherRegisterProgram(patcher, (const SceGxmProgram *)bg_vs_gxp, &bg_vs_id) == 0 &&
              sceGxmShaderPatcherRegisterProgram(patcher, (const SceGxmProgram *)bg_fs_gxp, &bg_fs_id) == 0 &&
              sceGxmShaderPatcherRegisterProgram(patcher, (const SceGxmProgram *)wd_vs_gxp, &wd_vs_id) == 0 &&
              sceGxmShaderPatcherRegisterProgram(patcher, (const SceGxmProgram *)wd_fs_gxp, &wd_fs_id) == 0;

    const SceGxmProgramParameter *u_bg_ac = NULL, *u_bg_ln = NULL;
    const SceGxmProgramParameter *u_wd_rc = NULL, *u_wd_ac = NULL, *u_wd_pm = NULL;

    if (ok) {
        const SceGxmProgram *bv = (const SceGxmProgram *)bg_vs_gxp;
        const SceGxmProgram *bf = (const SceGxmProgram *)bg_fs_gxp;
        const SceGxmProgram *wv = (const SceGxmProgram *)wd_vs_gxp;
        const SceGxmProgram *wf = (const SceGxmProgram *)wd_fs_gxp;

        const SceGxmProgramParameter *bp_pos = sceGxmProgramFindParameterByName(bv, "a_pos");
        u_bg_ac = sceGxmProgramFindParameterByName(bf, "u_accent");
        u_bg_ln = sceGxmProgramFindParameterByName(bf, "u_line");

        const SceGxmProgramParameter *wp_pos = sceGxmProgramFindParameterByName(wv, "a_pos");
        const SceGxmProgramParameter *wp_uv  = sceGxmProgramFindParameterByName(wv, "a_uv");
        u_wd_rc = sceGxmProgramFindParameterByName(wv, "u_rect");
        u_wd_ac = sceGxmProgramFindParameterByName(wf, "u_accent");
        u_wd_pm = sceGxmProgramFindParameterByName(wf, "u_params");

        SceGxmVertexAttribute ba = { 0u, 0u, SCE_GXM_ATTRIBUTE_FORMAT_F32, 2u,
                                     sceGxmProgramParameterGetResourceIndex(bp_pos) };
        SceGxmVertexStream bs = { 8u, SCE_GXM_INDEX_SOURCE_INDEX_16BIT };

        SceGxmVertexAttribute wa[2];
        wa[0].streamIndex = 0u; wa[0].offset = 0u;
        wa[0].format = SCE_GXM_ATTRIBUTE_FORMAT_F32; wa[0].componentCount = 2u;
        wa[0].regIndex = sceGxmProgramParameterGetResourceIndex(wp_pos);
        wa[1].streamIndex = 0u; wa[1].offset = 8u;
        wa[1].format = SCE_GXM_ATTRIBUTE_FORMAT_F32; wa[1].componentCount = 2u;
        wa[1].regIndex = sceGxmProgramParameterGetResourceIndex(wp_uv);
        SceGxmVertexStream ws = { 16u, SCE_GXM_INDEX_SOURCE_INDEX_16BIT };

        SceGxmBlendInfo bi_opaque;
        memset(&bi_opaque, 0, sizeof(bi_opaque));
        bi_opaque.colorMask = SCE_GXM_COLOR_MASK_ALL;
        bi_opaque.colorFunc = SCE_GXM_BLEND_FUNC_NONE;
        bi_opaque.alphaFunc = SCE_GXM_BLEND_FUNC_NONE;

        SceGxmBlendInfo bi_alpha;
        memset(&bi_alpha, 0, sizeof(bi_alpha));
        bi_alpha.colorMask = SCE_GXM_COLOR_MASK_ALL;
        bi_alpha.colorFunc = bi_alpha.alphaFunc = SCE_GXM_BLEND_FUNC_ADD;
        bi_alpha.colorSrc  = SCE_GXM_BLEND_FACTOR_SRC_ALPHA;
        bi_alpha.colorDst  = SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        bi_alpha.alphaSrc  = SCE_GXM_BLEND_FACTOR_ONE;
        bi_alpha.alphaDst  = SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;

        ok = sceGxmShaderPatcherCreateVertexProgram(patcher, bg_vs_id, &ba, 1, &bs, 1, &bg_vp) == 0 &&
             sceGxmShaderPatcherCreateFragmentProgram(patcher, bg_fs_id, SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
                                                      g_ov.cfg.msaa_mode, &bi_opaque, bv, &bg_fp) == 0 &&
             sceGxmShaderPatcherCreateVertexProgram(patcher, wd_vs_id, wa, 2, &ws, 1, &wd_vp) == 0 &&
             sceGxmShaderPatcherCreateFragmentProgram(patcher, wd_fs_id, SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
                                                      g_ov.cfg.msaa_mode, &bi_alpha, wv, &wd_fp) == 0;
    }

    if (ok) {
        float ar, ag, ab;
        themeRgb(&ar, &ag, &ab);

        /* Exact 448x112 centered wordmark on 960x544 (matching VitaRender vren_splash.c) */
        const float base_w_ndc = (448.0f / 960.0f) * 2.0f;
        const float base_h_ndc = (112.0f / 544.0f) * 2.0f;
        const float k_pi       = 3.14159265358979323846f;

        ast.go = 1;
        uint64_t t0 = sceKernelGetProcessTimeWide();

        for (;;) {
            uint64_t el = sceKernelGetProcessTimeWide() - t0;
            if (el >= GXM_OV_SPLASH_US) break;
            float t = (float)el * 1e-6f;

            float fade_in  = spEaseOutCubic(t / 0.45f);
            float fade_out = 1.0f;
            if (t >= 2.80f) {
                fade_out = 0.0f;
            } else if (t > 2.00f) {
                float u = clamp01((t - 2.00f) / 0.80f);
                float c = cosf(u * (k_pi * 0.5f));
                fade_out = c * c;
            }
            float master_a = fade_in * fade_out;

            float scale = 0.965f + 0.035f * spEaseOutCubic(t / 0.55f);
            float w_ndc = base_w_ndc * scale;
            float h_ndc = base_h_ndc * scale;
            float x_ndc = -w_ndc * 0.5f;
            float y_ndc = -h_ndc * 0.5f + 0.03f;

            float line_hw   = 0.165f * spEaseOutExpo((t - 0.16f) / 0.58f);
            float line_a    = spEaseOutCubic((t - 0.14f) / 0.30f);
            float sheen_t   = clamp01((t - 0.95f) / 0.80f);
            float sheen_env = (t >= 0.95f && t <= 1.78f) ? sinf(sheen_t * k_pi) : 0.0f;
            float sheen_pos = -0.25f + 1.50f * sheen_t;

            g_ov.cfg.splash_begin_frame(g_ov.cfg.user_data);
            setupSplashGxmState(ctx);

            /* 1. Pure OLED dark studio card + ambient vignette + glowing 1px accent hairline */
            sceGxmSetVertexProgram(ctx, bg_vp);
            sceGxmSetFragmentProgram(ctx, bg_fp);
            void *fub = NULL;
            if (sceGxmReserveFragmentDefaultUniformBuffer(ctx, &fub) == 0 && fub) {
                float acc[4] = { ar, ag, ab, master_a };
                float ln[4]  = { line_hw, line_a, 0.0f, 0.0f };
                if (u_bg_ac) sceGxmSetUniformDataF(fub, u_bg_ac, 0, 4, acc);
                if (u_bg_ln) sceGxmSetUniformDataF(fub, u_bg_ln, 0, 4, ln);
            }
            sceGxmSetVertexStream(ctx, 0, bg_vtx_ptr);
            sceGxmDraw(ctx, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, g_ov.ibuf_mem.ptr, 6);

            /* 2. Centered "VitaRender" typography with diagonal specular sheen */
            if (master_a > 0.002f) {
                sceGxmSetVertexProgram(ctx, wd_vp);
                sceGxmSetFragmentProgram(ctx, wd_fp);
                void *vub = NULL;
                if (u_wd_rc && sceGxmReserveVertexDefaultUniformBuffer(ctx, &vub) == 0 && vub) {
                    float rect[4] = { x_ndc, y_ndc, w_ndc, h_ndc };
                    sceGxmSetUniformDataF(vub, u_wd_rc, 0, 4, rect);
                }
                if (sceGxmReserveFragmentDefaultUniformBuffer(ctx, &fub) == 0 && fub) {
                    float acc[4] = { ar, ag, ab, master_a };
                    float pm[4]  = { VREN_SPLASH_LOGO_VITA_U, sheen_pos, sheen_env, 0.0f };
                    if (u_wd_ac) sceGxmSetUniformDataF(fub, u_wd_ac, 0, 4, acc);
                    if (u_wd_pm) sceGxmSetUniformDataF(fub, u_wd_pm, 0, 4, pm);
                }
                sceGxmSetFragmentTexture(ctx, 0, &logo_tex);
                sceGxmSetVertexStream(ctx, 0, word_vtx_ptr);
                sceGxmDraw(ctx, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, g_ov.ibuf_mem.ptr, 6);
            }

            g_ov.cfg.splash_end_frame(true, g_ov.cfg.user_data);
        }

        /* Flush swapchain buffers to pure OLED black before handing off to game load */
        for (int b = 0; b < 3; ++b) {
            g_ov.cfg.splash_begin_frame(g_ov.cfg.user_data);
            setupSplashGxmState(ctx);
            sceGxmSetVertexProgram(ctx, bg_vp);
            sceGxmSetFragmentProgram(ctx, bg_fp);
            void *fub = NULL;
            if (sceGxmReserveFragmentDefaultUniformBuffer(ctx, &fub) == 0 && fub) {
                float z4[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
                if (u_bg_ac) sceGxmSetUniformDataF(fub, u_bg_ac, 0, 4, z4);
                if (u_bg_ln) sceGxmSetUniformDataF(fub, u_bg_ln, 0, 4, z4);
            }
            sceGxmSetVertexStream(ctx, 0, bg_vtx_ptr);
            sceGxmDraw(ctx, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, g_ov.ibuf_mem.ptr, 6);
            g_ov.cfg.splash_end_frame(true, g_ov.cfg.user_data);
        }
        sceGxmFinish(ctx);
    }

    if (ath >= 0) {
        ast.stop = 1;
        SceUInt timeout = 500000u;
        sceKernelWaitThreadEnd(ath, NULL, &timeout);
        sceKernelDeleteThread(ath);
    }

    if (wd_fp)    sceGxmShaderPatcherReleaseFragmentProgram(patcher, wd_fp);
    if (wd_vp)    sceGxmShaderPatcherReleaseVertexProgram(patcher, wd_vp);
    if (bg_fp)    sceGxmShaderPatcherReleaseFragmentProgram(patcher, bg_fp);
    if (bg_vp)    sceGxmShaderPatcherReleaseVertexProgram(patcher, bg_vp);
    if (wd_fs_id) sceGxmShaderPatcherUnregisterProgram(patcher, wd_fs_id);
    if (wd_vs_id) sceGxmShaderPatcherUnregisterProgram(patcher, wd_vs_id);
    if (bg_fs_id) sceGxmShaderPatcherUnregisterProgram(patcher, bg_fs_id);
    if (bg_vs_id) sceGxmShaderPatcherUnregisterProgram(patcher, bg_vs_id);
    free(bg_vs_gxp);
    free(bg_fs_gxp);
    free(wd_vs_gxp);
    free(wd_fs_gxp);
    gpuFree(&logo_mem);
    gpuFree(&geom_mem);
}

/* --- Telemetry & Input Update --- */

static void updateTelemetry(void) {
    uint64_t now = sceKernelGetProcessTimeWide();
    g_ov.frame_counter++;
    if (g_ov.last_us == 0u) {
        g_ov.boot_us     = now;
        g_ov.last_us     = now;
        g_ov.stat_ts_us  = now;
        g_ov.fps         = 60.0f;
        g_ov.fps_min     = 60.0f;
        g_ov.fps_max     = 60.0f;
        g_ov.win_fps_min = 999.0f;
        g_ov.ms_avg      = 16.6f;
        g_ov.ms_max      = 16.6f;
        for (int i = 0; i < GXM_OV_HIST_N; ++i) g_ov.ft_hist[i] = 16.66f;
        return;
    }

    if (g_ov.cfg.get_stats) {
        g_ov.cfg.get_stats(&g_ov.host_stats, g_ov.cfg.user_data);
    }

    float dt_ms = (float)(now - g_ov.last_us) * 0.001f;
    if (dt_ms < 0.1f)   dt_ms = 0.1f;
    if (dt_ms > 200.0f) dt_ms = 200.0f;
    g_ov.last_us = now;

    float inst_fps = 1000.0f / dt_ms;
    if (inst_fps < g_ov.win_fps_min) g_ov.win_fps_min = inst_fps;
    if (inst_fps > g_ov.win_fps_max) g_ov.win_fps_max = inst_fps;
    g_ov.ft_hist[g_ov.ft_pos] = dt_ms;
    g_ov.ft_pos = (g_ov.ft_pos + 1) % GXM_OV_HIST_N;
    if (dt_ms > g_ov.ms_win_max) g_ov.ms_win_max = dt_ms;
    g_ov.stat_frames++;

    uint64_t win_us = now - g_ov.stat_ts_us;
    if (win_us >= 500000ULL) {
        g_ov.fps    = (float)g_ov.stat_frames * 1e6f / (float)win_us;
        g_ov.ms_avg = g_ov.stat_frames ? ((float)win_us * 1e-3f / (float)g_ov.stat_frames) : 16.6f;
        g_ov.ms_max = g_ov.ms_win_max;
        if (g_ov.win_fps_min < 998.0f) g_ov.fps_min = g_ov.win_fps_min;
        if (g_ov.win_fps_max > 0.1f)   g_ov.fps_max = (g_ov.win_fps_max < 99.0f) ? g_ov.win_fps_max : 99.0f;
        if ((++g_ov.fps_hist_tick & 1u) == 0u) {
            int fi = clampi((int)(g_ov.fps + 0.5f), 0, 255);
            g_ov.fps_hist[g_ov.fps_hist_n % 30u] = (uint8_t)fi;
            g_ov.fps_hist_n++;
        }
        g_ov.ms_win_max  = 0.0f;
        g_ov.win_fps_min = 999.0f;
        g_ov.win_fps_max = 0.0f;
        g_ov.stat_frames = 0u;
        g_ov.stat_ts_us  = now;

        if (g_ov.set.hud_mode == 0 && !g_ov.menu_open && !g_ov.set.live_log) {
            g_ov.has_sysinfo = false;
            return;
        }

        SceKernelSystemInfo si;
        memset(&si, 0, sizeof(si));
        si.size = sizeof(si);
        if (sceKernelGetSystemInfo(&si) == 0) {
            if (g_ov.has_sysinfo) {
                for (int c = 0; c < 4; ++c) {
                    SceUInt64 cur = si.cpuInfo[c].idleClock;
                    SceUInt64 d   = (cur >= g_ov.prev_idle[c]) ? (cur - g_ov.prev_idle[c]) : 0ULL;
                    g_ov.cpu_pct[c]   = (1.0f - clamp01((float)d / (float)win_us)) * 100.0f;
                    g_ov.prev_idle[c] = cur;
                }
            } else {
                for (int c = 0; c < 4; ++c) g_ov.prev_idle[c] = si.cpuInfo[c].idleClock;
                g_ov.has_sysinfo = true;
            }
        }

        g_ov.arm_mhz     = scePowerGetArmClockFrequency();
        g_ov.gpu_mhz     = scePowerGetGpuClockFrequency();
        g_ov.bus_mhz     = scePowerGetBusClockFrequency();
        int pct          = scePowerGetBatteryLifePercent();
        if (pct >= 0 && pct <= 100) g_ov.bat_pct = pct;
        g_ov.bat_temp    = scePowerGetBatteryTemp() / 100;
        g_ov.bat_chg     = scePowerIsBatteryCharging();
        g_ov.bat_volt_mv = scePowerGetBatteryVolt();
        g_ov.bat_rem_mah = scePowerGetBatteryRemainCapacity();
        g_ov.bat_min     = scePowerGetBatteryLifeTime();
        if (!g_ov.bat_chg && g_ov.bat_min > 0 && g_ov.bat_rem_mah > 0 && g_ov.bat_volt_mv > 0) {
            float ma = ((float)g_ov.bat_rem_mah * 60.0f) / (float)g_ov.bat_min;
            float w  = ((float)g_ov.bat_volt_mv * ma) * 1e-6f;
            g_ov.bat_watts = (w > 9.9f) ? 9.9f : w;
        } else {
            g_ov.bat_watts = -1.0f;
        }

        /* Periodic crash-safe live log heartbeat every 2 seconds (Core 3 async flush) */
        if (g_ov.set.live_log && (g_ov.fps_hist_tick & 3u) == 0u) {
            if (g_ov.boot_us == 0ULL) g_ov.boot_us = now;
            uint32_t up_s = (uint32_t)((now - g_ov.boot_us) / 1000000ULL);
            float cavg = (g_ov.cpu_pct[0] + g_ov.cpu_pct[1] + g_ov.cpu_pct[2] + g_ov.cpu_pct[3]) * 0.25f;
            float cpk  = g_ov.cpu_pct[0];
            for (int c = 1; c < 4; ++c) if (g_ov.cpu_pct[c] > cpk) cpk = g_ov.cpu_pct[c];
            char line[192];
            int n = snprintf(line, sizeof(line),
                             "T=%us FPS=%.1f (%.0f..%.0f) ms=%.1f CPU=%.0f/%.0f [%.0f %.0f %.0f %.0f] V=%.0fM R=%.0fM d=%u s=%u\n",
                             (unsigned)up_s, g_ov.fps, g_ov.fps_min, g_ov.fps_max, g_ov.ms_avg,
                             cavg, cpk, g_ov.cpu_pct[0], g_ov.cpu_pct[1], g_ov.cpu_pct[2], g_ov.cpu_pct[3],
                             g_ov.host_stats.vram_used_mb, g_ov.host_stats.ram_used_mb,
                             (unsigned)g_ov.host_stats.frame_draws, (unsigned)g_ov.host_stats.frame_scenes);
            if (n > 0) liveLogEnqueue(line, (size_t)n);
        }
    }
}

/* --- Menu Navigation --- */

static inline bool goptHasAutoSection(void) {
    return (g_ov.n_opts > 0 && g_ov.opts[0].kind != GXM_OV_SECTION);
}

static int tabRowCount(int tab) {
    if (tab == 0) return g_ov.n_cheats;
    if (tab == 1) return PERF_COUNT;
    if (tab == 2) return GOPT_BUILTIN_COUNT + (goptHasAutoSection() ? 1 : 0) + g_ov.n_opts;
    return TOOL_COUNT;
}

static bool isSectionRow(int tab, int row) {
    if (tab == 0 && row >= 0 && row < g_ov.n_cheats) return g_ov.cheats[row].kind == GXM_OV_SECTION;
    if (tab == 2) {
        if (row == GOPT_SEC_DISPLAY || row == GOPT_SEC_SYSTEM) return true;
        int auto_sec = goptHasAutoSection() ? 1 : 0;
        if (auto_sec && row == GOPT_BUILTIN_COUNT) return true;
        int cidx = row - GOPT_BUILTIN_COUNT - auto_sec;
        if (cidx >= 0 && cidx < g_ov.n_opts) return g_ov.opts[cidx].kind == GXM_OV_SECTION;
    }
    return false;
}

static int snapSelectable(int tab, int cur, int dir) {
    int count = tabRowCount(tab);
    if (count <= 0) return 0;
    cur = clampi(cur, 0, count - 1);
    int step = (dir < 0) ? -1 : 1;
    for (int tries = 0; tries < count; ++tries) {
        if (!isSectionRow(tab, cur)) return cur;
        cur = (cur + step + count) % count;
    }
    return cur;
}

static void showCheatToast(const GxmOvItem *it) {
    if (!it || it->kind == GXM_OV_SECTION) return;
    char msg[128];
    if (it->kind == GXM_OV_BOOL && it->bool_val) {
        snprintf(msg, sizeof(msg), "%s: %s", it->label, *it->bool_val ? "ON" : "OFF");
    } else if (it->kind == GXM_OV_INT && it->int_val) {
        int v = *it->int_val;
        if (it->enum_labels && v >= it->min_v && v <= it->max_v) {
            snprintf(msg, sizeof(msg), "%s: %s", it->label, it->enum_labels[v - it->min_v]);
        } else {
            snprintf(msg, sizeof(msg), "%s: %d", it->label, v);
        }
    } else {
        snprintf(msg, sizeof(msg), "%s: Activated", it->label);
    }
    vrenGxmOverlaySetToast(msg);
}

static void adjustRegisteredItem(GxmOvItem *it, int dir, bool trigger) {
    if (!it || it->kind == GXM_OV_SECTION) return;
    if (it->kind == GXM_OV_BOOL && it->bool_val) {
        *it->bool_val = !(*it->bool_val);
        if (it->cb) it->cb(it->user);
    } else if (it->kind == GXM_OV_INT && it->int_val) {
        int step = (it->step > 0) ? it->step : 1;
        int d    = (dir != 0) ? dir : 1;
        int nv   = *it->int_val + d * step;
        if (nv > it->max_v) nv = it->min_v;
        if (nv < it->min_v) nv = it->max_v;
        *it->int_val = nv;
        if (it->cb) it->cb(it->user);
    } else if (it->kind == GXM_OV_ACTION && trigger) {
        if (it->cb) it->cb(it->user);
    }
}

static void handleMenuInput(void) {
    SceCtrlData pad;
    memset(&pad, 0, sizeof(pad));
    sceCtrlPeekBufferPositive(0, &pad, 1);
    uint32_t btns    = pad.buttons;
    uint32_t pressed = btns & ~g_ov.prev_btns;
    g_ov.prev_btns   = btns;

    if (g_ov.grace_frames > 0) g_ov.grace_frames--;
    if (g_ov.toast_frames > 0) g_ov.toast_frames--;

    const uint32_t combo_mask = SCE_CTRL_LTRIGGER | SCE_CTRL_RTRIGGER | SCE_CTRL_SELECT;
    bool combo_now = (btns & combo_mask) == combo_mask;
    if (combo_now && !g_ov.combo_prev) {
        g_ov.menu_open   = !g_ov.menu_open;
        g_ov.reset_modal = false;
        if (g_ov.menu_open) {
            g_ov.cursor[g_ov.tab] = snapSelectable(g_ov.tab, g_ov.cursor[g_ov.tab], 1);
        } else {
            saveIni();
            g_ov.grace_frames = 10;
        }
    }
    g_ov.combo_prev = combo_now;
    if (!g_ov.menu_open) return;

    if (g_ov.reset_modal) {
        if (pressed & (SCE_CTRL_LEFT | SCE_CTRL_RIGHT)) g_ov.reset_sel ^= 1;
        if (pressed & SCE_CTRL_CIRCLE) g_ov.reset_modal = false;
        if (pressed & SCE_CTRL_CROSS) {
            if (g_ov.reset_sel == 1) resetDefaults();
            g_ov.reset_modal = false;
        }
        return;
    }

    if (pressed & SCE_CTRL_CIRCLE) {
        g_ov.menu_open    = false;
        g_ov.grace_frames = 10;
        saveIni();
        return;
    }
    if (pressed & SCE_CTRL_TRIANGLE) {
        g_ov.reset_modal = true;
        g_ov.reset_sel   = 0;
        return;
    }
    if (pressed & SCE_CTRL_LTRIGGER) {
        g_ov.tab = (g_ov.tab + GXM_OV_NUM_TABS - 1) % GXM_OV_NUM_TABS;
        g_ov.cursor[g_ov.tab] = snapSelectable(g_ov.tab, g_ov.cursor[g_ov.tab], 1);
        return;
    }
    if (pressed & SCE_CTRL_RTRIGGER) {
        g_ov.tab = (g_ov.tab + 1) % GXM_OV_NUM_TABS;
        g_ov.cursor[g_ov.tab] = snapSelectable(g_ov.tab, g_ov.cursor[g_ov.tab], 1);
        return;
    }

    int count = tabRowCount(g_ov.tab);
    if (count <= 0) return;

    int cur = snapSelectable(g_ov.tab, g_ov.cursor[g_ov.tab], 1);
    if (pressed & SCE_CTRL_DOWN) {
        cur = snapSelectable(g_ov.tab, (cur + 1) % count, 1);
    } else if (pressed & SCE_CTRL_UP) {
        cur = snapSelectable(g_ov.tab, (cur + count - 1) % count, -1);
    }
    g_ov.cursor[g_ov.tab] = cur;

    int dir = (pressed & SCE_CTRL_RIGHT) ? 1 : ((pressed & SCE_CTRL_LEFT) ? -1 : 0);
    bool ok = (pressed & SCE_CTRL_CROSS) != 0u;
    if (!dir && !ok) return;

    if (g_ov.tab == 0) {
        if (cur >= 0 && cur < g_ov.n_cheats) {
            uint32_t seq_before = g_ov.toast_seq;
            adjustRegisteredItem(&g_ov.cheats[cur], dir, ok);
            if (g_ov.toast_seq == seq_before &&
                (g_ov.cheats[cur].kind != GXM_OV_ACTION || ok)) {
                showCheatToast(&g_ov.cheats[cur]);
            }
        }
    } else if (g_ov.tab == 1) {
        int d = dir ? dir : 1;
        switch (cur) {
            case PERF_HUD_MODE:   g_ov.set.hud_mode       = (g_ov.set.hud_mode + d + 5) % 5; saveIni(); break;
            case PERF_HUD_CORNER: g_ov.set.hud_pos        = (g_ov.set.hud_pos  + d + 4) % 4; saveIni(); break;
            case PERF_SHOW_GRAPH: g_ov.set.hud_show_graph ^= 1; saveIni(); break;
            case PERF_SHOW_CPU:   g_ov.set.hud_show_cpu   ^= 1; saveIni(); break;
            case PERF_SHOW_GPU:   g_ov.set.hud_show_gpu   ^= 1; saveIni(); break;
            case PERF_SHOW_MEM:   g_ov.set.hud_show_mem   ^= 1; saveIni(); break;
            case PERF_TOUCH_SHOT: g_ov.set.touch_shot     ^= 1; saveIni(); break;
            case PERF_TAKE_SHOT:
                if (ok) {
                    g_ov.shot_delay   = 2;
                    g_ov.menu_open    = false;
                    g_ov.grace_frames = 10;
                }
                break;
            case PERF_UI_THEME:
                g_ov.set.ui_theme = (g_ov.set.ui_theme + d + GXM_OV_THEME_COUNT) % GXM_OV_THEME_COUNT;
                saveIni();
                break;
            case PERF_RESET_MINMAX:
                g_ov.fps_min = g_ov.fps; g_ov.fps_max = g_ov.fps; g_ov.ms_max = g_ov.ms_avg;
                vrenGxmOverlaySetToast("Min/Max FPS reset");
                break;
            default: break;
        }
    } else if (g_ov.tab == 2) {
        int d = dir ? dir : 1;
        if (cur == GOPT_VSYNC) {
            g_ov.set.vsync_mode = (g_ov.set.vsync_mode + d + 4) % 4;
            applyVsync(g_ov.set.vsync_mode);
            saveIni();
        } else if (cur == GOPT_CLOCKS) {
            g_ov.set.clock_preset = (g_ov.set.clock_preset + d + 3) % 3;
            applyClocks(g_ov.set.clock_preset);
            saveIni();
        } else if (cur == GOPT_SPLASH) {
            g_ov.set.splash_on ^= 1;
            saveIni();
        } else if (cur == GOPT_SPLASH_SOUND) {
            g_ov.set.splash_sfx ^= 1;
            saveIni();
        } else {
            int auto_sec = goptHasAutoSection() ? 1 : 0;
            int cidx = cur - GOPT_BUILTIN_COUNT - auto_sec;
            if (cidx >= 0 && cidx < g_ov.n_opts) {
                adjustRegisteredItem(&g_ov.opts[cidx], dir, ok);
            }
        }
    } else if (g_ov.tab == 3) {
        if (cur == TOOL_SAVE_LOG) {
            g_ov.set.live_log ^= 1;
            if (g_ov.set.live_log) {
                if (liveLogStart()) {
                    saveIni();
                    const char *tid = g_ov.title_id[0] ? g_ov.title_id : "APP";
                    char msg[128];
                    snprintf(msg, sizeof(msg), "Live logs ON -> logs/%s_logs.txt", tid);
                    vrenGxmOverlaySetToast(msg);
                } else {
                    g_ov.set.live_log = 0;
                    vrenGxmOverlaySetToast("Failed to save logs");
                }
            } else {
                saveIni();
                liveLogStop();
                vrenGxmOverlaySetToast("Live logs OFF");
            }
        } else if (ok && cur == TOOL_TAKE_SHOT) {
            g_ov.shot_delay   = 2;
            g_ov.menu_open    = false;
            g_ov.grace_frames = 10;
        } else if (ok && cur == TOOL_RESET_MINMAX) {
            g_ov.fps_min = g_ov.fps; g_ov.fps_max = g_ov.fps; g_ov.ms_max = g_ov.ms_avg;
            vrenGxmOverlaySetToast("Min/Max FPS reset");
        }
    }
}

/* --- Performance HUD Rendering (Matches VitaRender Official Layout) --- */

static void drawFpsOnlyHud(void) {
    char num[16];
    snprintf(num, sizeof(num), "%.0f", g_ov.fps);
    const float sc = 1.0f;
    float lbl_w = measureText(sc, "FPS ");
    float num_w = measureText(sc, "888");
    float bw = lbl_w + num_w + 18.0f;
    float bh = 24.0f;
    float x = (g_ov.set.hud_pos == 1 || g_ov.set.hud_pos == 3) ? (GXM_OV_SCREEN_W - bw - 8.0f) : 8.0f;
    float y = (g_ov.set.hud_pos == 2 || g_ov.set.hud_pos == 3) ? (GXM_OV_SCREEN_H - bh - 8.0f) : 8.0f;
    float fr = (g_ov.fps >= 55.0f) ? 0.35f : 1.00f;
    float fg = (g_ov.fps >= 55.0f) ? 0.96f : ((g_ov.fps >= 30.0f) ? 0.85f : 0.35f);
    float fb = (g_ov.fps >= 55.0f) ? 0.48f : ((g_ov.fps >= 30.0f) ? 0.25f : 0.35f);
    drawRect(x, y, bw, bh, 0.02f, 0.02f, 0.03f, 0.84f);
    g_ov.hud_rect_valid = true;
    g_ov.hud_x = x; g_ov.hud_y = y; g_ov.hud_w = bw; g_ov.hud_h = bh;
    float cx = drawSeg(x + 9.0f, y + 2.0f, sc, 0.94f, 0.96f, 0.99f, "FPS ");
    (void)drawSlotRight(cx, y + 2.0f, sc, num_w, fr, fg, fb, num);
}

static void drawCompactHud(bool is_plus) {
    const float sc      = 0.90f;
    const float barh    = 24.0f;
    const float ty      = 3.0f;
    const float spark_w = 72.0f;

    float c_avg = (g_ov.cpu_pct[0] + g_ov.cpu_pct[1] + g_ov.cpu_pct[2] + g_ov.cpu_pct[3]) * 0.25f;
    float c_pk  = g_ov.cpu_pct[0];
    for (int i = 1; i < 4; ++i) if (g_ov.cpu_pct[i] > c_pk) c_pk = g_ov.cpu_pct[i];

    float vram_used = g_ov.host_stats.vram_used_mb;
    float vram_tot  = (float)(g_ov.host_stats.sys_vram_tot_mb ? g_ov.host_stats.sys_vram_tot_mb : 128u);
    float ram_used  = g_ov.host_stats.ram_used_mb;
    float ram_tot   = (float)(g_ov.host_stats.sys_ram_tot_mb  ? g_ov.host_stats.sys_ram_tot_mb  : 365u);

    const float w_vren = measureText(sc, "VREN");
    const float w_fps  = measureText(sc, "FPS");
    const float w_3d   = measureText(sc, "888");
    const float w_dn   = measureText(sc, VREN_CH_DOWN);
    const float w_up   = measureText(sc, VREN_CH_UP);
    const float w_slup = measureText(sc, "/" VREN_CH_UP);
    const float w_pct  = measureText(sc, "100%");
    const float w_mhz  = measureText(sc, "444MHz");
    const float w_tmp  = measureText(sc, "88" VREN_CH_DEG "C");
    const float w_cpu  = measureText(sc, "CPU");
    const float w_gpu  = measureText(sc, "GPU");
    const float w_vram = measureText(sc, "VRAM");
    const float w_ram  = measureText(sc, "RAM");
    const float w_sl   = measureText(sc, "/");
    const float w_3dm  = measureText(sc, "888M");

    float row1_w = 8.0f + w_vren + 10.0f
                 + w_fps + 3.0f + w_3d + 5.0f + w_dn + w_3d + 2.0f + w_up + w_3d;
    if (g_ov.set.hud_show_graph) row1_w += 10.0f + spark_w + 18.0f;
    if (g_ov.set.hud_show_cpu)   row1_w += 10.0f + w_cpu + 4.0f + w_pct + w_slup + w_pct + 5.0f + w_mhz;
    if (g_ov.set.hud_show_gpu)   row1_w += 10.0f + w_gpu + 4.0f + w_mhz + 5.0f + w_tmp;
    if (g_ov.set.hud_show_mem)   row1_w += 10.0f + w_vram + 4.0f + w_3d + w_sl + w_3dm
                                         + 10.0f + w_ram  + 4.0f + w_3d + w_sl + w_3dm;
    row1_w += 8.0f;

    const float w_cores = measureText(sc, "CORES");
    const float w_cn    = measureText(sc, "C0");
    const float w_bat   = measureText(sc, "BAT");
    const float w_bpct  = measureText(sc, "100%+");
    const float w_watt  = measureText(sc, "8.8W");
    const float w_volt  = measureText(sc, "4.20V");
    const float w_time  = measureText(sc, "9h59m");
    const float w_res   = measureText(sc, "RES");
    const float w_resv  = measureText(sc, "1280x720");
    float row2_w = 8.0f + w_cores + 8.0f + 4.0f * (w_cn + 2.0f + w_pct + 8.0f)
                 + 10.0f + w_bat + 5.0f + w_bpct + 8.0f + w_watt + 8.0f + w_volt + 8.0f + w_time
                 + 10.0f + w_res + 5.0f + w_resv + 8.0f;

    int num_rows  = is_plus ? 2 : 1;
    float total_w = (is_plus && row2_w > row1_w) ? row2_w : row1_w;
    if (total_w > GXM_OV_SCREEN_W - 12.0f) total_w = GXM_OV_SCREEN_W - 12.0f;
    float total_h = (float)num_rows * barh + (float)(num_rows - 1);

    float x0 = (g_ov.set.hud_pos == 1 || g_ov.set.hud_pos == 3) ? (GXM_OV_SCREEN_W - total_w - 6.0f) : 6.0f;
    float y0 = (g_ov.set.hud_pos == 2 || g_ov.set.hud_pos == 3) ? (GXM_OV_SCREEN_H - total_h - 6.0f) : 6.0f;

    drawRect(x0, y0, total_w, total_h, 0.02f, 0.02f, 0.03f, 0.88f);
    g_ov.hud_rect_valid = true;
    g_ov.hud_x = x0; g_ov.hud_y = y0; g_ov.hud_w = total_w; g_ov.hud_h = total_h;

    char buf[24];
    float cx = x0 + 8.0f;
    cx = drawSeg(cx, y0 + ty, sc, 0.98f, 0.36f, 0.45f, "VREN");
    cx = drawDiv(cx, y0, barh);

    float fr = (g_ov.fps >= 55.0f) ? 0.96f : 1.00f;
    float fg = (g_ov.fps >= 55.0f) ? 0.97f : ((g_ov.fps >= 30.0f) ? 0.85f : 0.38f);
    float fb = (g_ov.fps >= 55.0f) ? 0.98f : ((g_ov.fps >= 30.0f) ? 0.32f : 0.38f);
    cx = drawSeg(cx, y0 + ty, sc, 0.96f, 0.97f, 0.99f, "FPS") + 3.0f;
    snprintf(buf, sizeof(buf), "%.0f", g_ov.fps);
    cx = drawSlotRight(cx, y0 + ty, sc, w_3d, fr, fg, fb, buf) + 5.0f;
    cx = drawSeg(cx, y0 + ty, sc, 0.72f, 0.76f, 0.82f, VREN_CH_DOWN);
    snprintf(buf, sizeof(buf), "%.0f", g_ov.fps_min);
    cx = drawSlotRight(cx, y0 + ty, sc, w_3d, 0.82f, 0.85f, 0.90f, buf) + 2.0f;
    cx = drawSeg(cx, y0 + ty, sc, 0.72f, 0.76f, 0.82f, VREN_CH_UP);
    snprintf(buf, sizeof(buf), "%.0f", g_ov.fps_max);
    cx = drawSlotRight(cx, y0 + ty, sc, w_3d, 0.82f, 0.85f, 0.90f, buf);

    if (g_ov.set.hud_show_graph) {
        cx = drawDiv(cx, y0, barh);
        float gx = cx, gy = y0 + 3.0f, gh = barh - 6.0f;
        drawRect(gx, gy, spark_w, gh, 0.04f, 0.06f, 0.05f, 0.70f);
        float px_prev = gx, py_prev = gy + gh * 0.25f;
        for (int i = 0; i < GXM_OV_HIST_N; ++i) {
            float m = g_ov.ft_hist[(g_ov.ft_pos + i) % GXM_OV_HIST_N];
            float f = (m > 0.1f) ? (1000.0f / m) : 60.0f;
            float norm = clamp01(f / 65.0f);
            float px = gx + ((float)i / (float)(GXM_OV_HIST_N - 1)) * spark_w;
            float py = gy + gh - norm * (gh - 2.0f) - 1.0f;
            if (i > 0) {
                float lr = (f >= 50.0f) ? 0.22f : 0.96f;
                float lg = (f >= 50.0f) ? 0.88f : ((f >= 30.0f) ? 0.78f : 0.24f);
                float lb = (f >= 50.0f) ? 0.36f : ((f >= 30.0f) ? 0.20f : 0.26f);
                drawLine(px_prev, py_prev, px, py, 1.5f, lr, lg, lb, 0.95f);
            }
            px_prev = px; py_prev = py;
        }
        drawText(gx + spark_w + 2.0f, y0 + 1.0f,  0.62f, 0.30f, 0.90f, 0.42f, 0.95f, "60");
        drawText(gx + spark_w + 2.0f, y0 + 11.0f, 0.62f, 0.30f, 0.90f, 0.42f, 0.75f, "0");
        cx = gx + spark_w + 18.0f;
    }

    if (g_ov.set.hud_show_cpu) {
        cx = drawDiv(cx, y0, barh);
        cx = drawSeg(cx, y0 + ty, sc, 0.98f, 0.86f, 0.28f, "CPU") + 4.0f;
        snprintf(buf, sizeof(buf), "%.0f%%", c_avg);
        cx = drawSlotRight(cx, y0 + ty, sc, w_pct, 0.94f, 0.95f, 0.98f, buf);
        cx = drawSeg(cx, y0 + ty, sc, 0.72f, 0.76f, 0.82f, "/" VREN_CH_UP);
        snprintf(buf, sizeof(buf), "%.0f%%", c_pk);
        cx = drawSlotRight(cx, y0 + ty, sc, w_pct, 0.94f, 0.95f, 0.98f, buf) + 5.0f;
        snprintf(buf, sizeof(buf), "%dMHz", g_ov.arm_mhz);
        cx = drawSlotRight(cx, y0 + ty, sc, w_mhz, 0.82f, 0.86f, 0.92f, buf);
    }
    if (g_ov.set.hud_show_gpu) {
        cx = drawDiv(cx, y0, barh);
        cx = drawSeg(cx, y0 + ty, sc, 0.30f, 0.90f, 0.44f, "GPU") + 4.0f;
        snprintf(buf, sizeof(buf), "%dMHz", g_ov.gpu_mhz);
        cx = drawSlotRight(cx, y0 + ty, sc, w_mhz, 0.94f, 0.95f, 0.98f, buf) + 5.0f;
        snprintf(buf, sizeof(buf), "%d" VREN_CH_DEG "C", g_ov.bat_temp);
        cx = drawSlotRight(cx, y0 + ty, sc, w_tmp, 0.88f, 0.90f, 0.94f, buf);
    }
    if (g_ov.set.hud_show_mem) {
        cx = drawDiv(cx, y0, barh);
        cx = drawSeg(cx, y0 + ty, sc, 0.98f, 0.36f, 0.42f, "VRAM") + 4.0f;
        snprintf(buf, sizeof(buf), "%.0f", vram_used);
        cx = drawSlotRight(cx, y0 + ty, sc, w_3d, 0.94f, 0.95f, 0.98f, buf);
        cx = drawSeg(cx, y0 + ty, sc, 0.65f, 0.70f, 0.76f, "/");
        snprintf(buf, sizeof(buf), "%.0fM", vram_tot);
        cx = drawSlotRight(cx, y0 + ty, sc, w_3dm, 0.82f, 0.86f, 0.92f, buf);

        cx = drawDiv(cx, y0, barh);
        cx = drawSeg(cx, y0 + ty, sc, 0.78f, 0.46f, 0.98f, "RAM") + 4.0f;
        snprintf(buf, sizeof(buf), "%.0f", ram_used);
        cx = drawSlotRight(cx, y0 + ty, sc, w_3d, 0.94f, 0.95f, 0.98f, buf);
        cx = drawSeg(cx, y0 + ty, sc, 0.65f, 0.70f, 0.76f, "/");
        snprintf(buf, sizeof(buf), "%.0fM", ram_tot);
        (void)drawSlotRight(cx, y0 + ty, sc, w_3dm, 0.82f, 0.86f, 0.92f, buf);
    }

    if (is_plus) {
        float y1 = y0 + barh + 1.0f;
        drawRect(x0 + 6.0f, y0 + barh, total_w - 12.0f, 1.0f, 1.0f, 1.0f, 1.0f, 0.14f);

        float rx = x0 + 8.0f;
        rx = drawSeg(rx, y1 + ty, sc, 0.98f, 0.86f, 0.28f, "CORES") + 8.0f;
        static const char *const k_cnames[4] = { "C0", "C1", "C2", "C3" };
        for (int c = 0; c < 4; ++c) {
            float cr, cg, cb;
            coreLoadColor(g_ov.cpu_pct[c], &cr, &cg, &cb);
            rx = drawSeg(rx, y1 + ty, sc, 0.68f, 0.74f, 0.84f, k_cnames[c]) + 2.0f;
            snprintf(buf, sizeof(buf), "%.0f%%", g_ov.cpu_pct[c]);
            rx = drawSlotRight(rx, y1 + ty, sc, w_pct, cr, cg, cb, buf) + 8.0f;
        }

        rx = drawDiv(rx, y1, barh);
        rx = drawSeg(rx, y1 + ty, sc, 0.30f, 0.90f, 0.88f, "BAT") + 5.0f;

        float br = (g_ov.bat_pct <= 20) ? 1.00f : ((g_ov.bat_pct <= 40) ? 1.00f : 0.36f);
        float bg = (g_ov.bat_pct <= 20) ? 0.34f : ((g_ov.bat_pct <= 40) ? 0.84f : 0.95f);
        float bb = (g_ov.bat_pct <= 20) ? 0.34f : ((g_ov.bat_pct <= 40) ? 0.26f : 0.54f);
        snprintf(buf, sizeof(buf), "%d%%%s", g_ov.bat_pct, g_ov.bat_chg ? "+" : "");
        rx = drawSlotRight(rx, y1 + ty, sc, w_bpct, br, bg, bb, buf) + 8.0f;

        if (g_ov.bat_chg) {
            rx = drawSlotRight(rx, y1 + ty, sc, w_watt, 0.36f, 0.95f, 0.65f, "CHG") + 8.0f;
        } else if (g_ov.bat_watts > 0.0f) {
            float wr = (g_ov.bat_watts >= 2.8f) ? 1.00f : 0.94f;
            float wg = (g_ov.bat_watts >= 2.8f) ? 0.62f : 0.95f;
            float wb = (g_ov.bat_watts >= 2.8f) ? 0.30f : 0.98f;
            snprintf(buf, sizeof(buf), "%.1fW", g_ov.bat_watts);
            rx = drawSlotRight(rx, y1 + ty, sc, w_watt, wr, wg, wb, buf) + 8.0f;
        } else {
            rx = drawSlotRight(rx, y1 + ty, sc, w_watt, 0.62f, 0.68f, 0.76f, "--.-W") + 8.0f;
        }

        if (g_ov.bat_volt_mv > 0) {
            snprintf(buf, sizeof(buf), "%.2fV", (float)g_ov.bat_volt_mv * 0.001f);
            rx = drawSlotRight(rx, y1 + ty, sc, w_volt, 0.82f, 0.86f, 0.92f, buf) + 8.0f;
        } else {
            rx = drawSlotRight(rx, y1 + ty, sc, w_volt, 0.62f, 0.68f, 0.76f, "-.--V") + 8.0f;
        }

        if (g_ov.bat_chg) {
            rx = drawSlotRight(rx, y1 + ty, sc, w_time, 0.36f, 0.95f, 0.65f, "AC");
        } else if (g_ov.bat_min > 0 && g_ov.bat_min < 6000) {
            snprintf(buf, sizeof(buf), "%dh%02dm", g_ov.bat_min / 60, g_ov.bat_min % 60);
            rx = drawSlotRight(rx, y1 + ty, sc, w_time, 0.78f, 0.84f, 0.92f, buf);
        } else {
            rx = drawSlotRight(rx, y1 + ty, sc, w_time, 0.62f, 0.68f, 0.76f, "--h--m");
        }

        rx = drawDiv(rx, y1, barh);
        rx = drawSeg(rx, y1 + ty, sc, 0.42f, 0.82f, 1.00f, "RES") + 5.0f;
        snprintf(buf, sizeof(buf), "%ux%u", g_ov.fb_w, g_ov.fb_h);
        (void)drawSlotRight(rx, y1 + ty, sc, w_resv, 0.94f, 0.96f, 0.99f, buf);
    }
}

static void drawFullHud(void) {
    const float pw = 374.0f, ph = 248.0f;
    float x = (g_ov.set.hud_pos == 1 || g_ov.set.hud_pos == 3) ? (GXM_OV_SCREEN_W - pw - 10.0f) : 10.0f;
    float y = (g_ov.set.hud_pos == 2 || g_ov.set.hud_pos == 3) ? (GXM_OV_SCREEN_H - ph - 10.0f) : 10.0f;

    float tr, tg, tb;
    themeRgb(&tr, &tg, &tb);

    drawRect(x, y, pw, ph, 0.03f, 0.04f, 0.07f, 0.88f);
    drawRect(x, y, pw, 2.0f, tr, tg, tb, 0.96f);
    g_ov.hud_rect_valid = true;
    g_ov.hud_x = x; g_ov.hud_y = y; g_ov.hud_w = pw; g_ov.hud_h = ph;

    float cy = y + 8.0f;
    const float sc = 0.88f;
    const float lh = 17.5f;
    char line[128];

    float vw_vita = measureText(sc, "Vita");
    drawText(x + 10.0f, cy, sc, tr, tg, tb, 1.0f, "Vita");
    snprintf(line, sizeof(line), "Render Telemetry   [%s]", g_ov.title_id);
    drawText(x + 10.0f + vw_vita, cy, sc, 0.94f, 0.96f, 1.00f, 1.0f, line);
    cy += lh + 2.0f;
    drawRect(x + 10.0f, cy - 2.0f, pw - 20.0f, 1.0f, 1.0f, 1.0f, 1.0f, 0.14f);

    float fr = (g_ov.fps >= 55.0f) ? 0.32f : 1.00f;
    float fg = (g_ov.fps >= 55.0f) ? 0.96f : ((g_ov.fps >= 30.0f) ? 0.84f : 0.34f);
    float fb = (g_ov.fps >= 55.0f) ? 0.46f : ((g_ov.fps >= 30.0f) ? 0.24f : 0.34f);
    snprintf(line, sizeof(line), "FPS %.1f  (" VREN_CH_DOWN "%.0f " VREN_CH_UP "%.0f)   %.2f ms (max %.1f)",
             g_ov.fps, g_ov.fps_min, g_ov.fps_max, g_ov.ms_avg, g_ov.ms_max);
    drawText(x + 10.0f, cy, sc, fr, fg, fb, 1.0f, line);
    cy += lh;

    float gx = x + 10.0f, gy = cy + 2.0f, gw = pw - 20.0f, gh = 30.0f;
    drawRect(gx, gy, gw, gh, 0.06f, 0.08f, 0.13f, 0.92f);
    drawRect(gx, gy + gh * 0.5f, gw, 1.0f, 0.30f, 0.90f, 0.45f, 0.30f);
    float bw = gw / (float)GXM_OV_HIST_N;
    for (int i = 0; i < GXM_OV_HIST_N; ++i) {
        float m = g_ov.ft_hist[(g_ov.ft_pos + i) % GXM_OV_HIST_N];
        float norm = clamp01(m / 33.33f);
        float bh = norm * (gh - 2.0f);
        float br = (m <= 17.5f) ? 0.25f : 0.98f;
        float bg = (m <= 17.5f) ? 0.90f : ((m <= 33.5f) ? 0.78f : 0.26f);
        float bb = (m <= 17.5f) ? 0.52f : ((m <= 33.5f) ? 0.22f : 0.28f);
        drawRect(gx + (float)i * bw, gy + gh - bh, bw - 0.8f, bh, br, bg, bb, 0.95f);
    }
    cy += gh + 6.0f;

    snprintf(line, sizeof(line), "CPU  C0:%2.0f%%  C1:%2.0f%%  C2:%2.0f%%  C3:%2.0f%%",
             g_ov.cpu_pct[0], g_ov.cpu_pct[1], g_ov.cpu_pct[2], g_ov.cpu_pct[3]);
    drawText(x + 10.0f, cy, sc, 0.98f, 0.88f, 0.42f, 1.0f, line);
    cy += lh;

    uint32_t vt = g_ov.host_stats.sys_vram_tot_mb ? g_ov.host_stats.sys_vram_tot_mb : 128u;
    uint32_t rt = g_ov.host_stats.sys_ram_tot_mb  ? g_ov.host_stats.sys_ram_tot_mb  : 365u;
    snprintf(line, sizeof(line), "VRAM %.0f/%u MB   RAM %.0f/%u MB   Free %.0f MB",
             g_ov.host_stats.vram_used_mb, vt,
             g_ov.host_stats.ram_used_mb,  rt, g_ov.host_stats.os_free_mb);
    drawText(x + 10.0f, cy, sc, 0.85f, 0.92f, 1.00f, 1.0f, line);
    cy += lh;

    snprintf(line, sizeof(line), "Draws %u   Scenes %u   VP %u   FP %u",
             g_ov.host_stats.frame_draws, g_ov.host_stats.frame_scenes,
             g_ov.host_stats.vp_count, g_ov.host_stats.fp_count);
    drawText(x + 10.0f, cy, sc, 0.92f, 0.94f, 0.98f, 1.0f, line);
    cy += lh;

    snprintf(line, sizeof(line), "Tex %.1f MB   Buf %.1f MB   Res %ux%u",
             g_ov.host_stats.tex_mb, g_ov.host_stats.buf_mb, g_ov.fb_w, g_ov.fb_h);
    drawText(x + 10.0f, cy, sc, 0.78f, 0.84f, 0.92f, 1.0f, line);
    cy += lh;

    snprintf(line, sizeof(line), "Clocks %d/%d/%d MHz   Bat %d%%%s %d" VREN_CH_DEG "C",
             g_ov.arm_mhz, g_ov.gpu_mhz, g_ov.bus_mhz,
             g_ov.bat_pct, g_ov.bat_chg ? "+" : "", g_ov.bat_temp);
    drawText(x + 10.0f, cy, sc, 0.70f, 0.90f, 0.78f, 1.0f, line);
}

/* --- 4-Tab Interactive Menu & Reset Modal (Matches VitaRender Official Layout) --- */

static void formatRegisteredValue(const GxmOvItem *it, char *val, size_t cap, bool *is_active) {
    *is_active = false;
    val[0] = '\0';
    if (!it) return;
    if (it->kind == GXM_OV_BOOL && it->bool_val) {
        bool on = *it->bool_val;
        snprintf(val, cap, "%s", on ? "ON" : "OFF");
        *is_active = on;
    } else if (it->kind == GXM_OV_INT && it->int_val) {
        int v = *it->int_val;
        if (it->enum_labels && v >= it->min_v && v <= it->max_v) {
            snprintf(val, cap, "%s", it->enum_labels[v - it->min_v]);
            *is_active = (v != it->min_v);
        } else {
            snprintf(val, cap, "%d", v);
            *is_active = (v != 0);
        }
    } else if (it->kind == GXM_OV_ACTION) {
        snprintf(val, cap, "[Run]");
    }
}

static void getRowLabelAndValue(int tab, int row, char *lbl, size_t lcap,
                                char *val, size_t vcap, bool *is_active)
{
    lbl[0] = '\0'; val[0] = '\0'; *is_active = false;
    if (tab == 0 && row >= 0 && row < g_ov.n_cheats) {
        snprintf(lbl, lcap, "%s", g_ov.cheats[row].label);
        formatRegisteredValue(&g_ov.cheats[row], val, vcap, is_active);
        return;
    }
    if (tab == 1) {
        switch (row) {
            case PERF_HUD_MODE:
                snprintf(lbl, lcap, "Performance HUD");
                snprintf(val, vcap, "%s", k_hud_modes[g_ov.set.hud_mode]);
                *is_active = (g_ov.set.hud_mode != 0);
                break;
            case PERF_HUD_CORNER:
                snprintf(lbl, lcap, "HUD Corner");
                snprintf(val, vcap, "%s", k_hud_pos[g_ov.set.hud_pos]);
                break;
            case PERF_SHOW_GRAPH:
                snprintf(lbl, lcap, "Compact Graph");
                snprintf(val, vcap, "%s", g_ov.set.hud_show_graph ? "ON" : "OFF");
                *is_active = (g_ov.set.hud_show_graph != 0);
                break;
            case PERF_SHOW_CPU:
                snprintf(lbl, lcap, "Show CPU");
                snprintf(val, vcap, "%s", g_ov.set.hud_show_cpu ? "ON" : "OFF");
                *is_active = (g_ov.set.hud_show_cpu != 0);
                break;
            case PERF_SHOW_GPU:
                snprintf(lbl, lcap, "Show GPU");
                snprintf(val, vcap, "%s", g_ov.set.hud_show_gpu ? "ON" : "OFF");
                *is_active = (g_ov.set.hud_show_gpu != 0);
                break;
            case PERF_SHOW_MEM:
                snprintf(lbl, lcap, "Show Memory");
                snprintf(val, vcap, "%s", g_ov.set.hud_show_mem ? "ON" : "OFF");
                *is_active = (g_ov.set.hud_show_mem != 0);
                break;
            case PERF_TOUCH_SHOT:
                snprintf(lbl, lcap, "Touch HUD Screenshot");
                snprintf(val, vcap, "%s", g_ov.set.touch_shot ? "ON" : "OFF");
                *is_active = (g_ov.set.touch_shot != 0);
                break;
            case PERF_TAKE_SHOT:
                snprintf(lbl, lcap, "Take Screenshot");
                snprintf(val, vcap, "[Save]");
                break;
            case PERF_UI_THEME:
                snprintf(lbl, lcap, "UI Theme Color");
                snprintf(val, vcap, "%s", k_theme_names[g_ov.set.ui_theme]);
                *is_active = (g_ov.set.ui_theme != 0);
                break;
            case PERF_RESET_MINMAX:
                snprintf(lbl, lcap, "Reset Min/Max FPS");
                snprintf(val, vcap, "[Run]");
                break;
            default: break;
        }
        return;
    }
    if (tab == 2) {
        switch (row) {
            case GOPT_SEC_DISPLAY:
                snprintf(lbl, lcap, "Display");
                return;
            case GOPT_VSYNC:
                snprintf(lbl, lcap, "V-Sync Mode");
                snprintf(val, vcap, "%s", k_vsyncs[g_ov.set.vsync_mode]);
                *is_active = (g_ov.set.vsync_mode != 0);
                return;
            case GOPT_SEC_SYSTEM:
                snprintf(lbl, lcap, "System");
                return;
            case GOPT_CLOCKS:
                snprintf(lbl, lcap, "CPU / GPU Clocks");
                snprintf(val, vcap, "%s", k_clocks[g_ov.set.clock_preset]);
                *is_active = (g_ov.set.clock_preset != 0);
                return;
            case GOPT_SPLASH:
                snprintf(lbl, lcap, "VitaRender Intro");
                snprintf(val, vcap, "%s", g_ov.set.splash_on ? "ON" : "OFF");
                *is_active = (g_ov.set.splash_on != 0);
                return;
            case GOPT_SPLASH_SOUND:
                snprintf(lbl, lcap, "Intro Sound");
                snprintf(val, vcap, "%s", g_ov.set.splash_sfx ? "ON" : "OFF");
                *is_active = (g_ov.set.splash_sfx != 0);
                return;
            default: break;
        }
        int auto_sec = goptHasAutoSection() ? 1 : 0;
        if (auto_sec && row == GOPT_BUILTIN_COUNT) {
            snprintf(lbl, lcap, "Game");
            return;
        }
        int cidx = row - GOPT_BUILTIN_COUNT - auto_sec;
        if (cidx >= 0 && cidx < g_ov.n_opts) {
            snprintf(lbl, lcap, "%s", g_ov.opts[cidx].label);
            formatRegisteredValue(&g_ov.opts[cidx], val, vcap, is_active);
        }
        return;
    }
    if (tab == 3) {
        if (row == TOOL_SAVE_LOG) {
            snprintf(lbl, lcap, "Save Logs");
            snprintf(val, vcap, "%s", g_ov.set.live_log ? "[X] ON" : "[ ] OFF");
            *is_active = (g_ov.set.live_log != 0);
        } else if (row == TOOL_TAKE_SHOT) {
            snprintf(lbl, lcap, "Take Screenshot Now (JPG)");
            snprintf(val, vcap, "[Run]");
        } else {
            snprintf(lbl, lcap, "Reset Min / Max FPS");
            snprintf(val, vcap, "[Run]");
        }
    }
}

static void drawResetModal(float tr, float tg, float tb) {
    const float bw = 476.0f, bh = 186.0f;
    const float bx = (GXM_OV_SCREEN_W - bw) * 0.5f;
    const float by = (GXM_OV_SCREEN_H - bh) * 0.5f;

    drawRect(0.0f, 0.0f, GXM_OV_SCREEN_W, GXM_OV_SCREEN_H, 0.0f, 0.0f, 0.0f, 0.58f);
    drawRect(bx - 1.0f, by - 1.0f, bw + 2.0f, bh + 2.0f, tr, tg, tb, 0.42f);
    drawRect(bx, by, bw, bh, 0.035f, 0.045f, 0.080f, 0.98f);
    drawRect(bx, by, bw, 3.0f, tr, tg, tb, 1.0f);

    const char *title = "Reset to Defaults";
    float tw = measureText(1.06f, title);
    drawText(bx + (bw - tw) * 0.5f, by + 16.0f, 1.06f,
             0.28f + tr * 0.72f, 0.28f + tg * 0.72f, 0.28f + tb * 0.72f, 1.0f, title);
    drawRect(bx + 22.0f, by + 42.0f, bw - 44.0f, 1.0f, 1.0f, 1.0f, 1.0f, 0.14f);

    const char *line1 = "Are you sure you want to reset all settings";
    const char *line2 = "to their default values?";
    drawText(bx + (bw - measureText(0.92f, line1)) * 0.5f, by + 56.0f, 0.92f, 0.95f, 0.97f, 1.00f, 1.0f, line1);
    drawText(bx + (bw - measureText(0.92f, line2)) * 0.5f, by + 79.0f, 0.92f, 0.76f, 0.82f, 0.90f, 1.0f, line2);

    const float btn_w = 148.0f, btn_h = 34.0f, gap = 24.0f;
    const float row_x = bx + (bw - (btn_w * 2.0f + gap)) * 0.5f;
    const float btn_y = by + 114.0f;
    static const char *const k_btns[2] = { "No", "Yes" };

    for (int i = 0; i < 2; ++i) {
        float x = row_x + (float)i * (btn_w + gap);
        bool sel = (g_ov.reset_sel == i);
        if (sel) {
            drawRect(x, btn_y, btn_w, btn_h,
                     0.06f + tr * 0.28f, 0.07f + tg * 0.28f, 0.11f + tb * 0.28f, 0.98f);
            drawRect(x, btn_y + btn_h - 2.5f, btn_w, 2.5f, tr, tg, tb, 1.0f);
        } else {
            drawRect(x, btn_y, btn_w, btn_h, 0.07f, 0.09f, 0.14f, 0.78f);
            drawRect(x, btn_y + btn_h - 1.0f, btn_w, 1.0f, 1.0f, 1.0f, 1.0f, 0.12f);
        }
        float lw = measureText(0.94f, k_btns[i]);
        drawText(x + (btn_w - lw) * 0.5f, btn_y + 7.0f, 0.94f,
                 sel ? 1.0f : 0.68f, sel ? 1.0f : 0.74f, sel ? 1.0f : 0.84f, 1.0f, k_btns[i]);
    }

    const float hsc = 0.84f, hy = by + bh - 25.0f;
    float tot = measureText(hsc,
        VREN_CH_DPAD_LR " Select    "
        VREN_CH_CROSS   " Confirm    "
        VREN_CH_CIRCLE  " Cancel");
    float hx = bx + (bw - tot) * 0.5f;
    hx = drawSeg(hx, hy, hsc, 0.86f, 0.90f, 0.96f, VREN_CH_DPAD_LR);
    hx = drawSeg(hx, hy, hsc, 0.62f, 0.69f, 0.79f, " Select    ");
    hx = drawSeg(hx, hy, hsc, 0.42f, 0.74f, 1.00f, VREN_CH_CROSS);
    hx = drawSeg(hx, hy, hsc, 0.62f, 0.69f, 0.79f, " Confirm    ");
    hx = drawSeg(hx, hy, hsc, 1.00f, 0.44f, 0.48f, VREN_CH_CIRCLE);
    (void)drawSeg(hx, hy, hsc, 0.62f, 0.69f, 0.79f, " Cancel");
}

static void drawInGameMenu(void) {
    const float mw = 680.0f, mh = 412.0f;
    const float mx = (GXM_OV_SCREEN_W - mw) * 0.5f;
    const float my = (GXM_OV_SCREEN_H - mh) * 0.5f - 10.0f;

    float tr, tg, tb;
    themeRgb(&tr, &tg, &tb);

    drawRect(0.0f, 0.0f, GXM_OV_SCREEN_W, GXM_OV_SCREEN_H, 0.0f, 0.0f, 0.0f, 0.54f);
    drawRect(mx, my, mw, mh, 0.035f, 0.045f, 0.075f, 0.95f);
    drawRect(mx, my, mw, 2.5f, tr, tg, tb, 0.98f);
    drawRect(mx, my + mh - 1.5f, mw, 1.5f, tr, tg, tb, 0.42f);

    /* Top tab bar flanked by PlayStation L / R shoulder icons */
    float tab_y   = my + 12.0f;
    float tab_h   = 32.0f;
    float sh_w    = 26.0f;
    float tabs_x  = mx + 16.0f + sh_w;
    float inner_w = mw - 32.0f - sh_w * 2.0f;
    float tab_w   = inner_w / (float)GXM_OV_NUM_TABS;

    drawText(mx + 18.0f, tab_y + 7.5f, 0.95f, 0.78f, 0.84f, 0.92f, 0.95f, VREN_CH_L);
    drawText(mx + mw - 16.0f - sh_w + 5.0f, tab_y + 7.5f, 0.95f, 0.78f, 0.84f, 0.92f, 0.95f, VREN_CH_R);

    for (int t = 0; t < GXM_OV_NUM_TABS; ++t) {
        float tx = tabs_x + (float)t * tab_w;
        bool sel = (t == g_ov.tab);
        if (sel) {
            drawRect(tx + 2.0f, tab_y, tab_w - 4.0f, tab_h,
                     0.05f + tr * 0.24f, 0.06f + tg * 0.24f, 0.10f + tb * 0.24f, 0.96f);
            drawRect(tx + 2.0f, tab_y + tab_h - 2.5f, tab_w - 4.0f, 2.5f, tr, tg, tb, 1.0f);
        } else {
            drawRect(tx + 2.0f, tab_y, tab_w - 4.0f, tab_h, 0.07f, 0.09f, 0.14f, 0.72f);
        }
        float tw = measureText(0.95f, k_tab_names[t]);
        drawText(tx + (tab_w - tw) * 0.5f, tab_y + 6.0f, 0.95f,
                 sel ? 1.0f : 0.65f, sel ? 1.0f : 0.72f, sel ? 1.0f : 0.82f, 1.0f, k_tab_names[t]);
    }

    float list_y = tab_y + tab_h + 12.0f;
    drawRect(mx + 16.0f, list_y - 5.0f, mw - 32.0f, 1.0f, 1.0f, 1.0f, 1.0f, 0.12f);

    int count = tabRowCount(g_ov.tab);
    if (count == 0) {
        const char *empty_msg = "No cheats registered for this game";
        float ew = measureText(0.96f, empty_msg);
        drawText(mx + (mw - ew) * 0.5f, list_y + 115.0f, 0.96f, 0.62f, 0.68f, 0.78f, 1.0f, empty_msg);
    } else {
        const int max_vis = 10;
        const float row_h = 30.0f;
        int cur = clampi(g_ov.cursor[g_ov.tab], 0, count - 1);
        if (cur < g_ov.scroll[g_ov.tab]) g_ov.scroll[g_ov.tab] = cur;
        if (cur >= g_ov.scroll[g_ov.tab] + max_vis) g_ov.scroll[g_ov.tab] = cur - max_vis + 1;
        int scr = g_ov.scroll[g_ov.tab];
        int end = (scr + max_vis < count) ? (scr + max_vis) : count;

        for (int i = scr; i < end; ++i) {
            float ry = list_y + (float)(i - scr) * row_h;
            char lbl[64], val[64];
            bool active = false;
            getRowLabelAndValue(g_ov.tab, i, lbl, sizeof(lbl), val, sizeof(val), &active);

            if (isSectionRow(g_ov.tab, i)) {
                float hsc = 0.80f;
                float lw  = measureText(hsc, lbl);
                float hy  = ry + 9.0f;
                drawText(mx + 24.0f, hy, hsc,
                         0.24f + tr * 0.76f, 0.24f + tg * 0.76f, 0.24f + tb * 0.76f, 0.96f, lbl);
                float line_x = mx + 24.0f + lw + 10.0f;
                float line_w = (mx + mw - 24.0f) - line_x;
                if (line_w > 4.0f) drawRect(line_x, hy + 8.0f, line_w, 1.0f, tr, tg, tb, 0.30f);
                continue;
            }

            bool sel = (i == cur);
            if (sel) {
                drawRect(mx + 16.0f, ry, mw - 32.0f, row_h - 2.0f,
                         0.05f + tr * 0.22f, 0.06f + tg * 0.22f, 0.10f + tb * 0.22f, 0.92f);
                drawRect(mx + 16.0f, ry, 3.5f, row_h - 2.0f, tr, tg, tb, 1.0f);
            } else if ((i & 1) == 0) {
                drawRect(mx + 16.0f, ry, mw - 32.0f, row_h - 2.0f, 1.0f, 1.0f, 1.0f, 0.025f);
            }

            drawText(mx + 30.0f, ry + 4.0f, 0.96f,
                     sel ? 1.0f : 0.88f, sel ? 1.0f : 0.91f, sel ? 1.0f : 0.96f, 1.0f, lbl);

            float vw = measureText(0.96f, val);
            float vx = mx + mw - 30.0f - vw;
            if (g_ov.tab == 1 && i == PERF_UI_THEME) {
                float sw = 12.0f;
                float sx = vx - sw - 8.0f;
                float sy = ry + (row_h - 2.0f - sw) * 0.5f;
                drawRect(sx - 1.0f, sy - 1.0f, sw + 2.0f, sw + 2.0f, 1.0f, 1.0f, 1.0f, 0.45f);
                drawRect(sx, sy, sw, sw, tr, tg, tb, 1.0f);
            }
            float vr = active ? (0.22f + tr * 0.78f) : (sel ? (0.68f + tr * 0.32f) : 0.66f);
            float vg = active ? (0.22f + tg * 0.78f) : (sel ? (0.68f + tg * 0.32f) : 0.72f);
            float vb = active ? (0.22f + tb * 0.78f) : (sel ? (0.68f + tb * 0.32f) : 0.80f);
            drawText(vx, ry + 4.0f, 0.96f, vr, vg, vb, 1.0f, val);
        }

        if (count > max_vis) {
            float track_h = (float)max_vis * row_h - 4.0f;
            float thumb_h = track_h * ((float)max_vis / (float)count);
            float thumb_y = list_y + (track_h - thumb_h) * ((float)scr / (float)(count - max_vis));
            drawRect(mx + mw - 12.0f, list_y, 3.0f, track_h, 1.0f, 1.0f, 1.0f, 0.10f);
            drawRect(mx + mw - 12.0f, thumb_y, 3.0f, thumb_h, tr, tg, tb, 0.85f);
        }
    }

    /* Footer PlayStation button hints inside card */
    drawRect(mx + 16.0f, my + mh - 36.0f, mw - 32.0f, 1.0f, 1.0f, 1.0f, 1.0f, 0.14f);
    {
        const float hsc = 0.84f;
        const float hy  = my + mh - 28.0f;
        float tot = measureText(hsc,
            VREN_CH_L VREN_CH_R " Tab   "
            VREN_CH_DPAD " Nav   "
            VREN_CH_CROSS "/" VREN_CH_DPAD_LR " Change   "
            VREN_CH_TRIANGLE " Defaults   "
            VREN_CH_CIRCLE " / " VREN_CH_L "+" VREN_CH_R "+SELECT Close");
        float hx = mx + (mw - tot) * 0.5f;
        hx = drawSeg(hx, hy, hsc, 0.86f, 0.90f, 0.96f, VREN_CH_L VREN_CH_R);
        hx = drawSeg(hx, hy, hsc, 0.62f, 0.70f, 0.80f, " Tab   ");
        hx = drawSeg(hx, hy, hsc, 0.86f, 0.90f, 0.96f, VREN_CH_DPAD);
        hx = drawSeg(hx, hy, hsc, 0.62f, 0.70f, 0.80f, " Nav   ");
        hx = drawSeg(hx, hy, hsc, 0.42f, 0.74f, 1.00f, VREN_CH_CROSS);
        hx = drawSeg(hx, hy, hsc, 0.62f, 0.70f, 0.80f, "/");
        hx = drawSeg(hx, hy, hsc, 0.86f, 0.90f, 0.96f, VREN_CH_DPAD_LR);
        hx = drawSeg(hx, hy, hsc, 0.62f, 0.70f, 0.80f, " Change   ");
        hx = drawSeg(hx, hy, hsc, 0.34f, 0.90f, 0.62f, VREN_CH_TRIANGLE);
        hx = drawSeg(hx, hy, hsc, 0.62f, 0.70f, 0.80f, " Defaults   ");
        hx = drawSeg(hx, hy, hsc, 1.00f, 0.44f, 0.48f, VREN_CH_CIRCLE);
        hx = drawSeg(hx, hy, hsc, 0.62f, 0.70f, 0.80f, " / ");
        hx = drawSeg(hx, hy, hsc, 0.86f, 0.90f, 0.96f, VREN_CH_L);
        hx = drawSeg(hx, hy, hsc, 0.62f, 0.70f, 0.80f, "+");
        hx = drawSeg(hx, hy, hsc, 0.86f, 0.90f, 0.96f, VREN_CH_R);
        (void)drawSeg(hx, hy, hsc, 0.62f, 0.70f, 0.80f, "+SELECT Close");
    }

    /* Discreet left-aligned "Powered by VitaRender" watermark below the card */
    {
        const float fsc = 0.80f;
        const char *p1 = "Powered by ", *p2 = "Vita", *p3 = "Render";
        float w1 = measureText(fsc, p1);
        float w2 = measureText(fsc, p2);
        float fx = mx + 6.0f, fy = my + mh + 9.0f;
        drawText(fx + 1.0f,           fy + 1.0f, fsc, 0.0f, 0.0f, 0.0f, 0.65f, p1);
        drawText(fx + w1 + 1.0f,      fy + 1.0f, fsc, 0.0f, 0.0f, 0.0f, 0.65f, p2);
        drawText(fx + w1 + w2 + 1.0f, fy + 1.0f, fsc, 0.0f, 0.0f, 0.0f, 0.65f, p3);
        drawText(fx,           fy, fsc, 0.86f, 0.89f, 0.94f, 0.76f, p1);
        drawText(fx + w1,      fy, fsc, tr,    tg,    tb,    0.92f, p2);
        drawText(fx + w1 + w2, fy, fsc, 0.96f, 0.98f, 1.00f, 0.88f, p3);
    }

    if (g_ov.reset_modal) {
        drawResetModal(tr, tg, tb);
    }
}

/* --- Public API --- */

void vrenGxmOverlayDefaultConfig(VrenGxmOverlayConfig *cfg) {
    if (!cfg) return;
    memset(cfg, 0, sizeof(*cfg));
    cfg->width           = 960u;
    cfg->height          = 544u;
    cfg->msaa_mode       = SCE_GXM_MULTISAMPLE_NONE;
    cfg->theme_color_rgb = 0x38B6FFu;
}

bool vrenGxmOverlayInit(const VrenGxmOverlayConfig *cfg) {
    if (!cfg || !cfg->gxm_ctx || !cfg->patcher) return false;
    if (g_ov.inited) vrenGxmOverlayShutdown();

    memset(&g_ov, 0, sizeof(g_ov));
    g_ov.font_mem.uid = -1;
    g_ov.ibuf_mem.uid = -1;
    g_ov.llog_thr     = -1;
    for (uint32_t i = 0u; i < GXM_OV_RING_SLOTS; ++i) g_ov.vbuf_mem[i].uid = -1;

    g_ov.cfg         = *cfg;
    g_ov.fb_w        = cfg->width  ? cfg->width  : 960u;
    g_ov.fb_h        = cfg->height ? cfg->height : 544u;
    g_ov.default_rgb = cfg->theme_color_rgb ? (cfg->theme_color_rgb & 0xFFFFFFu) : 0x38B6FFu;
    g_ov.tab         = 1;
    g_ov.bat_pct     = 100;
    g_ov.bat_watts   = -1.0f;
    g_ov.arm_mhz       = scePowerGetArmClockFrequency();
    g_ov.gpu_mhz       = scePowerGetGpuClockFrequency();
    g_ov.bus_mhz       = scePowerGetBusClockFrequency();
    g_ov.boot_arm_mhz  = g_ov.arm_mhz;
    g_ov.boot_bus_mhz  = g_ov.bus_mhz;
    g_ov.boot_gpu_mhz  = g_ov.gpu_mhz;
    g_ov.boot_xbar_mhz = scePowerGetGpuXbarClockFrequency();
    if (g_ov.arm_mhz <= 0) g_ov.arm_mhz = 444;
    if (g_ov.gpu_mhz <= 0) g_ov.gpu_mhz = 222;
    if (g_ov.bus_mhz <= 0) g_ov.bus_mhz = 222;

    if (cfg->title_id && cfg->title_id[0]) {
        snprintf(g_ov.title_id, sizeof(g_ov.title_id), "%s", cfg->title_id);
    } else if (sceAppMgrAppParamGetString(0, 12, g_ov.title_id, sizeof(g_ov.title_id)) < 0 || !g_ov.title_id[0]) {
        snprintf(g_ov.title_id, sizeof(g_ov.title_id), "VREN00000");
    }
    snprintf(g_ov.game_title, sizeof(g_ov.game_title), "%s",
             (cfg->game_title && cfg->game_title[0]) ? cfg->game_title : "VitaRender");
    if (cfg->ini_path && cfg->ini_path[0]) {
        snprintf(g_ov.ini_path, sizeof(g_ov.ini_path), "%s", cfg->ini_path);
    } else {
        snprintf(g_ov.ini_path, sizeof(g_ov.ini_path), "ux0:data/vitarender/%s.ini", g_ov.title_id);
    }

    sceTouchSetSamplingState(SCE_TOUCH_PORT_FRONT, SCE_TOUCH_SAMPLING_STATE_START);
    setDefaultSettings(&g_ov.set);
    loadIni();
    if (g_ov.set.live_log) liveLogStart();
    if (g_ov.set.clock_preset > 0) applyClocks(g_ov.set.clock_preset);
    applyVsync(g_ov.set.vsync_mode);
    g_ov.inited = true;
    return true;
}

void vrenGxmOverlayDraw(void) {
    if (!g_ov.inited) return;

    if (g_ov.shot_toast_ready) {
        g_ov.shot_toast_ready = 0;
        vrenGxmOverlaySetToast(g_ov.shot_toast_msg);
    }
    if (g_ov.shot_delay > 0) {
        g_ov.shot_delay--;
        if (g_ov.shot_delay == 0) captureScreenshotJpg();
    }

    updateTelemetry();
    handleMenuInput();
    pollHudTouchScreenshot();

    bool need_draw = (g_ov.set.hud_mode != 0) || g_ov.menu_open ||
                     (g_ov.toast_frames > 0) || (g_ov.shot_flash_frames > 0);
    if (!need_draw) {
        g_ov.hud_rect_valid = false;
        return;
    }
    if (!initUiGpu()) return;

    g_ov.nverts         = 0u;
    g_ov.hud_rect_valid = false;
    if      (g_ov.set.hud_mode == 1) drawCompactHud(false);
    else if (g_ov.set.hud_mode == 2) drawCompactHud(true);
    else if (g_ov.set.hud_mode == 3) drawFullHud();
    else if (g_ov.set.hud_mode == 4) drawFpsOnlyHud();

    /* Tactile flash highlight around the Performance HUD when tapped for a screenshot */
    if (g_ov.shot_flash_frames > 0) {
        if (g_ov.hud_rect_valid) {
            float tr, tg, tb;
            themeRgb(&tr, &tg, &tb);
            float fa = (float)g_ov.shot_flash_frames / 6.0f;
            drawRect(g_ov.hud_x, g_ov.hud_y, g_ov.hud_w, g_ov.hud_h,
                     0.5f + tr * 0.5f, 0.5f + tg * 0.5f, 0.5f + tb * 0.5f, fa * 0.45f);
            drawRect(g_ov.hud_x, g_ov.hud_y, g_ov.hud_w, 2.0f, 1.0f, 1.0f, 1.0f, fa * 0.95f);
        }
        g_ov.shot_flash_frames--;
    }

    if (g_ov.menu_open) {
        drawInGameMenu();
    }

    /* Toast notification pill (matches VitaRender official overlay) */
    if (g_ov.toast_frames > 0 && g_ov.toast[0]) {
        float tr, tg, tb;
        themeRgb(&tr, &tg, &tb);
        float alpha = (g_ov.toast_frames < 20) ? ((float)g_ov.toast_frames / 20.0f) : 1.0f;
        float tw = measureText(0.94f, g_ov.toast) + 28.0f;
        float tx = (GXM_OV_SCREEN_W - tw) * 0.5f;
        float ty = g_ov.menu_open ? 18.0f : (GXM_OV_SCREEN_H - 44.0f);
        drawRect(tx, ty, tw, 28.0f,
                 0.03f + tr * 0.10f, 0.04f + tg * 0.10f, 0.07f + tb * 0.10f, 0.94f * alpha);
        drawRect(tx, ty, tw, 2.0f, tr, tg, tb, 0.98f * alpha);
        drawText(tx + 14.0f, ty + 4.0f, 0.94f, 0.95f, 0.98f, 1.00f, alpha, g_ov.toast);
    }

    flushUiToGxm();
}

void vrenGxmOverlayShutdown(void) {
    if (!g_ov.inited) return;
    liveLogStop();
    if (g_ov.llog_mtx_ready) {
        sceKernelDeleteLwMutex(&g_ov.llog_mtx);
        g_ov.llog_mtx_ready = false;
    }
    for (int i = 0; i < 50 && g_ov.shot_busy; ++i) {
        sceKernelDelayThread(10000);
    }
    if (g_ov.cfg.gxm_ctx) sceGxmFinish(g_ov.cfg.gxm_ctx);
    SceGxmShaderPatcher *p = g_ov.cfg.patcher;
    if (p) {
        if (g_ov.ui_fp)    sceGxmShaderPatcherReleaseFragmentProgram(p, g_ov.ui_fp);
        if (g_ov.ui_vp)    sceGxmShaderPatcherReleaseVertexProgram(p, g_ov.ui_vp);
        if (g_ov.ui_fs_id) sceGxmShaderPatcherUnregisterProgram(p, g_ov.ui_fs_id);
        if (g_ov.ui_vs_id) sceGxmShaderPatcherUnregisterProgram(p, g_ov.ui_vs_id);
    }
    free(g_ov.ui_vs_gxp);
    free(g_ov.ui_fs_gxp);
    gpuFree(&g_ov.font_mem);
    gpuFree(&g_ov.ibuf_mem);
    for (uint32_t i = 0u; i < GXM_OV_RING_SLOTS; ++i) gpuFree(&g_ov.vbuf_mem[i]);
    memset(&g_ov, 0, sizeof(g_ov));
}

bool vrenGxmOverlayIsMenuOpen(void) {
    return g_ov.menu_open;
}

bool vrenGxmOverlayIsInputBlocked(void) {
    return g_ov.menu_open || g_ov.grace_frames > 0;
}

bool vrenGxmOverlayIsTouchBlocked(void) {
    return g_ov.menu_open || g_ov.touch_block_frames > 0;
}

static void addItem(GxmOvItem *arr, int *cnt, GxmOvItemKind kind, const char *label,
                    bool *bv, int *iv, int mn, int mx, int st, const char *const *en,
                    VrenGxmOverlayCallback cb, void *user)
{
    if (*cnt >= GXM_OV_MAX_ITEMS) return;
    GxmOvItem *it = &arr[(*cnt)++];
    memset(it, 0, sizeof(*it));
    it->kind        = kind;
    snprintf(it->label, sizeof(it->label), "%s", label ? label : "");
    it->bool_val    = bv;
    it->int_val     = iv;
    it->min_v       = mn;
    it->max_v       = mx;
    it->step        = st;
    it->enum_labels = en;
    it->cb          = cb;
    it->user        = user;
}

void vrenGxmOverlayRegisterCheatSection(const char *title) {
    addItem(g_ov.cheats, &g_ov.n_cheats, GXM_OV_SECTION, title, NULL, NULL, 0, 0, 0, NULL, NULL, NULL);
}
void vrenGxmOverlayRegisterCheatBool(const char *label, bool *val, VrenGxmOverlayCallback cb, void *user) {
    addItem(g_ov.cheats, &g_ov.n_cheats, GXM_OV_BOOL, label, val, NULL, 0, 1, 1, NULL, cb, user);
}
void vrenGxmOverlayRegisterCheatInt(const char *label, int *val, int mn, int mx, int st,
                                    const char *const *en, VrenGxmOverlayCallback cb, void *user) {
    addItem(g_ov.cheats, &g_ov.n_cheats, GXM_OV_INT, label, NULL, val, mn, mx, st, en, cb, user);
}
void vrenGxmOverlayRegisterCheatAction(const char *label, VrenGxmOverlayCallback cb, void *user) {
    addItem(g_ov.cheats, &g_ov.n_cheats, GXM_OV_ACTION, label, NULL, NULL, 0, 0, 0, NULL, cb, user);
}

void vrenGxmOverlayRegisterOptionSection(const char *title) {
    addItem(g_ov.opts, &g_ov.n_opts, GXM_OV_SECTION, title, NULL, NULL, 0, 0, 0, NULL, NULL, NULL);
}
void vrenGxmOverlayRegisterOptionBool(const char *label, bool *val, VrenGxmOverlayCallback cb, void *user) {
    addItem(g_ov.opts, &g_ov.n_opts, GXM_OV_BOOL, label, val, NULL, 0, 1, 1, NULL, cb, user);
}
void vrenGxmOverlayRegisterOptionInt(const char *label, int *val, int mn, int mx, int st,
                                     const char *const *en, VrenGxmOverlayCallback cb, void *user) {
    addItem(g_ov.opts, &g_ov.n_opts, GXM_OV_INT, label, NULL, val, mn, mx, st, en, cb, user);
}
void vrenGxmOverlayRegisterOptionAction(const char *label, VrenGxmOverlayCallback cb, void *user) {
    addItem(g_ov.opts, &g_ov.n_opts, GXM_OV_ACTION, label, NULL, NULL, 0, 0, 0, NULL, cb, user);
}

void vrenGxmOverlayAddResetDefaultsCallback(VrenGxmOverlayCallback fn, void *user) {
    if (!fn) return;
    for (int i = 0; i < g_ov.n_reset_cbs; ++i) {
        if (g_ov.reset_cbs[i].fn == fn) {
            g_ov.reset_cbs[i].user = user;
            return;
        }
    }
    if (g_ov.n_reset_cbs < GXM_OV_MAX_RESET_CBS) {
        g_ov.reset_cbs[g_ov.n_reset_cbs].fn   = fn;
        g_ov.reset_cbs[g_ov.n_reset_cbs].user = user;
        g_ov.n_reset_cbs++;
    }
}

void vrenGxmOverlayClearMenuItems(void) {
    g_ov.n_cheats    = 0;
    g_ov.n_opts      = 0;
    g_ov.n_reset_cbs = 0;
}
