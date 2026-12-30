/* VitaRenderDX: Generic DirectShow filter graph and VMR-9 renderless HLE over vren_video. */
#include "vren_dx_dshow.h"
#include "vren_dx_com.h"
#include "vren_video.h"

#include <math.h>
#include <stdio.h>
#include <string.h>
#include <psp2/io/stat.h>

#define DS_S_OK                        0u
#define DS_S_FALSE                     1u
#define DS_E_NOINTERFACE               0x80004002u
#define DS_E_POINTER                   0x80004003u
#define DS_E_ABORT                     0x80004004u
#define DS_VFW_E_NOT_FOUND             0x80040216u
#define DS_EC_COMPLETE                 1u
#define DS_VMR9_ALLOC_TEXTURE_SURFACE  4u
#define DS_D3DFMT_X8R8G8B8             22u

static int hexVal(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    return (c | 32) - 'a' + 10;
}

static void parseGuid(const char *s, uint8_t g[16]) {
    uint8_t raw[16];
    int k = 0;
    for (const char *p = s; p[0] && p[1] && k < 16; ++p) {
        if (*p == '-') continue;
        raw[k++] = (uint8_t)((hexVal(p[0]) << 4) | hexVal(p[1]));
        ++p;
    }
    g[0] = raw[3]; g[1] = raw[2]; g[2] = raw[1]; g[3] = raw[0];
    g[4] = raw[5]; g[5] = raw[4]; g[6] = raw[7]; g[7] = raw[6];
    memcpy(g + 8, raw + 8, 8u);
}

enum {
    DS_IID_UNKNOWN = 0,
    DS_IID_FILTERGRAPH,
    DS_IID_GRAPHBUILDER,
    DS_IID_MEDIACONTROL,
    DS_IID_MEDIAEVENT,
    DS_IID_MEDIAEVENTEX,
    DS_IID_BASICAUDIO,
    DS_IID_PERSIST,
    DS_IID_MEDIAFILTER,
    DS_IID_BASEFILTER,
    DS_IID_FILTERCONFIG9,
    DS_IID_ALLOCNOTIFY9,
    DS_IID_PRESENTER9,
    DS_CLSID_FILTERGRAPH,
    DS_CLSID_VMR9,
    DS_NGUIDS
};

static const char *const k_guid_text[DS_NGUIDS] = {
    "00000000-0000-0000-C000-000000000046",
    "56A8689F-0AD4-11CE-B03A-0020AF0BA770",
    "56A868A9-0AD4-11CE-B03A-0020AF0BA770",
    "56A868B1-0AD4-11CE-B03A-0020AF0BA770",
    "56A868B6-0AD4-11CE-B03A-0020AF0BA770",
    "56A868C0-0AD4-11CE-B03A-0020AF0BA770",
    "56A868B3-0AD4-11CE-B03A-0020AF0BA770",
    "0000010C-0000-0000-C000-000000000046",
    "56A86899-0AD4-11CE-B03A-0020AF0BA770",
    "56A86895-0AD4-11CE-B03A-0020AF0BA770",
    "5A804648-4F66-4867-9C43-4F5C822CF1B8",
    "DCA3F5DF-BB3A-4D03-BD81-84614BFBFA0C",
    "69188C61-12A3-40F0-8FFC-342E7B433FD7",
    "E436EBB3-524F-11CE-9F53-0020AF0BA770",
    "51B4ABF3-748F-4E3B-A276-C828330E926A",
};

static uint8_t g_guid[DS_NGUIDS][16];
static int isGuid(const uint8_t *iid, int which) {
    return iid && memcmp(iid, g_guid[which], 16u) == 0;
}

static VrenDxDShowConfig g_cfg = { NULL, NULL, 512u, 512u, 4u, 3u, NULL };
static uint32_t g_vt_graph, g_vt_control, g_vt_event, g_vt_audio;
static uint32_t g_vt_vmr, g_vt_config, g_vt_notify, g_vt_enum;
static int      g_inited;

static struct {
    uint32_t graph, control, event, audio;
    uint32_t vmr, config, notify;
    uint32_t sound;
    uint32_t alloc, presenter, user_id;
    uint32_t surface;
    char     path[300];
    int      started, running, ended, reported;
    int32_t  volume; /* IBasicAudio: 1/100 dB, 0 = full */
    uint32_t frames;
} g_mv;

static uint32_t guestVcall(uint32_t obj, int slot, int nargs, const uint32_t *args) {
    uint32_t a[8] = { obj };
    for (int i = 0; i < nargs && i < 7; ++i) a[1 + i] = args[i];
    return hle_call_guest(MEM32(MEM32(obj) + 4u * (uint32_t)slot), nargs + 1, a);
}

static void stopPresenting(void) {
    if (g_mv.presenter) {
        uint32_t a[1] = { g_mv.user_id };
        guestVcall(g_mv.presenter, 4, 1, a); /* StopPresenting */
        guestVcall(g_mv.presenter, 2, 0, NULL); /* Release */
        g_mv.presenter = 0u;
    }
    if (g_mv.surface) {
        if (MEM32(g_mv.surface + 4u)) MEM32(g_mv.surface + 4u)--;
        g_mv.surface = 0u;
    }
}

void vrenDxDShowStop(void) {
    if (g_cfg.present_video) g_cfg.present_video(0u, 0, 0, g_cfg.user_data);
    if (g_mv.running) vrenVideoStop();
    g_mv.running = 0;
    stopPresenting();
}

bool vrenDxDShowIsPlaying(void) {
    return g_mv.running != 0;
}

static int startPresenting(uint32_t sw, uint32_t sh) {
    uint32_t mark = hle_scratch_mark();
    uint32_t info = hle_scratch(40u);
    uint32_t num  = hle_scratch(4u);
    uint32_t out  = hle_scratch(4u);
    uint32_t *ai  = (uint32_t *)hle_ptr(info);
    ai[0] = DS_VMR9_ALLOC_TEXTURE_SURFACE;
    ai[1] = sw;
    ai[2] = sh;
    ai[3] = DS_D3DFMT_X8R8G8B8;
    ai[4] = 0u; /* D3DPOOL_DEFAULT */
    ai[5] = 1u; /* MinBuffers */
    ai[6] = g_cfg.aspect_num;
    ai[7] = g_cfg.aspect_den;
    ai[8] = sw;
    ai[9] = sh;
    MEM32(num) = 1u;

    uint32_t a1[3] = { g_mv.user_id, info, num };
    uint32_t hr    = guestVcall(g_mv.alloc, 3, 3, a1); /* InitializeDevice */
    if (hr != DS_S_OK) {
        hle_scratch_release(mark);
        return -1;
    }

    uint32_t a2[4] = { g_mv.user_id, 0u, 0u, out };
    hr = guestVcall(g_mv.alloc, 5, 4, a2); /* GetSurface(0) */
    g_mv.surface = (hr == DS_S_OK) ? MEM32(out) : 0u;

    uint32_t a3[2] = { hle_scratch_copy(g_guid[DS_IID_PRESENTER9], 16u), out };
    MEM32(out) = 0u;
    guestVcall(g_mv.alloc, 0, 2, a3); /* QueryInterface(IVMRImagePresenter9) */
    g_mv.presenter = MEM32(out);
    hle_scratch_release(mark);

    if (!g_mv.surface || !g_mv.presenter) {
        stopPresenting();
        return -1;
    }

    uint32_t a4[1] = { g_mv.user_id };
    guestVcall(g_mv.presenter, 3, 1, a4); /* StartPresenting */
    return 0;
}

static void presentFrame(uint32_t sw, uint32_t sh) {
    uint32_t mark = hle_scratch_mark();
    uint32_t pi   = hle_scratch(72u);
    uint8_t *p    = (uint8_t *)hle_ptr(pi);
    uint64_t t0   = (uint64_t)g_mv.frames * 333333ULL;
    uint64_t t1   = t0 + 333333ULL;
    uint32_t aspect[2] = { g_cfg.aspect_num, g_cfg.aspect_den };
    uint32_t rect[4]   = { 0u, 0u, sw, sh };
    memset(p, 0, 72u);
    MEM32(pi + 4u) = g_mv.surface;
    memcpy(p + 8,  &t0, 8u);
    memcpy(p + 16, &t1, 8u);
    memcpy(p + 24, aspect, 8u);
    memcpy(p + 32, rect, 16u);
    memcpy(p + 48, rect, 16u);
    uint32_t a[2] = { g_mv.user_id, pi };
    guestVcall(g_mv.presenter, 5, 2, a); /* PresentImage */
    hle_scratch_release(mark);
    g_mv.frames++;
}

static void pumpVideo(void) {
    if (!g_mv.running) return;
    if (vrenVideoPoll()) {
        if (g_cfg.present_video) g_cfg.present_video(0u, 0, 0, g_cfg.user_data);
        g_mv.running = 0;
        g_mv.ended   = 1;
        stopPresenting();
        return;
    }
    int w = 0, h = 0;
    bool fresh = false;
    GLuint tex = vrenVideoGetTexture(&w, &h, &fresh);
    if (!tex || !fresh || !g_mv.alloc) return;

    uint32_t sw = g_cfg.surface_width;
    uint32_t sh = g_cfg.surface_height;
    if (!g_mv.presenter && startPresenting(sw, sh) < 0) {
        vrenDxDShowStop();
        g_mv.ended = 1;
        return;
    }
    if (g_cfg.present_video) g_cfg.present_video((uint32_t)tex, w, h, g_cfg.user_data);
    presentFrame(sw, sh);
}

static uint32_t qiResult(uint32_t obj, uint32_t out) {
    if (out) MEM32(out) = obj;
    if (obj) MEM32(obj + 4u)++;
    return obj ? DS_S_OK : DS_E_NOINTERFACE;
}

static void g_QueryInterface(void) {
    const uint8_t *iid = (const uint8_t *)APTR(1);
    uint32_t obj = 0u;
    if (isGuid(iid, DS_IID_UNKNOWN) || isGuid(iid, DS_IID_FILTERGRAPH) || isGuid(iid, DS_IID_GRAPHBUILDER))
        obj = A32(0);
    else if (isGuid(iid, DS_IID_MEDIACONTROL))
        obj = g_mv.control;
    else if (isGuid(iid, DS_IID_MEDIAEVENT) || isGuid(iid, DS_IID_MEDIAEVENTEX))
        obj = g_mv.event;
    else if (isGuid(iid, DS_IID_BASICAUDIO))
        obj = g_mv.audio;
    RET(qiResult(obj, A32(2)), 3);
}

static void g_Release(void) {
    uint32_t o = A32(0), n = MEM32(o + 4u);
    if (n) MEM32(o + 4u) = --n;
    if (!n && o == g_mv.graph) {
        vrenDxDShowStop();
        g_mv.graph = 0u;
        g_mv.alloc = 0u;
    }
    RET(n, 1);
}

static void g_AddFilter(void) { RET(DS_S_OK, 3); }

static void g_EnumFilters(void) {
    if (!A32(1)) RET(DS_E_POINTER, 2);
    uint32_t e = vrenDxComNew(g_vt_enum, 12u);
    MEM32(e + 8u) = 0u;
    MEM32(A32(1)) = e;
    RET(DS_S_OK, 2);
}

static void en_Next(void) {
    uint32_t e = A32(0), want = A32(1), out = A32(2), got = 0u;
    uint32_t list[2] = { g_mv.sound, g_mv.vmr };
    while (got < want && MEM32(e + 8u) < 2u) {
        uint32_t f = list[MEM32(e + 8u)++];
        if (!f) continue;
        MEM32(f + 4u)++;
        MEM32(out + 4u * got++) = f;
    }
    if (A32(3)) MEM32(A32(3)) = got;
    RET(got == want ? DS_S_OK : DS_S_FALSE, 4);
}

static void en_Skip(void)  { MEM32(A32(0) + 8u) += A32(1); RET(DS_S_OK, 2); }
static void en_Reset(void) { MEM32(A32(0) + 8u) = 0u; RET(DS_S_OK, 1); }

static void g_RenderFile(void) {
    const uint16_t *w = (const uint16_t *)APTR(1);
    char guest[256];
    int n = 0;
    for (; w && w[n] && n < 255; ++n) guest[n] = (char)w[n];
    guest[n] = '\0';

    char host[300];
    hle_host_path(guest, host, sizeof(host));
    char *sep1 = strrchr(host, '/');
    char *sep2 = strrchr(host, '\\');
    char *base = (sep1 && sep2) ? ((sep1 > sep2) ? (sep1 + 1) : (sep2 + 1))
               : sep1 ? (sep1 + 1)
               : sep2 ? (sep2 + 1)
               : host;
    char *dot = strrchr(base, '.');
    if (dot) {
        size_t avail = sizeof(host) - (size_t)(dot - host);
        snprintf(dot, avail, ".mp4");
    } else {
        size_t len = strlen(host);
        if (len + 4u < sizeof(host)) {
            memcpy(host + len, ".mp4", 5u);
        }
    }
    char *slash = strstr(host, ":/");
    if (slash) memmove(slash + 1, slash + 2, strlen(slash + 2) + 1u);

    SceIoStat st;
    if (sceIoGetstat(host, &st) < 0) RET(DS_VFW_E_NOT_FOUND, 3);

    snprintf(g_mv.path, sizeof(g_mv.path), "%s", host);
    g_mv.started  = 0;
    g_mv.running  = 0;
    g_mv.ended    = 0;
    g_mv.reported = 0;
    g_mv.frames   = 0u;
    RET(DS_S_OK, 3);
}

static void c_Run(void) {
    if (!g_mv.started && g_mv.path[0]) {
        g_mv.started = 1;
        if (vrenVideoPlay(g_mv.path, false)) g_mv.running = 1;
        else                                 g_mv.ended   = 1;
        vrenVideoSetVolume((int)(32768.0 * pow(10.0, (double)g_mv.volume / 2000.0)));
    }
    RET(DS_S_OK, 1);
}

static void c_Pause(void) { RET(DS_S_OK, 1); }
static void c_Stop(void)  { vrenDxDShowStop(); RET(DS_S_OK, 1); }

static void c_GetState(void) {
    pumpVideo();
    if (A32(2)) MEM32(A32(2)) = g_mv.running ? 2u : 0u;
    RET(DS_S_OK, 3);
}

static void c_StopWhenReady(void) { vrenDxDShowStop(); RET(DS_S_OK, 1); }

static void e_GetEventHandle(void) {
    if (A32(1)) MEM32(A32(1)) = 0u;
    RET(DS_S_OK, 2);
}

static void e_GetEvent(void) {
    pumpVideo();
    if (g_mv.ended && !g_mv.reported) {
        g_mv.reported = 1;
        if (A32(1)) MEM32(A32(1)) = DS_EC_COMPLETE;
        if (A32(2)) MEM32(A32(2)) = DS_S_OK;
        if (A32(3)) MEM32(A32(3)) = 0u;
        RET(DS_S_OK, 5);
    }
    RET(DS_E_ABORT, 5);
}

static void e_WaitForCompletion(void) {
    pumpVideo();
    if (A32(2)) MEM32(A32(2)) = g_mv.ended ? DS_EC_COMPLETE : 0u;
    RET(DS_S_OK, 3);
}

static void e_FreeEventParams(void) { RET(DS_S_OK, 4); }

static void a_put_Volume(void) {
    g_mv.volume = (int32_t)A32(1);
    if (g_mv.volume > 0) g_mv.volume = 0;
    if (g_mv.volume < -10000) g_mv.volume = -10000;
    vrenVideoSetVolume((int)(32768.0 * pow(10.0, (double)g_mv.volume / 2000.0)));
    RET(DS_S_OK, 2);
}

static void a_get_Volume(void) {
    if (A32(1)) MEM32(A32(1)) = (uint32_t)g_mv.volume;
    RET(DS_S_OK, 2);
}

static void v_QueryInterface(void) {
    const uint8_t *iid = (const uint8_t *)APTR(1);
    uint32_t obj = 0u;
    if (isGuid(iid, DS_IID_UNKNOWN) || isGuid(iid, DS_IID_PERSIST) ||
        isGuid(iid, DS_IID_MEDIAFILTER) || isGuid(iid, DS_IID_BASEFILTER))
        obj = A32(0);
    else if (A32(0) == g_mv.sound)
        obj = isGuid(iid, DS_IID_BASICAUDIO) ? g_mv.audio : 0u;
    else if (isGuid(iid, DS_IID_FILTERCONFIG9))
        obj = g_mv.config;
    else if (isGuid(iid, DS_IID_ALLOCNOTIFY9))
        obj = g_mv.notify;
    RET(qiResult(obj, A32(2)), 3);
}

static void v_QueryFilterInfo(void) {
    uint32_t info = A32(1);
    if (!info) RET(DS_E_POINTER, 2);
    const char *name = (A32(0) == g_mv.sound) ? "Default DirectSound Device" : "Video Mixing Renderer 9";
    uint16_t *w = (uint16_t *)hle_ptr(info);
    int i = 0;
    for (; name[i] && i < 127; ++i) w[i] = (uint16_t)name[i];
    w[i] = 0u;
    MEM32(info + 256u) = g_mv.graph;
    if (g_mv.graph) MEM32(g_mv.graph + 4u)++;
    RET(DS_S_OK, 2);
}

static void f_SetRenderingMode(void)   { RET(DS_S_OK, 2); }
static void f_GetRenderingMode(void)   { if (A32(1)) MEM32(A32(1)) = 4u; RET(DS_S_OK, 2); }
static void f_SetNumberOfStreams(void) { RET(DS_S_OK, 2); }

static void n_AdviseSurfaceAllocator(void) {
    g_mv.user_id = A32(1);
    g_mv.alloc   = A32(2);
    RET(DS_S_OK, 3);
}

static void n_SetD3DDevice(void) { RET(DS_S_OK, 3); }

static void n_AllocateSurfaceHelper(void) {
    uint32_t info = A32(1), pcount = A32(2), out = A32(3);
    if (!info || !pcount || !out) RET(DS_E_POINTER, 4);
    uint32_t w   = MEM32(info + 4u);
    uint32_t h   = MEM32(info + 8u);
    uint32_t fmt = MEM32(info + 12u);
    uint32_t n   = MEM32(pcount) ? MEM32(pcount) : 1u;
    if (!fmt || fmt > 0xFFFFu) fmt = DS_D3DFMT_X8R8G8B8;
    for (uint32_t i = 0u; i < n; ++i) {
        MEM32(out + 4u * i) = g_cfg.alloc_surface
                              ? g_cfg.alloc_surface(w, h, fmt, g_cfg.user_data)
                              : 0u;
    }
    MEM32(pcount) = n;
    RET(DS_S_OK, 4);
}

static void n_NotifyEvent(void) { RET(DS_S_OK, 4); }

static uint32_t createGraph(const uint8_t *iid, uint32_t *out) {
    if (g_mv.graph) vrenDxDShowStop();
    memset(&g_mv, 0, sizeof(g_mv));
    g_mv.graph   = vrenDxComNew(g_vt_graph, 8u);
    g_mv.control = vrenDxComNew(g_vt_control, 8u);
    g_mv.event   = vrenDxComNew(g_vt_event, 8u);
    g_mv.audio   = vrenDxComNew(g_vt_audio, 8u);
    g_mv.sound   = vrenDxComNew(g_vt_vmr, 8u);
    uint32_t obj = isGuid(iid, DS_IID_MEDIACONTROL) ? g_mv.control
                 : isGuid(iid, DS_IID_MEDIAEVENT)   ? g_mv.event
                 : g_mv.graph;
    if (out) *out = obj;
    return DS_S_OK;
}

static uint32_t createVmr(const uint8_t *iid, uint32_t *out) {
    g_mv.vmr    = vrenDxComNew(g_vt_vmr, 8u);
    g_mv.config = vrenDxComNew(g_vt_config, 8u);
    g_mv.notify = vrenDxComNew(g_vt_notify, 8u);
    uint32_t obj = isGuid(iid, DS_IID_FILTERCONFIG9) ? g_mv.config
                 : isGuid(iid, DS_IID_ALLOCNOTIFY9)  ? g_mv.notify
                 : g_mv.vmr;
    if (out) *out = obj;
    return DS_S_OK;
}

void vrenDxDShowDefaultConfig(VrenDxDShowConfig *cfg) {
    if (!cfg) return;
    memset(cfg, 0, sizeof(*cfg));
    cfg->surface_width  = 512u;
    cfg->surface_height = 512u;
    cfg->aspect_num     = 4u;
    cfg->aspect_den     = 3u;
}

void vrenDxDShowInit(const VrenDxDShowConfig *cfg) {
    if (cfg) g_cfg = *cfg;
    else     vrenDxDShowDefaultConfig(&g_cfg);
    if (!g_cfg.surface_width)  g_cfg.surface_width  = 512u;
    if (!g_cfg.surface_height) g_cfg.surface_height = 512u;
    if (!g_cfg.aspect_num)     g_cfg.aspect_num     = 4u;
    if (!g_cfg.aspect_den)     g_cfg.aspect_den     = 3u;

    if (g_inited) return;
    g_inited = 1;

    for (int i = 0; i < DS_NGUIDS; ++i) parseGuid(k_guid_text[i], g_guid[i]);

    static const VrenDxComImpl k_graph[] = {
        { "QueryInterface", g_QueryInterface }, { "Release", g_Release },
        { "AddFilter", g_AddFilter }, { "EnumFilters", g_EnumFilters },
        { "RenderFile", g_RenderFile }, { NULL, NULL }
    };
    static const VrenDxComImpl k_enum[] = {
        { "Next", en_Next }, { "Skip", en_Skip }, { "Reset", en_Reset }, { NULL, NULL }
    };
    static const VrenDxComImpl k_control[] = {
        { "Run", c_Run }, { "Pause", c_Pause }, { "Stop", c_Stop },
        { "GetState", c_GetState }, { "StopWhenReady", c_StopWhenReady }, { NULL, NULL }
    };
    static const VrenDxComImpl k_event[] = {
        { "GetEventHandle", e_GetEventHandle }, { "GetEvent", e_GetEvent },
        { "WaitForCompletion", e_WaitForCompletion }, { "FreeEventParams", e_FreeEventParams },
        { NULL, NULL }
    };
    static const VrenDxComImpl k_audio[] = {
        { "put_Volume", a_put_Volume }, { "get_Volume", a_get_Volume }, { NULL, NULL }
    };
    static const VrenDxComImpl k_vmr[] = {
        { "QueryInterface", v_QueryInterface }, { "QueryFilterInfo", v_QueryFilterInfo }, { NULL, NULL }
    };
    static const VrenDxComImpl k_config[] = {
        { "SetRenderingMode", f_SetRenderingMode }, { "GetRenderingMode", f_GetRenderingMode },
        { "SetNumberOfStreams", f_SetNumberOfStreams }, { NULL, NULL }
    };
    static const VrenDxComImpl k_notify[] = {
        { "AdviseSurfaceAllocator", n_AdviseSurfaceAllocator }, { "SetD3DDevice", n_SetD3DDevice },
        { "ChangeD3DDevice", n_SetD3DDevice }, { "AllocateSurfaceHelper", n_AllocateSurfaceHelper },
        { "NotifyEvent", n_NotifyEvent }, { NULL, NULL }
    };

    g_vt_graph   = vrenDxComVtable("IGraphBuilder", k_graph);
    g_vt_enum    = vrenDxComVtable("IEnumFilters", k_enum);
    g_vt_control = vrenDxComVtable("IMediaControl", k_control);
    g_vt_event   = vrenDxComVtable("IMediaEventEx", k_event);
    g_vt_audio   = vrenDxComVtable("IBasicAudio", k_audio);
    g_vt_vmr     = vrenDxComVtable("IBaseFilter", k_vmr);
    g_vt_config  = vrenDxComVtable("IVMRFilterConfig9", k_config);
    g_vt_notify  = vrenDxComVtable("IVMRSurfaceAllocatorNotify9", k_notify);

    hle_com_register_class(g_guid[DS_CLSID_FILTERGRAPH], createGraph);
    hle_com_register_class(g_guid[DS_CLSID_VMR9], createVmr);
}
