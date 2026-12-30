#include "vren_internal.h"
#include "vren_font_atlas.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <psp2/appmgr.h>
#include <psp2/ctrl.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/power.h>
#include <psp2/rtc.h>
#include <psp2/touch.h>

/*
 * VitaRender Built-in Overlay & Universal In-Game Menu (L + R + SELECT).
 *
 * Tabs:
 *   1. Cheats       — Per-game registered cheats / trainer toggles
 *   2. Performance  — Compact, Compact Plus, Full Telemetry, FPS Only
 *   3. Game Options — Target FPS, clocks, texture filter, splash + per-game options
 *   4. Tools        — Save Logs, Screenshot, Reset Min/Max FPS (or Dev Tools if VREN_DEV_TOOLS)
 *
 * Uses a single 256x128 smooth Inter SemiBold (SIL OFL 1.1) alpha atlas
 * so all panels, tabs, sparklines, dividers, and text render in 1 draw call.
 */

typedef struct {
    float   x, y;
    float   u, v;
    uint8_t r, g, b, a;
} UiVert;

#define UI_MAX_VERTS 16384
static UiVert   *g_ui_verts    = NULL;
static uint32_t  g_ui_vcount   = 0;
static GLuint    g_ui_prog     = 0;
static GLuint    g_ui_font_tex = 0;
static GLint     g_ui_u_scale  = -1;

/* Solid-white 4x4 corner pixel inside the font atlas so rects & text share 1 draw call */
#define ATLAS_WHITE_U (1.5f / (float)VREN_FONT_ATLAS_W)
#define ATLAS_WHITE_V (1.5f / (float)VREN_FONT_ATLAS_H)

/* --- Per-Game Custom Menu Item Registry --- */

#define VREN_MAX_CUSTOM_ITEMS 32

typedef enum VrenCustomKind {
    VREN_ITEM_BOOL = 0,
    VREN_ITEM_INT,
    VREN_ITEM_ACTION,
    VREN_ITEM_SECTION
} VrenCustomKind;

typedef struct VrenCustomItem {
    char               label[48];
    VrenCustomKind     kind;
    bool               requires_restart;
    int                open_snapshot;
    bool               dirty_since_open;
    bool              *bptr;
    int               *iptr;
    int                min_v;
    int                max_v;
    int                step;
    const char *const *enum_labels;
    VrenItemCallback   cb;
    void              *user;
} VrenCustomItem;

static VrenCustomItem g_cheat_items[VREN_MAX_CUSTOM_ITEMS];
static int            g_cheat_count = 0;

static VrenCustomItem g_gopt_items[VREN_MAX_CUSTOM_ITEMS];
static int            g_gopt_count = 0;

static VrenCustomItem *g_last_reg_item = NULL;

/* "Restart Required" modal dialog state (informational notice only) */
static bool g_restart_modal_open    = false;
static char g_restart_modal_opt[64] = "";
static char g_restart_modal_val[64] = "";

/* "Reset to Defaults" confirmation modal state (Triangle; starts on No) */
#define VREN_MAX_RESET_CALLBACKS 8
typedef struct VrenResetCbEntry {
    VrenItemCallback fn;
    void            *user;
} VrenResetCbEntry;

static bool             g_reset_modal_open = false;
static int              g_reset_modal_sel  = 0; /* 0 = No (default), 1 = Yes */
static VrenResetCbEntry g_reset_cbs[VREN_MAX_RESET_CALLBACKS];
static int              g_reset_cb_count   = 0;

#ifdef VREN_DEV_TOOLS
static VrenCustomItem g_dev_items[VREN_MAX_CUSTOM_ITEMS];
static int            g_dev_count = 0;
static bool           g_remember_dev = false;
static bool           g_saved_dev_has[VREN_MAX_CUSTOM_ITEMS];
static bool           g_saved_dev_val[VREN_MAX_CUSTOM_ITEMS];
#endif

static VrenMemCallback g_extra_free_ram_cb = NULL;

/* --- Live Telemetry State --- */

#define HIST_N 60
static float     g_ft_hist[HIST_N];
static uint32_t  g_ft_pos       = 0;
static SceUInt64 g_last_swap_us = 0;
static SceUInt64 g_stat_ts_us   = 0;
static uint64_t  g_stat_frames  = 0;
static float     g_fps          = 60.0f;
static float     g_fps_min      = 60.0f;
static float     g_fps_max      = 60.0f;
static float     g_win_fps_min  = 999.0f;
static float     g_win_fps_max  = 0.0f;
static float     g_ms_avg       = 16.6f;
static float     g_ms_max       = 16.6f;
static float     g_ms_win_max   = 0.0f;

static SceUInt64 g_prev_idle[4] = {0, 0, 0, 0};
static bool      g_has_sysinfo  = false;
static float     g_cpu_pct[4]   = {0, 0, 0, 0};
static int       g_arm_mhz = 444, g_gpu_mhz = 222, g_bus_mhz = 222;
static int       g_bat_pct = 100, g_bat_temp = 0, g_bat_chg = 0;
static int       g_bat_volt_mv = 0, g_bat_rem_mah = 0, g_bat_min = 0;
static float     g_bat_watts = -1.0f;
static uint32_t  g_free_main_mb   = 0;
static uint32_t  g_sys_ram_tot_mb = 256;
static uint32_t  g_sys_vram_tot_mb = 128;
static float     g_ram_used_mb    = 0.0f;
static float     g_vram_used_mb   = 0.0f;

/* --- In-Game Menu Navigation State --- */

#define VREN_NUM_TABS 4

/* Safe numeric event ring & 30-second 1Hz FPS history for Tools -> Save Logs.txt */
#define VREN_EV_RING_CAP 64u
typedef struct VrenEvEntry {
    uint32_t t_ms;
    uint16_t code;
    uint16_t pad;
    uint32_t a;
    uint32_t b;
} VrenEvEntry;

static VrenEvEntry       g_ev_ring[VREN_EV_RING_CAP];
static volatile uint32_t g_ev_count   = 0u;
static SceUInt64         g_ev_boot_us = 0ULL;
static uint8_t           g_fps_hist[30];
static uint32_t          g_fps_hist_n = 0u;
static uint32_t          g_fps_hist_tick = 0u;

/* Crash-safe live log writer (background Core 3 flusher, 0 ms Core 2 stall) */
#define VREN_LLOG_RING_SIZE 4096u
#define VREN_LLOG_MAX_BYTES (128u * 1024u)
static char              g_llog_path[160] = "";
static char              g_llog_ring[VREN_LLOG_RING_SIZE];
static uint32_t          g_llog_head = 0u;
static uint32_t          g_llog_tail = 0u;
static uint32_t          g_llog_written = 0u;
static SceKernelLwMutexWork g_llog_mtx;
static bool              g_llog_mtx_ready = false;
static SceUID            g_llog_thr = -1;
static volatile int      g_llog_stop = 0;

static void liveLogEnqueue(const char *s, size_t len);
static bool liveLogStart(void);
static void liveLogStop(void);

static int       g_active_tab   = 0;
static int       g_tab_cursor[4] = { 0, 0, 0, 0 };
static int       g_tab_scroll[4] = { 0, 0, 0, 0 };
static uint32_t  g_prev_btns    = 0;
static bool      g_combo_prev   = false;
static char      g_toast[128]   = "";
static int       g_toast_frames = 0;
static uint32_t  g_toast_seq    = 0u;

/* Touch-to-screenshot HUD hit box & background JPG saver state */
static bool      g_hud_rect_valid = false;
static float     g_hud_rect_x = 0.0f, g_hud_rect_y = 0.0f;
static float     g_hud_rect_w = 0.0f, g_hud_rect_h = 0.0f;
static bool      g_touch_prev     = false;
static int       g_shot_flash_frames = 0;
static volatile int g_shot_busy   = 0;
static volatile int g_shot_toast_ready = 0;
static char      g_shot_toast_msg[128] = "";
static uint32_t  g_shot_seq_sec   = 0;
static uint32_t  g_shot_seq_idx   = 0;

static VrenState g_saved_ui_st;
static bool      g_saved_wire, g_saved_depth_dis, g_saved_opaque, g_saved_null_gpu, g_saved_batch_en;
static int       g_saved_cull_ov;

#ifdef VREN_DEV_TOOLS
/* Dev Tools: AI 10-second Perf Snapshot Recorder (600 frames) */
#define PERF_REC_MAX 600
typedef struct VrenPerfSample {
    float    ms;
    uint16_t draws;
    uint16_t vbo_draws;
    uint16_t client_draws;
    uint32_t tris;
    uint16_t fbo_sw;
    uint16_t ubuf_kb;
    uint16_t vp_miss;
    uint16_t fp_miss;
    uint16_t tex_up;
    uint16_t scratch_kb;
    uint8_t  cpu_avg;
    uint8_t  cpu_peak;
} VrenPerfSample;

static VrenPerfSample *g_perf_samples = NULL;
static int             g_perf_rec_n   = 0;
static bool            g_perf_rec_on  = false;
static uint32_t        g_dump_count   = 0;
#endif

static const char k_ui_vs[] =
    "uniform float2 u_inv_size;\n"
    "void main(\n"
    "    float2 a_pos : POSITION,\n"
    "    float2 a_uv  : TEXCOORD0,\n"
    "    float4 a_col : COLOR0,\n"
    "    float4 out v_pos : POSITION,\n"
    "    half2  out v_uv  : TEXCOORD0,\n"
    "    half4  out v_col : COLOR0)\n"
    "{\n"
    "    v_pos = float4(a_pos.x * u_inv_size.x - 1.0f, 1.0f - a_pos.y * u_inv_size.y, 0.0f, 1.0f);\n"
    "    v_uv  = (half2)a_uv;\n"
    "    v_col = (half4)a_col;\n"
    "}\n";

static const char k_ui_fs[] =
    "uniform sampler2D u_tex;\n"
    "half4 main(half2 v_uv : TEXCOORD0, half4 v_col : COLOR0) : COLOR {\n"
    "    half a = (half)tex2D(u_tex, float2(v_uv)).a;\n"
    "    return half4(v_col.rgb, v_col.a * a);\n"
    "}\n";

static void setToast(const char *msg) {
    snprintf(g_toast, sizeof(g_toast), "%s", msg ? msg : "");
    g_toast_frames = 140;
    g_toast_seq++;
}

void vrenSetOverlayToast(const char *msg) {
    setToast(msg);
}

static void applyClockPreset(int preset) {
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
    }
}

/* --- Per-Game Config (.ini) in ux0:data/vitarender/<TITLEID>.ini --- */

static void getRootDir(char *out, size_t cap) {
    snprintf(out, cap, "ux0:data/vitarender");
}

static void getConfigPath(char *out, size_t cap) {
    char root[64];
    getRootDir(root, sizeof(root));
    snprintf(out, cap, "%s/%s.ini", root,
             g_vren.ov.title_id[0] ? g_vren.ov.title_id : "DEFAULT");
}

static void loadPerGameConfig(void) {
    char path[128];
    getConfigPath(path, sizeof(path));
    SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (fd < 0) return;

    char buf[1024];
    int rd = sceIoRead(fd, buf, sizeof(buf) - 1);
    sceIoClose(fd);
    if (rd <= 0) return;
    buf[rd] = '\0';

    char *p = buf;
    while (*p) {
        char *nl = strchr(p, '\n');
        if (nl) *nl = '\0';
        char *eq = strchr(p, '=');
        if (eq) {
            *eq = '\0';
            int val = atoi(eq + 1);
            if      (strcmp(p, "hud_mode")   == 0 && val >= 0 && val <= 4) g_vren.ov.hud_mode       = val;
            else if (strcmp(p, "hud_corner") == 0 && val >= 0 && val <= 3) g_vren.ov.hud_corner     = val;
            else if (strcmp(p, "hud_graph")  == 0)                         g_vren.ov.hud_show_graph = (val != 0);
            else if (strcmp(p, "hud_cpu")    == 0)                         g_vren.ov.hud_show_cpu   = (val != 0);
            else if (strcmp(p, "hud_gpu")    == 0)                         g_vren.ov.hud_show_gpu   = (val != 0);
            else if (strcmp(p, "hud_mem")    == 0)                         g_vren.ov.hud_show_mem   = (val != 0);
            else if (strcmp(p, "vsync")      == 0 && val >= 0 && val <= 2) {
                g_vren.ov.vsync_mode     = val;
                g_vren.ov.vsync_user_set = (val != (g_vren.cfg.wait_vblank ? 0 : 1));
            }
            else if (strcmp(p, "clock")      == 0 && val >= 0 && val <= 2) g_vren.ov.clock_preset   = val;
            else if (strcmp(p, "tex_filter") == 0 && val >= 0 && val <= 2) g_vren.ov.tex_filter     = val;
            else if (strcmp(p, "msaa")       == 0 && val >= 0 && val <= 3) g_vren.ov.msaa_override      = val;
            else if (strcmp(p, "splash")     == 0)                         g_vren.ov.splash_enabled     = (val != 0);
            else if (strcmp(p, "splash_sfx") == 0)                         g_vren.ov.splash_sound       = (val != 0);
            else if (strcmp(p, "touch_shot") == 0)                         g_vren.ov.touch_shot_enabled = (val != 0);
            else if (strcmp(p, "live_log")   == 0)                         g_vren.ov.live_log_enabled   = (val != 0);
            else if (strcmp(p, "ui_theme")   == 0 && val >= 0 && val < VREN_THEME_COUNT) g_vren.ov.ui_theme = val;
        }
        if (!nl) break;
        p = nl + 1;
    }
    if (g_vren.ov.clock_preset > 0) applyClockPreset(g_vren.ov.clock_preset);
}

static void savePerGameConfig(bool show_toast) {
    char root[64];
    getRootDir(root, sizeof(root));
    sceIoMkdir(root, 0777);

    char path[128];
    getConfigPath(path, sizeof(path));
    SceUID fd = sceIoOpen(path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    if (fd < 0) {
        if (show_toast) setToast("Failed to save config");
        return;
    }
    char buf[416];
    int n = snprintf(buf, sizeof(buf),
                     "hud_mode=%d\nhud_corner=%d\nhud_graph=%d\nhud_cpu=%d\nhud_gpu=%d\nhud_mem=%d\n"
                     "vsync=%d\nclock=%d\ntex_filter=%d\nmsaa=%d\nsplash=%d\nsplash_sfx=%d\ntouch_shot=%d\nlive_log=%d\nui_theme=%d\n",
                     g_vren.ov.hud_mode, g_vren.ov.hud_corner,
                     g_vren.ov.hud_show_graph ? 1 : 0, g_vren.ov.hud_show_cpu ? 1 : 0,
                     g_vren.ov.hud_show_gpu ? 1 : 0,   g_vren.ov.hud_show_mem ? 1 : 0,
                     g_vren.ov.vsync_mode, g_vren.ov.clock_preset, g_vren.ov.tex_filter,
                     g_vren.ov.msaa_override, g_vren.ov.splash_enabled ? 1 : 0,
                     g_vren.ov.splash_sound ? 1 : 0,
                     g_vren.ov.touch_shot_enabled ? 1 : 0,
                     g_vren.ov.live_log_enabled ? 1 : 0,
                     g_vren.ov.ui_theme);
    if (n > 0) sceIoWrite(fd, buf, (SceSize)n);
    sceIoClose(fd);
    if (show_toast) setToast("Settings saved");
}

#ifdef VREN_DEV_TOOLS
static void getDevConfigPath(char *out, size_t cap) {
    snprintf(out, cap, "ux0:data/vitarender/%s_dev.ini",
             g_vren.ov.title_id[0] ? g_vren.ov.title_id : "DEFAULT");
}

static void saveDevConfig(void) {
    sceIoMkdir("ux0:data", 0777);
    sceIoMkdir("ux0:data/vitarender", 0777);
    char path[128];
    getDevConfigPath(path, sizeof(path));
    SceUID fd = sceIoOpen(path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    if (fd < 0) return;

    char buf[768];
    int pos = 0;
    if (!g_remember_dev) {
        pos += snprintf(buf + pos, sizeof(buf) - (size_t)pos, "remember_dev=0\n");
    } else {
        pos += snprintf(buf + pos, sizeof(buf) - (size_t)pos,
                        "remember_dev=1\nnull_gpu=%d\nwireframe=%d\ncull_ov=%d\ndepth_dis=%d\nforce_opaque=%d\n",
                        g_vren.ov.null_gpu ? 1 : 0,
                        g_vren.ov.wireframe ? 1 : 0,
                        g_vren.ov.cull_override,
                        g_vren.ov.depth_disable ? 1 : 0,
                        g_vren.ov.force_opaque ? 1 : 0);
        for (int i = 0; i < g_dev_count && pos < (int)sizeof(buf) - 32; ++i) {
            if (g_dev_items[i].kind == VREN_ITEM_BOOL && g_dev_items[i].bptr) {
                pos += snprintf(buf + pos, sizeof(buf) - (size_t)pos,
                                "dev_%d=%d\n", i, *g_dev_items[i].bptr ? 1 : 0);
            }
        }
    }
    if (pos > 0) sceIoWrite(fd, buf, (SceSize)pos);
    sceIoClose(fd);
}

static void loadDevConfig(void) {
    g_remember_dev = false;
    memset(g_saved_dev_has, 0, sizeof(g_saved_dev_has));
    memset(g_saved_dev_val, 0, sizeof(g_saved_dev_val));

    char path[128];
    getDevConfigPath(path, sizeof(path));
    SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (fd < 0) return;

    char buf[1024];
    int rd = sceIoRead(fd, buf, sizeof(buf) - 1);
    sceIoClose(fd);
    if (rd <= 0) return;
    buf[rd] = '\0';

    bool rem = false;
    bool ng = false, wf = false, dd = false, fo = false;
    int co = 0;
    bool dh[VREN_MAX_CUSTOM_ITEMS];
    bool dv[VREN_MAX_CUSTOM_ITEMS];
    memset(dh, 0, sizeof(dh));
    memset(dv, 0, sizeof(dv));

    char *p = buf;
    while (*p) {
        char *nl = strchr(p, '\n');
        if (nl) *nl = '\0';
        char *eq = strchr(p, '=');
        if (eq) {
            *eq = '\0';
            int val = atoi(eq + 1);
            if      (strcmp(p, "remember_dev") == 0) rem = (val != 0);
            else if (strcmp(p, "null_gpu")     == 0) ng  = (val != 0);
            else if (strcmp(p, "wireframe")    == 0) wf  = (val != 0);
            else if (strcmp(p, "cull_ov")      == 0 && val >= 0 && val <= 2) co = val;
            else if (strcmp(p, "depth_dis")    == 0) dd  = (val != 0);
            else if (strcmp(p, "force_opaque") == 0) fo  = (val != 0);
            else if (strncmp(p, "dev_", 4)     == 0) {
                int idx = atoi(p + 4);
                if (idx >= 0 && idx < VREN_MAX_CUSTOM_ITEMS) {
                    dh[idx] = true;
                    dv[idx] = (val != 0);
                }
            }
        }
        if (!nl) break;
        p = nl + 1;
    }

    if (rem) {
        g_remember_dev          = true;
        g_vren.ov.null_gpu      = ng;
        g_vren.ov.wireframe     = wf;
        g_vren.ov.cull_override = co;
        g_vren.ov.depth_disable = dd;
        g_vren.ov.force_opaque  = fo;
        memcpy(g_saved_dev_has, dh, sizeof(dh));
        memcpy(g_saved_dev_val, dv, sizeof(dv));
    }
}
#endif

/* Detect PS Vita app MAIN RAM quota (256 / 285 / 333 / 365 MB) from app0:sce_sys/param.sfo ATTRIBUTE2 */
static uint32_t detectSysRamTotalMb(void) {
    SceUID fd = sceIoOpen("app0:sce_sys/param.sfo", SCE_O_RDONLY, 0);
    if (fd < 0) return 256u;
    uint8_t buf[4096];
    int rd = sceIoRead(fd, buf, sizeof(buf));
    sceIoClose(fd);
    if (rd < 20) return 256u;
    uint32_t magic, key_tbl, data_tbl, nent;
    memcpy(&magic,    buf + 0,  4);
    memcpy(&key_tbl,  buf + 8,  4);
    memcpy(&data_tbl, buf + 12, 4);
    memcpy(&nent,     buf + 16, 4);
    if (magic != 0x46535000u || key_tbl >= (uint32_t)rd || data_tbl >= (uint32_t)rd) return 256u;
    if (nent > 128u) nent = 128u;
    for (uint32_t i = 0; i < nent; ++i) {
        uint32_t eoff = 20u + i * 16u;
        if (eoff + 16u > (uint32_t)rd) break;
        uint16_t koff, dfmt;
        uint32_t doff;
        memcpy(&koff, buf + eoff + 0,  2);
        memcpy(&dfmt, buf + eoff + 2,  2);
        memcpy(&doff, buf + eoff + 12, 4);
        if (key_tbl + koff < (uint32_t)rd && dfmt == 0x0404u && data_tbl + doff + 4u <= (uint32_t)rd) {
            const char *k = (const char *)(buf + key_tbl + koff);
            if (strncmp(k, "ATTRIBUTE2", 11) == 0) {
                uint32_t a2 = 0;
                memcpy(&a2, buf + data_tbl + doff, 4);
                uint32_t mode = a2 & 0x0Cu;
                if (mode == 12u) return 365u;
                if (mode == 8u)  return 333u;
                if (mode == 4u)  return 285u;
                return 256u;
            }
        }
    }
    return 256u;
}

static void sampleSystemMemory(void) {
    VrenMemStats vm, rm;
    vrenGetMemStats(VREN_MEM_VRAM, &vm);
    vrenGetMemStats(VREN_MEM_RAM,  &rm);
    SceKernelFreeMemorySizeInfo mi;
    memset(&mi, 0, sizeof(mi));
    mi.size = sizeof(mi);
    if (sceKernelGetFreeMemorySize(&mi) == 0) {
        uint32_t extra_free  = g_extra_free_ram_cb ? g_extra_free_ram_cb() : 0u;
        uint32_t free_ram_b  = (uint32_t)mi.size_user  + rm.free_bytes + extra_free;
        uint32_t free_vram_b = (uint32_t)mi.size_cdram + vm.free_bytes;
        uint32_t tot_ram_b   = g_sys_ram_tot_mb  * (1024u * 1024u);
        uint32_t tot_vram_b  = g_sys_vram_tot_mb * (1024u * 1024u);
        g_free_main_mb = (uint32_t)(mi.size_user >> 20);
        g_ram_used_mb  = (free_ram_b  < tot_ram_b)  ? ((float)(tot_ram_b  - free_ram_b)  / (1024.0f * 1024.0f)) : 0.0f;
        g_vram_used_mb = (free_vram_b < tot_vram_b) ? ((float)(tot_vram_b - free_vram_b) / (1024.0f * 1024.0f)) : 0.0f;
    } else {
        g_ram_used_mb  = (float)rm.used_bytes / (1024.0f * 1024.0f);
        g_vram_used_mb = (float)vm.used_bytes / (1024.0f * 1024.0f);
    }
}

void vrenSetExtraFreeRamCallback(VrenMemCallback fn) {
    g_extra_free_ram_cb = fn;
    sampleSystemMemory();
}

/* --- Public Registration API --- */

static void pushCustomItem(VrenCustomItem *arr, int *count, const char *label,
                           VrenCustomKind kind, bool *bptr, int *iptr,
                           int min_v, int max_v, int step,
                           const char *const *enum_labels,
                           VrenItemCallback cb, void *user)
{
    if (!label || !count || *count >= VREN_MAX_CUSTOM_ITEMS) {
        g_last_reg_item = NULL;
        return;
    }
    VrenCustomItem *it = &arr[(*count)++];
    memset(it, 0, sizeof(*it));
    snprintf(it->label, sizeof(it->label), "%s", label);
    it->kind             = kind;
    it->requires_restart = (kind != VREN_ITEM_SECTION && strstr(label, "(Restart)") != NULL);
    it->bptr             = bptr;
    it->iptr             = iptr;
    it->min_v            = min_v;
    it->max_v            = max_v;
    it->step             = (step > 0) ? step : 1;
    it->enum_labels      = enum_labels;
    it->cb               = cb;
    it->user             = user;
    g_last_reg_item      = it;
}

void vrenRegisterCheatSection(const char *title) {
    pushCustomItem(g_cheat_items, &g_cheat_count, title, VREN_ITEM_SECTION, NULL, NULL, 0, 0, 1, NULL, NULL, NULL);
}

void vrenRegisterCheatBool(const char *label, bool *val, VrenItemCallback on_change, void *user) {
    pushCustomItem(g_cheat_items, &g_cheat_count, label, VREN_ITEM_BOOL, val, NULL, 0, 1, 1, NULL, on_change, user);
}

void vrenRegisterCheatInt(const char *label, int *val, int min_v, int max_v, int step,
                          const char *const *enum_labels, VrenItemCallback on_change, void *user) {
    pushCustomItem(g_cheat_items, &g_cheat_count, label, VREN_ITEM_INT, NULL, val, min_v, max_v, step, enum_labels, on_change, user);
}

void vrenRegisterCheatAction(const char *label, VrenItemCallback on_trigger, void *user) {
    pushCustomItem(g_cheat_items, &g_cheat_count, label, VREN_ITEM_ACTION, NULL, NULL, 0, 0, 1, NULL, on_trigger, user);
}

void vrenRegisterGameOptionSection(const char *title) {
    pushCustomItem(g_gopt_items, &g_gopt_count, title, VREN_ITEM_SECTION, NULL, NULL, 0, 0, 1, NULL, NULL, NULL);
}

void vrenRegisterGameOptionBool(const char *label, bool *val, VrenItemCallback on_change, void *user) {
    pushCustomItem(g_gopt_items, &g_gopt_count, label, VREN_ITEM_BOOL, val, NULL, 0, 1, 1, NULL, on_change, user);
}

void vrenRegisterGameOptionInt(const char *label, int *val, int min_v, int max_v, int step,
                               const char *const *enum_labels, VrenItemCallback on_change, void *user) {
    pushCustomItem(g_gopt_items, &g_gopt_count, label, VREN_ITEM_INT, NULL, val, min_v, max_v, step, enum_labels, on_change, user);
}

void vrenRegisterGameOptionAction(const char *label, VrenItemCallback on_trigger, void *user) {
    pushCustomItem(g_gopt_items, &g_gopt_count, label, VREN_ITEM_ACTION, NULL, NULL, 0, 0, 1, NULL, on_trigger, user);
}

void vrenRegisterDevSection(const char *title) {
#ifdef VREN_DEV_TOOLS
    pushCustomItem(g_dev_items, &g_dev_count, title, VREN_ITEM_SECTION, NULL, NULL, 0, 0, 1, NULL, NULL, NULL);
#else
    (void)title;
#endif
}

void vrenRegisterDevBool(const char *label, bool *val, VrenItemCallback on_change, void *user) {
#ifdef VREN_DEV_TOOLS
    int idx = g_dev_count;
    pushCustomItem(g_dev_items, &g_dev_count, label, VREN_ITEM_BOOL, val, NULL, 0, 1, 1, NULL, on_change, user);
    if (g_remember_dev && idx < g_dev_count && val && g_saved_dev_has[idx]) {
        bool want = g_saved_dev_val[idx];
        if (*val != want) {
            *val = want;
            if (on_change) on_change(user);
        }
    }
#else
    (void)label; (void)val; (void)on_change; (void)user;
#endif
}

void vrenRegisterDevAction(const char *label, VrenItemCallback on_trigger, void *user) {
#ifdef VREN_DEV_TOOLS
    pushCustomItem(g_dev_items, &g_dev_count, label, VREN_ITEM_ACTION, NULL, NULL, 0, 0, 1, NULL, on_trigger, user);
#else
    (void)label; (void)on_trigger; (void)user;
#endif
}

void vrenMarkLastItemRequiresRestart(void) {
    if (g_last_reg_item && g_last_reg_item->kind != VREN_ITEM_SECTION) {
        g_last_reg_item->requires_restart = true;
    }
}

static void openRestartModal(const char *opt_name, const char *new_val) {
    g_restart_modal_open = true;
    snprintf(g_restart_modal_opt, sizeof(g_restart_modal_opt), "%s",
             (opt_name && opt_name[0]) ? opt_name : "Setting");
    snprintf(g_restart_modal_val, sizeof(g_restart_modal_val), "%s",
             (new_val && new_val[0]) ? new_val : "");
}

void vrenNotifyRestartRequired(const char *option_name) {
    openRestartModal(option_name, NULL);
}

void vrenAddResetDefaultsCallback(VrenItemCallback fn, void *user) {
    if (!fn) return;
    for (int i = 0; i < g_reset_cb_count; ++i) {
        if (g_reset_cbs[i].fn == fn) {
            g_reset_cbs[i].user = user;
            return;
        }
    }
    if (g_reset_cb_count < VREN_MAX_RESET_CALLBACKS) {
        g_reset_cbs[g_reset_cb_count].fn   = fn;
        g_reset_cbs[g_reset_cb_count].user = user;
        g_reset_cb_count++;
    }
}

void vrenSetResetDefaultsCallback(VrenItemCallback fn, void *user) {
    if (!fn) {
        g_reset_cb_count = 0;
        return;
    }
    vrenAddResetDefaultsCallback(fn, user);
}

void vrenClearMenuItems(void) {
    g_cheat_count         = 0;
    g_gopt_count          = 0;
    g_last_reg_item       = NULL;
    g_restart_modal_open  = false;
    g_reset_modal_open    = false;
    g_reset_modal_sel     = 0;
    g_reset_cb_count      = 0;
#ifdef VREN_DEV_TOOLS
    g_dev_count           = 0;
#endif
    memset(g_tab_cursor, 0, sizeof(g_tab_cursor));
    memset(g_tab_scroll, 0, sizeof(g_tab_scroll));
}

static uint32_t g_pre_theme_rgb = 0u;

static const uint32_t k_theme_preset_rgb[VREN_THEME_COUNT] = {
    0x38B6FFu, /* VREN_THEME_GAME_DEFAULT (fallback if game_theme_rgb == 0) */
    0x38B6FFu, /* VREN_THEME_BLUE     — Vita / Sonic Blue                   */
    0xFF3B5Cu, /* VREN_THEME_CRIMSON  — Crimson Red                         */
    0xF5B942u, /* VREN_THEME_GOLD     — Studio Gold                         */
    0xA86BFFu, /* VREN_THEME_VIOLET   — Electric Violet                     */
    0x2EE69Au, /* VREN_THEME_EMERALD  — Emerald Green                       */
    0xFF8A2Bu, /* VREN_THEME_AMBER    — Sunset Amber                        */
    0xE6EEF8u  /* VREN_THEME_PLATINUM — Platinum White                      */
};

void vrenSetThemeColor(uint32_t rgb) {
    uint32_t c = rgb & 0xFFFFFFu;
    g_pre_theme_rgb          = c ? c : 0x38B6FFu;
    g_vren.ov.game_theme_rgb = g_pre_theme_rgb;
}

void vrenSetThemePreset(VrenThemePreset preset) {
    if ((unsigned)preset >= (unsigned)VREN_THEME_COUNT) return;
    g_vren.ov.ui_theme = (int)preset;
}

void vrenOverlayGetThemeRgb(float *r, float *g, float *b) {
    uint32_t rgb;
    if (g_vren.ov.ui_theme > 0 && g_vren.ov.ui_theme < VREN_THEME_COUNT) {
        rgb = k_theme_preset_rgb[g_vren.ov.ui_theme];
    } else if (g_vren.ov.game_theme_rgb != 0u) {
        rgb = g_vren.ov.game_theme_rgb;
    } else if (g_pre_theme_rgb != 0u) {
        rgb = g_pre_theme_rgb;
    } else if (g_vren.cfg.theme_color_rgb != 0u) {
        rgb = g_vren.cfg.theme_color_rgb & 0xFFFFFFu;
    } else {
        rgb = 0x38B6FFu;
    }
    if (r) *r = (float)((rgb >> 16) & 0xFFu) * (1.0f / 255.0f);
    if (g) *g = (float)((rgb >>  8) & 0xFFu) * (1.0f / 255.0f);
    if (b) *b = (float)((rgb >>  0) & 0xFFu) * (1.0f / 255.0f);
}

void vrenSetVsyncMode(int mode) {
    if (mode < 0 || mode > 2) return;
    g_vren.ov.vsync_mode     = mode;
    g_vren.ov.vsync_user_set = (mode != (g_vren.cfg.wait_vblank ? 0 : 1));
}

void vrenSetOverlayHudMode(int mode) {
    if (mode < 0 || mode > 4) return;
    g_vren.ov.hud_mode = mode;
}

void vrenSetRenderResolution(uint32_t width, uint32_t height) {
    g_vren.ov.render_w = width;
    g_vren.ov.render_h = height;
}

/* --- Fast JPG Screenshot Capture --- */

typedef struct VrenShotJob {
    uint8_t *pixels;
    uint32_t width;
    uint32_t height;
    char     path[192];
    char     short_label[112];
} VrenShotJob;

static int screenshotWorkerThread(SceSize args, void *argp) {
    (void)args;
    VrenShotJob *job = *(VrenShotJob **)argp;
    bool ok = false;
    if (job && job->pixels) {
        ok = vrenWriteJpegRgba(job->path, job->pixels, job->width, job->height, job->width, 88);
    }
    if (job) {
        if (ok) {
            snprintf(g_shot_toast_msg, sizeof(g_shot_toast_msg), "Saved -> %s", job->short_label);
        } else {
            snprintf(g_shot_toast_msg, sizeof(g_shot_toast_msg), "Screenshot save failed");
        }
        g_shot_toast_ready = 1;
        free(job->pixels);
        free(job);
    }
    g_shot_busy = 0;
    return sceKernelExitDeleteThread(0);
}

static void captureScreenshotJpg(void) {
    if (g_shot_busy) return;

    uint32_t w      = g_vren.fb_width;
    uint32_t h      = g_vren.fb_height;
    uint32_t stride = g_vren.fb_stride;
    /* Read the completed front buffer (currently displayed -> zero GPU stall!) */
    const uint8_t *fb = (const uint8_t *)g_vren.fb_data[g_vren.front_buf];
    if (!fb || w == 0u || h == 0u) return;

    char root[64];
    getRootDir(root, sizeof(root));
    sceIoMkdir(root, 0777);

    char shot_root[96];
    snprintf(shot_root, sizeof(shot_root), "%s/screenshot", root);
    sceIoMkdir(shot_root, 0777);

    const char *tid = g_vren.ov.title_id[0] ? g_vren.ov.title_id : "VREN";
    char game_dir[128];
    snprintf(game_dir, sizeof(game_dir), "%s/%s", shot_root, tid);
    sceIoMkdir(game_dir, 0777);

    SceDateTime dt;
    memset(&dt, 0, sizeof(dt));
    char fname[64];
    if (sceRtcGetCurrentClockLocalTime(&dt) >= 0 && dt.year >= 2000) {
        uint32_t sec_key = (uint32_t)dt.hour * 3600u + (uint32_t)dt.minute * 60u + (uint32_t)dt.second;
        if (sec_key == g_shot_seq_sec) {
            g_shot_seq_idx++;
            snprintf(fname, sizeof(fname), "%s_%04u%02u%02u_%02u%02u%02u_%02u.jpg",
                     tid, dt.year, dt.month, dt.day, dt.hour, dt.minute, dt.second, g_shot_seq_idx);
        } else {
            g_shot_seq_sec = sec_key;
            g_shot_seq_idx = 0;
            snprintf(fname, sizeof(fname), "%s_%04u%02u%02u_%02u%02u%02u.jpg",
                     tid, dt.year, dt.month, dt.day, dt.hour, dt.minute, dt.second);
        }
    } else {
        snprintf(fname, sizeof(fname), "%s_%06llu.jpg", tid, (unsigned long long)g_vren.frame_index);
    }

    char full_path[192];
    snprintf(full_path, sizeof(full_path), "%s/%s", game_dir, fname);
    char short_lbl[112];
    snprintf(short_lbl, sizeof(short_lbl), "screenshot/%s/%s", tid, fname);

    /* Fast path: snapshot framebuffer and encode JPEG asynchronously on worker thread */
    VrenShotJob *job = (VrenShotJob *)calloc(1, sizeof(VrenShotJob));
    uint8_t *copy    = job ? (uint8_t *)malloc((size_t)w * (size_t)h * 4u) : NULL;
    if (job && copy) {
        for (uint32_t y = 0; y < h; ++y) {
            vrenFastCopy(copy + (size_t)y * w * 4u, fb + (size_t)y * stride * 4u, (size_t)w * 4u);
        }
        job->pixels = copy;
        job->width  = w;
        job->height = h;
        snprintf(job->path, sizeof(job->path), "%s", full_path);
        snprintf(job->short_label, sizeof(job->short_label), "%s", short_lbl);

        g_shot_busy = 1;
        int fb_aff = SCE_KERNEL_CPU_MASK_USER_1 | SCE_KERNEL_CPU_MASK_USER_2;
        int aff    = vrenBgCpuAffinity(fb_aff);
        SceUID thid = sceKernelCreateThread("VREN_JPG", screenshotWorkerThread,
                                            0x10000100, 0x10000, 0, aff, NULL);
        if (thid < 0 && aff != fb_aff) {
            thid = sceKernelCreateThread("VREN_JPG", screenshotWorkerThread,
                                         0x10000100, 0x10000, 0, fb_aff, NULL);
        }
        if (thid >= 0) {
            if (sceKernelStartThread(thid, sizeof(job), &job) >= 0) {
                g_shot_flash_frames = 6;
                return;
            }
            sceKernelDeleteThread(thid);
        }
        g_shot_busy = 0;
        free(copy);
        free(job);
    } else {
        free(copy);
        free(job);
    }

    /* Zero-heap fallback: encode synchronously directly from front buffer */
    bool ok = vrenWriteJpegRgba(full_path, fb, w, h, stride, 88);
    g_shot_flash_frames = 6;
    if (ok) {
        char msg[128];
        snprintf(msg, sizeof(msg), "Saved -> %s", short_lbl);
        setToast(msg);
    } else {
        setToast("Screenshot save failed");
    }
}

/* --- Compact Telemetry Support Report (Save Logs.txt) --- */

static void liveLogDrainToDisk(void) {
    if (!g_llog_path[0] || !g_llog_mtx_ready) return;
    char tmp[1024];
    uint32_t total = 0u;
    sceKernelLockLwMutex(&g_llog_mtx, 1, NULL);
    while (g_llog_tail != g_llog_head && total < sizeof(tmp)) {
        uint32_t avail = (g_llog_head - g_llog_tail) & (VREN_LLOG_RING_SIZE - 1u);
        uint32_t cont  = VREN_LLOG_RING_SIZE - g_llog_tail;
        uint32_t take  = avail < cont ? avail : cont;
        if (take > sizeof(tmp) - total) take = sizeof(tmp) - total;
        memcpy(tmp + total, g_llog_ring + g_llog_tail, take);
        g_llog_tail = (g_llog_tail + take) & (VREN_LLOG_RING_SIZE - 1u);
        total += take;
    }
    sceKernelUnlockLwMutex(&g_llog_mtx, 1);
    if (total == 0u) return;

    int flags = SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND;
    if (g_llog_written + total > VREN_LLOG_MAX_BYTES) {
        flags = SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC;
        g_llog_written = 0u;
    }
    SceUID fd = sceIoOpen(g_llog_path, flags, 0777);
    if (fd >= 0) {
        sceIoWrite(fd, tmp, total);
        sceIoClose(fd);
        g_llog_written += total;
    }
}

static int liveLogWorkerThread(SceSize args, void *argp) {
    (void)args; (void)argp;
    while (!g_llog_stop) {
        liveLogDrainToDisk();
        sceKernelDelayThread(500000);
    }
    liveLogDrainToDisk();
    return 0;
}

static void liveLogEnqueue(const char *s, size_t len) {
    if (!g_vren.ov.live_log_enabled || !g_llog_mtx_ready || !s || len == 0u) return;
    if (len >= VREN_LLOG_RING_SIZE) len = VREN_LLOG_RING_SIZE - 1u;
    sceKernelLockLwMutex(&g_llog_mtx, 1, NULL);
    uint32_t used = (g_llog_head - g_llog_tail) & (VREN_LLOG_RING_SIZE - 1u);
    uint32_t free_sp = VREN_LLOG_RING_SIZE - 1u - used;
    if (len <= free_sp) {
        uint32_t cont = VREN_LLOG_RING_SIZE - g_llog_head;
        if (len <= cont) {
            memcpy(g_llog_ring + g_llog_head, s, len);
        } else {
            memcpy(g_llog_ring + g_llog_head, s, cont);
            memcpy(g_llog_ring, s + cont, len - cont);
        }
        g_llog_head = (g_llog_head + (uint32_t)len) & (VREN_LLOG_RING_SIZE - 1u);
    }
    sceKernelUnlockLwMutex(&g_llog_mtx, 1);
}

static bool liveLogStart(void) {
    if (g_llog_thr >= 0) return true;
    if (!vrenSaveSupportLog(g_llog_path, sizeof(g_llog_path))) return false;
    g_llog_written = 512u;
    g_llog_head = g_llog_tail = 0u;
    g_llog_stop = 0;
    if (!g_llog_mtx_ready) {
        sceKernelCreateLwMutex(&g_llog_mtx, "vren_llog", 0, 0, NULL);
        g_llog_mtx_ready = true;
    }
    int fb_aff = SCE_KERNEL_CPU_MASK_USER_1 | SCE_KERNEL_CPU_MASK_USER_2;
    int aff    = vrenBgCpuAffinity(fb_aff);
    g_llog_thr = sceKernelCreateThread("VREN_LOG", liveLogWorkerThread,
                                       0x10000100, 0x4000, 0, aff, NULL);
    if (g_llog_thr < 0 && aff != fb_aff) {
        g_llog_thr = sceKernelCreateThread("VREN_LOG", liveLogWorkerThread,
                                           0x10000100, 0x4000, 0, fb_aff, NULL);
    }
    if (g_llog_thr >= 0) {
        sceKernelStartThread(g_llog_thr, 0, NULL);
    }
    return true;
}

static void liveLogStop(void) {
    if (g_llog_thr >= 0) {
        g_llog_stop = 1;
        sceKernelWaitThreadEnd(g_llog_thr, NULL, NULL);
        sceKernelDeleteThread(g_llog_thr);
        g_llog_thr = -1;
    }
    liveLogDrainToDisk();
}

void vrenReportEvent(uint16_t code, uint32_t a, uint32_t b) {
    SceUInt64 now = sceKernelGetProcessTimeWide();
    if (g_ev_boot_us == 0ULL) g_ev_boot_us = now;
    uint32_t t_ms = (uint32_t)((now - g_ev_boot_us) / 1000ULL);
    uint32_t slot = __atomic_fetch_add(&g_ev_count, 1u, __ATOMIC_RELAXED) & (VREN_EV_RING_CAP - 1u);
    g_ev_ring[slot].t_ms = t_ms;
    g_ev_ring[slot].code = code;
    g_ev_ring[slot].pad  = 0u;
    g_ev_ring[slot].a    = a;
    g_ev_ring[slot].b    = b;
    if (g_vren.ov.live_log_enabled && g_llog_mtx_ready) {
        char line[64];
        int n = snprintf(line, sizeof(line), "EV %u.%u %04X %u %u\n",
                         (unsigned)(t_ms / 1000u), (unsigned)((t_ms % 1000u) / 100u),
                         (unsigned)code, (unsigned)a, (unsigned)b);
        if (n > 0) liveLogEnqueue(line, (size_t)n);
    }
}

bool vrenSaveSupportLog(char *out_path, size_t out_cap) {
    char root[64];
    getRootDir(root, sizeof(root));
    sceIoMkdir("ux0:data", 0777);
    sceIoMkdir(root, 0777);

    char log_dir[96];
    snprintf(log_dir, sizeof(log_dir), "%s/logs", root);
    sceIoMkdir(log_dir, 0777);

    const char *tid = g_vren.ov.title_id[0] ? g_vren.ov.title_id : "APP";
    char full_path[160];
    snprintf(full_path, sizeof(full_path), "%s/%s_logs.txt", log_dir, tid);

    if (out_path && out_cap > 0u) {
        snprintf(out_path, out_cap, "%s", full_path);
    }

    SceUID fd = sceIoOpen(full_path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    if (fd < 0) return false;

    SceUInt64 now = sceKernelGetProcessTimeWide();
    if (g_ev_boot_us == 0ULL) g_ev_boot_us = now;
    uint32_t up_s = (uint32_t)((now - g_ev_boot_us) / 1000000ULL);
    float cavg = (g_cpu_pct[0] + g_cpu_pct[1] + g_cpu_pct[2] + g_cpu_pct[3]) * 0.25f;
    float cpk  = g_cpu_pct[0];
    for (int c = 1; c < 4; ++c) if (g_cpu_pct[c] > cpk) cpk = g_cpu_pct[c];

    char buf[2048];
    int n = snprintf(buf, sizeof(buf),
        "# Log\n"
        "ID: %s\n"
        "B: %c\n"
        "V: %d.%d.%d\n"
        "T: %us\n"
        "MODE: %ux%u b%u m%d v%d\n"
        "FPS: %.1f (%.1f..%.1f) ms=%.1f\n"
        "CPU: %.0f%%/%.0f%% [%.0f %.0f %.0f %.0f]\n"
        "CLK: %d/%d/%d\n"
        "BAT: %d%% %dC %.2fW\n"
        "MEM: V=%.0f/%uM R=%.0f/%uM S=%uK\n"
        "CNT: d=%u t=%u\n",
        tid,
#ifdef VREN_DEV_TOOLS
        'D',
#else
        'R',
#endif
        VREN_VERSION_MAJOR, VREN_VERSION_MINOR, VREN_VERSION_PATCH,
        (unsigned)up_s,
        (unsigned)g_vren.fb_width, (unsigned)g_vren.fb_height,
        (unsigned)g_vren.num_buffers, (int)vrenGetMsaaMode(), (int)g_vren.ov.vsync_mode,
        g_fps, g_fps_min, g_fps_max, g_ms_avg,
        cavg, cpk, g_cpu_pct[0], g_cpu_pct[1], g_cpu_pct[2], g_cpu_pct[3],
        g_arm_mhz, g_gpu_mhz, g_bus_mhz,
        g_bat_pct, g_bat_temp, (g_bat_watts >= 0.0f) ? g_bat_watts : 0.0f,
        g_vram_used_mb, (unsigned)g_sys_vram_tot_mb,
        g_ram_used_mb, (unsigned)g_sys_ram_tot_mb,
        (unsigned)(vrenScratchUsed() >> 10),
        (unsigned)g_vren.frame_draws, (unsigned)g_vren.frame_tris);
    if (n > 0) {
        if ((size_t)n >= sizeof(buf)) n = (int)sizeof(buf) - 1;
        sceIoWrite(fd, buf, (SceSize)n);
    }

    uint32_t hn = g_fps_hist_n;
    if (hn > 0u) {
        uint32_t show = (hn < 30u) ? hn : 30u;
        uint32_t start = (hn > 30u) ? (hn - 30u) : 0u;
        int p = snprintf(buf, sizeof(buf), "H30:");
        for (uint32_t i = 0u; i < show && p + 6 < (int)sizeof(buf); ++i) {
            p += snprintf(buf + p, sizeof(buf) - (size_t)p, " %u", (unsigned)g_fps_hist[(start + i) % 30u]);
        }
        if (p + 2 < (int)sizeof(buf)) { buf[p++] = '\n'; buf[p] = '\0'; }
        sceIoWrite(fd, buf, (SceSize)p);
    }

    uint32_t ec = __atomic_load_n(&g_ev_count, __ATOMIC_ACQUIRE);
    uint32_t show_ev = (ec < VREN_EV_RING_CAP) ? ec : VREN_EV_RING_CAP;
    uint32_t ev_start = (ec > VREN_EV_RING_CAP) ? (ec - VREN_EV_RING_CAP) : 0u;
    int ep = snprintf(buf, sizeof(buf), "EV(%u):\n", (unsigned)show_ev);
    for (uint32_t i = 0u; i < show_ev && ep + 48 < (int)sizeof(buf); ++i) {
        const VrenEvEntry *ev = &g_ev_ring[(ev_start + i) & (VREN_EV_RING_CAP - 1u)];
        ep += snprintf(buf + ep, sizeof(buf) - (size_t)ep, "%u.%u %04X %u %u\n",
                       (unsigned)(ev->t_ms / 1000u), (unsigned)((ev->t_ms % 1000u) / 100u),
                       (unsigned)ev->code, (unsigned)ev->a, (unsigned)ev->b);
    }
    if (ep > 0) sceIoWrite(fd, buf, (SceSize)ep);

    sceIoClose(fd);
    return true;
}

#ifdef VREN_DEV_TOOLS
/* --- Dev Tools Diagnostics --- */

static void dumpResourcesReport(void) {
    sceIoMkdir("ux0:data", 0777);
    sceIoMkdir("ux0:data/vitarender", 0777);
    const char *tid = g_vren.ov.title_id[0] ? g_vren.ov.title_id : "VREN";
    char path[128];
    snprintf(path, sizeof(path), "ux0:data/vitarender/res_%s.txt", tid);
    SceUID fd = sceIoOpen(path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    if (fd < 0) {
        setToast("Resource dump failed");
        return;
    }

    char line[256];
    VrenMemStats vm, rm;
    vrenGetMemStats(VREN_MEM_VRAM, &vm);
    vrenGetMemStats(VREN_MEM_RAM,  &rm);
    int n = snprintf(line, sizeof(line),
                     "=== VitaRender Resource Inspector (%s, frame %llu) ===\n"
                     "VRAM: used=%u/%u KiB (peak=%u KiB, allocs=%u)\n"
                     "RAM : used=%u/%u KiB (peak=%u KiB, allocs=%u)\n"
                     "Shader cache: hits=%u misses=%u\n\n"
                     "--- Live Textures ---\n",
                     tid, (unsigned long long)g_vren.frame_index,
                     vm.used_bytes >> 10, vm.total_bytes >> 10, vm.peak_used_bytes >> 10, vm.alloc_count,
                     rm.used_bytes >> 10, rm.total_bytes >> 10, rm.peak_used_bytes >> 10, rm.alloc_count,
                     g_vren.shader_cache_hits, g_vren.shader_cache_misses);
    if (n > 0) sceIoWrite(fd, line, (SceSize)n);

    uint32_t tex_count = 0, tex_bytes = 0;
    for (uint32_t i = 1; i < VREN_MAX_TEXTURES; ++i) {
        VrenTextureObj *t = &g_vren.textures[i];
        if (!t->used || !t->valid) continue;
        uint32_t bytes = t->alloc_bytes ? t->alloc_bytes : (t->stride_px * t->height * t->bpp);
        tex_count++;
        tex_bytes += bytes;
        n = snprintf(line, sizeof(line),
                     "tex=%4u %4ux%-4u stride=%-4u bpp=%u mips=%u swiz=%d fbo=%d fmt=0x%08X (%u KiB)\n",
                     i, t->width, t->height, t->stride_px, t->bpp, t->mip_count,
                     t->is_swizzled ? 1 : 0, t->is_fbo_target ? 1 : 0,
                     (unsigned)t->gxm_fmt, (bytes + 1023u) >> 10);
        if (n > 0) sceIoWrite(fd, line, (SceSize)n);
    }
    n = snprintf(line, sizeof(line), "Total live textures: %u (%u KiB)\n\n--- Linked Shader Programs ---\n",
                 tex_count, tex_bytes >> 10);
    if (n > 0) sceIoWrite(fd, line, (SceSize)n);

    for (uint32_t i = 1; i < VREN_MAX_PROGRAMS; ++i) {
        VrenProgramObj *p = &g_vren.programs[i];
        if (!p->used || !p->linked) continue;
        int vp_cnt = 0, fp_cnt = 0;
        for (int k = 0; k < VREN_MAX_VP_CACHE; ++k) if (p->vp_cache[k].valid) vp_cnt++;
        for (int k = 0; k < VREN_MAX_FP_CACHE; ++k) if (p->fp_cache[k].valid) fp_cnt++;
        n = snprintf(line, sizeof(line),
                     "prog=%2u v_ubuf=%4uB f_ubuf=%4uB uniforms=%2u samplers=%u attrs=%u vp_variants=%d fp_variants=%d\n",
                     i, p->v_ubuf_size, p->f_ubuf_size, p->uniform_count, p->sampler_count,
                     p->reflected_attr_count, vp_cnt, fp_cnt);
        if (n > 0) sceIoWrite(fd, line, (SceSize)n);
    }
    sceIoClose(fd);
    char toast[128];
    snprintf(toast, sizeof(toast), "Saved -> res_%s.txt", tid);
    setToast(toast);
}

static int cmpFloatAsc(const void *a, const void *b) {
    float fa = *(const float *)a;
    float fb = *(const float *)b;
    return (fa < fb) ? -1 : ((fa > fb) ? 1 : 0);
}

static void flushPerfRecording(void) {
    if (!g_perf_samples || g_perf_rec_n <= 0) {
        g_perf_rec_on = false;
        g_perf_rec_n  = 0;
        return;
    }
    sceIoMkdir("ux0:data", 0777);
    sceIoMkdir("ux0:data/vitarender", 0777);
    char path[128];
    snprintf(path, sizeof(path), "ux0:data/vitarender/perf_%s.txt",
             g_vren.ov.title_id[0] ? g_vren.ov.title_id : "VREN");
    SceUID fd = sceIoOpen(path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    if (fd < 0) {
        g_perf_rec_on = false;
        g_perf_rec_n  = 0;
        setToast("Perf report write failed");
        return;
    }

    int count = g_perf_rec_n;
    float *ms_sorted = (float *)malloc((size_t)count * sizeof(float));
    double sum_ms = 0, sum_draws = 0, sum_vbo = 0, sum_cli = 0, sum_tris = 0;
    double sum_fbo = 0, sum_ubuf = 0, sum_scr = 0, sum_cpu = 0, sum_cpu_pk = 0;
    uint32_t tot_vp_miss = 0, tot_fp_miss = 0, tot_tex_up = 0, over20 = 0, over33 = 0;
    float max_ms = 0.0f;

    for (int i = 0; i < count; ++i) {
        VrenPerfSample *s = &g_perf_samples[i];
        if (ms_sorted) ms_sorted[i] = s->ms;
        sum_ms     += s->ms;
        sum_draws  += s->draws;
        sum_vbo    += s->vbo_draws;
        sum_cli    += s->client_draws;
        sum_tris   += s->tris;
        sum_fbo    += s->fbo_sw;
        sum_ubuf   += s->ubuf_kb;
        sum_scr    += s->scratch_kb;
        sum_cpu    += s->cpu_avg;
        sum_cpu_pk += s->cpu_peak;
        tot_vp_miss += s->vp_miss;
        tot_fp_miss += s->fp_miss;
        tot_tex_up  += s->tex_up;
        if (s->ms > 20.0f) over20++;
        if (s->ms > 33.3f) over33++;
        if (s->ms > max_ms) max_ms = s->ms;
    }

    float p50 = 0, p95 = 0, p99 = 0;
    if (ms_sorted) {
        qsort(ms_sorted, (size_t)count, sizeof(float), cmpFloatAsc);
        p50 = ms_sorted[count / 2];
        p95 = ms_sorted[(count * 95) / 100];
        p99 = ms_sorted[(count * 99) / 100];
        free(ms_sorted);
    }

    double avg_ms     = sum_ms / (double)count;
    double avg_fps    = (avg_ms > 0.01) ? (1000.0 / avg_ms) : 0.0;
    double avg_draws  = sum_draws / (double)count;
    double avg_ubuf   = sum_ubuf / (double)count;
    double avg_fbo    = sum_fbo / (double)count;
    double avg_cpu    = sum_cpu / (double)count;
    double avg_cpu_pk = sum_cpu_pk / (double)count;

    const char *hint = "Balanced / running smoothly";
    if (tot_vp_miss + tot_fp_miss > 10u)                         hint = "Shader variant patching mid-gameplay (VP/FP cache misses)";
    else if (avg_fbo > 5.0)                                      hint = "High FBO scene switches per frame (SGX543 tile flush overhead)";
    else if (avg_ubuf > 400.0)                                   hint = "High UBO bandwidth to uncached ring (reduce uniform buffer size)";
    else if (avg_draws > 450.0)                                  hint = "High draw-call count (>450/frame) - batch or cull geometry";
    else if ((avg_cpu > 85.0 || avg_cpu_pk > 90.0) && avg_ms > 18.0) hint = "Single-core CPU-bound (CPU_pk >90%; toggle Null-GPU to verify)";
    else if (avg_ms > 18.0)                                      hint = "Likely GPU fillrate/shader-bound (verify with Null-GPU toggle)";

    char line[1024];
    int n = snprintf(line, sizeof(line),
                     "=== VitaRender AI Perf Report (%s) ===\n"
                     "Frames: %d | Avg FPS: %.1f | ms avg=%.2f p50=%.2f p95=%.2f p99=%.2f max=%.2f\n"
                     "Drops : >20ms=%u  >33ms=%u\n"
                     "Draws : avg=%.1f (VBO=%.1f Client=%.1f) | Tris avg=%.0f | FBO sw/f=%.2f\n"
                     "GPU BW: UBO=%.1f KiB/f | Scratch=%.1f KiB/f | VP_miss=%u FP_miss=%u | TexUploads=%u\n"
                     "System: CPU_avg=%.0f%% CPU_pk=%.0f%% | VSync=%d | Clocks=%d/%d/%d MHz | VRAM_free=%u KiB | RAM_free=%u KiB\n"
                     "Hint  : %s\n\n"
                     "frame,ms,draws,vbo,client,tris,fbo_sw,ubuf_kb,scratch_kb,vp_miss,fp_miss,tex_up,cpu_avg,cpu_pk\n",
                     g_vren.ov.title_id, count, avg_fps, avg_ms, p50, p95, p99, max_ms,
                     over20, over33, avg_draws, sum_vbo / count, sum_cli / count, sum_tris / count, avg_fbo,
                     avg_ubuf, sum_scr / count, tot_vp_miss, tot_fp_miss, tot_tex_up,
                     avg_cpu, avg_cpu_pk, g_vren.ov.vsync_mode, g_arm_mhz, g_gpu_mhz, g_bus_mhz,
                     vrenMemFree(VREN_MEM_VRAM) >> 10, vrenMemFree(VREN_MEM_RAM) >> 10, hint);
    if (n > 0) {
        if ((size_t)n >= sizeof(line)) n = (int)(sizeof(line) - 1u);
        sceIoWrite(fd, line, (SceSize)n);
    }

    for (int i = 0; i < count; ++i) {
        VrenPerfSample *s = &g_perf_samples[i];
        n = snprintf(line, sizeof(line), "%d,%.2f,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u\n",
                     i, s->ms, s->draws, s->vbo_draws, s->client_draws, s->tris,
                     s->fbo_sw, s->ubuf_kb, s->scratch_kb, s->vp_miss, s->fp_miss,
                     s->tex_up, s->cpu_avg, s->cpu_peak);
        if (n > 0) sceIoWrite(fd, line, (SceSize)n);
    }

    sceIoClose(fd);
    g_perf_rec_on = false;
    g_perf_rec_n  = 0;
    {
        const char *tid = g_vren.ov.title_id[0] ? g_vren.ov.title_id : "VREN";
        char toast[128];
        snprintf(toast, sizeof(toast), "Perf report saved -> perf_%s.txt", tid);
        setToast(toast);
    }
}
#endif /* VREN_DEV_TOOLS */


/* --- Overlay Initialization & Shutdown --- */

void vrenOverlayInit(void) {
    memset(&g_vren.ov, 0, sizeof(g_vren.ov));
    g_vren.ov.vsync_mode         = g_vren.cfg.wait_vblank ? 0 : 1;
    g_vren.ov.splash_enabled     = true;
    g_vren.ov.splash_sound       = true;
    g_vren.ov.touch_shot_enabled = true;
    g_vren.ov.game_theme_rgb = g_pre_theme_rgb
                             ? g_pre_theme_rgb
                             : (g_vren.cfg.theme_color_rgb ? (g_vren.cfg.theme_color_rgb & 0xFFFFFFu) : 0x38B6FFu);
    g_vren.ov.ui_theme       = VREN_THEME_GAME_DEFAULT;
    g_vren.ov.hud_show_graph = true;
    g_vren.ov.hud_show_cpu   = true;
    g_vren.ov.hud_show_gpu   = true;
    g_vren.ov.hud_show_mem   = true;
    g_vren.ov.dump_fd        = -1;

    char tid[16];
    memset(tid, 0, sizeof(tid));
    if (sceAppMgrAppParamGetString(0, 12, tid, sizeof(tid)) >= 0 && tid[0]) {
        snprintf(g_vren.ov.title_id, sizeof(g_vren.ov.title_id), "%s", tid);
    } else {
        snprintf(g_vren.ov.title_id, sizeof(g_vren.ov.title_id), "VRENAPP");
    }

    g_sys_ram_tot_mb  = detectSysRamTotalMb();
    g_sys_vram_tot_mb = 128u;
    sampleSystemMemory();

    loadPerGameConfig();
    if (g_vren.ov.live_log_enabled) {
        liveLogStart();
    }
    if (g_vren.ov.msaa_override > 0) {
        VrenMsaaMode want = (VrenMsaaMode)(g_vren.ov.msaa_override - 1);
        vrenGxmApplyMsaaMode(want);
    }
#ifdef VREN_DEV_TOOLS
    loadDevConfig();
#endif

    if (!g_vren.shacccg_ready) return;

    g_vren.use_common_shader_cache = true;
    GLuint vs = glCreateShader(GL_VERTEX_SHADER);
    GLuint fs = glCreateShader(GL_FRAGMENT_SHADER);
    const char *vsrc = k_ui_vs;
    const char *fsrc = k_ui_fs;
    glShaderSource(vs, 1, &vsrc, NULL);
    glShaderSource(fs, 1, &fsrc, NULL);
    glCompileShader(vs);
    glCompileShader(fs);
    g_vren.use_common_shader_cache = false;
    GLint ok_v = 0, ok_f = 0;
    glGetShaderiv(vs, GL_COMPILE_STATUS, &ok_v);
    glGetShaderiv(fs, GL_COMPILE_STATUS, &ok_f);
    if (!ok_v || !ok_f) {
        glDeleteShader(vs);
        glDeleteShader(fs);
        return;
    }

    g_ui_prog = glCreateProgram();
    glAttachShader(g_ui_prog, vs);
    glAttachShader(g_ui_prog, fs);
    glBindAttribLocation(g_ui_prog, 0, "a_pos");
    glBindAttribLocation(g_ui_prog, 1, "a_uv");
    glBindAttribLocation(g_ui_prog, 2, "a_col");
    glLinkProgram(g_ui_prog);
    glDeleteShader(vs);
    glDeleteShader(fs);

    g_ui_u_scale = glGetUniformLocation(g_ui_prog, "u_inv_size");
    glUseProgram(g_ui_prog);
    GLint u_tex = glGetUniformLocation(g_ui_prog, "u_tex");
    if (u_tex >= 0) glUniform1i(u_tex, 0);
    glUseProgram(0);

    /* Unpack 4-bit smooth anti-aliased Inter SemiBold (SIL OFL 1.1) alpha atlas into a 256x128 GL_ALPHA texture */
    uint32_t npix = VREN_FONT_ATLAS_W * VREN_FONT_ATLAS_H;
    uint8_t *alpha_px = (uint8_t *)malloc(npix);
    if (alpha_px) {
        for (uint32_t i = 0; i < npix; i += 2u) {
            uint8_t b = k_vren_font_nibble[i >> 1];
            alpha_px[i + 0u] = (uint8_t)((b & 0x0Fu) * 17u);
            alpha_px[i + 1u] = (uint8_t)((b >> 4)    * 17u);
        }
        glGenTextures(1, &g_ui_font_tex);
        glBindTexture(GL_TEXTURE_2D, g_ui_font_tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_ALPHA,
                     (GLsizei)VREN_FONT_ATLAS_W, (GLsizei)VREN_FONT_ATLAS_H,
                     0, GL_ALPHA, GL_UNSIGNED_BYTE, alpha_px);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glBindTexture(GL_TEXTURE_2D, 0);
        free(alpha_px);
    }

    g_ui_verts = (UiVert *)malloc(UI_MAX_VERTS * sizeof(UiVert));
    if (!g_ui_verts || !g_ui_font_tex) return;

    for (int i = 0; i < HIST_N; ++i) g_ft_hist[i] = 16.66f;
    g_last_swap_us = sceKernelGetProcessTimeWide();
    g_stat_ts_us   = g_last_swap_us;
    g_vren.ov.ready = true;
}

void vrenOverlayShutdown(void) {
    liveLogStop();
    if (g_llog_mtx_ready) {
        sceKernelDeleteLwMutex(&g_llog_mtx);
        g_llog_mtx_ready = false;
    }
    for (int i = 0; i < 50 && g_shot_busy; ++i) {
        sceKernelDelayThread(10000);
    }
    if (g_vren.ov.dump_fd >= 0) {
        sceIoClose(g_vren.ov.dump_fd);
        g_vren.ov.dump_fd = -1;
    }
#ifdef VREN_DEV_TOOLS
    free(g_perf_samples);
    g_perf_samples = NULL;
    g_perf_rec_on  = false;
    g_perf_rec_n   = 0;
#endif
    vrenInputSetMenuOpen(false);
    if (g_ui_prog != 0) {
        glDeleteProgram(g_ui_prog);
        g_ui_prog = 0;
    }
    if (g_ui_font_tex != 0) {
        glDeleteTextures(1, &g_ui_font_tex);
        g_ui_font_tex = 0;
    }
    free(g_ui_verts);
    g_ui_verts      = NULL;
    g_vren.ov.ready = false;
}

/* --- Public internal 2D batched UI helpers (also used by vren_splash.c!) --- */

void vrenOverlayBeginUi(void) {
    vrenBatchFlushIfPending();
    g_ui_vcount       = 0;
    g_saved_ui_st     = g_vren.st;
    g_saved_wire      = g_vren.ov.wireframe;
    g_saved_depth_dis = g_vren.ov.depth_disable;
    g_saved_opaque    = g_vren.ov.force_opaque;
    g_saved_null_gpu  = g_vren.ov.null_gpu;
    g_saved_batch_en  = g_vren.batch_enabled;
    g_saved_cull_ov   = g_vren.ov.cull_override;

    g_vren.ov.wireframe           = false;
    g_vren.ov.depth_disable       = false;
    g_vren.ov.force_opaque        = false;
    g_vren.ov.null_gpu            = false;
    g_vren.batch_enabled          = false;
    g_vren.ov.cull_override       = 0;
    g_vren.st.blend_dirty         = true;
    g_vren.st.attrib_layout_dirty = true;
    g_vren.cached_vp_valid        = false;
    g_vren.cached_cli_vp_valid    = false;
    g_vren.cached_fp              = NULL;
}

static inline uint8_t uiF2U8(float v) {
    if (v <= 0.0f) return 0u;
    if (v >= 1.0f) return 255u;
    return (uint8_t)(v * 255.0f + 0.5f);
}

static inline void uiPushQuad(float x0, float y0, float x1, float y1,
                              float u0, float v0, float u1, float v1,
                              float r, float g, float b, float a)
{
    if (!g_ui_verts || g_ui_vcount + 6u > UI_MAX_VERTS) return;
    uint8_t cr = uiF2U8(r), cg = uiF2U8(g), cb = uiF2U8(b), ca = uiF2U8(a);
    UiVert *v = &g_ui_verts[g_ui_vcount];
    v[0] = (UiVert){ x0, y0, u0, v0, cr, cg, cb, ca };
    v[1] = (UiVert){ x1, y0, u1, v0, cr, cg, cb, ca };
    v[2] = (UiVert){ x1, y1, u1, v1, cr, cg, cb, ca };
    v[3] = (UiVert){ x0, y0, u0, v0, cr, cg, cb, ca };
    v[4] = (UiVert){ x1, y1, u1, v1, cr, cg, cb, ca };
    v[5] = (UiVert){ x0, y1, u0, v1, cr, cg, cb, ca };
    g_ui_vcount += 6u;
}

void vrenOverlayDrawRect(float x, float y, float w, float h, float r, float g, float b, float a) {
    uiPushQuad(x, y, x + w, y + h,
               ATLAS_WHITE_U, ATLAS_WHITE_V, ATLAS_WHITE_U, ATLAS_WHITE_V,
               r, g, b, a);
}

void vrenOverlayDrawLine(float x0, float y0, float x1, float y1, float thick,
                         float r, float g, float b, float a)
{
    if (!g_ui_verts || g_ui_vcount + 6u > UI_MAX_VERTS) return;
    float dx = x1 - x0;
    float dy = y1 - y0;
    float len = sqrtf(dx * dx + dy * dy);
    if (len < 0.01f) return;
    float nx = -dy / len * (thick * 0.5f);
    float ny =  dx / len * (thick * 0.5f);
    uint8_t cr = uiF2U8(r), cg = uiF2U8(g), cb = uiF2U8(b), ca = uiF2U8(a);
    UiVert *v = &g_ui_verts[g_ui_vcount];
    v[0] = (UiVert){ x0 + nx, y0 + ny, ATLAS_WHITE_U, ATLAS_WHITE_V, cr, cg, cb, ca };
    v[1] = (UiVert){ x1 + nx, y1 + ny, ATLAS_WHITE_U, ATLAS_WHITE_V, cr, cg, cb, ca };
    v[2] = (UiVert){ x1 - nx, y1 - ny, ATLAS_WHITE_U, ATLAS_WHITE_V, cr, cg, cb, ca };
    v[3] = (UiVert){ x0 + nx, y0 + ny, ATLAS_WHITE_U, ATLAS_WHITE_V, cr, cg, cb, ca };
    v[4] = (UiVert){ x1 - nx, y1 - ny, ATLAS_WHITE_U, ATLAS_WHITE_V, cr, cg, cb, ca };
    v[5] = (UiVert){ x0 - nx, y0 - ny, ATLAS_WHITE_U, ATLAS_WHITE_V, cr, cg, cb, ca };
    g_ui_vcount += 6u;
}

static inline int mapGlyphIdx(unsigned char c) {
    if (c >= 32u && c < 32u + VREN_FONT_COUNT) return (int)(c - 32u);
    return 0;
}

float vrenOverlayMeasureText(float scale, const char *text) {
    if (!text) return 0.0f;
    float w = 0.0f;
    for (const unsigned char *p = (const unsigned char *)text; *p; ++p) {
        if (*p == '\n') break;
        w += (float)k_vren_glyphs[mapGlyphIdx(*p)].adv * scale;
    }
    return w;
}

void vrenOverlayDrawText(float x, float y, float scale,
                         float r, float g, float b, float a, const char *text)
{
    if (!text) return;
    const float inv_w = 1.0f / (float)VREN_FONT_ATLAS_W;
    const float inv_h = 1.0f / (float)VREN_FONT_ATLAS_H;
    float cx = x;
    float cy = y;
    for (const unsigned char *p = (const unsigned char *)text; *p; ++p) {
        if (*p == '\n') {
            cx = x;
            cy += (float)VREN_FONT_LINE_H * scale;
            continue;
        }
        const VrenGlyph *gl = &k_vren_glyphs[mapGlyphIdx(*p)];
        if (gl->w > 0 && gl->h > 0) {
            float gx0 = cx + (float)gl->xoff * scale;
            float gy0 = cy + (float)gl->yoff * scale;
            float gx1 = gx0 + (float)gl->w * scale;
            float gy1 = gy0 + (float)gl->h * scale;
            float u0  = (float)gl->x * inv_w;
            float v0  = (float)gl->y * inv_h;
            float u1  = (float)(gl->x + gl->w) * inv_w;
            float v1  = (float)(gl->y + gl->h) * inv_h;
            uiPushQuad(gx0, gy0, gx1, gy1, u0, v0, u1, v1, r, g, b, a);
        }
        cx += (float)gl->adv * scale;
    }
}

void vrenOverlayEndUi(void) {
    if (g_ui_vcount > 0 && g_ui_prog != 0 && g_ui_font_tex != 0) {
        bool was_dump = g_vren.ov.dump_active;
        g_vren.ov.dump_active = false;

        glViewport(0, 0, (GLsizei)g_vren.fb_width, (GLsizei)g_vren.fb_height);
        glDisable(GL_SCISSOR_TEST);
        glDisable(GL_DEPTH_TEST);
        glDepthMask(GL_FALSE);
        glDisable(GL_CULL_FACE);
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        glBlendEquation(GL_FUNC_ADD);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);

        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, g_ui_font_tex);
        glUseProgram(g_ui_prog);
        glUniform2f(g_ui_u_scale, 2.0f / (float)g_vren.fb_width, 2.0f / (float)g_vren.fb_height);

        glBindBuffer(GL_ARRAY_BUFFER, 0);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
        glEnableVertexAttribArray(0);
        glEnableVertexAttribArray(1);
        glEnableVertexAttribArray(2);
        glDisableVertexAttribArray(3);
        glVertexAttribPointer(0, 2, GL_FLOAT,         GL_FALSE, sizeof(UiVert), &g_ui_verts[0].x);
        glVertexAttribPointer(1, 2, GL_FLOAT,         GL_FALSE, sizeof(UiVert), &g_ui_verts[0].u);
        glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_TRUE,  sizeof(UiVert), &g_ui_verts[0].r);
        glDrawArrays(GL_TRIANGLES, 0, (GLsizei)g_ui_vcount);
        vrenBatchFlushIfPending();

        g_vren.ov.dump_active = was_dump;
    }

    g_vren.ov.wireframe           = g_saved_wire;
    g_vren.ov.depth_disable       = g_saved_depth_dis;
    g_vren.ov.force_opaque        = g_saved_opaque;
    g_vren.ov.null_gpu            = g_saved_null_gpu;
    g_vren.batch_enabled          = g_saved_batch_en;
    g_vren.ov.cull_override       = g_saved_cull_ov;
    g_vren.st                     = g_saved_ui_st;
    g_vren.st.dirty_mask          = VREN_DIRTY_ALL;
    g_vren.st.blend_dirty         = true;
    g_vren.st.attrib_layout_dirty = true;
    g_vren.batch_layout_valid     = false;
    g_vren.cached_vp_valid        = false;
    g_vren.cached_cli_vp_valid    = false;
    g_vren.cur_sampler_prog       = 0u;
    g_vren.cached_fp              = NULL;
    g_ui_vcount = 0;
}

/* --- Draw-Call Trace Logger --- */

void vrenOverlayOnDraw(GLenum mode, uint32_t idx_count, uint32_t tris) {
#ifdef VREN_DEV_TOOLS
    if (g_vren.ov.dump_fd < 0) return;
    GLuint tid = g_vren.st.bound_tex[0];
    uint32_t tw = 0, th = 0;
    int swiz = 0;
    if (tid != 0 && tid < VREN_MAX_TEXTURES && g_vren.textures[tid].valid) {
        tw   = g_vren.textures[tid].width;
        th   = g_vren.textures[tid].height;
        swiz = g_vren.textures[tid].is_swizzled ? 1 : 0;
    }
    char line[256];
    int n = snprintf(line, sizeof(line),
                     "#%04u fbo=%u prog=%u mode=0x%X idx=%u tris=%u tex=%u(%ux%u swiz=%d) "
                     "blend=%d(%X/%X) depth=%d/%d cull=%d/%X vbo=%u\n",
                     g_dump_count++, g_vren.scene_fbo, g_vren.st.active_program,
                     (unsigned)mode, idx_count, tris, tid, tw, th, swiz,
                     g_vren.st.blend_enabled ? 1 : 0,
                     (unsigned)g_vren.st.blend_src_rgb, (unsigned)g_vren.st.blend_dst_rgb,
                     g_vren.st.depth_test ? 1 : 0, g_vren.st.depth_mask ? 1 : 0,
                     g_vren.st.cull_enabled ? 1 : 0, (unsigned)g_vren.st.cull_mode,
                     g_vren.st.attribs[0].vbo_id);
    if (n > 0) sceIoWrite(g_vren.ov.dump_fd, line, (SceSize)n);
#else
    (void)mode; (void)idx_count; (void)tris;
#endif
}

/* --- Telemetry Sampling --- */

static void updateTelemetry(void) {
    SceUInt64 now = sceKernelGetProcessTimeWide();
    SceUInt64 dt  = (now > g_last_swap_us) ? (now - g_last_swap_us) : 16667ULL;
    g_last_swap_us = now;

    float ms = (float)dt * 1e-3f;
    if (ms < 0.1f)   ms = 0.1f;
    if (ms > 200.0f) ms = 200.0f;

    float inst_fps = 1000.0f / ms;
    if (inst_fps < g_win_fps_min) g_win_fps_min = inst_fps;
    if (inst_fps > g_win_fps_max) g_win_fps_max = inst_fps;

    g_ft_hist[g_ft_pos] = ms;
    g_ft_pos = (g_ft_pos + 1u) % HIST_N;
    if (ms > g_ms_win_max) g_ms_win_max = ms;
    g_stat_frames++;

#ifdef VREN_DEV_TOOLS
    if (g_perf_rec_on && g_perf_samples && !g_vren.ov.menu_open) {
        if (g_perf_rec_n < PERF_REC_MAX) {
            float cavg = (g_cpu_pct[0] + g_cpu_pct[1] + g_cpu_pct[2] + g_cpu_pct[3]) * 0.25f;
            float cpk  = g_cpu_pct[0];
            for (int c = 1; c < 4; ++c) if (g_cpu_pct[c] > cpk) cpk = g_cpu_pct[c];
            VrenPerfSample *s = &g_perf_samples[g_perf_rec_n++];
            s->ms           = ms;
            s->draws        = (uint16_t)(g_vren.frame_draws > 65535u ? 65535u : g_vren.frame_draws);
            s->vbo_draws    = (uint16_t)(g_vren.frame_vbo_draws > 65535u ? 65535u : g_vren.frame_vbo_draws);
            s->client_draws = (uint16_t)(g_vren.frame_client_draws > 65535u ? 65535u : g_vren.frame_client_draws);
            s->tris         = g_vren.frame_tris;
            s->fbo_sw       = (uint16_t)(g_vren.frame_fbo_switches > 65535u ? 65535u : g_vren.frame_fbo_switches);
            s->ubuf_kb      = (uint16_t)((g_vren.frame_ubuf_bytes + 1023u) >> 10);
            s->vp_miss      = (uint16_t)(g_vren.frame_vp_misses > 65535u ? 65535u : g_vren.frame_vp_misses);
            s->fp_miss      = (uint16_t)(g_vren.frame_fp_misses > 65535u ? 65535u : g_vren.frame_fp_misses);
            s->tex_up       = (uint16_t)(g_vren.frame_tex_uploads > 65535u ? 65535u : g_vren.frame_tex_uploads);
            s->scratch_kb   = (uint16_t)((vrenScratchUsed() + 1023u) >> 10);
            s->cpu_avg      = (uint8_t)cavg;
            s->cpu_peak     = (uint8_t)cpk;
        }
        if (g_perf_rec_n >= PERF_REC_MAX) {
            flushPerfRecording();
        }
    }
#endif

    SceUInt64 win_us = now - g_stat_ts_us;
    if (win_us >= 500000ULL) {
        g_fps     = (float)g_stat_frames * 1e6f / (float)win_us;
        g_ms_avg  = (g_stat_frames > 0) ? ((float)win_us * 1e-3f / (float)g_stat_frames) : 16.6f;
        g_ms_max  = g_ms_win_max;
        if (g_win_fps_min < 998.0f) g_fps_min = g_win_fps_min;
        if (g_win_fps_max > 0.1f)   g_fps_max = g_win_fps_max;
        if ((++g_fps_hist_tick & 1u) == 0u) {
            int f_int = (int)(g_fps + 0.5f);
            if (f_int < 0) f_int = 0;
            if (f_int > 255) f_int = 255;
            g_fps_hist[g_fps_hist_n % 30u] = (uint8_t)f_int;
            g_fps_hist_n++;
        }

        g_ms_win_max  = 0.0f;
        g_win_fps_min = 999.0f;
        g_win_fps_max = 0.0f;
        g_stat_frames = 0;
        g_stat_ts_us  = now;

        bool need_sys = (g_vren.ov.hud_mode != 0) || g_vren.ov.menu_open || g_vren.ov.live_log_enabled;
#ifdef VREN_DEV_TOOLS
        if (g_perf_rec_on) need_sys = true;
#endif
        if (!need_sys) {
            g_has_sysinfo = false;
            return;
        }

        SceKernelSystemInfo si;
        memset(&si, 0, sizeof(si));
        si.size = sizeof(si);
        if (sceKernelGetSystemInfo(&si) == 0) {
            if (g_has_sysinfo) {
                for (int c = 0; c < 4; ++c) {
                    SceUInt64 cur_idle = si.cpuInfo[c].idleClock;
                    SceUInt64 d_idle = (cur_idle >= g_prev_idle[c]) ? (cur_idle - g_prev_idle[c]) : 0ULL;
                    float idle_frac = (float)d_idle / (float)win_us;
                    if (idle_frac < 0.0f) idle_frac = 0.0f;
                    if (idle_frac > 1.0f) idle_frac = 1.0f;
                    g_cpu_pct[c] = (1.0f - idle_frac) * 100.0f;
                    g_prev_idle[c] = cur_idle;
                }
            } else {
                for (int c = 0; c < 4; ++c) g_prev_idle[c] = si.cpuInfo[c].idleClock;
                g_has_sysinfo = true;
            }
        }

        g_arm_mhz     = scePowerGetArmClockFrequency();
        g_gpu_mhz     = scePowerGetGpuClockFrequency();
        g_bus_mhz     = scePowerGetBusClockFrequency();
        g_bat_pct     = scePowerGetBatteryLifePercent();
        g_bat_temp    = scePowerGetBatteryTemp() / 100;
        g_bat_chg     = scePowerIsBatteryCharging();
        g_bat_volt_mv = scePowerGetBatteryVolt();
        g_bat_rem_mah = scePowerGetBatteryRemainCapacity();
        g_bat_min     = scePowerGetBatteryLifeTime();
        if (!g_bat_chg && g_bat_min > 0 && g_bat_rem_mah > 0 && g_bat_volt_mv > 0) {
            float ma = ((float)g_bat_rem_mah * 60.0f) / (float)g_bat_min;
            g_bat_watts = ((float)g_bat_volt_mv * ma) * 1e-6f;
            if (g_bat_watts > 9.9f) g_bat_watts = 9.9f;
        } else {
            g_bat_watts = -1.0f;
        }

        sampleSystemMemory();

        /* Periodic crash-safe live log heartbeat every 2 seconds (Core 3 async flush) */
        if (g_vren.ov.live_log_enabled && (g_fps_hist_tick & 3u) == 0u) {
            if (g_ev_boot_us == 0ULL) g_ev_boot_us = now;
            uint32_t up_s = (uint32_t)((now - g_ev_boot_us) / 1000000ULL);
            float cavg = (g_cpu_pct[0] + g_cpu_pct[1] + g_cpu_pct[2] + g_cpu_pct[3]) * 0.25f;
            float cpk  = g_cpu_pct[0];
            for (int c = 1; c < 4; ++c) if (g_cpu_pct[c] > cpk) cpk = g_cpu_pct[c];
            char line[192];
            int n = snprintf(line, sizeof(line),
                             "T=%us FPS=%.1f (%.0f..%.0f) ms=%.1f CPU=%.0f/%.0f [%.0f %.0f %.0f %.0f] V=%.0fM R=%.0fM d=%u t=%u\n",
                             (unsigned)up_s, g_fps, g_fps_min, g_fps_max, g_ms_avg,
                             cavg, cpk, g_cpu_pct[0], g_cpu_pct[1], g_cpu_pct[2], g_cpu_pct[3],
                             g_vram_used_mb, g_ram_used_mb,
                             (unsigned)g_vren.frame_draws, (unsigned)g_vren.frame_tris);
            if (n > 0) liveLogEnqueue(line, (size_t)n);
        }
    }
}

/* --- HUD Drawing (Compact, Compact Plus, Full Telemetry, FPS Only) --- */

static inline float drawSeg(float x, float y, float scale,
                            float r, float g, float b, const char *txt)
{
    vrenOverlayDrawText(x, y, scale, r, g, b, 1.0f, txt);
    return x + vrenOverlayMeasureText(scale, txt);
}

/* Right-aligns text inside a fixed-width column so numbers never shift the bar horizontally */
static inline float drawSlotRight(float x, float y, float scale, float slot_w,
                                  float r, float g, float b, const char *txt)
{
    float tw = vrenOverlayMeasureText(scale, txt);
    float dx = (slot_w > tw) ? (slot_w - tw) : 0.0f;
    vrenOverlayDrawText(x + dx, y, scale, r, g, b, 1.0f, txt);
    return x + slot_w;
}

static inline float drawDiv(float x, float y, float bar_h) {
    vrenOverlayDrawRect(x + 4.0f, y + 4.0f, 1.0f, bar_h - 8.0f, 0.55f, 0.58f, 0.65f, 0.45f);
    return x + 10.0f;
}

static inline void coreLoadColor(float pct, float *r, float *g, float *b) {
    if (pct >= 85.0f)      { *r = 1.00f; *g = 0.36f; *b = 0.36f; }
    else if (pct >= 50.0f) { *r = 1.00f; *g = 0.84f; *b = 0.28f; }
    else                   { *r = 0.34f; *g = 0.94f; *b = 0.52f; }
}

static void drawFpsOnlyHud(void) {
    char num[16];
    snprintf(num, sizeof(num), "%.0f", g_fps);
    const float scale = 1.0f;
    float lbl_w = vrenOverlayMeasureText(scale, "FPS ");
    float num_w = vrenOverlayMeasureText(scale, "888");
    float bw = lbl_w + num_w + 18.0f;
    float bh = 24.0f;
    float x = (g_vren.ov.hud_corner == 1 || g_vren.ov.hud_corner == 3) ? ((float)g_vren.fb_width  - bw - 8.0f) : 8.0f;
    float y = (g_vren.ov.hud_corner == 2 || g_vren.ov.hud_corner == 3) ? ((float)g_vren.fb_height - bh - 8.0f) : 8.0f;
    float fr = (g_fps >= 55.0f) ? 0.35f : ((g_fps >= 30.0f) ? 1.00f : 1.00f);
    float fg = (g_fps >= 55.0f) ? 0.96f : ((g_fps >= 30.0f) ? 0.85f : 0.35f);
    float fb = (g_fps >= 55.0f) ? 0.48f : ((g_fps >= 30.0f) ? 0.25f : 0.35f);
    vrenOverlayDrawRect(x, y, bw, bh, 0.02f, 0.02f, 0.03f, 0.84f);
    g_hud_rect_valid = true;
    g_hud_rect_x = x; g_hud_rect_y = y; g_hud_rect_w = bw; g_hud_rect_h = bh;
    float cx = drawSeg(x + 9.0f, y + 2.0f, scale, 0.94f, 0.96f, 0.99f, "FPS ");
    (void)drawSlotRight(cx, y + 2.0f, scale, num_w, fr, fg, fb, num);
}

#ifdef VREN_DEV_TOOLS
/* Builds active Dev Tools status text (e.g. "Log:ON  Profile:ON") */
static bool buildDevStatusString(char *out, size_t cap) {
    out[0] = '\0';
    int pos = 0;
    for (int i = 0; i < g_dev_count; ++i) {
        if (g_dev_items[i].kind != VREN_ITEM_BOOL || !g_dev_items[i].bptr || !(*g_dev_items[i].bptr))
            continue;
        const char *lbl = g_dev_items[i].label;
        char tag[24];
        if (strstr(lbl, "Log") || strstr(lbl, "log")) {
            snprintf(tag, sizeof(tag), "Log:ON");
        } else if (strstr(lbl, "Profil") || strstr(lbl, "profil")) {
            snprintf(tag, sizeof(tag), "Profile:ON");
        } else {
            size_t k = 0;
            while (lbl[k] && lbl[k] != ' ' && k < 14u) { tag[k] = lbl[k]; k++; }
            tag[k] = '\0';
            snprintf(tag + k, sizeof(tag) - k, ":ON");
        }
        pos += snprintf(out + pos, cap - (size_t)pos, "%s%s", pos ? "   " : "", tag);
    }
    if (g_vren.ov.null_gpu)  pos += snprintf(out + pos, cap - (size_t)pos, "%sNullGPU",   pos ? "   " : "");
    if (g_vren.ov.wireframe) pos += snprintf(out + pos, cap - (size_t)pos, "%sWireframe", pos ? "   " : "");
    return pos > 0;
}

static bool devStatusAttachedToBottomHud(void) {
    return (g_vren.ov.hud_mode == 1 || g_vren.ov.hud_mode == 2) &&
           (g_vren.ov.hud_corner == 2 || g_vren.ov.hud_corner == 3);
}

static void drawDevStatusCornerPill(const char *status) {
    const float sc = 0.88f;
    const float ph = 22.0f;
    float tw = vrenOverlayMeasureText(sc, "DEV  ") + vrenOverlayMeasureText(sc, status);
    float pw = tw + 18.0f;
    /* Default Bottom-Left; move to Bottom-Right if Full/FPS Only occupies Bottom-Left */
    bool use_right = (g_vren.ov.hud_mode >= 3 && g_vren.ov.hud_corner == 2);
    float x = use_right ? ((float)g_vren.fb_width - pw - 8.0f) : 8.0f;
    float y = (float)g_vren.fb_height - ph - 6.0f;
    vrenOverlayDrawRect(x, y, pw, ph, 0.02f, 0.03f, 0.05f, 0.88f);
    vrenOverlayDrawRect(x, y, 3.0f, ph, 1.00f, 0.72f, 0.20f, 0.95f);
    float cx = drawSeg(x + 9.0f, y + 2.5f, sc, 1.00f, 0.78f, 0.28f, "DEV  ");
    (void)drawSeg(cx, y + 2.5f, sc, 0.38f, 0.96f, 0.88f, status);
}
#endif

static void drawCompactHud(bool is_plus) {
    const float sc   = 0.90f;
    const float barh = 24.0f;
    const float ty   = 3.0f;
    const float spark_w = 72.0f;

    float c_avg = (g_cpu_pct[0] + g_cpu_pct[1] + g_cpu_pct[2] + g_cpu_pct[3]) * 0.25f;
    float c_pk  = g_cpu_pct[0];
    for (int i = 1; i < 4; ++i) if (g_cpu_pct[i] > c_pk) c_pk = g_cpu_pct[i];

    float vram_used = g_vram_used_mb;
    float vram_tot  = (float)g_sys_vram_tot_mb;
    float ram_used  = g_ram_used_mb;
    float ram_tot   = (float)g_sys_ram_tot_mb;

    /* Constant reference slot widths (independent of live digits -> zero jitter!) */
    const float w_vren = vrenOverlayMeasureText(sc, "VREN");
    const float w_fps  = vrenOverlayMeasureText(sc, "FPS");
    const float w_3d   = vrenOverlayMeasureText(sc, "888");
    const float w_dn   = vrenOverlayMeasureText(sc, VREN_CH_DOWN);
    const float w_up   = vrenOverlayMeasureText(sc, VREN_CH_UP);
    const float w_slup = vrenOverlayMeasureText(sc, "/" VREN_CH_UP);
    const float w_pct  = vrenOverlayMeasureText(sc, "100%");
    const float w_mhz  = vrenOverlayMeasureText(sc, "444MHz");
    const float w_tmp  = vrenOverlayMeasureText(sc, "88" VREN_CH_DEG "C");
    const float w_cpu  = vrenOverlayMeasureText(sc, "CPU");
    const float w_gpu  = vrenOverlayMeasureText(sc, "GPU");
    const float w_vram = vrenOverlayMeasureText(sc, "VRAM");
    const float w_ram  = vrenOverlayMeasureText(sc, "RAM");
    const float w_sl   = vrenOverlayMeasureText(sc, "/");
    const float w_3dm  = vrenOverlayMeasureText(sc, "888M");

    float row1_w = 8.0f + w_vren + 10.0f
                 + w_fps + 3.0f + w_3d + 5.0f + w_dn + w_3d + 2.0f + w_up + w_3d;
    if (g_vren.ov.hud_show_graph) row1_w += 10.0f + spark_w + 18.0f;
    if (g_vren.ov.hud_show_cpu)   row1_w += 10.0f + w_cpu + 4.0f + w_pct + w_slup + w_pct + 5.0f + w_mhz;
    if (g_vren.ov.hud_show_gpu)   row1_w += 10.0f + w_gpu + 4.0f + w_mhz + 5.0f + w_tmp;
    if (g_vren.ov.hud_show_mem)   row1_w += 10.0f + w_vram + 4.0f + w_3d + w_sl + w_3dm
                                          + 10.0f + w_ram  + 4.0f + w_3d + w_sl + w_3dm;
    row1_w += 8.0f;

    /* Row 2 (Compact Plus) fixed width */
    const float w_cores = vrenOverlayMeasureText(sc, "CORES");
    const float w_cn    = vrenOverlayMeasureText(sc, "C0");
    const float w_bat   = vrenOverlayMeasureText(sc, "BAT");
    const float w_bpct  = vrenOverlayMeasureText(sc, "100%+");
    const float w_watt  = vrenOverlayMeasureText(sc, "8.8W");
    const float w_volt  = vrenOverlayMeasureText(sc, "4.20V");
    const float w_time  = vrenOverlayMeasureText(sc, "9h59m");
    const float w_res   = vrenOverlayMeasureText(sc, "RES");
    const float w_resv  = vrenOverlayMeasureText(sc, "1280x720");
    float row2_w = 8.0f + w_cores + 8.0f + 4.0f * (w_cn + 2.0f + w_pct + 8.0f)
                 + 10.0f + w_bat + 5.0f + w_bpct + 8.0f + w_watt + 8.0f + w_volt + 8.0f + w_time
                 + 10.0f + w_res + 5.0f + w_resv + 8.0f;

#ifdef VREN_DEV_TOOLS
    bool show_dev_row = false;
    char dev_str[128];
    dev_str[0] = '\0';
    if (devStatusAttachedToBottomHud() && buildDevStatusString(dev_str, sizeof(dev_str))) {
        show_dev_row = true;
    }

    int num_rows = 1 + (is_plus ? 1 : 0) + (show_dev_row ? 1 : 0);
#else
    int num_rows = 1 + (is_plus ? 1 : 0);
#endif
    float total_w = (is_plus && row2_w > row1_w) ? row2_w : row1_w;
    if (total_w > (float)g_vren.fb_width - 12.0f) total_w = (float)g_vren.fb_width - 12.0f;
    float total_h = (float)num_rows * barh + (float)(num_rows - 1);

    float x0 = 6.0f;
    float y0 = 6.0f;
    if (g_vren.ov.hud_corner == 1 || g_vren.ov.hud_corner == 3) x0 = (float)g_vren.fb_width  - total_w - 6.0f;
    if (g_vren.ov.hud_corner == 2 || g_vren.ov.hud_corner == 3) y0 = (float)g_vren.fb_height - total_h - 6.0f;

    vrenOverlayDrawRect(x0, y0, total_w, total_h, 0.02f, 0.02f, 0.03f, 0.88f);
    g_hud_rect_valid = true;
    g_hud_rect_x = x0; g_hud_rect_y = y0; g_hud_rect_w = total_w; g_hud_rect_h = total_h;

    /* --- Row 1 --- */
    char buf[24];
    float cx = x0 + 8.0f;
    cx = drawSeg(cx, y0 + ty, sc, 0.98f, 0.36f, 0.45f, "VREN");
    cx = drawDiv(cx, y0, barh);

    float fr = (g_fps >= 55.0f) ? 0.96f : ((g_fps >= 30.0f) ? 1.00f : 1.00f);
    float fg = (g_fps >= 55.0f) ? 0.97f : ((g_fps >= 30.0f) ? 0.85f : 0.38f);
    float fb = (g_fps >= 55.0f) ? 0.98f : ((g_fps >= 30.0f) ? 0.32f : 0.38f);
    cx = drawSeg(cx, y0 + ty, sc, 0.96f, 0.97f, 0.99f, "FPS") + 3.0f;
    snprintf(buf, sizeof(buf), "%.0f", g_fps);
    cx = drawSlotRight(cx, y0 + ty, sc, w_3d, fr, fg, fb, buf) + 5.0f;
    cx = drawSeg(cx, y0 + ty, sc, 0.72f, 0.76f, 0.82f, VREN_CH_DOWN);
    snprintf(buf, sizeof(buf), "%.0f", g_fps_min);
    cx = drawSlotRight(cx, y0 + ty, sc, w_3d, 0.82f, 0.85f, 0.90f, buf) + 2.0f;
    cx = drawSeg(cx, y0 + ty, sc, 0.72f, 0.76f, 0.82f, VREN_CH_UP);
    snprintf(buf, sizeof(buf), "%.0f", g_fps_max);
    cx = drawSlotRight(cx, y0 + ty, sc, w_3d, 0.82f, 0.85f, 0.90f, buf);

    if (g_vren.ov.hud_show_graph) {
        cx = drawDiv(cx, y0, barh);
        float gx = cx;
        float gy = y0 + 3.0f;
        float gh = barh - 6.0f;
        vrenOverlayDrawRect(gx, gy, spark_w, gh, 0.04f, 0.06f, 0.05f, 0.70f);
        float px_prev = gx, py_prev = gy + gh * 0.25f;
        for (int i = 0; i < HIST_N; ++i) {
            float m = g_ft_hist[(g_ft_pos + (uint32_t)i) % HIST_N];
            float f = (m > 0.1f) ? (1000.0f / m) : 60.0f;
            float norm = f / 65.0f;
            if (norm > 1.0f) norm = 1.0f;
            if (norm < 0.0f) norm = 0.0f;
            float px = gx + ((float)i / (float)(HIST_N - 1)) * spark_w;
            float py = gy + gh - norm * (gh - 2.0f) - 1.0f;
            if (i > 0) {
                float lr = (f >= 50.0f) ? 0.22f : ((f >= 30.0f) ? 0.96f : 0.96f);
                float lg = (f >= 50.0f) ? 0.88f : ((f >= 30.0f) ? 0.78f : 0.24f);
                float lb = (f >= 50.0f) ? 0.36f : ((f >= 30.0f) ? 0.20f : 0.26f);
                vrenOverlayDrawLine(px_prev, py_prev, px, py, 1.5f, lr, lg, lb, 0.95f);
            }
            px_prev = px; py_prev = py;
        }
        vrenOverlayDrawText(gx + spark_w + 2.0f, y0 + 1.0f,  0.62f, 0.30f, 0.90f, 0.42f, 0.95f, "60");
        vrenOverlayDrawText(gx + spark_w + 2.0f, y0 + 11.0f, 0.62f, 0.30f, 0.90f, 0.42f, 0.75f, "0");
        cx = gx + spark_w + 18.0f;
    }

    if (g_vren.ov.hud_show_cpu) {
        cx = drawDiv(cx, y0, barh);
        cx = drawSeg(cx, y0 + ty, sc, 0.98f, 0.86f, 0.28f, "CPU") + 4.0f;
        snprintf(buf, sizeof(buf), "%.0f%%", c_avg);
        cx = drawSlotRight(cx, y0 + ty, sc, w_pct, 0.94f, 0.95f, 0.98f, buf);
        cx = drawSeg(cx, y0 + ty, sc, 0.72f, 0.76f, 0.82f, "/" VREN_CH_UP);
        snprintf(buf, sizeof(buf), "%.0f%%", c_pk);
        cx = drawSlotRight(cx, y0 + ty, sc, w_pct, 0.94f, 0.95f, 0.98f, buf) + 5.0f;
        snprintf(buf, sizeof(buf), "%dMHz", g_arm_mhz);
        cx = drawSlotRight(cx, y0 + ty, sc, w_mhz, 0.82f, 0.86f, 0.92f, buf);
    }
    if (g_vren.ov.hud_show_gpu) {
        cx = drawDiv(cx, y0, barh);
        cx = drawSeg(cx, y0 + ty, sc, 0.30f, 0.90f, 0.44f, "GPU") + 4.0f;
        snprintf(buf, sizeof(buf), "%dMHz", g_gpu_mhz);
        cx = drawSlotRight(cx, y0 + ty, sc, w_mhz, 0.94f, 0.95f, 0.98f, buf) + 5.0f;
        snprintf(buf, sizeof(buf), "%d" VREN_CH_DEG "C", g_bat_temp);
        cx = drawSlotRight(cx, y0 + ty, sc, w_tmp, 0.88f, 0.90f, 0.94f, buf);
    }
    if (g_vren.ov.hud_show_mem) {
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

    /* --- Row 2 (Compact Plus): Individual Core Loads + Battery % & Consumption --- */
    float next_y = y0 + barh;
    if (is_plus) {
        float y1 = next_y + 1.0f;
        vrenOverlayDrawRect(x0 + 6.0f, next_y, total_w - 12.0f, 1.0f, 1.0f, 1.0f, 1.0f, 0.14f);

        float rx = x0 + 8.0f;
        rx = drawSeg(rx, y1 + ty, sc, 0.98f, 0.86f, 0.28f, "CORES") + 8.0f;
        static const char *k_cnames[4] = { "C0", "C1", "C2", "C3" };
        for (int c = 0; c < 4; ++c) {
            float cr, cg, cb;
            coreLoadColor(g_cpu_pct[c], &cr, &cg, &cb);
            rx = drawSeg(rx, y1 + ty, sc, 0.68f, 0.74f, 0.84f, k_cnames[c]) + 2.0f;
            snprintf(buf, sizeof(buf), "%.0f%%", g_cpu_pct[c]);
            rx = drawSlotRight(rx, y1 + ty, sc, w_pct, cr, cg, cb, buf) + 8.0f;
        }

        rx = drawDiv(rx, y1, barh);
        rx = drawSeg(rx, y1 + ty, sc, 0.30f, 0.90f, 0.88f, "BAT") + 5.0f;

        float br = (g_bat_pct <= 20) ? 1.00f : ((g_bat_pct <= 40) ? 1.00f : 0.36f);
        float bg = (g_bat_pct <= 20) ? 0.34f : ((g_bat_pct <= 40) ? 0.84f : 0.95f);
        float bb = (g_bat_pct <= 20) ? 0.34f : ((g_bat_pct <= 40) ? 0.26f : 0.54f);
        snprintf(buf, sizeof(buf), "%d%%%s", g_bat_pct, g_bat_chg ? "+" : "");
        rx = drawSlotRight(rx, y1 + ty, sc, w_bpct, br, bg, bb, buf) + 8.0f;

        if (g_bat_chg) {
            rx = drawSlotRight(rx, y1 + ty, sc, w_watt, 0.36f, 0.95f, 0.65f, "CHG") + 8.0f;
        } else if (g_bat_watts > 0.0f) {
            float wr = (g_bat_watts >= 2.8f) ? 1.00f : 0.94f;
            float wg = (g_bat_watts >= 2.8f) ? 0.62f : 0.95f;
            float wb = (g_bat_watts >= 2.8f) ? 0.30f : 0.98f;
            snprintf(buf, sizeof(buf), "%.1fW", g_bat_watts);
            rx = drawSlotRight(rx, y1 + ty, sc, w_watt, wr, wg, wb, buf) + 8.0f;
        } else {
            rx = drawSlotRight(rx, y1 + ty, sc, w_watt, 0.62f, 0.68f, 0.76f, "--.-W") + 8.0f;
        }

        if (g_bat_volt_mv > 0) {
            snprintf(buf, sizeof(buf), "%.2fV", (float)g_bat_volt_mv * 0.001f);
            rx = drawSlotRight(rx, y1 + ty, sc, w_volt, 0.82f, 0.86f, 0.92f, buf) + 8.0f;
        } else {
            rx = drawSlotRight(rx, y1 + ty, sc, w_volt, 0.62f, 0.68f, 0.76f, "-.--V") + 8.0f;
        }

        if (g_bat_chg) {
            rx = drawSlotRight(rx, y1 + ty, sc, w_time, 0.36f, 0.95f, 0.65f, "AC");
        } else if (g_bat_min > 0 && g_bat_min < 6000) {
            snprintf(buf, sizeof(buf), "%dh%02dm", g_bat_min / 60, g_bat_min % 60);
            rx = drawSlotRight(rx, y1 + ty, sc, w_time, 0.78f, 0.84f, 0.92f, buf);
        } else {
            rx = drawSlotRight(rx, y1 + ty, sc, w_time, 0.62f, 0.68f, 0.76f, "--h--m");
        }

        uint32_t disp_w = g_vren.ov.render_w ? g_vren.ov.render_w : g_vren.fb_width;
        uint32_t disp_h = g_vren.ov.render_h ? g_vren.ov.render_h : g_vren.fb_height;
        rx = drawDiv(rx, y1, barh);
        rx = drawSeg(rx, y1 + ty, sc, 0.42f, 0.82f, 1.00f, "RES") + 5.0f;
        snprintf(buf, sizeof(buf), "%ux%u", disp_w, disp_h);
        (void)drawSlotRight(rx, y1 + ty, sc, w_resv, 0.94f, 0.96f, 0.99f, buf);
        next_y = y1 + barh;
    }

#ifdef VREN_DEV_TOOLS
    /* --- Optional 2nd/3rd Row (Bottom HUD): Active Dev Tools Status --- */
    if (show_dev_row) {
        float y2 = next_y + 1.0f;
        vrenOverlayDrawRect(x0 + 6.0f, next_y, total_w - 12.0f, 1.0f, 1.0f, 1.0f, 1.0f, 0.14f);
        vrenOverlayDrawRect(x0, y2, 3.0f, barh, 1.00f, 0.72f, 0.20f, 0.95f);
        float dx = drawSeg(x0 + 8.0f, y2 + ty, sc, 1.00f, 0.78f, 0.28f, "DEV");
        dx = drawDiv(dx, y2, barh);
        (void)drawSeg(dx, y2 + ty, sc, 0.38f, 0.96f, 0.88f, dev_str);
    }
#else
    (void)next_y;
#endif
}

static void drawFullHud(void) {
    const float pw = 374.0f;
    const float ph = 248.0f;
    float x = 10.0f, y = 10.0f;
    if (g_vren.ov.hud_corner == 1 || g_vren.ov.hud_corner == 3) x = (float)g_vren.fb_width  - pw - 10.0f;
    if (g_vren.ov.hud_corner == 2 || g_vren.ov.hud_corner == 3) y = (float)g_vren.fb_height - ph - 10.0f;

    float tr, tg, tb;
    vrenOverlayGetThemeRgb(&tr, &tg, &tb);

    vrenOverlayDrawRect(x, y, pw, ph, 0.03f, 0.04f, 0.07f, 0.88f);
    vrenOverlayDrawRect(x, y, pw, 2.0f, tr, tg, tb, 0.96f);
    g_hud_rect_valid = true;
    g_hud_rect_x = x; g_hud_rect_y = y; g_hud_rect_w = pw; g_hud_rect_h = ph;

    float cy = y + 8.0f;
    const float sc = 0.88f;
    const float lh = 17.5f;

    char line[128];
    float vw_vita = vrenOverlayMeasureText(sc, "Vita");
    vrenOverlayDrawText(x + 10.0f, cy, sc, tr, tg, tb, 1.0f, "Vita");
    snprintf(line, sizeof(line), "Render Telemetry   [%s]", g_vren.ov.title_id);
    vrenOverlayDrawText(x + 10.0f + vw_vita, cy, sc, 0.94f, 0.96f, 1.00f, 1.0f, line);
    cy += lh + 2.0f;
    vrenOverlayDrawRect(x + 10.0f, cy - 2.0f, pw - 20.0f, 1.0f, 1.0f, 1.0f, 1.0f, 0.14f);

    float fr = (g_fps >= 55.0f) ? 0.32f : ((g_fps >= 30.0f) ? 1.00f : 1.00f);
    float fg = (g_fps >= 55.0f) ? 0.96f : ((g_fps >= 30.0f) ? 0.84f : 0.34f);
    float fb = (g_fps >= 55.0f) ? 0.46f : ((g_fps >= 30.0f) ? 0.24f : 0.34f);
    snprintf(line, sizeof(line), "FPS %.1f  (" VREN_CH_DOWN "%.0f " VREN_CH_UP "%.0f)   %.2f ms (max %.1f)",
             g_fps, g_fps_min, g_fps_max, g_ms_avg, g_ms_max);
    vrenOverlayDrawText(x + 10.0f, cy, sc, fr, fg, fb, 1.0f, line);
    cy += lh;

    float gx = x + 10.0f, gy = cy + 2.0f, gw = pw - 20.0f, gh = 30.0f;
    vrenOverlayDrawRect(gx, gy, gw, gh, 0.06f, 0.08f, 0.13f, 0.92f);
    vrenOverlayDrawRect(gx, gy + gh * 0.5f, gw, 1.0f, 0.30f, 0.90f, 0.45f, 0.30f);
    float bw = gw / (float)HIST_N;
    for (int i = 0; i < HIST_N; ++i) {
        float m = g_ft_hist[(g_ft_pos + (uint32_t)i) % HIST_N];
        float norm = m / 33.33f;
        if (norm > 1.0f) norm = 1.0f;
        float bh = norm * (gh - 2.0f);
        float br = (m <= 17.5f) ? 0.25f : ((m <= 33.5f) ? 0.98f : 0.98f);
        float bg = (m <= 17.5f) ? 0.90f : ((m <= 33.5f) ? 0.78f : 0.26f);
        float bb = (m <= 17.5f) ? 0.52f : ((m <= 33.5f) ? 0.22f : 0.28f);
        vrenOverlayDrawRect(gx + (float)i * bw, gy + gh - bh, bw - 0.8f, bh, br, bg, bb, 0.95f);
    }
    cy += gh + 6.0f;

    snprintf(line, sizeof(line), "CPU  C0:%2.0f%%  C1:%2.0f%%  C2:%2.0f%%  C3:%2.0f%%",
             g_cpu_pct[0], g_cpu_pct[1], g_cpu_pct[2], g_cpu_pct[3]);
    vrenOverlayDrawText(x + 10.0f, cy, sc, 0.98f, 0.88f, 0.42f, 1.0f, line);
    cy += lh;

    snprintf(line, sizeof(line), "VRAM %.0f/%u MB   RAM %.0f/%u MB   OS Free %u MB",
             g_vram_used_mb, g_sys_vram_tot_mb,
             g_ram_used_mb,  g_sys_ram_tot_mb, g_free_main_mb);
    vrenOverlayDrawText(x + 10.0f, cy, sc, 0.85f, 0.92f, 1.00f, 1.0f, line);
    cy += lh;

    snprintf(line, sizeof(line), "Draws %u   Tris %u   FBO %u   ProgSw %u",
             g_vren.frame_draws, g_vren.frame_tris,
             g_vren.frame_fbo_switches, g_vren.frame_prog_switches);
    vrenOverlayDrawText(x + 10.0f, cy, sc, 0.92f, 0.94f, 0.98f, 1.0f, line);
    cy += lh;

    uint32_t ntex = 0, nvbo = 0;
    for (uint32_t i = 1; i < VREN_MAX_TEXTURES; ++i) if (g_vren.textures[i].used) ntex++;
    for (uint32_t i = 1; i < VREN_MAX_BUFFERS;  ++i) if (g_vren.buffers[i].used)  nvbo++;
    snprintf(line, sizeof(line), "Tex %u   VBO %u   Scratch %u/%u KB   GC %u",
             ntex, nvbo, vrenScratchUsed() >> 10, vrenScratchCapacity() >> 10, vrenGcPendingCount());
    vrenOverlayDrawText(x + 10.0f, cy, sc, 0.78f, 0.84f, 0.92f, 1.0f, line);
    cy += lh;

    snprintf(line, sizeof(line), "Clocks %d/%d/%d MHz   Bat %d%%%s %d" VREN_CH_DEG "C",
             g_arm_mhz, g_gpu_mhz, g_bus_mhz, g_bat_pct, g_bat_chg ? "+" : "", g_bat_temp);
    vrenOverlayDrawText(x + 10.0f, cy, sc, 0.70f, 0.90f, 0.78f, 1.0f, line);
}

/* --- 4-Tab Interactive In-Game Menu (L + R + SELECT) --- */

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
    PERF_BUILTIN_COUNT
};

enum {
    GOPT_SEC_DISPLAY = 0,
    GOPT_VSYNC,
    GOPT_MSAA,
    GOPT_TEX_FILTER,
    GOPT_SEC_SYSTEM,
    GOPT_CLOCKS,
    GOPT_SPLASH,
    GOPT_SPLASH_SOUND,
    GOPT_BUILTIN_COUNT
};

#ifdef VREN_DEV_TOOLS
enum {
    DEV_SAVE_LOG = 0,
    DEV_REMEMBER,
    DEV_PERF_REC,
    DEV_NULL_GPU,
    DEV_DUMP_RES,
    DEV_DUMP_FRAME,
    DEV_WIREFRAME,
    DEV_CULL,
    DEV_DEPTH,
    DEV_OPAQUE,
    DEV_BUILTIN_COUNT
};
#else
enum {
    TOOL_SAVE_LOG = 0,
    TOOL_TAKE_SHOT,
    TOOL_RESET_MINMAX,
    TOOL_BUILTIN_COUNT
};
#endif

static inline bool goptHasAutoSection(void) {
    return (g_gopt_count > 0 && g_gopt_items[0].kind != VREN_ITEM_SECTION);
}

static int getTabItemCount(int tab) {
    switch (tab) {
        case VREN_TAB_CHEATS:       return g_cheat_count;
        case VREN_TAB_PERFORMANCE:  return PERF_BUILTIN_COUNT;
        case VREN_TAB_GAME_OPTIONS: return GOPT_BUILTIN_COUNT + (goptHasAutoSection() ? 1 : 0) + g_gopt_count;
#ifdef VREN_DEV_TOOLS
        case VREN_TAB_DEV_TOOLS:    return g_dev_count + DEV_BUILTIN_COUNT;
#else
        case VREN_TAB_TOOLS:        return TOOL_BUILTIN_COUNT;
#endif
        default:                    return 0;
    }
}

static bool isRowSection(int tab, int idx) {
    if (tab == VREN_TAB_CHEATS) {
        return (idx >= 0 && idx < g_cheat_count && g_cheat_items[idx].kind == VREN_ITEM_SECTION);
    }
    if (tab == VREN_TAB_GAME_OPTIONS) {
        if (idx == GOPT_SEC_DISPLAY || idx == GOPT_SEC_SYSTEM) return true;
        int auto_sec = goptHasAutoSection() ? 1 : 0;
        if (auto_sec && idx == GOPT_BUILTIN_COUNT) return true;
        int cidx = idx - GOPT_BUILTIN_COUNT - auto_sec;
        return (cidx >= 0 && cidx < g_gopt_count && g_gopt_items[cidx].kind == VREN_ITEM_SECTION);
    }
#ifdef VREN_DEV_TOOLS
    if (tab == VREN_TAB_DEV_TOOLS) {
        return (idx >= 0 && idx < g_dev_count && g_dev_items[idx].kind == VREN_ITEM_SECTION);
    }
#endif
    return false;
}

static bool isRowRestartRequired(int tab, int idx) {
    if (tab == VREN_TAB_CHEATS) {
        return (idx >= 0 && idx < g_cheat_count && g_cheat_items[idx].requires_restart);
    }
    if (tab == VREN_TAB_GAME_OPTIONS) {
        int auto_sec = goptHasAutoSection() ? 1 : 0;
        int cidx = idx - GOPT_BUILTIN_COUNT - auto_sec;
        return (cidx >= 0 && cidx < g_gopt_count && g_gopt_items[cidx].requires_restart);
    }
#ifdef VREN_DEV_TOOLS
    if (tab == VREN_TAB_DEV_TOOLS) {
        return (idx >= 0 && idx < g_dev_count && g_dev_items[idx].requires_restart);
    }
#endif
    return false;
}

static int snapCursorToSelectable(int tab, int cur, int dir) {
    int count = getTabItemCount(tab);
    if (count <= 0) return 0;
    if (cur < 0)      cur = 0;
    if (cur >= count) cur = count - 1;
    int step = (dir < 0) ? -1 : 1;
    for (int tries = 0; tries < count; ++tries) {
        if (!isRowSection(tab, cur)) return cur;
        cur = (cur + step + count) % count;
    }
    return cur;
}

static void formatCustomValue(const VrenCustomItem *it, char *val, size_t cap, bool *is_active);

static void snapshotCustomArray(VrenCustomItem *arr, int count) {
    for (int i = 0; i < count; ++i) {
        VrenCustomItem *it = &arr[i];
        it->dirty_since_open = false;
        if (it->kind == VREN_ITEM_BOOL && it->bptr)      it->open_snapshot = (*it->bptr) ? 1 : 0;
        else if (it->kind == VREN_ITEM_INT && it->iptr)  it->open_snapshot = *it->iptr;
        else                                              it->open_snapshot = 0;
    }
}

static void snapshotRestartItems(void) {
    snapshotCustomArray(g_cheat_items, g_cheat_count);
    snapshotCustomArray(g_gopt_items,  g_gopt_count);
#ifdef VREN_DEV_TOOLS
    snapshotCustomArray(g_dev_items,   g_dev_count);
#endif
}

static void scanRestartArray(const VrenCustomItem *arr, int count, int *changed_count,
                             const VrenCustomItem **last_changed) {
    for (int i = 0; i < count; ++i) {
        const VrenCustomItem *it = &arr[i];
        if (!it->requires_restart || it->kind == VREN_ITEM_SECTION) continue;
        bool changed = false;
        if (it->kind == VREN_ITEM_BOOL && it->bptr) {
            changed = (((*it->bptr) ? 1 : 0) != it->open_snapshot);
        } else if (it->kind == VREN_ITEM_INT && it->iptr) {
            changed = (*it->iptr != it->open_snapshot);
        } else if (it->kind == VREN_ITEM_ACTION) {
            changed = it->dirty_since_open;
        }
        if (changed) {
            (*changed_count)++;
            *last_changed = it;
        }
    }
}

/* Close menu cleanly, or defer into a single "Restart Required" prompt if any
 * restart-required setting actually differs from when the menu was opened. */
static void requestMenuClose(void) {
    int changed = 0;
    const VrenCustomItem *last = NULL;
    scanRestartArray(g_cheat_items, g_cheat_count, &changed, &last);
    scanRestartArray(g_gopt_items,  g_gopt_count,  &changed, &last);
#ifdef VREN_DEV_TOOLS
    scanRestartArray(g_dev_items,   g_dev_count,   &changed, &last);
#endif
    if (changed == 1 && last) {
        char val[64];
        bool dummy = false;
        formatCustomValue(last, val, sizeof(val), &dummy);
        openRestartModal(last->label, val);
        return;
    }
    if (changed > 1) {
        char summary[64];
        snprintf(summary, sizeof(summary), "%d settings", changed);
        openRestartModal(summary, NULL);
        return;
    }
    g_restart_modal_open = false;
    g_reset_modal_open   = false;
    g_vren.ov.menu_open  = false;
    vrenInputSetMenuOpen(false);
}

static void resetAllSettingsToDefaults(void) {
    g_vren.ov.hud_mode           = 0;
    g_vren.ov.hud_corner         = 0;
    g_vren.ov.hud_show_graph     = true;
    g_vren.ov.hud_show_cpu       = true;
    g_vren.ov.hud_show_gpu       = true;
    g_vren.ov.hud_show_mem       = true;
    g_vren.ov.touch_shot_enabled = true;
    g_vren.ov.ui_theme           = VREN_THEME_GAME_DEFAULT;
    g_vren.ov.vsync_mode         = g_vren.cfg.wait_vblank ? 0 : 1;
    g_vren.ov.vsync_user_set     = false;
    g_vren.ov.clock_preset       = 0;
    g_vren.ov.tex_filter         = 0;
    vrenTextureReapplyAllParams();
    if (g_vren.ov.msaa_override != 0) {
        g_vren.ov.msaa_override = 0;
        g_vren.ov.msaa_pending  = true;
    }
    g_vren.ov.splash_enabled     = true;
    g_vren.ov.splash_sound       = true;
    if (g_vren.ov.live_log_enabled) {
        g_vren.ov.live_log_enabled = false;
        liveLogStop();
    }
    savePerGameConfig(false);

#ifdef VREN_DEV_TOOLS
    g_remember_dev          = false;
    g_vren.ov.null_gpu      = false;
    g_vren.ov.wireframe     = false;
    g_vren.ov.cull_override = 0;
    g_vren.ov.depth_disable = false;
    g_vren.ov.force_opaque  = false;
    g_vren.st.dirty_mask   |= VREN_DIRTY_POLY | VREN_DIRTY_CULL | VREN_DIRTY_DEPTH;
    g_vren.st.blend_dirty   = true;
    g_vren.cached_fp        = NULL;
    saveDevConfig();
#endif

    for (int i = 0; i < g_reset_cb_count; ++i) {
        if (g_reset_cbs[i].fn) {
            g_reset_cbs[i].fn(g_reset_cbs[i].user);
        }
    }
    setToast("Settings reset to defaults");
}

static void adjustCustomItem(VrenCustomItem *it, int dir) {
    if (!it || it->kind == VREN_ITEM_SECTION) return;
    if (it->kind == VREN_ITEM_BOOL) {
        if (it->bptr) *it->bptr = !(*it->bptr);
        if (it->cb) it->cb(it->user);
    } else if (it->kind == VREN_ITEM_INT) {
        if (it->iptr) {
            int v = *it->iptr + dir * it->step;
            if (v > it->max_v) v = it->min_v;
            if (v < it->min_v) v = it->max_v;
            *it->iptr = v;
        }
        if (it->cb) it->cb(it->user);
    } else if (it->kind == VREN_ITEM_ACTION) {
        if (it->cb) it->cb(it->user);
        if (it->requires_restart) it->dirty_since_open = true;
    }
}

static void formatCustomValue(const VrenCustomItem *it, char *val, size_t cap, bool *is_active) {
    *is_active = false;
    if (!it) { val[0] = '\0'; return; }
    if (it->kind == VREN_ITEM_BOOL) {
        bool on = it->bptr ? *it->bptr : false;
        snprintf(val, cap, "%s", on ? "ON" : "OFF");
        *is_active = on;
    } else if (it->kind == VREN_ITEM_INT) {
        int v = it->iptr ? *it->iptr : 0;
        if (it->enum_labels && v >= it->min_v && v <= it->max_v) {
            snprintf(val, cap, "%s", it->enum_labels[v - it->min_v]);
            *is_active = (v != it->min_v);
        } else {
            snprintf(val, cap, "%d", v);
            *is_active = (v != 0);
        }
    } else {
        snprintf(val, cap, "[Run]");
    }
}

static void showCheatToast(const VrenCustomItem *it) {
    if (!it || it->kind == VREN_ITEM_SECTION) return;
    char msg[128];
    if (it->kind == VREN_ITEM_BOOL) {
        bool on = it->bptr ? *it->bptr : false;
        snprintf(msg, sizeof(msg), "%s: %s", it->label, on ? "ON" : "OFF");
    } else if (it->kind == VREN_ITEM_INT) {
        char val[64];
        bool dummy = false;
        formatCustomValue(it, val, sizeof(val), &dummy);
        snprintf(msg, sizeof(msg), "%s: %s", it->label, val);
    } else {
        snprintf(msg, sizeof(msg), "%s: Activated", it->label);
    }
    setToast(msg);
}

static void applyMenuAction(int tab, int idx, int dir) {
    if (tab == VREN_TAB_CHEATS) {
        if (idx >= 0 && idx < g_cheat_count) {
            uint32_t seq_before = g_toast_seq;
            adjustCustomItem(&g_cheat_items[idx], dir);
            if (g_toast_seq == seq_before) {
                showCheatToast(&g_cheat_items[idx]);
            }
        }
        return;
    }

    if (tab == VREN_TAB_PERFORMANCE) {
        switch (idx) {
            case PERF_HUD_MODE:
                g_vren.ov.hud_mode = (g_vren.ov.hud_mode + dir + 5) % 5;
                savePerGameConfig(false);
                break;
            case PERF_HUD_CORNER:
                g_vren.ov.hud_corner = (g_vren.ov.hud_corner + dir + 4) % 4;
                savePerGameConfig(false);
                break;
            case PERF_SHOW_GRAPH:
                g_vren.ov.hud_show_graph = !g_vren.ov.hud_show_graph;
                savePerGameConfig(false);
                break;
            case PERF_SHOW_CPU:
                g_vren.ov.hud_show_cpu = !g_vren.ov.hud_show_cpu;
                savePerGameConfig(false);
                break;
            case PERF_SHOW_GPU:
                g_vren.ov.hud_show_gpu = !g_vren.ov.hud_show_gpu;
                savePerGameConfig(false);
                break;
            case PERF_SHOW_MEM:
                g_vren.ov.hud_show_mem = !g_vren.ov.hud_show_mem;
                savePerGameConfig(false);
                break;
            case PERF_TOUCH_SHOT:
                g_vren.ov.touch_shot_enabled = !g_vren.ov.touch_shot_enabled;
                savePerGameConfig(false);
                break;
            case PERF_TAKE_SHOT:
                g_vren.ov.shot_delay = 2; /* Wait 2 frames so menu clears from front_buf */
                g_vren.ov.menu_open  = false;
                vrenInputSetMenuOpen(false);
                break;
            case PERF_UI_THEME:
                g_vren.ov.ui_theme = (g_vren.ov.ui_theme + dir + VREN_THEME_COUNT) % VREN_THEME_COUNT;
                savePerGameConfig(false);
                break;
            case PERF_RESET_MINMAX:
                g_fps_min = g_fps;
                g_fps_max = g_fps;
                g_win_fps_min = 999.0f;
                g_win_fps_max = 0.0f;
                setToast("Min/Max FPS reset");
                break;
            default: break;
        }
        return;
    }

    if (tab == VREN_TAB_GAME_OPTIONS) {
        if (idx < GOPT_BUILTIN_COUNT) {
            switch (idx) {
                case GOPT_VSYNC:
                    g_vren.ov.vsync_mode     = (g_vren.ov.vsync_mode + dir + 3) % 3;
                    g_vren.ov.vsync_user_set = (g_vren.ov.vsync_mode != (g_vren.cfg.wait_vblank ? 0 : 1));
                    savePerGameConfig(false);
                    break;
                case GOPT_CLOCKS:
                    g_vren.ov.clock_preset = (g_vren.ov.clock_preset + dir + 3) % 3;
                    if (g_vren.ov.clock_preset > 0) applyClockPreset(g_vren.ov.clock_preset);
                    savePerGameConfig(false);
                    break;
                case GOPT_MSAA:
                    g_vren.ov.msaa_override = (g_vren.ov.msaa_override + dir + 4) % 4;
                    g_vren.ov.msaa_pending  = true;
                    savePerGameConfig(false);
                    break;
                case GOPT_TEX_FILTER:
                    g_vren.ov.tex_filter = (g_vren.ov.tex_filter + dir + 3) % 3;
                    vrenTextureReapplyAllParams();
                    savePerGameConfig(false);
                    break;
                case GOPT_SPLASH:
                    g_vren.ov.splash_enabled = !g_vren.ov.splash_enabled;
                    savePerGameConfig(false);
                    break;
                case GOPT_SPLASH_SOUND:
                    g_vren.ov.splash_sound = !g_vren.ov.splash_sound;
                    savePerGameConfig(false);
                    break;
                default: break;
            }
        } else {
            int auto_sec = goptHasAutoSection() ? 1 : 0;
            int cidx = idx - GOPT_BUILTIN_COUNT - auto_sec;
            if (cidx >= 0 && cidx < g_gopt_count) {
                adjustCustomItem(&g_gopt_items[cidx], dir);
            }
        }
        return;
    }

#ifdef VREN_DEV_TOOLS
    if (tab == VREN_TAB_DEV_TOOLS) {
        if (idx < g_dev_count) {
            adjustCustomItem(&g_dev_items[idx], dir);
            if (g_remember_dev) saveDevConfig();
            return;
        }
        int didx = idx - g_dev_count;
        switch (didx) {
            case DEV_SAVE_LOG: {
                g_vren.ov.live_log_enabled = !g_vren.ov.live_log_enabled;
                if (g_vren.ov.live_log_enabled) {
                    if (liveLogStart()) {
                        savePerGameConfig(false);
                        const char *tid = g_vren.ov.title_id[0] ? g_vren.ov.title_id : "APP";
                        char msg[128];
                        snprintf(msg, sizeof(msg), "Live logs ON -> logs/%s_logs.txt", tid);
                        setToast(msg);
                    } else {
                        g_vren.ov.live_log_enabled = false;
                        setToast("Failed to save logs");
                    }
                } else {
                    savePerGameConfig(false);
                    liveLogStop();
                    setToast("Live logs OFF");
                }
                break;
            }
            case DEV_REMEMBER:
                g_remember_dev = !g_remember_dev;
                saveDevConfig();
                setToast(g_remember_dev ? "Dev settings will be remembered" : "Dev settings reset on next boot");
                break;
            case DEV_PERF_REC:
                if (!g_perf_rec_on) {
                    if (!g_perf_samples) {
                        g_perf_samples = (VrenPerfSample *)malloc(PERF_REC_MAX * sizeof(VrenPerfSample));
                    }
                    if (g_perf_samples) {
                        g_perf_rec_n  = 0;
                        g_perf_rec_on = true;
                        g_vren.ov.menu_open = false;
                        vrenInputSetMenuOpen(false);
                        setToast("Recording 600 frames...");
                    }
                } else {
                    flushPerfRecording();
                }
                break;
            case DEV_NULL_GPU:
                g_vren.ov.null_gpu = !g_vren.ov.null_gpu;
                if (g_remember_dev) saveDevConfig();
                break;
            case DEV_DUMP_RES:
                dumpResourcesReport();
                break;
            case DEV_DUMP_FRAME:
                g_vren.ov.dump_next_frame = true;
                g_vren.ov.menu_open       = false;
                vrenInputSetMenuOpen(false);
                setToast("Next frame trace armed");
                break;
            case DEV_WIREFRAME:
                g_vren.ov.wireframe = !g_vren.ov.wireframe;
                g_vren.st.dirty_mask |= VREN_DIRTY_POLY;
                if (g_remember_dev) saveDevConfig();
                break;
            case DEV_CULL:
                g_vren.ov.cull_override = (g_vren.ov.cull_override + dir + 3) % 3;
                g_vren.st.dirty_mask |= VREN_DIRTY_CULL;
                if (g_remember_dev) saveDevConfig();
                break;
            case DEV_DEPTH:
                g_vren.ov.depth_disable = !g_vren.ov.depth_disable;
                g_vren.st.dirty_mask |= VREN_DIRTY_DEPTH;
                if (g_remember_dev) saveDevConfig();
                break;
            case DEV_OPAQUE:
                g_vren.ov.force_opaque = !g_vren.ov.force_opaque;
                g_vren.st.blend_dirty  = true;
                g_vren.cached_fp       = NULL;
                if (g_remember_dev) saveDevConfig();
                break;
            default: break;
        }
    }
#else
    if (tab == VREN_TAB_TOOLS) {
        switch (idx) {
            case TOOL_SAVE_LOG: {
                g_vren.ov.live_log_enabled = !g_vren.ov.live_log_enabled;
                if (g_vren.ov.live_log_enabled) {
                    if (liveLogStart()) {
                        savePerGameConfig(false);
                        const char *tid = g_vren.ov.title_id[0] ? g_vren.ov.title_id : "APP";
                        char msg[128];
                        snprintf(msg, sizeof(msg), "Live logs ON -> logs/%s_logs.txt", tid);
                        setToast(msg);
                    } else {
                        g_vren.ov.live_log_enabled = false;
                        setToast("Failed to save logs");
                    }
                } else {
                    savePerGameConfig(false);
                    liveLogStop();
                    setToast("Live logs OFF");
                }
                break;
            }
            case TOOL_TAKE_SHOT:
                g_vren.ov.shot_delay = 2; /* Wait 2 frames so menu clears from front_buf */
                g_vren.ov.menu_open  = false;
                vrenInputSetMenuOpen(false);
                break;
            case TOOL_RESET_MINMAX:
                g_fps_min = g_fps;
                g_fps_max = g_fps;
                g_win_fps_min = 999.0f;
                g_win_fps_max = 0.0f;
                setToast("Min/Max FPS reset");
                break;
            default: break;
        }
    }
#endif
}

static void getRowLabelAndValue(int tab, int idx, char *label, size_t lcap,
                                char *val, size_t vcap, bool *is_active)
{
    static const char *k_hud[]    = { "Off", "Compact", "Compact Plus", "Full Telemetry", "FPS Only" };
    static const char *k_corner[] = { "Top-Left", "Top-Right", "Bottom-Left", "Bottom-Right" };
    static const char *k_theme[]  = { "Game Default", "Vita Blue", "Crimson", "Gold", "Violet", "Emerald", "Amber", "Platinum" };
    static const char *k_vsync[]  = { "V-Sync 60", "Uncapped", "Lock 30" };
    static const char *k_clk[]    = { "App Default", "Balanced (333/166)", "Max (444/222)" };
    static const char *k_msaa[]   = { "App Default", "Off (1x)", "2x MSAA", "4x MSAA" };
    static const char *k_filt[]   = { "App Default", "Force Linear", "Force Nearest" };
#ifdef VREN_DEV_TOOLS
    static const char *k_cull[]   = { "App Default", "No Culling", "Flip CW/CCW" };
#endif

    *is_active = false;
    label[0] = '\0';
    val[0]   = '\0';

    if (tab == VREN_TAB_CHEATS) {
        if (idx >= 0 && idx < g_cheat_count) {
            snprintf(label, lcap, "%s", g_cheat_items[idx].label);
            formatCustomValue(&g_cheat_items[idx], val, vcap, is_active);
        }
        return;
    }

    if (tab == VREN_TAB_PERFORMANCE) {
        switch (idx) {
            case PERF_HUD_MODE:
                snprintf(label, lcap, "Performance HUD");
                snprintf(val, vcap, "%s", k_hud[g_vren.ov.hud_mode]);
                *is_active = (g_vren.ov.hud_mode != 0);
                break;
            case PERF_HUD_CORNER:
                snprintf(label, lcap, "HUD Corner");
                snprintf(val, vcap, "%s", k_corner[g_vren.ov.hud_corner]);
                break;
            case PERF_SHOW_GRAPH:
                snprintf(label, lcap, "Frametime Graph");
                snprintf(val, vcap, "%s", g_vren.ov.hud_show_graph ? "ON" : "OFF");
                *is_active = g_vren.ov.hud_show_graph;
                break;
            case PERF_SHOW_CPU:
                snprintf(label, lcap, "CPU Telemetry");
                snprintf(val, vcap, "%s", g_vren.ov.hud_show_cpu ? "ON" : "OFF");
                *is_active = g_vren.ov.hud_show_cpu;
                break;
            case PERF_SHOW_GPU:
                snprintf(label, lcap, "GPU & Temperature");
                snprintf(val, vcap, "%s", g_vren.ov.hud_show_gpu ? "ON" : "OFF");
                *is_active = g_vren.ov.hud_show_gpu;
                break;
            case PERF_SHOW_MEM:
                snprintf(label, lcap, "VRAM & RAM Usage");
                snprintf(val, vcap, "%s", g_vren.ov.hud_show_mem ? "ON" : "OFF");
                *is_active = g_vren.ov.hud_show_mem;
                break;
            case PERF_TOUCH_SHOT:
                snprintf(label, lcap, "Tap HUD for Screenshot (JPG)");
                snprintf(val, vcap, "%s", g_vren.ov.touch_shot_enabled ? "ON" : "OFF");
                *is_active = g_vren.ov.touch_shot_enabled;
                break;
            case PERF_TAKE_SHOT:
                snprintf(label, lcap, "Take Screenshot Now (JPG)");
                snprintf(val, vcap, "[Run]");
                break;
            case PERF_UI_THEME:
                snprintf(label, lcap, "UI Theme Color");
                snprintf(val, vcap, "%s", k_theme[g_vren.ov.ui_theme]);
                *is_active = true;
                break;
            case PERF_RESET_MINMAX:
                snprintf(label, lcap, "Reset Min / Max FPS");
                snprintf(val, vcap, "[Run]");
                break;
            default: break;
        }
        return;
    }

    if (tab == VREN_TAB_GAME_OPTIONS) {
        if (idx < GOPT_BUILTIN_COUNT) {
            switch (idx) {
                case GOPT_SEC_DISPLAY:
                    snprintf(label, lcap, "DISPLAY & ENGINE");
                    break;
                case GOPT_VSYNC:
                    snprintf(label, lcap, "Target FPS / V-Sync");
                    snprintf(val, vcap, "%s", k_vsync[g_vren.ov.vsync_mode]);
                    *is_active = (g_vren.ov.vsync_mode != (g_vren.cfg.wait_vblank ? 0 : 1));
                    break;
                case GOPT_MSAA:
                    snprintf(label, lcap, "Anti-Aliasing (MSAA)");
                    snprintf(val, vcap, "%s", k_msaa[g_vren.ov.msaa_override]);
                    *is_active = (g_vren.ov.msaa_override != 0);
                    break;
                case GOPT_TEX_FILTER:
                    snprintf(label, lcap, "Texture Filter");
                    snprintf(val, vcap, "%s", k_filt[g_vren.ov.tex_filter]);
                    *is_active = (g_vren.ov.tex_filter != 0);
                    break;
                case GOPT_SEC_SYSTEM:
                    snprintf(label, lcap, "SYSTEM & BOOT");
                    break;
                case GOPT_CLOCKS:
                    snprintf(label, lcap, "CPU / GPU Clocks");
                    snprintf(val, vcap, "%s", k_clk[g_vren.ov.clock_preset]);
                    *is_active = (g_vren.ov.clock_preset != 0);
                    break;
                case GOPT_SPLASH:
                    snprintf(label, lcap, "Boot Splash");
                    snprintf(val, vcap, "%s", g_vren.ov.splash_enabled ? "ON" : "OFF");
                    *is_active = g_vren.ov.splash_enabled;
                    break;
                case GOPT_SPLASH_SOUND:
                    snprintf(label, lcap, "Boot Splash Sound");
                    snprintf(val, vcap, "%s", g_vren.ov.splash_sound ? "ON" : "OFF");
                    *is_active = g_vren.ov.splash_sound;
                    break;
                default: break;
            }
        } else {
            int auto_sec = goptHasAutoSection() ? 1 : 0;
            if (auto_sec && idx == GOPT_BUILTIN_COUNT) {
                snprintf(label, lcap, "GAME SETTINGS");
            } else {
                int cidx = idx - GOPT_BUILTIN_COUNT - auto_sec;
                if (cidx >= 0 && cidx < g_gopt_count) {
                    snprintf(label, lcap, "%s", g_gopt_items[cidx].label);
                    if (g_gopt_items[cidx].kind != VREN_ITEM_SECTION) {
                        formatCustomValue(&g_gopt_items[cidx], val, vcap, is_active);
                    }
                }
            }
        }
        return;
    }

#ifdef VREN_DEV_TOOLS
    if (tab == VREN_TAB_DEV_TOOLS) {
        if (idx < g_dev_count) {
            snprintf(label, lcap, "%s", g_dev_items[idx].label);
            formatCustomValue(&g_dev_items[idx], val, vcap, is_active);
            return;
        }
        int didx = idx - g_dev_count;
        switch (didx) {
            case DEV_SAVE_LOG:
                snprintf(label, lcap, "Save Logs");
                snprintf(val, vcap, "%s", g_vren.ov.live_log_enabled ? "[X] ON" : "[ ] OFF");
                *is_active = g_vren.ov.live_log_enabled;
                break;
            case DEV_REMEMBER:
                snprintf(label, lcap, "Remember Dev Settings");
                snprintf(val, vcap, "%s", g_remember_dev ? "[X] ON" : "[ ] OFF");
                *is_active = g_remember_dev;
                break;
            case DEV_PERF_REC:
                snprintf(label, lcap, "Record 10s Perf Report");
                if (g_perf_rec_on) {
                    snprintf(val, vcap, "REC %d/%d", g_perf_rec_n, PERF_REC_MAX);
                    *is_active = true;
                } else {
                    snprintf(val, vcap, "[Run]");
                }
                break;
            case DEV_NULL_GPU:
                snprintf(label, lcap, "Null-GPU (Skip Draws)");
                snprintf(val, vcap, "%s", g_vren.ov.null_gpu ? "ON" : "OFF");
                *is_active = g_vren.ov.null_gpu;
                break;
            case DEV_DUMP_RES:
                snprintf(label, lcap, "Dump Textures & Shaders");
                snprintf(val, vcap, "[Run]");
                break;
            case DEV_DUMP_FRAME:
                snprintf(label, lcap, "Dump Next Frame Trace");
                snprintf(val, vcap, "[Run]");
                break;
            case DEV_WIREFRAME:
                snprintf(label, lcap, "Wireframe Mode");
                snprintf(val, vcap, "%s", g_vren.ov.wireframe ? "ON" : "OFF");
                *is_active = g_vren.ov.wireframe;
                break;
            case DEV_CULL:
                snprintf(label, lcap, "Culling Override");
                snprintf(val, vcap, "%s", k_cull[g_vren.ov.cull_override]);
                *is_active = (g_vren.ov.cull_override != 0);
                break;
            case DEV_DEPTH:
                snprintf(label, lcap, "Depth Test");
                snprintf(val, vcap, "%s", g_vren.ov.depth_disable ? "FORCE OFF" : "App Default");
                *is_active = g_vren.ov.depth_disable;
                break;
            case DEV_OPAQUE:
                snprintf(label, lcap, "Force Opaque (No Blend)");
                snprintf(val, vcap, "%s", g_vren.ov.force_opaque ? "ON" : "OFF");
                *is_active = g_vren.ov.force_opaque;
                break;
            default: break;
        }
    }
#else
    if (tab == VREN_TAB_TOOLS) {
        switch (idx) {
            case TOOL_SAVE_LOG:
                snprintf(label, lcap, "Save Logs");
                snprintf(val, vcap, "%s", g_vren.ov.live_log_enabled ? "[X] ON" : "[ ] OFF");
                *is_active = g_vren.ov.live_log_enabled;
                break;
            case TOOL_TAKE_SHOT:
                snprintf(label, lcap, "Take Screenshot Now (JPG)");
                snprintf(val, vcap, "[Run]");
                break;
            case TOOL_RESET_MINMAX:
                snprintf(label, lcap, "Reset Min / Max FPS");
                snprintf(val, vcap, "[Run]");
                break;
            default: break;
        }
    }
#endif
}

static void pollMenuInput(void) {
    SceCtrlData pad;
    if (vrenInputPollReal(&pad) < 0) return;

    uint32_t btns    = pad.buttons;
    uint32_t pressed = btns & ~g_prev_btns;
    g_prev_btns      = btns;

    const uint32_t combo_mask = SCE_CTRL_LTRIGGER | SCE_CTRL_RTRIGGER | SCE_CTRL_SELECT;
    bool combo = ((btns & combo_mask) == combo_mask);
    if (combo && !g_combo_prev) {
        if (!g_vren.ov.menu_open) {
            snapshotRestartItems();
            g_reset_modal_open  = false;
            g_vren.ov.menu_open = true;
            vrenInputSetMenuOpen(true);
        } else if (g_restart_modal_open || g_reset_modal_open) {
            g_restart_modal_open = false;
            g_reset_modal_open   = false;
            g_vren.ov.menu_open  = false;
            vrenInputSetMenuOpen(false);
        } else {
            requestMenuClose();
        }
        g_combo_prev = true;
        return; /* Consume toggle frame so L/R doesn't switch tab on open */
    }
    g_combo_prev = combo;

    if (!g_vren.ov.menu_open) {
        vrenInputTickGrace();
        return;
    }

    /* Handle "Restart Required" informational modal popup exclusively while open */
    if (g_restart_modal_open) {
        if (pressed & (SCE_CTRL_CROSS | SCE_CTRL_CIRCLE)) {
            g_restart_modal_open = false;
            g_vren.ov.menu_open  = false;
            vrenInputSetMenuOpen(false);
        }
        return;
    }

    /* Handle "Reset to Defaults" confirmation modal (starts on No; move to Yes) */
    if (g_reset_modal_open) {
        if (pressed & (SCE_CTRL_LEFT | SCE_CTRL_RIGHT)) {
            g_reset_modal_sel ^= 1;
        } else if (pressed & SCE_CTRL_CIRCLE) {
            g_reset_modal_open = false;
        } else if (pressed & SCE_CTRL_CROSS) {
            bool do_reset = (g_reset_modal_sel == 1);
            g_reset_modal_open = false;
            if (do_reset) {
                resetAllSettingsToDefaults();
            }
        }
        return;
    }

    if (pressed & SCE_CTRL_CIRCLE) {
        requestMenuClose();
        return;
    }

    if (pressed & SCE_CTRL_TRIANGLE) {
        g_reset_modal_sel  = 0; /* Always default to No */
        g_reset_modal_open = true;
        return;
    }

    /* Switch tabs with L / R (only when SELECT is not held) */
    if (!(btns & SCE_CTRL_SELECT)) {
        if (pressed & SCE_CTRL_LTRIGGER) {
            g_active_tab = (g_active_tab + VREN_NUM_TABS - 1) % VREN_NUM_TABS;
        }
        if (pressed & SCE_CTRL_RTRIGGER) {
            g_active_tab = (g_active_tab + 1) % VREN_NUM_TABS;
        }
    }

    int count = getTabItemCount(g_active_tab);
    if (count <= 0) return;

    int cur = snapCursorToSelectable(g_active_tab, g_tab_cursor[g_active_tab], +1);

    if (pressed & SCE_CTRL_UP) {
        cur = snapCursorToSelectable(g_active_tab, (cur + count - 1) % count, -1);
    } else if (pressed & SCE_CTRL_DOWN) {
        cur = snapCursorToSelectable(g_active_tab, (cur + 1) % count, +1);
    }

    g_tab_cursor[g_active_tab] = cur;

    /* Maintain scroll window of 10 visible rows (keep section header visible above top item) */
    int vis = 10;
    int scr = g_tab_scroll[g_active_tab];
    if (cur < scr)        scr = cur;
    if (cur > 0 && isRowSection(g_active_tab, cur - 1) && scr == cur) scr = cur - 1;
    if (cur >= scr + vis) scr = cur - vis + 1;
    if (scr < 0)          scr = 0;
    if (count > vis && scr > count - vis) scr = count - vis;
    g_tab_scroll[g_active_tab] = scr;

    if (!isRowSection(g_active_tab, cur)) {
        if (pressed & (SCE_CTRL_CROSS | SCE_CTRL_RIGHT)) {
            applyMenuAction(g_active_tab, cur, +1);
        } else if (pressed & SCE_CTRL_LEFT) {
            applyMenuAction(g_active_tab, cur, -1);
        }
    }
}

static void drawRestartModal(float tr, float tg, float tb) {
    const float fb_w = (float)g_vren.fb_width;
    const float fb_h = (float)g_vren.fb_height;
    const float bw   = 476.0f;
    const float bh   = 186.0f;
    const float bx   = (fb_w - bw) * 0.5f;
    const float by   = (fb_h - bh) * 0.5f;

    /* Dim scrim over underlying menu */
    vrenOverlayDrawRect(0.0f, 0.0f, fb_w, fb_h, 0.0f, 0.0f, 0.0f, 0.58f);

    /* Studio modal card */
    vrenOverlayDrawRect(bx - 1.0f, by - 1.0f, bw + 2.0f, bh + 2.0f, tr, tg, tb, 0.42f);
    vrenOverlayDrawRect(bx, by, bw, bh, 0.035f, 0.045f, 0.080f, 0.98f);
    vrenOverlayDrawRect(bx, by, bw, 3.0f, tr, tg, tb, 1.0f);

    /* Title */
    const char *title = "Restart Required";
    float tw = vrenOverlayMeasureText(1.06f, title);
    vrenOverlayDrawText(bx + (bw - tw) * 0.5f, by + 16.0f, 1.06f,
                        0.28f + tr * 0.72f, 0.28f + tg * 0.72f, 0.28f + tb * 0.72f, 1.0f, title);
    vrenOverlayDrawRect(bx + 22.0f, by + 42.0f, bw - 44.0f, 1.0f, 1.0f, 1.0f, 1.0f, 0.14f);

    /* Body lines */
    char line1[136];
    if (g_restart_modal_val[0]) {
        snprintf(line1, sizeof(line1), "%s:  %s", g_restart_modal_opt, g_restart_modal_val);
    } else {
        snprintf(line1, sizeof(line1), "%s updated.", g_restart_modal_opt);
    }
    const char *line2 = "Close and reopen the game to apply this change.";

    float w1 = vrenOverlayMeasureText(0.92f, line1);
    float w2 = vrenOverlayMeasureText(0.88f, line2);
    vrenOverlayDrawText(bx + (bw - w1) * 0.5f, by + 56.0f, 0.92f, 0.95f, 0.97f, 1.00f, 1.0f, line1);
    vrenOverlayDrawText(bx + (bw - w2) * 0.5f, by + 80.0f, 0.88f, 0.72f, 0.78f, 0.88f, 1.0f, line2);

    /* Single centered OK button */
    const float btn_w = 186.0f;
    const float btn_h = 34.0f;
    float btn_x = bx + (bw - btn_w) * 0.5f;
    float btn_y = by + 114.0f;
    vrenOverlayDrawRect(btn_x, btn_y, btn_w, btn_h,
                        0.06f + tr * 0.28f, 0.07f + tg * 0.28f, 0.11f + tb * 0.28f, 0.98f);
    vrenOverlayDrawRect(btn_x, btn_y + btn_h - 2.5f, btn_w, 2.5f, tr, tg, tb, 1.0f);
    float lw = vrenOverlayMeasureText(0.94f, "OK");
    vrenOverlayDrawText(btn_x + (btn_w - lw) * 0.5f, btn_y + 7.0f, 0.94f, 1.0f, 1.0f, 1.0f, 1.0f, "OK");

    /* Centered PlayStation button hints */
    {
        const float hsc = 0.84f;
        const float hy  = by + bh - 25.0f;
        float w_a = vrenOverlayMeasureText(hsc, VREN_CH_CROSS);
        float w_b = vrenOverlayMeasureText(hsc, " / ");
        float w_c = vrenOverlayMeasureText(hsc, VREN_CH_CIRCLE);
        float w_d = vrenOverlayMeasureText(hsc, " OK");
        float hx  = bx + (bw - (w_a + w_b + w_c + w_d)) * 0.5f;
        hx = drawSeg(hx, hy, hsc, 0.42f, 0.74f, 1.00f, VREN_CH_CROSS);
        hx = drawSeg(hx, hy, hsc, 0.62f, 0.69f, 0.79f, " / ");
        hx = drawSeg(hx, hy, hsc, 1.00f, 0.44f, 0.48f, VREN_CH_CIRCLE);
        (void)drawSeg(hx, hy, hsc, 0.62f, 0.69f, 0.79f, " OK");
    }
}

static void drawResetModal(float tr, float tg, float tb) {
    const float fb_w = (float)g_vren.fb_width;
    const float fb_h = (float)g_vren.fb_height;
    const float bw   = 476.0f;
    const float bh   = 186.0f;
    const float bx   = (fb_w - bw) * 0.5f;
    const float by   = (fb_h - bh) * 0.5f;

    /* Dim scrim over underlying menu */
    vrenOverlayDrawRect(0.0f, 0.0f, fb_w, fb_h, 0.0f, 0.0f, 0.0f, 0.58f);

    /* Studio modal card */
    vrenOverlayDrawRect(bx - 1.0f, by - 1.0f, bw + 2.0f, bh + 2.0f, tr, tg, tb, 0.42f);
    vrenOverlayDrawRect(bx, by, bw, bh, 0.035f, 0.045f, 0.080f, 0.98f);
    vrenOverlayDrawRect(bx, by, bw, 3.0f, tr, tg, tb, 1.0f);

    /* Title */
    const char *title = "Reset to Defaults";
    float tw = vrenOverlayMeasureText(1.06f, title);
    vrenOverlayDrawText(bx + (bw - tw) * 0.5f, by + 16.0f, 1.06f,
                        0.28f + tr * 0.72f, 0.28f + tg * 0.72f, 0.28f + tb * 0.72f, 1.0f, title);
    vrenOverlayDrawRect(bx + 22.0f, by + 42.0f, bw - 44.0f, 1.0f, 1.0f, 1.0f, 1.0f, 0.14f);

    /* Body lines */
    const char *line1 = "Are you sure you want to reset all settings";
    const char *line2 = "to their default values?";
    float w1 = vrenOverlayMeasureText(0.92f, line1);
    float w2 = vrenOverlayMeasureText(0.92f, line2);
    vrenOverlayDrawText(bx + (bw - w1) * 0.5f, by + 56.0f, 0.92f, 0.95f, 0.97f, 1.00f, 1.0f, line1);
    vrenOverlayDrawText(bx + (bw - w2) * 0.5f, by + 79.0f, 0.92f, 0.76f, 0.82f, 0.90f, 1.0f, line2);

    /* Side-by-side No (default) and Yes buttons */
    const float btn_w = 148.0f;
    const float btn_h = 34.0f;
    const float gap   = 24.0f;
    const float row_x = bx + (bw - (btn_w * 2.0f + gap)) * 0.5f;
    const float btn_y = by + 114.0f;
    static const char *k_btns[2] = { "No", "Yes" };

    for (int i = 0; i < 2; ++i) {
        float x   = row_x + (float)i * (btn_w + gap);
        bool  sel = (g_reset_modal_sel == i);
        if (sel) {
            vrenOverlayDrawRect(x, btn_y, btn_w, btn_h,
                                0.06f + tr * 0.28f, 0.07f + tg * 0.28f, 0.11f + tb * 0.28f, 0.98f);
            vrenOverlayDrawRect(x, btn_y + btn_h - 2.5f, btn_w, 2.5f, tr, tg, tb, 1.0f);
        } else {
            vrenOverlayDrawRect(x, btn_y, btn_w, btn_h, 0.07f, 0.09f, 0.14f, 0.78f);
            vrenOverlayDrawRect(x, btn_y + btn_h - 1.0f, btn_w, 1.0f, 1.0f, 1.0f, 1.0f, 0.12f);
        }
        float lw = vrenOverlayMeasureText(0.94f, k_btns[i]);
        vrenOverlayDrawText(x + (btn_w - lw) * 0.5f, btn_y + 7.0f, 0.94f,
                            sel ? 1.0f : 0.68f, sel ? 1.0f : 0.74f, sel ? 1.0f : 0.84f, 1.0f, k_btns[i]);
    }

    /* Centered PlayStation button hints */
    {
        const float hsc = 0.84f;
        const float hy  = by + bh - 25.0f;
        float tot = vrenOverlayMeasureText(hsc,
            VREN_CH_DPAD_LR " Select    "
            VREN_CH_CROSS " Confirm    "
            VREN_CH_CIRCLE " Cancel");
        float hx  = bx + (bw - tot) * 0.5f;
        hx = drawSeg(hx, hy, hsc, 0.86f, 0.90f, 0.96f, VREN_CH_DPAD_LR);
        hx = drawSeg(hx, hy, hsc, 0.62f, 0.69f, 0.79f, " Select    ");
        hx = drawSeg(hx, hy, hsc, 0.42f, 0.74f, 1.00f, VREN_CH_CROSS);
        hx = drawSeg(hx, hy, hsc, 0.62f, 0.69f, 0.79f, " Confirm    ");
        hx = drawSeg(hx, hy, hsc, 1.00f, 0.44f, 0.48f, VREN_CH_CIRCLE);
        (void)drawSeg(hx, hy, hsc, 0.62f, 0.69f, 0.79f, " Cancel");
    }
}

static void drawInGameMenu(void) {
    static const char *k_tab_names[4] = {
        "Cheats",
        "Performance",
        "Game Options",
#ifdef VREN_DEV_TOOLS
        "Dev Tools"
#else
        "Tools"
#endif
    };

    const float fb_w = (float)g_vren.fb_width;
    const float fb_h = (float)g_vren.fb_height;
    const float mw = 680.0f;
    const float mh = 412.0f;
    const float mx = (fb_w - mw) * 0.5f;
    const float my = (fb_h - mh) * 0.5f - 10.0f;

    float tr, tg, tb;
    vrenOverlayGetThemeRgb(&tr, &tg, &tb);

    /* Subtle dark backdrop over game */
    vrenOverlayDrawRect(0.0f, 0.0f, fb_w, fb_h, 0.0f, 0.0f, 0.0f, 0.54f);

    /* Main window card */
    vrenOverlayDrawRect(mx, my, mw, mh, 0.035f, 0.045f, 0.075f, 0.95f);
    vrenOverlayDrawRect(mx, my, mw, 2.5f, tr, tg, tb, 0.98f);
    vrenOverlayDrawRect(mx, my + mh - 1.5f, mw, 1.5f, tr, tg, tb, 0.42f);

    /* Top tab bar flanked by PlayStation L / R shoulder icons */
    float tab_y = my + 12.0f;
    float tab_h = 32.0f;
    float sh_w  = 26.0f;
    float tabs_x = mx + 16.0f + sh_w;
    float inner_w = mw - 32.0f - sh_w * 2.0f;
    float tab_w = inner_w / (float)VREN_NUM_TABS;

    vrenOverlayDrawText(mx + 18.0f, tab_y + 7.5f, 0.95f, 0.78f, 0.84f, 0.92f, 0.95f, VREN_CH_L);
    vrenOverlayDrawText(mx + mw - 16.0f - sh_w + 5.0f, tab_y + 7.5f, 0.95f, 0.78f, 0.84f, 0.92f, 0.95f, VREN_CH_R);

    for (int t = 0; t < VREN_NUM_TABS; ++t) {
        float tx = tabs_x + (float)t * tab_w;
        bool sel = (t == g_active_tab);
        if (sel) {
            vrenOverlayDrawRect(tx + 2.0f, tab_y, tab_w - 4.0f, tab_h,
                                0.05f + tr * 0.24f, 0.06f + tg * 0.24f, 0.10f + tb * 0.24f, 0.96f);
            vrenOverlayDrawRect(tx + 2.0f, tab_y + tab_h - 2.5f, tab_w - 4.0f, 2.5f, tr, tg, tb, 1.0f);
        } else {
            vrenOverlayDrawRect(tx + 2.0f, tab_y, tab_w - 4.0f, tab_h, 0.07f, 0.09f, 0.14f, 0.72f);
        }
        float tw = vrenOverlayMeasureText(0.95f, k_tab_names[t]);
        float cx = tx + (tab_w - tw) * 0.5f;
        vrenOverlayDrawText(cx, tab_y + 6.0f, 0.95f,
                            sel ? 1.0f : 0.65f,
                            sel ? 1.0f : 0.72f,
                            sel ? 1.0f : 0.82f, 1.0f, k_tab_names[t]);
    }

    float list_y = tab_y + tab_h + 12.0f;
    vrenOverlayDrawRect(mx + 16.0f, list_y - 5.0f, mw - 32.0f, 1.0f, 1.0f, 1.0f, 1.0f, 0.12f);

    int count = getTabItemCount(g_active_tab);
    if (count == 0) {
        const char *empty_msg = "No cheats registered for this game";
        float ew = vrenOverlayMeasureText(0.96f, empty_msg);
        vrenOverlayDrawText(mx + (mw - ew) * 0.5f, list_y + 115.0f, 0.96f,
                            0.62f, 0.68f, 0.78f, 1.0f, empty_msg);
    } else {
        const int max_vis = 10;
        const float row_h = 30.0f;
        int cur = g_tab_cursor[g_active_tab];
        int scr = g_tab_scroll[g_active_tab];
        int end = (scr + max_vis < count) ? (scr + max_vis) : count;

        for (int i = scr; i < end; ++i) {
            float ry = list_y + (float)(i - scr) * row_h;
            char lbl[64], val[64];
            bool active = false;
            getRowLabelAndValue(g_active_tab, i, lbl, sizeof(lbl), val, sizeof(val), &active);

            if (isRowSection(g_active_tab, i)) {
                /* Non-selectable category section header with themed hairline */
                float hsc = 0.80f;
                float lw  = vrenOverlayMeasureText(hsc, lbl);
                float hy  = ry + 9.0f;
                vrenOverlayDrawText(mx + 24.0f, hy, hsc,
                                    0.24f + tr * 0.76f, 0.24f + tg * 0.76f, 0.24f + tb * 0.76f, 0.96f, lbl);
                float line_x = mx + 24.0f + lw + 10.0f;
                float line_w = (mx + mw - 24.0f) - line_x;
                if (line_w > 4.0f) {
                    vrenOverlayDrawRect(line_x, hy + 8.0f, line_w, 1.0f, tr, tg, tb, 0.30f);
                }
                continue;
            }

            bool sel = (i == cur);
            if (sel) {
                vrenOverlayDrawRect(mx + 16.0f, ry, mw - 32.0f, row_h - 2.0f,
                                    0.05f + tr * 0.22f, 0.06f + tg * 0.22f, 0.10f + tb * 0.22f, 0.92f);
                vrenOverlayDrawRect(mx + 16.0f, ry, 3.5f, row_h - 2.0f, tr, tg, tb, 1.0f);
            } else if ((i & 1) == 0) {
                vrenOverlayDrawRect(mx + 16.0f, ry, mw - 32.0f, row_h - 2.0f, 1.0f, 1.0f, 1.0f, 0.025f);
            }

            vrenOverlayDrawText(mx + 30.0f, ry + 4.0f, 0.96f,
                                sel ? 1.0f : 0.88f, sel ? 1.0f : 0.91f, sel ? 1.0f : 0.96f, 1.0f, lbl);

            if (isRowRestartRequired(g_active_tab, i) && strstr(lbl, "Restart") == NULL) {
                float lw = vrenOverlayMeasureText(0.96f, lbl);
                vrenOverlayDrawText(mx + 30.0f + lw + 8.0f, ry + 6.5f, 0.76f,
                                    0.96f, 0.74f, 0.36f, sel ? 0.95f : 0.72f, "[Restart]");
            }

            float vw = vrenOverlayMeasureText(0.96f, val);
            float vx = mx + mw - 30.0f - vw;
            if (g_active_tab == VREN_TAB_PERFORMANCE && i == PERF_UI_THEME) {
                /* Live color swatch next to UI Theme Color value */
                float sw = 12.0f;
                float sx = vx - sw - 8.0f;
                float sy = ry + (row_h - 2.0f - sw) * 0.5f;
                vrenOverlayDrawRect(sx - 1.0f, sy - 1.0f, sw + 2.0f, sw + 2.0f, 1.0f, 1.0f, 1.0f, 0.45f);
                vrenOverlayDrawRect(sx, sy, sw, sw, tr, tg, tb, 1.0f);
            }
            float vr = active ? (0.22f + tr * 0.78f) : (sel ? (0.68f + tr * 0.32f) : 0.66f);
            float vg = active ? (0.22f + tg * 0.78f) : (sel ? (0.68f + tg * 0.32f) : 0.72f);
            float vb = active ? (0.22f + tb * 0.78f) : (sel ? (0.68f + tb * 0.32f) : 0.80f);
            vrenOverlayDrawText(vx, ry + 4.0f, 0.96f, vr, vg, vb, 1.0f, val);
        }

        /* Subtle scroll indicator if more than 10 items */
        if (count > max_vis) {
            float track_h = (float)max_vis * row_h - 4.0f;
            float thumb_h = track_h * ((float)max_vis / (float)count);
            float thumb_y = list_y + (track_h - thumb_h) * ((float)scr / (float)(count - max_vis));
            vrenOverlayDrawRect(mx + mw - 12.0f, list_y, 3.0f, track_h, 1.0f, 1.0f, 1.0f, 0.10f);
            vrenOverlayDrawRect(mx + mw - 12.0f, thumb_y, 3.0f, thumb_h, tr, tg, tb, 0.85f);
        }
    }

    /* Footer PlayStation button hints inside card */
    vrenOverlayDrawRect(mx + 16.0f, my + mh - 36.0f, mw - 32.0f, 1.0f, 1.0f, 1.0f, 1.0f, 0.14f);
    {
        const float hsc = 0.84f;
        const float hy  = my + mh - 28.0f;
        float tot = vrenOverlayMeasureText(hsc,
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

    /* Discreet left-aligned "Powered by VitaRender" watermark below the UI card */
    {
        const float fsc = 0.80f;
        const char *p1 = "Powered by ";
        const char *p2 = "Vita";
        const char *p3 = "Render";
        float w1 = vrenOverlayMeasureText(fsc, p1);
        float w2 = vrenOverlayMeasureText(fsc, p2);
        float fx = mx + 6.0f;
        float fy = my + mh + 9.0f;

        /* Subtle 1px drop shadow for legibility without a box/pill */
        vrenOverlayDrawText(fx + 1.0f,           fy + 1.0f, fsc, 0.0f, 0.0f, 0.0f, 0.65f, p1);
        vrenOverlayDrawText(fx + w1 + 1.0f,      fy + 1.0f, fsc, 0.0f, 0.0f, 0.0f, 0.65f, p2);
        vrenOverlayDrawText(fx + w1 + w2 + 1.0f, fy + 1.0f, fsc, 0.0f, 0.0f, 0.0f, 0.65f, p3);

        vrenOverlayDrawText(fx,           fy, fsc, 0.86f, 0.89f, 0.94f, 0.76f, p1);
        vrenOverlayDrawText(fx + w1,      fy, fsc, tr,    tg,    tb,    0.92f, p2);
        vrenOverlayDrawText(fx + w1 + w2, fy, fsc, 0.96f, 0.98f, 1.00f, 0.88f, p3);
    }

    if (g_restart_modal_open) {
        drawRestartModal(tr, tg, tb);
    } else if (g_reset_modal_open) {
        drawResetModal(tr, tg, tb);
    }
}

/* --- Per-Frame Entry Point called from vrenSwapBuffersEx() --- */

/* Tap anywhere on the visible Performance HUD (front touchscreen) to capture a JPG screenshot */
static void pollHudTouchScreenshot(void) {
    if (!g_vren.ov.touch_shot_enabled || g_vren.ov.menu_open ||
        g_vren.ov.hud_mode == 0 || !g_hud_rect_valid) {
        g_touch_prev = false;
        return;
    }

    SceTouchData td;
    if (vrenInputPollTouchFront(&td) < 0) return;

    bool touching = (td.reportNum > 0u);
    if (touching && !g_touch_prev) {
        /* PS Vita front touch panel coordinates: 1920 x 1088 -> scale to active fb_w x fb_h */
        float tx = (float)td.report[0].x * ((float)g_vren.fb_width  / 1920.0f);
        float ty = (float)td.report[0].y * ((float)g_vren.fb_height / 1088.0f);
        const float pad = 8.0f;
        if (tx >= g_hud_rect_x - pad && tx <= g_hud_rect_x + g_hud_rect_w + pad &&
            ty >= g_hud_rect_y - pad && ty <= g_hud_rect_y + g_hud_rect_h + pad) {
            vrenInputConsumeTouch(8);
            captureScreenshotJpg();
        }
    }
    g_touch_prev = touching;
}

#ifdef VREN_DEV_TOOLS
static char g_frame_dev_status[128];
static bool g_frame_has_dev_status = false;
#endif

bool vrenOverlayUpdate(void) {
    if (!g_vren.ov.ready) return false;

    if (g_shot_toast_ready) {
        g_shot_toast_ready = 0;
        setToast(g_shot_toast_msg);
    }

    if (g_vren.ov.shot_delay > 0) {
        g_vren.ov.shot_delay--;
        if (g_vren.ov.shot_delay == 0) {
            captureScreenshotJpg();
        }
    }

#ifdef VREN_DEV_TOOLS
    if (g_vren.ov.dump_active && g_vren.ov.dump_fd >= 0) {
        sceIoClose(g_vren.ov.dump_fd);
        g_vren.ov.dump_fd     = -1;
        g_vren.ov.dump_active = false;
        const char *tid = g_vren.ov.title_id[0] ? g_vren.ov.title_id : "VREN";
        char toast[128];
        snprintf(toast, sizeof(toast), "Frame dump saved -> frame_dump_%s.txt", tid);
        setToast(toast);
    }
    if (g_vren.ov.dump_next_frame) {
        g_vren.ov.dump_next_frame = false;
        sceIoMkdir("ux0:data", 0777);
        sceIoMkdir("ux0:data/vitarender", 0777);
        const char *tid = g_vren.ov.title_id[0] ? g_vren.ov.title_id : "VREN";
        char path[128];
        snprintf(path, sizeof(path), "ux0:data/vitarender/frame_dump_%s.txt", tid);
        g_vren.ov.dump_fd = sceIoOpen(path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
        if (g_vren.ov.dump_fd >= 0) {
            char hdr[128];
            int n = snprintf(hdr, sizeof(hdr), "=== VitaRender Draw Trace (%s, frame %llu) ===\n",
                             tid, (unsigned long long)(g_vren.frame_index + 1ULL));
            if (n > 0) sceIoWrite(g_vren.ov.dump_fd, hdr, (SceSize)n);
            g_dump_count = 0;
            g_vren.ov.dump_active = true;
        } else {
            setToast("Frame dump failed");
        }
    }
#endif

    updateTelemetry();
    pollMenuInput();
    pollHudTouchScreenshot();

    bool need_draw = (g_vren.ov.hud_mode != 0) || g_vren.ov.menu_open ||
                     (g_toast_frames > 0) || (g_shot_flash_frames > 0);
#ifdef VREN_DEV_TOOLS
    g_frame_has_dev_status = buildDevStatusString(g_frame_dev_status, sizeof(g_frame_dev_status));
    if (g_perf_rec_on || g_frame_has_dev_status) need_draw = true;
#endif
    if (!need_draw) {
        g_hud_rect_valid = false;
    }
    return need_draw;
}

void vrenOverlayDraw(void) {
    if (!g_vren.ov.ready) return;

    vrenOverlayBeginUi();

    g_hud_rect_valid = false;
    if (g_vren.ov.hud_mode == 1)      drawCompactHud(false);
    else if (g_vren.ov.hud_mode == 2) drawCompactHud(true);
    else if (g_vren.ov.hud_mode == 3) drawFullHud();
    else if (g_vren.ov.hud_mode == 4) drawFpsOnlyHud();

    /* Subtle tactile flash highlight around the Performance HUD when tapped for a screenshot */
    if (g_shot_flash_frames > 0) {
        if (g_hud_rect_valid) {
            float tr, tg, tb;
            vrenOverlayGetThemeRgb(&tr, &tg, &tb);
            float fa = (float)g_shot_flash_frames / 6.0f;
            vrenOverlayDrawRect(g_hud_rect_x, g_hud_rect_y, g_hud_rect_w, g_hud_rect_h,
                                0.5f + tr * 0.5f, 0.5f + tg * 0.5f, 0.5f + tb * 0.5f, fa * 0.45f);
            vrenOverlayDrawRect(g_hud_rect_x, g_hud_rect_y, g_hud_rect_w, 2.0f, 1.0f, 1.0f, 1.0f, fa * 0.95f);
        }
        g_shot_flash_frames--;
    }

#ifdef VREN_DEV_TOOLS
    if (g_frame_has_dev_status && !devStatusAttachedToBottomHud()) {
        drawDevStatusCornerPill(g_frame_dev_status);
    }
    if (g_perf_rec_on && !g_vren.ov.menu_open) {
        char rec[48];
        snprintf(rec, sizeof(rec), "REC PERF %d/%d", g_perf_rec_n, PERF_REC_MAX);
        float rw = vrenOverlayMeasureText(0.90f, rec) + 18.0f;
        float rx = (float)g_vren.fb_width - rw - 10.0f;
        float ry = (float)g_vren.fb_height - 32.0f;
        vrenOverlayDrawRect(rx, ry, rw, 24.0f, 0.45f, 0.05f, 0.08f, 0.90f);
        vrenOverlayDrawText(rx + 9.0f, ry + 3.0f, 0.90f, 1.0f, 0.90f, 0.90f, 1.0f, rec);
    }
#endif

    if (g_vren.ov.menu_open) {
        drawInGameMenu();
    }

    if (g_toast_frames > 0 && g_toast[0]) {
        float tr, tg, tb;
        vrenOverlayGetThemeRgb(&tr, &tg, &tb);
        float alpha = (g_toast_frames < 20) ? ((float)g_toast_frames / 20.0f) : 1.0f;
        float tw = vrenOverlayMeasureText(0.94f, g_toast) + 28.0f;
        float tx = ((float)g_vren.fb_width - tw) * 0.5f;
        float ty = g_vren.ov.menu_open ? 18.0f : ((float)g_vren.fb_height - 44.0f);
        vrenOverlayDrawRect(tx, ty, tw, 28.0f,
                            0.03f + tr * 0.10f, 0.04f + tg * 0.10f, 0.07f + tb * 0.10f, 0.94f * alpha);
        vrenOverlayDrawRect(tx, ty, tw, 2.0f, tr, tg, tb, 0.98f * alpha);
        vrenOverlayDrawText(tx + 14.0f, ty + 4.0f, 0.94f, 0.95f, 0.98f, 1.00f, alpha, g_toast);
        g_toast_frames--;
    }

    vrenOverlayEndUi();
}

void vrenOverlayRender(void) {
    if (vrenOverlayUpdate()) {
        vrenOverlayDraw();
    }
}
