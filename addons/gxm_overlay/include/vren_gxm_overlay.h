/* VitaRenderGxmOverlay: Standalone 3.0s splash card & L+R+SELECT telemetry/options overlay
 * rendered directly over an external SceGxmContext (no VitaRender OpenGL ES 2.0 layer required). */
#ifndef VREN_GXM_OVERLAY_H
#define VREN_GXM_OVERLAY_H

#include <stdbool.h>
#include <stdint.h>
#include <psp2/gxm.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*VrenGxmOverlayCallback)(void *user);

/* Optional host engine telemetry snapshot reported by get_stats callback */
typedef struct VrenGxmOverlayStats {
    uint32_t frame_draws;
    uint32_t frame_scenes;
    uint32_t vp_count;
    uint32_t fp_count;
    float    vram_used_mb;
    float    ram_used_mb;
    float    tex_mb;
    float    buf_mb;
    float    os_free_mb;      /* Optional: free main RAM in MiB (0 = auto) */
    uint32_t sys_vram_tot_mb; /* Optional: total VRAM MiB (0 = 128)        */
    uint32_t sys_ram_tot_mb;  /* Optional: total RAM MiB  (0 = 365)        */
} VrenGxmOverlayStats;

typedef struct VrenGxmOverlayConfig {
    SceGxmContext        *gxm_ctx;            /* Required: host engine SceGxmContext              */
    SceGxmShaderPatcher  *patcher;            /* Required: host engine SceGxmShaderPatcher        */
    uint32_t              width;              /* Display width (default 960)                      */
    uint32_t              height;             /* Display height (default 544)                     */
    SceGxmMultisampleMode msaa_mode;          /* Backbuffer MSAA mode (default NONE)              */
    const char           *title_id;           /* Optional (auto-detected if NULL)                 */
    const char           *game_title;         /* Optional display title (default "VitaRender")    */
    const char           *ini_path;           /* Optional settings INI path                       */
    uint32_t              theme_color_rgb;    /* Default accent 0xRRGGBB (0 = Vita Blue 0x38B6FF) */

    /* Optional host callbacks */
    void (*set_vsync)(int mode, void *user);  /* -1=Game Default, 0=Uncapped, 1=60fps, 2=30fps    */
    void (*get_stats)(VrenGxmOverlayStats *out, void *user);
    void (*splash_begin_frame)(void *user);   /* Begin backbuffer scene for intro splash          */
    void (*splash_end_frame)(bool wait_vblank, void *user); /* End scene & swap for intro splash  */
    /* Optional: return completed RGBA8888 front/backbuffer pointer for Touch HUD & menu screenshots */
    const void *(*get_backbuffer_rgba)(uint32_t *out_w, uint32_t *out_h,
                                       uint32_t *out_stride_px, void *user);
    /* Optional: notify host to ignore front touch input for N frames after tapping the HUD */
    void (*consume_touch)(int frames, void *user);
    void *user_data;
} VrenGxmOverlayConfig;

void vrenGxmOverlayDefaultConfig(VrenGxmOverlayConfig *cfg);
bool vrenGxmOverlayInit(const VrenGxmOverlayConfig *cfg);
void vrenGxmOverlayRunSplash(void);
void vrenGxmOverlayDraw(void);
void vrenGxmOverlayShutdown(void);

bool vrenGxmOverlayIsMenuOpen(void);
bool vrenGxmOverlayIsInputBlocked(void);
bool vrenGxmOverlayIsTouchBlocked(void);
void vrenGxmOverlaySetToast(const char *msg);

/* Per-game Cheats tab registration */
void vrenGxmOverlayRegisterCheatSection(const char *title);
void vrenGxmOverlayRegisterCheatBool(const char *label, bool *val,
                                     VrenGxmOverlayCallback on_change, void *user);
void vrenGxmOverlayRegisterCheatInt(const char *label, int *val, int min_v, int max_v, int step,
                                    const char *const *enum_labels,
                                    VrenGxmOverlayCallback on_change, void *user);
void vrenGxmOverlayRegisterCheatAction(const char *label,
                                       VrenGxmOverlayCallback on_trigger, void *user);

/* Per-game Options tab registration */
void vrenGxmOverlayRegisterOptionSection(const char *title);
void vrenGxmOverlayRegisterOptionBool(const char *label, bool *val,
                                      VrenGxmOverlayCallback on_change, void *user);
void vrenGxmOverlayRegisterOptionInt(const char *label, int *val, int min_v, int max_v, int step,
                                     const char *const *enum_labels,
                                     VrenGxmOverlayCallback on_change, void *user);
void vrenGxmOverlayRegisterOptionAction(const char *label,
                                        VrenGxmOverlayCallback on_trigger, void *user);

void vrenGxmOverlayAddResetDefaultsCallback(VrenGxmOverlayCallback fn, void *user);
void vrenGxmOverlayClearMenuItems(void);

/* Crash-safe numeric event ring & live support log (ux0:data/vitarender/logs/<TITLEID>_logs.txt) */
void vrenGxmOverlayReportEvent(uint16_t code, uint32_t a, uint32_t b);
bool vrenGxmOverlaySaveSupportLog(char *out_path, size_t out_cap);

#ifdef __cplusplus
}
#endif

#endif /* VREN_GXM_OVERLAY_H */
