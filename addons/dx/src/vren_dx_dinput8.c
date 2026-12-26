/* VitaRenderDX: Generic DirectInput 8 HLE implementation for PS Vita. */
#include "vren_dx_dinput8.h"
#include "vren_dx_com.h"

#include <math.h>
#include <string.h>
#include <psp2/ctrl.h>
#include <psp2/touch.h>
#include <psp2/kernel/processmgr.h>

#define DI_OK              0u
#define DIERR_NOTFOUND     0x80070002u
#define DIERR_INVALIDPARAM 0x80070057u
#define DIENUM_CONTINUE    1u

#define DEV_KEYBOARD 1
#define DEV_MOUSE    2
#define DEV_PAD      3
#define DEVTYPE_PAD  0x00010215u

typedef struct {
    int      kind;
    int32_t  lo, hi;
    uint32_t format_size;
    uint8_t  prev_keys[256];
    uint32_t seq;
} DiDev;

static VrenDxInputConfig g_cfg = {
    "PS Vita Gamepad", 26.0f, 24, true, NULL, NULL, NULL,
    false, false, true, NULL
};
static uint32_t       g_vt_di, g_vt_dev, g_di;
static int            g_hw_ready;
static int            g_rear_ready;
static VrenDxPadState g_last_pad = { 0, 128, 128, 128, 128, 0, 0, 0, 0 };

static const uint8_t k_guid_kb[16]  = { 0x61,0x2B,0x1D,0x6F,0xA0,0xD5,0xCF,0x11,0xBF,0xC7,0x44,0x45,0x53,0x54,0x00,0x00 };
static const uint8_t k_guid_ms[16]  = { 0x60,0x2B,0x1D,0x6F,0xA0,0xD5,0xCF,0x11,0xBF,0xC7,0x44,0x45,0x53,0x54,0x00,0x00 };
static const uint8_t k_guid_pi[16]  = { 0x56,0x49,0x54,0x41,0x56,0x52,0x45,0x4E,0x50,0x41,0x44,0x00,0x00,0x00,0x00,0x01 };
static const uint8_t k_guid_pp[16]  = { 0x56,0x49,0x54,0x41,0x00,0x00,0x00,0x00,0x00,0x00,0x50,0x49,0x44,0x56,0x49,0x44 };

static DiDev *devOf(uint32_t o) { return (DiDev *)((uint8_t *)hle_ptr(o) + 8); }

void vrenDxInputDefaultConfig(VrenDxInputConfig *cfg) {
    if (!cfg) return;
    memset(cfg, 0, sizeof(*cfg));
    cfg->pad_name            = "PS Vita Gamepad";
    cfg->left_deadzone       = 26.0f;
    cfg->right_deadzone      = 24;
    cfg->dpad_overrides_left = true;
    cfg->reverse_axes        = false;
    cfg->enable_rear_touch   = false;
    cfg->radial_left_stick   = true;
    cfg->filter_joy          = NULL;
}

void vrenDxInputConfigure(const VrenDxInputConfig *cfg) {
    if (!cfg) {
        vrenDxInputDefaultConfig(&g_cfg);
        return;
    }
    g_cfg = *cfg;
    if (!g_cfg.pad_name || !g_cfg.pad_name[0]) g_cfg.pad_name = "PS Vita Gamepad";
}

void vrenDxInputGetLastPad(VrenDxPadState *out) {
    if (out) *out = g_last_pad;
}

static void pollVitaHw(VrenDxPadState *out) {
    if (!g_hw_ready) {
        sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG_WIDE);
        sceTouchSetSamplingState(SCE_TOUCH_PORT_FRONT, SCE_TOUCH_SAMPLING_STATE_START);
        g_hw_ready = 1;
    }
    SceCtrlData c;
    memset(&c, 0, sizeof(c));
    c.lx = c.ly = c.rx = c.ry = 128;
    sceCtrlPeekBufferPositive(0, &c, 1);

    if (g_cfg.enable_rear_touch && !g_rear_ready) {
        sceTouchSetSamplingState(SCE_TOUCH_PORT_BACK, SCE_TOUCH_SAMPLING_STATE_START);
        g_rear_ready = 1;
    }

    SceTouchData t;
    memset(&t, 0, sizeof(t));
    sceTouchPeek(SCE_TOUCH_PORT_FRONT, &t, 1);

    int rear_cnt = 0;
    if (g_cfg.enable_rear_touch) {
        SceTouchData rt;
        memset(&rt, 0, sizeof(rt));
        sceTouchPeek(SCE_TOUCH_PORT_BACK, &rt, 1);
        rear_cnt = (int)rt.reportNum;
    }

    out->buttons     = c.buttons;
    out->lx          = (int)c.lx;
    out->ly          = (int)c.ly;
    out->rx          = (int)c.rx;
    out->ry          = (int)c.ry;
    out->front_touch = (t.reportNum > 0) ? 1 : 0;
    out->front_x     = (t.reportNum > 0) ? (int)(t.report[0].x / 2) : 0;
    out->front_y     = (t.reportNum > 0) ? (int)(t.report[0].y / 2) : 0;
    out->rear_touch  = rear_cnt;
    g_last_pad       = *out;
}

static void fillInstance(uint8_t *p) {
    memset(p, 0, 580);
    *(uint32_t *)p = 580u;
    memcpy(p + 4,  k_guid_pi, 16);
    memcpy(p + 20, k_guid_pp, 16);
    *(uint32_t *)(p + 36) = DEVTYPE_PAD;
    strncpy((char *)p + 40,  g_cfg.pad_name, 259);
    strncpy((char *)p + 300, g_cfg.pad_name, 259);
    *(uint16_t *)(p + 576) = 1u;
    *(uint16_t *)(p + 578) = 5u;
}

static void i_CreateDevice(void) {
    const uint8_t *g = (const uint8_t *)APTR(1);
    uint32_t *out    = (uint32_t *)APTR(2);
    if (!g || !out) RET(DIERR_INVALIDPARAM, 4);
    int kind = (memcmp(g, k_guid_kb, 16) == 0) ? DEV_KEYBOARD
             : (memcmp(g, k_guid_ms, 16) == 0) ? DEV_MOUSE
             : (memcmp(g, k_guid_pi, 16) == 0 || memcmp(g, k_guid_pp, 16) == 0) ? DEV_PAD : 0;
    if (!kind) RET(DIERR_NOTFOUND, 4);

    uint32_t o = vrenDxComNew(g_vt_dev, 8u + (uint32_t)sizeof(DiDev));
    DiDev *d   = devOf(o);
    d->kind = kind;
    d->lo   = 0;
    d->hi   = 65535;
    *out    = o;
    RET(DI_OK, 4);
}

static void i_EnumDevices(void) {
    uint32_t type = A32(1), cb = A32(2), ref = A32(3);
    if (cb && (type == 0u || type == 4u || type == 0x14u || type == 0x15u)) {
        uint32_t mark = hle_scratch_mark();
        uint32_t inst = hle_scratch(580);
        fillInstance((uint8_t *)hle_ptr(inst));
        uint32_t args[2] = { inst, ref };
        hle_call_guest(cb, 2, args);
        hle_scratch_release(mark);
    }
    RET(DI_OK, 5);
}

static void i_GetDeviceStatus(void) { RET(DI_OK, 2); }
static void i_Initialize(void)      { RET(DI_OK, 3); }

static void d_GetCapabilities(void) {
    DiDev *d    = devOf(A32(0));
    uint32_t *c = (uint32_t *)APTR(1);
    if (c) {
        uint32_t sz = c[0] ? c[0] : 44u;
        memset(c, 0, sz);
        c[0] = sz;
        c[1] = 1u;
        if (d->kind == DEV_PAD)           { c[2] = DEVTYPE_PAD; c[3] = 4u; c[4] = 12u; c[5] = 1u; }
        else if (d->kind == DEV_KEYBOARD) { c[2] = 0x13u; c[4] = 128u; }
        else                              { c[2] = 0x12u; c[3] = 3u; c[4] = 3u; }
    }
    RET(DI_OK, 2);
}

typedef struct { const char *name; uint32_t ofs, type; uint8_t guid0; } DiObjDesc;

static const DiObjDesc k_objs_fwd[] = {
    { "X Axis",      0, 0x00000003u, 0xE0 }, { "Y Axis",      4, 0x00000103u, 0xE1 },
    { "Z Axis",      8, 0x00000203u, 0xE2 }, { "Z Rotation", 20, 0x00000303u, 0xE3 },
    { "Hat",        32, 0x00000010u, 0xF2 },
};

static const DiObjDesc k_objs_rev[] = {
    { "Z Rotation", 20, 0x00000003u, 0xE3 }, { "Z Axis",      8, 0x00000103u, 0xE2 },
    { "Y Axis",      4, 0x00000203u, 0xE1 }, { "X Axis",      0, 0x00000303u, 0xE0 },
    { "Hat",        32, 0x00000010u, 0xF2 },
};

static void d_EnumObjects(void) {
    DiDev *d = devOf(A32(0));
    uint32_t cb = A32(1), ref = A32(2), flags = A32(3);
    if (d->kind != DEV_PAD || !cb) RET(DI_OK, 4);
    uint32_t mark = hle_scratch_mark();
    uint32_t oi   = hle_scratch(316);
    uint8_t *p    = (uint8_t *)hle_ptr(oi);
    const DiObjDesc *objs = g_cfg.reverse_axes ? k_objs_rev : k_objs_fwd;
    static const uint8_t k_base[16] = { 0xE0,0x02,0x6D,0xA3,0xF3,0xC9,0xCF,0x11,0xBF,0xC7,0x44,0x45,0x53,0x54,0x00,0x00 };

    for (int pass = 0; pass < 2; ++pass) {
        int n = (pass == 0) ? 5 : 12;
        for (int i = 0; i < n; ++i) {
            uint32_t type = (pass == 0) ? objs[i].type : (0x0000000Cu | ((uint32_t)i << 8));
            if (flags && !(flags & type & 0x1Fu)) continue;
            memset(p, 0, 316);
            *(uint32_t *)p = 316u;
            memcpy(p + 4, k_base, 16);
            p[4]                   = (pass == 0) ? objs[i].guid0 : 0xF0u;
            *(uint32_t *)(p + 20)  = (pass == 0) ? objs[i].ofs   : (48u + (uint32_t)i);
            *(uint32_t *)(p + 24)  = type;
            strcpy((char *)p + 32, (pass == 0) ? objs[i].name : "Button");
            uint32_t args[2] = { oi, ref };
            if (hle_call_guest(cb, 2, args) != DIENUM_CONTINUE) { pass = 2; break; }
        }
    }
    hle_scratch_release(mark);
    RET(DI_OK, 4);
}

static void d_GetProperty(void) {
    DiDev *d     = devOf(A32(0));
    uint32_t prop = A32(1);
    uint32_t *h  = (uint32_t *)APTR(2);
    if (h && prop == 4u)      { h[4] = (uint32_t)d->lo; h[5] = (uint32_t)d->hi; }
    else if (h && prop == 1u) { h[4] = 0u; }
    RET(DI_OK, 3);
}

static void d_SetProperty(void) {
    DiDev *d          = devOf(A32(0));
    uint32_t prop     = A32(1);
    const uint32_t *h = (const uint32_t *)APTR(2);
    if (h && prop == 4u) { d->lo = (int32_t)h[4]; d->hi = (int32_t)h[5]; }
    RET(DI_OK, 3);
}

static void d_Acquire(void)              { RET(DI_OK, 1); }
static void d_Unacquire(void)            { RET(DI_OK, 1); }
static void d_Poll(void)                 { RET(DI_OK, 1); }
static void d_SetCooperativeLevel(void)  { RET(DI_OK, 3); }
static void d_SetEventNotification(void) { RET(DI_OK, 2); }

static void d_SetDataFormat(void) {
    DiDev *d          = devOf(A32(0));
    const uint32_t *f = (const uint32_t *)APTR(1);
    if (f) d->format_size = f[3];
    RET(DI_OK, 2);
}

static void d_GetDeviceInfo(void) {
    uint8_t *p = (uint8_t *)APTR(1);
    if (p && devOf(A32(0))->kind == DEV_PAD) fillInstance(p);
    RET(DI_OK, 2);
}

static void pollKeyboard(uint8_t out[256]) {
    memset(out, 0, 256);
    VrenDxPadState pad;
    pollVitaHw(&pad);
    if (g_cfg.map_keyboard) g_cfg.map_keyboard(&pad, out, g_cfg.user_data);
}

static void d_GetDeviceData(void) {
    DiDev *d      = devOf(A32(0));
    uint32_t cb   = A32(1);
    uint8_t *out  = (uint8_t *)APTR(2);
    uint32_t *pn  = (uint32_t *)APTR(3);
    uint32_t flg  = A32(4);
    if (!pn) RET(DIERR_INVALIDPARAM, 5);

    uint32_t cap = *pn, count = 0u;
    if (d->kind == DEV_KEYBOARD && cb >= 16u) {
        uint8_t cur[256];
        pollKeyboard(cur);
        uint32_t ts = (uint32_t)(sceKernelGetProcessTimeWide() / 1000u);
        for (uint32_t k = 0; k < 256u && count < cap; ++k) {
            if (cur[k] != d->prev_keys[k]) {
                if (out) {
                    uint32_t *rec = (uint32_t *)(out + count * cb);
                    memset(rec, 0, cb);
                    rec[0] = k;
                    rec[1] = cur[k];
                    rec[2] = ts;
                    rec[3] = ++d->seq;
                }
                if (!(flg & 1u)) d->prev_keys[k] = cur[k];
                count++;
            }
        }
    }
    *pn = count;
    RET(DI_OK, 5);
}

static int32_t axisLinear(const DiDev *d, int v) {
    int delta   = v - 128;
    int32_t mid = (d->lo + d->hi) / 2;
    if (delta == 0) return mid;
    int sign    = (delta < 0) ? -1 : 1;
    int mag     = (delta < 0) ? -delta : delta;
    int max_mag = (delta < 0) ? 128 : 127;
    if (mag > max_mag) mag = max_mag;
    int64_t half = ((int64_t)d->hi - d->lo) / 2;
    return (int32_t)(mid + sign * (half * mag) / max_mag);
}

static int32_t axisDz(const DiDev *d, int v, int dz) {
    int delta   = v - 128;
    int32_t mid = (d->lo + d->hi) / 2;
    if (delta > -dz && delta < dz) return mid;
    int sign    = (delta < 0) ? -1 : 1;
    int mag     = ((delta < 0) ? -delta : delta) - dz;
    int max_mag = ((delta < 0) ? 128 : 127) - dz;
    if (max_mag < 1) max_mag = 1;
    if (mag > max_mag) mag = max_mag;
    int64_t half = ((int64_t)d->hi - d->lo) / 2;
    return (int32_t)(mid + sign * (half * mag) / max_mag);
}

static void defaultMapButtons(const VrenDxPadState *v, uint8_t b[12]) {
    b[0]  = (v->buttons & SCE_CTRL_CROSS)    ? 0x80u : 0u;
    b[1]  = (v->buttons & SCE_CTRL_SQUARE)   ? 0x80u : 0u;
    b[2]  = (v->buttons & SCE_CTRL_CIRCLE)   ? 0x80u : 0u;
    b[3]  = (v->buttons & SCE_CTRL_TRIANGLE) ? 0x80u : 0u;
    b[4]  = (v->buttons & SCE_CTRL_LTRIGGER) ? 0x80u : 0u;
    b[5]  = (v->buttons & SCE_CTRL_RTRIGGER) ? 0x80u : 0u;
    b[6]  = (v->buttons & SCE_CTRL_SELECT)   ? 0x80u : 0u;
    b[7]  = (v->buttons & SCE_CTRL_START)    ? 0x80u : 0u;
    b[8]  = 0u;
    b[9]  = 0u;
    b[10] = (v->buttons & SCE_CTRL_SELECT)   ? 0x80u : 0u;
    b[11] = (v->buttons & SCE_CTRL_START)    ? 0x80u : 0u;
}

static void d_GetDeviceState(void) {
    DiDev *d   = devOf(A32(0));
    uint32_t n = A32(1);
    uint8_t *p = (uint8_t *)APTR(2);
    if (!p) RET(DIERR_INVALIDPARAM, 3);
    memset(p, 0, n);

    if (d->kind == DEV_KEYBOARD) {
        if (n >= 256u) pollKeyboard(p);
        RET(DI_OK, 3);
    }

    VrenDxPadState v;
    pollVitaHw(&v);
    if (d->kind != DEV_PAD) RET(DI_OK, 3);

    VrenDxJoyState joy;
    memset(&joy, 0, sizeof(joy));
    int rdz = g_cfg.right_deadzone;

    if (g_cfg.radial_left_stick) {
        int lx = 128, ly = 128;
        float dx = (float)v.lx - 128.0f;
        float dy = (float)v.ly - 128.0f;
        float r  = sqrtf(dx * dx + dy * dy);
        float dz = g_cfg.left_deadzone;
        if (r > dz && dz < 126.0f) {
            float nr     = (r - dz) / (127.0f - dz);
            if (nr > 1.0f) nr = 1.0f;
            float curved = nr * (0.65f + 0.35f * nr);
            float sc     = (curved * 127.0f) / r;
            int sx       = 128 + (int)lrintf(dx * sc);
            int sy       = 128 + (int)lrintf(dy * sc);
            lx = (sx < 0) ? 0 : ((sx > 255) ? 255 : sx);
            ly = (sy < 0) ? 0 : ((sy > 255) ? 255 : sy);
        }
        if (g_cfg.dpad_overrides_left &&
            (v.buttons & (SCE_CTRL_LEFT | SCE_CTRL_RIGHT | SCE_CTRL_UP | SCE_CTRL_DOWN))) {
            lx = 128;
            ly = 128;
            if (v.buttons & SCE_CTRL_LEFT)  lx = 0;
            if (v.buttons & SCE_CTRL_RIGHT) lx = 255;
            if (v.buttons & SCE_CTRL_UP)    ly = 0;
            if (v.buttons & SCE_CTRL_DOWN)  ly = 255;
        }
        joy.axes[0] = axisLinear(d, lx);
        joy.axes[1] = axisLinear(d, ly);
    } else {
        int ldz = (int)g_cfg.left_deadzone;
        joy.axes[0] = axisDz(d, v.lx, ldz);
        joy.axes[1] = axisDz(d, v.ly, ldz);
    }
    joy.axes[2] = axisDz(d, v.rx, rdz);
    joy.axes[3] = axisDz(d, v.rx, rdz);
    joy.axes[4] = axisDz(d, v.ry, rdz);
    joy.axes[5] = axisDz(d, v.ry, rdz);

    joy.pov[0] = joy.pov[1] = joy.pov[2] = joy.pov[3] = 0xFFFFFFFFu;
    int up = (v.buttons & SCE_CTRL_UP)    != 0;
    int dn = (v.buttons & SCE_CTRL_DOWN)  != 0;
    int lf = (v.buttons & SCE_CTRL_LEFT)  != 0;
    int rt = (v.buttons & SCE_CTRL_RIGHT) != 0;
    if (up && rt)      joy.pov[0] = 4500u;
    else if (rt && dn) joy.pov[0] = 13500u;
    else if (dn && lf) joy.pov[0] = 22500u;
    else if (lf && up) joy.pov[0] = 31500u;
    else if (up)       joy.pov[0] = 0u;
    else if (rt)       joy.pov[0] = 9000u;
    else if (dn)       joy.pov[0] = 18000u;
    else if (lf)       joy.pov[0] = 27000u;

    if (g_cfg.map_buttons) g_cfg.map_buttons(&v, joy.buttons, g_cfg.user_data);
    else                   defaultMapButtons(&v, joy.buttons);

    if (g_cfg.filter_joy) {
        g_cfg.filter_joy(&v, &joy, g_cfg.user_data);
    }
    if (joy.suppress_all) {
        int32_t mid = axisLinear(d, 128);
        for (int i = 0; i < 6; ++i) joy.axes[i] = mid;
        joy.pov[0] = joy.pov[1] = joy.pov[2] = joy.pov[3] = 0xFFFFFFFFu;
        memset(joy.buttons, 0, sizeof(joy.buttons));
    }

    if (n >= 24u) memcpy(p,      joy.axes,    24u);
    if (n >= 48u) memcpy(p + 32, joy.pov,     16u);
    if (n >= 60u) memcpy(p + 48, joy.buttons, 12u);
    RET(DI_OK, 3);
}

static void buildVtables(void) {
    static const VrenDxComImpl di[] = {
        { "Release", vrenDxComReleaseKeep },
        { "CreateDevice", i_CreateDevice }, { "EnumDevices", i_EnumDevices },
        { "GetDeviceStatus", i_GetDeviceStatus }, { "Initialize", i_Initialize },
        { NULL, NULL }
    };
    static const VrenDxComImpl dv[] = {
        { "GetCapabilities", d_GetCapabilities }, { "EnumObjects", d_EnumObjects },
        { "GetProperty", d_GetProperty }, { "SetProperty", d_SetProperty },
        { "Acquire", d_Acquire }, { "Unacquire", d_Unacquire },
        { "GetDeviceState", d_GetDeviceState }, { "GetDeviceData", d_GetDeviceData },
        { "SetDataFormat", d_SetDataFormat }, { "SetEventNotification", d_SetEventNotification },
        { "SetCooperativeLevel", d_SetCooperativeLevel }, { "GetDeviceInfo", d_GetDeviceInfo },
        { "Poll", d_Poll }, { NULL, NULL }
    };
    g_vt_di  = vrenDxComVtable("IDirectInput8A", di);
    g_vt_dev = vrenDxComVtable("IDirectInputDevice8A", dv);
}

static void DirectInput8Create(void) {
    uint32_t *out = (uint32_t *)APTR(3);
    if (!g_vt_di) buildVtables();
    if (!g_di) g_di = vrenDxComNew(g_vt_di, 16u);
    else       vrenDxComReuse(g_di);
    if (out) *out = g_di;
    RET(DI_OK, 5);
}

const win32hle_shim vren_dx_dinput8_shims[] = {
    { "DirectInput8Create", DirectInput8Create },
    { NULL, NULL }
};
