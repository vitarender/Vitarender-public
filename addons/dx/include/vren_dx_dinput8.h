/* VitaRenderDX: Generic DirectInput 8 HLE (PS Vita gamepad, keyboard, mouse). */
#ifndef VREN_DX_DINPUT8_H
#define VREN_DX_DINPUT8_H

#include <stdint.h>
#include <stdbool.h>
#include "win32hle.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct VrenDxPadState {
    uint32_t buttons;
    int      lx, ly, rx, ry;
    int      front_touch;
    int      front_x, front_y;
    int      rear_touch;
} VrenDxPadState;

/* Mutable DIJOYSTATE snapshot passed to optional filter_joy callback */
typedef struct VrenDxJoyState {
    int32_t axes[6];     /* X, Y, Z, Rx, Ry, Rz in configured DIPROP_RANGE */
    uint32_t pov[4];     /* POV hat degrees*100 (0xFFFFFFFF = centered) */
    uint8_t buttons[12]; /* 0x80 = pressed */
    bool    suppress_all;
} VrenDxJoyState;

/* Optional custom pad button mapper: fill DIJOYSTATE rgbButtons[0..11] (0x80=pressed) */
typedef void (*VrenDxPadMapFn)(const VrenDxPadState *pad, uint8_t buttons_out[12], void *user);
/* Optional full joy state filter (runs every pad poll before copying to guest) */
typedef void (*VrenDxPadStateFn)(const VrenDxPadState *pad, VrenDxJoyState *joy, void *user);
/* Optional keyboard mapper: fill 256-byte DIK state array */
typedef void (*VrenDxKbMapFn)(const VrenDxPadState *pad, uint8_t keys_out[256], void *user);

typedef struct VrenDxInputConfig {
    const char      *pad_name;            /* Reported HID product name (default "PS Vita Gamepad") */
    float            left_deadzone;       /* Deadzone in 0..127 space (default 26.0f) */
    int              right_deadzone;      /* Per-axis deadzone in 0..127 space (default 24) */
    bool             dpad_overrides_left; /* D-Pad overrides left stick X/Y (default true) */
    VrenDxPadMapFn   map_buttons;         /* NULL = standard 12-button PS Vita mapping */
    VrenDxKbMapFn    map_keyboard;        /* NULL = idle keyboard */
    void            *user_data;
    bool             reverse_axes;        /* EnumObjects order: Rz,Z,Y,X instead of X,Y,Z,Rz */
    bool             enable_rear_touch;   /* Lazily enable SCE_TOUCH_PORT_BACK and fill rear_touch */
    bool             radial_left_stick;   /* True = radial curve, false = per-axis deadzone */
    VrenDxPadStateFn filter_joy;          /* Optional post-map filter/override hook */
} VrenDxInputConfig;

void vrenDxInputDefaultConfig(VrenDxInputConfig *cfg);
void vrenDxInputConfigure(const VrenDxInputConfig *cfg);
void vrenDxInputGetLastPad(VrenDxPadState *out);

extern const win32hle_shim vren_dx_dinput8_shims[];

#ifdef __cplusplus
}
#endif

#endif /* VREN_DX_DINPUT8_H */
