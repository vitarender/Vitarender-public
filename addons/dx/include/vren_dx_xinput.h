/* VitaRenderDX: Generic XInput 1.3 / 1.4 / 9.1.0 HLE for PS Vita. */
#ifndef VREN_DX_XINPUT_H
#define VREN_DX_XINPUT_H

#include <stdint.h>
#include <stdbool.h>
#include "win32hle.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct VrenDxXInputGamepad {
    uint16_t buttons;
    uint8_t  left_trigger;
    uint8_t  right_trigger;
    int16_t  thumb_lx;
    int16_t  thumb_ly;
    int16_t  thumb_rx;
    int16_t  thumb_ry;
} VrenDxXInputGamepad;

typedef void (*VrenDxXInputMapFn)(uint32_t vita_buttons, VrenDxXInputGamepad *gp, void *user);

typedef struct VrenDxXInputConfig {
    bool              enable_rear_touch;      /* Static flag: rear touch left/right -> LT/RT */
    const bool       *rear_touch_enabled_ptr; /* Optional live toggle pointer (overrides flag) */
    int               left_deadzone;          /* 0..127 per-axis deadzone (default 0) */
    int               right_deadzone;         /* 0..127 per-axis deadzone (default 0) */
    VrenDxXInputMapFn filter_state;           /* Optional post-map filter/remap callback */
    void             *user_data;
} VrenDxXInputConfig;

void vrenDxXInputDefaultConfig(VrenDxXInputConfig *cfg);
void vrenDxXInputConfigure(const VrenDxXInputConfig *cfg);

extern const win32hle_shim vren_dx_xinput_shims[];

#ifdef __cplusplus
}
#endif

#endif /* VREN_DX_XINPUT_H */
