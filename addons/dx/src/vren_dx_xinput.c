/* VitaRenderDX: Generic XInput 1.3 / 1.4 / 9.1.0 HLE implementation for PS Vita. */
#include "vren_dx_xinput.h"
#include "vitarender.h"

#include <string.h>
#include <psp2/ctrl.h>
#include <psp2/touch.h>

#define XI_ERROR_SUCCESS              0u
#define XI_ERROR_DEVICE_NOT_CONNECTED 1167u
#define XI_ERROR_EMPTY                4306u

#define XI_DPAD_UP        0x0001u
#define XI_DPAD_DOWN      0x0002u
#define XI_DPAD_LEFT      0x0004u
#define XI_DPAD_RIGHT     0x0008u
#define XI_START          0x0010u
#define XI_BACK           0x0020u
#define XI_LEFT_SHOULDER  0x0100u
#define XI_RIGHT_SHOULDER 0x0200u
#define XI_A              0x1000u
#define XI_B              0x2000u
#define XI_X              0x4000u
#define XI_Y              0x8000u

static VrenDxXInputConfig g_xcfg = { false, NULL, 0, 0, NULL, NULL };
static uint32_t           g_packet_num;
static int                g_ctrl_ready;
static int                g_rear_ready;

void vrenDxXInputDefaultConfig(VrenDxXInputConfig *cfg) {
    if (!cfg) return;
    memset(cfg, 0, sizeof(*cfg));
}

void vrenDxXInputConfigure(const VrenDxXInputConfig *cfg) {
    if (!cfg) {
        vrenDxXInputDefaultConfig(&g_xcfg);
        return;
    }
    g_xcfg = *cfg;
}

static int16_t axisToI16(int v, int deadzone, int invert) {
    int d = v - 128;
    if (deadzone > 0 && d > -deadzone && d < deadzone) return 0;
    d *= 256;
    if (invert) d = -d;
    if (d < -32768) d = -32768;
    if (d >  32767) d =  32767;
    return (int16_t)d;
}

static void xi_GetState(void) {
    uint32_t idx = A32(0);
    uint8_t *st  = (uint8_t *)APTR(1);
    if (idx != 0u || !st) RET(XI_ERROR_DEVICE_NOT_CONNECTED, 2);

    if (!g_ctrl_ready) {
        sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG_WIDE);
        g_ctrl_ready = 1;
    }

    VrenDxXInputGamepad gp;
    memset(&gp, 0, sizeof(gp));

    if (!vrenIsInputBlocked()) {
        SceCtrlData c;
        memset(&c, 0, sizeof(c));
        c.lx = c.ly = c.rx = c.ry = 128;
        sceCtrlPeekBufferPositive(0, &c, 1);

        uint16_t btn = 0;
        if (c.buttons & SCE_CTRL_UP)       btn |= XI_DPAD_UP;
        if (c.buttons & SCE_CTRL_DOWN)     btn |= XI_DPAD_DOWN;
        if (c.buttons & SCE_CTRL_LEFT)     btn |= XI_DPAD_LEFT;
        if (c.buttons & SCE_CTRL_RIGHT)    btn |= XI_DPAD_RIGHT;
        if (c.buttons & SCE_CTRL_START)    btn |= XI_START;
        if (c.buttons & SCE_CTRL_SELECT)   btn |= XI_BACK;
        if (c.buttons & SCE_CTRL_LTRIGGER) btn |= XI_LEFT_SHOULDER;
        if (c.buttons & SCE_CTRL_RTRIGGER) btn |= XI_RIGHT_SHOULDER;
        if (c.buttons & SCE_CTRL_CROSS)    btn |= XI_A;
        if (c.buttons & SCE_CTRL_CIRCLE)   btn |= XI_B;
        if (c.buttons & SCE_CTRL_SQUARE)   btn |= XI_X;
        if (c.buttons & SCE_CTRL_TRIANGLE) btn |= XI_Y;

        gp.buttons  = btn;
        gp.thumb_lx = axisToI16(c.lx, g_xcfg.left_deadzone, 0);
        gp.thumb_ly = axisToI16(c.ly, g_xcfg.left_deadzone, 1);
        gp.thumb_rx = axisToI16(c.rx, g_xcfg.right_deadzone, 0);
        gp.thumb_ry = axisToI16(c.ry, g_xcfg.right_deadzone, 1);

        bool rear_on = g_xcfg.rear_touch_enabled_ptr
                     ? *g_xcfg.rear_touch_enabled_ptr
                     : g_xcfg.enable_rear_touch;
        if (rear_on) {
            if (!g_rear_ready) {
                sceTouchSetSamplingState(SCE_TOUCH_PORT_BACK, SCE_TOUCH_SAMPLING_STATE_START);
                g_rear_ready = 1;
            }
            SceTouchData rt;
            memset(&rt, 0, sizeof(rt));
            if (sceTouchPeek(SCE_TOUCH_PORT_BACK, &rt, 1) >= 0) {
                for (unsigned i = 0; i < rt.reportNum && i < 4u; ++i) {
                    if (rt.report[i].x < 960) gp.left_trigger  = 255u;
                    else                      gp.right_trigger = 255u;
                }
            }
        }

        if (g_xcfg.filter_state) {
            g_xcfg.filter_state(c.buttons, &gp, g_xcfg.user_data);
        }
    }

    memset(st, 0, 16);
    *(uint32_t *)(st +  0) = ++g_packet_num;
    *(uint16_t *)(st +  4) = gp.buttons;
    st[6]                  = gp.left_trigger;
    st[7]                  = gp.right_trigger;
    *(int16_t  *)(st +  8) = gp.thumb_lx;
    *(int16_t  *)(st + 10) = gp.thumb_ly;
    *(int16_t  *)(st + 12) = gp.thumb_rx;
    *(int16_t  *)(st + 14) = gp.thumb_ry;
    RET(XI_ERROR_SUCCESS, 2);
}

static void xi_SetState(void) {
    RET(A32(0) == 0u ? XI_ERROR_SUCCESS : XI_ERROR_DEVICE_NOT_CONNECTED, 2);
}

static void xi_GetCapabilities(void) {
    uint32_t idx  = A32(0);
    uint8_t *caps = (uint8_t *)APTR(2);
    if (idx != 0u || !caps) RET(XI_ERROR_DEVICE_NOT_CONNECTED, 3);
    memset(caps, 0, 20);
    caps[0] = 1u; /* XINPUT_DEVTYPE_GAMEPAD */
    caps[1] = 1u; /* XINPUT_DEVSUBTYPE_GAMEPAD */
    RET(XI_ERROR_SUCCESS, 3);
}

static void xi_Enable(void) { RET(0u, 1); }

static void xi_GetBatteryInformation(void) {
    uint32_t idx = A32(0);
    uint8_t *bat = (uint8_t *)APTR(2);
    if (idx != 0u || !bat) RET(XI_ERROR_DEVICE_NOT_CONNECTED, 3);
    bat[0] = 1u; /* BATTERY_TYPE_WIRED */
    bat[1] = 3u; /* BATTERY_LEVEL_FULL */
    RET(XI_ERROR_SUCCESS, 3);
}

static void xi_GetKeystroke(void) {
    RET(A32(0) == 0u || A32(0) == 0xFFu ? XI_ERROR_EMPTY : XI_ERROR_DEVICE_NOT_CONNECTED, 3);
}

const win32hle_shim vren_dx_xinput_shims[] = {
    { "XInputGetState",              xi_GetState },
    { "XInputSetState",              xi_SetState },
    { "XInputGetCapabilities",       xi_GetCapabilities },
    { "XInputEnable",                xi_Enable },
    { "XInputGetBatteryInformation", xi_GetBatteryInformation },
    { "XInputGetKeystroke",          xi_GetKeystroke },
    { "xinput1_3.dll#2",             xi_GetState },
    { "xinput1_3.dll#3",             xi_SetState },
    { "xinput1_3.dll#4",             xi_GetCapabilities },
    { "xinput1_3.dll#5",             xi_Enable },
    { "xinput1_3.dll#7",             xi_GetBatteryInformation },
    { "xinput1_3.dll#8",             xi_GetKeystroke },
    { "xinput1_4.dll#2",             xi_GetState },
    { "xinput1_4.dll#3",             xi_SetState },
    { "xinput1_4.dll#4",             xi_GetCapabilities },
    { "xinput1_4.dll#5",             xi_Enable },
    { "xinput9_1_0.dll#2",           xi_GetState },
    { "xinput9_1_0.dll#3",           xi_SetState },
    { "xinput9_1_0.dll#4",           xi_GetCapabilities },
    { NULL, NULL }
};
