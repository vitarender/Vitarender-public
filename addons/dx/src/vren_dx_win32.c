/* VitaRenderDX: Common Win32 HLE extras implementation. */
#include "vren_dx_win32.h"

#include <stdio.h>
#include <string.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>

static VrenDxWin32Config g_wcfg = { 960u, 544u, "C:\\Save", NULL, NULL, "C:\\game.exe" };

void vrenDxWin32DefaultConfig(VrenDxWin32Config *cfg) {
    if (!cfg) return;
    memset(cfg, 0, sizeof(*cfg));
    cfg->display_width  = 960u;
    cfg->display_height = 544u;
    cfg->save_folder    = "C:\\Save";
    cfg->exe_path       = "C:\\game.exe";
}

void vrenDxWin32Configure(const VrenDxWin32Config *cfg) {
    if (!cfg) {
        vrenDxWin32DefaultConfig(&g_wcfg);
        return;
    }
    g_wcfg = *cfg;
    if (!g_wcfg.display_width)  g_wcfg.display_width  = 960u;
    if (!g_wcfg.display_height) g_wcfg.display_height = 544u;
    if (!g_wcfg.save_folder || !g_wcfg.save_folder[0]) g_wcfg.save_folder = "C:\\Save";
    if (!g_wcfg.exe_path    || !g_wcfg.exe_path[0])    g_wcfg.exe_path    = "C:\\game.exe";
}

static void k_CreateFileW(void) {
    const uint16_t *w = (const uint16_t *)APTR(0);
    char a[520];
    int i = 0;
    for (; w && w[i] && i < 519; ++i) a[i] = (w[i] < 0x80u) ? (char)w[i] : '_';
    a[i] = '\0';
    if (w && (strncmp(a, "\\\\?\\pipe\\", 9) == 0 || strncmp(a, "\\\\.\\pipe\\", 9) == 0)) {
        hle_set_last_error(2u /* ERROR_FILE_NOT_FOUND */);
        RET(0xFFFFFFFFu, 7);
    }
    uint32_t mark = hle_scratch_mark();
    MEM32(g_esp + 4u) = w ? hle_scratch_copy(a, (uint32_t)i + 1u) : 0u;
    recomp_func_t f = recomp_lookup_import(hle_resolve("CreateFileA"));
    if (!f) hle_fatal("vren_dx_win32: CreateFileA shim not found");
    f();
    hle_scratch_release(mark);
}

static void k_SystemTimeToTzSpecificLocalTime(void) {
    void *utc = APTR(1), *local = APTR(2);
    if (!utc || !local) RET(0, 3);
    memmove(local, utc, 16u);
    RET(1, 3);
}

static void k_SetThreadAffinityMask(void)  { RET(1, 2); }
static void k_SetThreadPriorityBoost(void) { RET(1, 2); }
static void k_GetSystemDefaultLangID(void) { RET(0x0409u, 0); }

static void u_IsIconic(void)               { RET(0, 1); }
static void u_GetClassLongA(void)          { RET(0, 2); }
static void u_UnregisterClassA(void)       { RET(1, 2); }
static void u_GetKeyboardLayout(void)      { RET(0x04090409u, 1); }
static void u_MessageBoxExA(void)          { RET(1, 5); }
static void u_ChangeDisplaySettingsA(void) { RET(0, 2); }

static void u_GetWindowPlacement(void) {
    uint32_t *wp = (uint32_t *)APTR(1);
    if (wp) {
        memset(wp, 0, 44);
        wp[0]  = 44u;
        wp[2]  = 1u;
        wp[9]  = g_wcfg.display_width;
        wp[10] = g_wcfg.display_height;
    }
    RET(1, 2);
}

static void u_SystemParametersInfoA(void) {
    uint32_t action = A32(0);
    void *pv        = APTR(2);
    if (action == 48u && pv) {
        int32_t *rc = (int32_t *)pv;
        rc[0] = 0;
        rc[1] = 0;
        rc[2] = (int32_t)g_wcfg.display_width;
        rc[3] = (int32_t)g_wcfg.display_height;
    }
    RET(1, 4);
}

static void u_EnumDisplaySettingsA(void) {
    uint32_t mode = A32(1);
    uint8_t *dm   = (uint8_t *)APTR(2);
    if (!dm) RET(0, 3);
    static const uint32_t k_modes[][2] = {
        { 640u, 480u }, { 720u, 408u }, { 800u, 600u }, { 960u, 544u }, { 1024u, 768u }
    };
    uint32_t w, h;
    if (mode == 0xFFFFFFFFu || mode == 0xFFFFFFFEu) {
        w = g_wcfg.display_width;
        h = g_wcfg.display_height;
    } else if (mode < 5u) {
        w = k_modes[mode][0];
        h = k_modes[mode][1];
    } else {
        RET(0, 3);
    }
    uint16_t sz = *(uint16_t *)(dm + 36);
    if (sz < 156u) sz = 156u;
    memset(dm, 0, sz);
    strcpy((char *)dm, "DISPLAY");
    *(uint16_t *)(dm + 36)  = sz;
    *(uint32_t *)(dm + 40)  = 0x001C0000u | 0x00400000u;
    *(uint32_t *)(dm + 104) = 32u;
    *(uint32_t *)(dm + 108) = w;
    *(uint32_t *)(dm + 112) = h;
    *(uint32_t *)(dm + 120) = 60u;
    RET(1, 3);
}

static void shlw_PathIsDirectoryA(void) {
    const char *p = ASTR(0);
    if (!p || !*p) RET(0, 1);
    if (g_wcfg.vfs_is_dir && g_wcfg.vfs_is_dir(p, g_wcfg.user_data)) {
        RET(0x10u, 1);
    }
    char hpath[512];
    hle_host_path(p, hpath, sizeof(hpath));
    SceIoStat st;
    if (sceIoGetstat(hpath, &st) >= 0 && SCE_S_ISDIR(st.st_mode)) {
        RET(0x10u, 1);
    }
    RET(0, 1);
}

static char *lastPathSep(char *p) {
    char *s = NULL;
    for (; *p; ++p) if (*p == '\\' || *p == '/') s = p;
    return s;
}

static void shlw_PathRenameExtensionA(void) {
    char *path      = ASTR(0);
    const char *ext = ASTR(1);
    if (!path || !ext) RET(0, 2);
    char *sep = lastPathSep(path);
    char *dot = strrchr(sep ? sep : path, '.');
    if (dot) *dot = '\0';
    if (strlen(path) + strlen(ext) >= 260u) RET(0, 2);
    strcat(path, ext);
    RET(1, 2);
}

static void shlw_PathRemoveFileSpecA(void) {
    char *path = ASTR(0);
    if (!path || !*path) RET(0, 1);
    char *sep = lastPathSep(path);
    if (!sep) {
        path[0] = '\0';
        RET(1, 1);
    }
    if (sep == path || (sep == path + 2 && path[1] == ':')) sep[1] = '\0';
    else *sep = '\0';
    RET(1, 1);
}

static void shlw_PathAppendA(void) {
    char *dst        = ASTR(0);
    const char *more = ASTR(1);
    if (!dst) RET(0, 2);
    if (!more || !*more) RET(1, 2);
    while (*more == '\\' || *more == '/') more++;
    size_t len = strlen(dst);
    if (len > 0 && dst[len - 1u] != '\\' && dst[len - 1u] != '/') {
        if (len + 1u >= 260u) RET(0, 2);
        dst[len++] = '\\';
        dst[len]   = '\0';
    }
    if (len + strlen(more) >= 260u) RET(0, 2);
    strcat(dst, more);
    RET(1, 2);
}

static void shf_SHGetFolderPathA(void) {
    char *out = (char *)APTR(4);
    if (!out) RET(0x80070057u, 5);
    strcpy(out, g_wcfg.save_folder);
    RET(0, 5);
}

static void sh_DragQueryFileA(void)  { RET(0, 4); }
static void sh_DragFinish(void)      { RETV(1); }
static void sh_DragAcceptFiles(void) { RETV(2); }

const win32hle_shim vren_dx_win32_shims[] = {
    { "CreateFileW",                     k_CreateFileW },
    { "SystemTimeToTzSpecificLocalTime", k_SystemTimeToTzSpecificLocalTime },
    { "SetThreadAffinityMask",           k_SetThreadAffinityMask },
    { "SetThreadPriorityBoost",          k_SetThreadPriorityBoost },
    { "GetSystemDefaultLangID",          k_GetSystemDefaultLangID },
    { "IsIconic",                        u_IsIconic },
    { "GetClassLongA",                   u_GetClassLongA },
    { "UnregisterClassA",                u_UnregisterClassA },
    { "GetKeyboardLayout",               u_GetKeyboardLayout },
    { "MessageBoxExA",                   u_MessageBoxExA },
    { "GetWindowPlacement",              u_GetWindowPlacement },
    { "SystemParametersInfoA",           u_SystemParametersInfoA },
    { "EnumDisplaySettingsA",            u_EnumDisplaySettingsA },
    { "ChangeDisplaySettingsA",          u_ChangeDisplaySettingsA },
    { "PathIsDirectoryA",                shlw_PathIsDirectoryA },
    { "PathRenameExtensionA",            shlw_PathRenameExtensionA },
    { "PathRemoveFileSpecA",             shlw_PathRemoveFileSpecA },
    { "PathAppendA",                     shlw_PathAppendA },
    { "SHGetFolderPathA",                shf_SHGetFolderPathA },
    { "DragQueryFileA",                  sh_DragQueryFileA },
    { "DragFinish",                      sh_DragFinish },
    { "DragAcceptFiles",                 sh_DragAcceptFiles },
    { NULL, NULL }
};

/* --- Optional Vista+ / MSVC 2010+ Modern Win32 Shims --- */

static size_t mA2W(const char *a, uint16_t *out, size_t cap) {
    if (!out || !cap) return 0;
    if (!a) { out[0] = 0; return 0; }
    size_t i = 0;
    while (i + 1u < cap && a[i]) { out[i] = (uint8_t)a[i]; ++i; }
    out[i] = 0;
    return i;
}

static void mForwardTo(const char *name) {
    uint32_t va = hle_resolve(name);
    recomp_func_t fn = va ? recomp_lookup_import(va) : NULL;
    if (fn) fn();
}

static uint32_t mAllocGuest(uint32_t n) {
    void *p = hle_heap_alloc(n ? n : 16u, 1);
    return p ? hle_va(p) : 0u;
}

static void mFreeGuest(uint32_t va) {
    if (va) hle_heap_free(hle_ptr(va));
}

static void m_ret0_1(void) { RET(0u, 1); }
static void m_ret0_2(void) { RET(0u, 2); }
static void m_ret0_3(void) { RET(0u, 3); }
static void m_ret0_4(void) { RET(0u, 4); }
static void m_ret0_5(void) { RET(0u, 5); }
static void m_ret0_6(void) { RET(0u, 6); }
static void m_ret0_7(void) { RET(0u, 7); }

static void km_GetTickCount64(void) {
    uint64_t ms = sceKernelGetProcessTimeWide() / 1000ULL;
    g_edx = (uint32_t)(ms >> 32);
    RET((uint32_t)ms, 0);
}

#define VREN_PTR_XOR_KEY 0x5A3C9E17u
static void km_EncodePointer(void)     { RET(A32(0) ^ VREN_PTR_XOR_KEY, 1); }
static void km_DecodePointer(void)     { RET(A32(0) ^ VREN_PTR_XOR_KEY, 1); }
static void km_IsDebuggerPresent(void) { RET(0u, 0); }

#define VREN_FLS_MAX 128u
static uint8_t           g_fls_used[VREN_FLS_MAX];
static __thread uint32_t g_fls_vals[VREN_FLS_MAX];

static void km_FlsAlloc(void) {
    for (uint32_t i = 0; i < VREN_FLS_MAX; ++i) {
        if (!g_fls_used[i]) {
            g_fls_used[i] = 1;
            g_fls_vals[i] = 0;
            RET(i, 1);
        }
    }
    RET(0xFFFFFFFFu, 1);
}

static void km_FlsFree(void) {
    uint32_t i = A32(0);
    if (i < VREN_FLS_MAX) { g_fls_used[i] = 0; g_fls_vals[i] = 0; RET(1u, 1); }
    RET(0u, 1);
}

static void km_FlsGetValue(void) {
    uint32_t i = A32(0);
    RET(i < VREN_FLS_MAX ? g_fls_vals[i] : 0u, 1);
}

static void km_FlsSetValue(void) {
    uint32_t i = A32(0);
    if (i < VREN_FLS_MAX) { g_fls_vals[i] = A32(1); RET(1u, 2); }
    RET(0u, 2);
}

static void km_InitializeSListHead(void) {
    uint32_t h = A32(0);
    if (h) { MEM32(h) = 0; MEM32(h + 4) = 0; }
    RET(0u, 1);
}

static void km_QueryDepthSList(void) {
    uint32_t h = A32(0);
    RET(h ? (MEM32(h + 4) & 0xFFFFu) : 0u, 1);
}

static void km_InterlockedPushEntrySList(void) {
    uint32_t h = A32(0), e = A32(1);
    if (!h || !e) RET(0u, 2);
    uint32_t old = MEM32(h);
    MEM32(e) = old;
    MEM32(h) = e;
    uint32_t ds = MEM32(h + 4);
    uint16_t d  = (uint16_t)((ds & 0xFFFFu) + 1u);
    uint16_t s  = (uint16_t)(((ds >> 16) & 0xFFFFu) + 1u);
    MEM32(h + 4) = (uint32_t)d | ((uint32_t)s << 16);
    RET(old, 2);
}

static void km_InterlockedPopEntrySList(void) {
    uint32_t h = A32(0);
    if (!h) RET(0u, 1);
    uint32_t first = MEM32(h);
    if (!first) RET(0u, 1);
    MEM32(h) = MEM32(first);
    uint32_t ds = MEM32(h + 4);
    uint16_t d  = (uint16_t)(ds & 0xFFFFu);
    if (d) --d;
    uint16_t s  = (uint16_t)(((ds >> 16) & 0xFFFFu) + 1u);
    MEM32(h + 4) = (uint32_t)d | ((uint32_t)s << 16);
    RET(first, 1);
}

static void km_InterlockedFlushSList(void) {
    uint32_t h = A32(0);
    if (!h) RET(0u, 1);
    uint32_t first = MEM32(h);
    MEM32(h) = 0;
    uint32_t ds = MEM32(h + 4);
    uint16_t s  = (uint16_t)(((ds >> 16) & 0xFFFFu) + 1u);
    MEM32(h + 4) = ((uint32_t)s << 16);
    RET(first, 1);
}

static void km_InitOnceExecuteOnce(void) {
    uint32_t once_va = A32(0), fn_va = A32(1), param = A32(2), ctx_va = A32(3);
    if (!once_va) RET(0u, 4);
    if ((MEM32(once_va) & 3u) != 2u) {
        uint32_t args[3] = { once_va, param, ctx_va };
        uint32_t ok = fn_va ? hle_call_guest(fn_va, 3, args) : 1u;
        if (!ok) RET(0u, 4);
        MEM32(once_va) = 2u;
    }
    RET(1u, 4);
}

static void km_GetFileSizeEx(void) {
    uint32_t h = A32(0);
    uint64_t *out = (uint64_t *)APTR(1);
    if (!out) RET(0u, 2);
    uint32_t mark  = hle_scratch_mark();
    uint32_t hi_va = hle_scratch(4);
    uint32_t save_esp = g_esp;
    g_esp -= 12u;
    MEM32(g_esp + 0) = 0u;
    MEM32(g_esp + 4) = h;
    MEM32(g_esp + 8) = hi_va;
    mForwardTo("GetFileSize");
    uint32_t lo = g_eax;
    uint32_t hi = hi_va ? MEM32(hi_va) : 0u;
    g_esp = save_esp;
    hle_scratch_release(mark);
    if (lo == 0xFFFFFFFFu && hi == 0u) RET(0u, 2);
    *out = ((uint64_t)hi << 32) | lo;
    RET(1u, 2);
}

static void km_SetFilePointerEx(void) {
    uint32_t h = A32(0), dlo = A32(1), dhi = A32(2);
    uint64_t *out = (uint64_t *)APTR(3);
    uint32_t method = A32(4);
    uint32_t mark  = hle_scratch_mark();
    uint32_t hi_va = hle_scratch(4);
    if (hi_va) MEM32(hi_va) = dhi;
    uint32_t save_esp = g_esp;
    g_esp -= 20u;
    MEM32(g_esp +  0) = 0u;
    MEM32(g_esp +  4) = h;
    MEM32(g_esp +  8) = dlo;
    MEM32(g_esp + 12) = hi_va;
    MEM32(g_esp + 16) = method;
    mForwardTo("SetFilePointer");
    uint32_t lo  = g_eax;
    uint32_t nhi = hi_va ? MEM32(hi_va) : 0u;
    g_esp = save_esp;
    hle_scratch_release(mark);
    if (out) *out = ((uint64_t)nhi << 32) | lo;
    RET(lo != 0xFFFFFFFFu ? 1u : 0u, 5);
}

static void km_GetCommandLineW(void) {
    static uint32_t s_cmdw;
    if (!s_cmdw) {
        const char *p = g_wcfg.exe_path ? g_wcfg.exe_path : "C:\\game.exe";
        size_t len = strlen(p) + 1u;
        s_cmdw = mAllocGuest((uint32_t)(len * 2u));
        if (s_cmdw) mA2W(p, (uint16_t *)hle_ptr(s_cmdw), len);
    }
    RET(s_cmdw, 0);
}

static void km_GetModuleFileNameW(void) {
    uint32_t n = A32(2);
    uint16_t *out = (uint16_t *)APTR(1);
    const char *p = g_wcfg.exe_path ? g_wcfg.exe_path : "C:\\game.exe";
    size_t len = strlen(p);
    if (out && n > len) mA2W(p, out, n);
    RET((uint32_t)len, 3);
}

static void km_GetStartupInfoW(void) {
    uint32_t *si = (uint32_t *)APTR(0);
    if (si) { memset(si, 0, 68); si[0] = 68u; }
    RET(0u, 1);
}

static void km_GetVersionExW(void) {
    uint32_t *v = (uint32_t *)APTR(0);
    if (v && v[0] >= 276u) {
        uint32_t sz = v[0];
        memset(v, 0, sz);
        v[0] = sz;
        v[1] = 6u; v[2] = 0u; v[3] = 6002u; v[4] = 2u; /* Vista SP2 */
    }
    RET(1u, 1);
}

static void km_InitializeCriticalSectionAndSpinCount(void) {
    uint32_t *cs = (uint32_t *)APTR(0);
    if (cs) { memset(cs, 0, 24); cs[1] = 0xFFFFFFFFu; }
    RET(1u, 2);
}

static void km_InitializeCriticalSectionEx(void) {
    uint32_t *cs = (uint32_t *)APTR(0);
    if (cs) { memset(cs, 0, 24); cs[1] = 0xFFFFFFFFu; }
    RET(1u, 3);
}

static void km_SwitchToThread(void) {
    hle_block_begin();
    sceKernelDelayThread(0);
    hle_block_end();
    RET(1u, 0);
}

static void km_GetLogicalProcessorInformation(void) {
    uint8_t *buf  = (uint8_t *)APTR(0);
    uint32_t *len = (uint32_t *)APTR(1);
    const uint32_t need = 24u * 3u;
    if (!len) { hle_set_last_error(87u); RET(0u, 2); }
    if (!buf || *len < need) {
        *len = need;
        hle_set_last_error(122u /* ERROR_INSUFFICIENT_BUFFER */);
        RET(0u, 2);
    }
    memset(buf, 0, need);
    *(uint32_t *)(buf +  0) = 1u; *(uint32_t *)(buf +  4) = 0u; /* Core */
    *(uint32_t *)(buf + 24) = 1u; *(uint32_t *)(buf + 28) = 1u; /* NUMA */
    *(uint32_t *)(buf + 48) = 1u; *(uint32_t *)(buf + 52) = 3u; /* Package */
    *len = need;
    RET(1u, 2);
}

static void km_GetUserDefaultUILanguage(void)  { RET(0x0409u, 0); }
static void km_GetCurrentProcessorNumber(void) { RET(0u, 0); }
static void km_GetCurrentPackageId(void)       { RET(15700u, 2); }
static void km_GetNumaHighestNodeNumber(void) {
    uint32_t *p = (uint32_t *)APTR(0);
    if (p) *p = 0u;
    RET(1u, 1);
}

static void um_GetMonitorInfoA(void) {
    uint32_t *mi = (uint32_t *)APTR(1);
    if (mi && mi[0] >= 40u) {
        mi[1] = 0u; mi[2] = 0u; mi[3] = g_wcfg.display_width; mi[4] = g_wcfg.display_height;
        mi[5] = 0u; mi[6] = 0u; mi[7] = g_wcfg.display_width; mi[8] = g_wcfg.display_height;
        mi[9] = 1u;
        RET(1u, 2);
    }
    RET(0u, 2);
}

static void om_CoInitializeEx(void)        { RET(0u, 2); }
static void om_CoTaskMemAlloc(void)        { RET(mAllocGuest(A32(0)), 1); }
static void om_CoTaskMemFree(void)         { mFreeGuest(A32(0)); RET(0u, 1); }
static void om_CoSetProxyBlanket(void)     { RET(0u, 8); }
static void om_CoFreeUnusedLibraries(void) { RET(0u, 0); }

static void oam_VariantInit(void)  { void *p = APTR(0); if (p) memset(p, 0, 16); RET(0u, 1); }
static void oam_VariantClear(void) { void *p = APTR(0); if (p) memset(p, 0, 16); RET(0u, 1); }
static void oam_SysAllocString(void) {
    const uint16_t *w = (const uint16_t *)APTR(0);
    if (!w) RET(0u, 1);
    size_t n = 0;
    while (w[n] && n < 4096u) ++n;
    uint32_t va = mAllocGuest((uint32_t)(4u + (n + 1u) * 2u));
    if (!va) RET(0u, 1);
    MEM32(va) = (uint32_t)(n * 2u);
    memcpy((uint8_t *)hle_ptr(va) + 4, w, (n + 1u) * 2u);
    RET(va + 4u, 1);
}
static void oam_SysFreeString(void) {
    uint32_t s = A32(0);
    if (s > 4u) mFreeGuest(s - 4u);
    RET(0u, 1);
}

static void ws_WSAStartup(void) {
    uint8_t *wd = (uint8_t *)APTR(1);
    if (wd) { memset(wd, 0, 400); *(uint16_t *)wd = 0x0202u; *(uint16_t *)(wd + 2) = 0x0202u; }
    RET(0u, 2);
}
static void ws_WSACleanup(void)      { RET(0u, 0); }
static void ws_WSAGetLastError(void) { RET(10061u /* WSAECONNREFUSED */, 0); }
static void ws_htonl(void) {
    uint32_t v = A32(0);
    RET(((v & 0xFFu) << 24) | ((v & 0xFF00u) << 8) | ((v >> 8) & 0xFF00u) | ((v >> 24) & 0xFFu), 1);
}
static void ws_htons(void) {
    uint32_t v = A32(0);
    RET(((v & 0xFFu) << 8) | ((v >> 8) & 0xFFu), 1);
}
static void ws_getaddrinfo(void)  { RET(11001u /* WSAHOST_NOT_FOUND */, 4); }
static void ws_freeaddrinfo(void) { RET(0u, 1); }

const win32hle_shim vren_dx_win32_modern_shims[] = {
    { "GetTickCount64",                        km_GetTickCount64 },
    { "EncodePointer",                         km_EncodePointer },
    { "DecodePointer",                         km_DecodePointer },
    { "IsDebuggerPresent",                     km_IsDebuggerPresent },
    { "FlsAlloc",                              km_FlsAlloc },
    { "FlsFree",                               km_FlsFree },
    { "FlsGetValue",                           km_FlsGetValue },
    { "FlsSetValue",                           km_FlsSetValue },
    { "InitializeSListHead",                   km_InitializeSListHead },
    { "QueryDepthSList",                       km_QueryDepthSList },
    { "InterlockedPushEntrySList",             km_InterlockedPushEntrySList },
    { "InterlockedPopEntrySList",              km_InterlockedPopEntrySList },
    { "InterlockedFlushSList",                 km_InterlockedFlushSList },
    { "InitOnceExecuteOnce",                   km_InitOnceExecuteOnce },
    { "GetFileSizeEx",                         km_GetFileSizeEx },
    { "SetFilePointerEx",                      km_SetFilePointerEx },
    { "GetCommandLineW",                       km_GetCommandLineW },
    { "GetModuleFileNameW",                    km_GetModuleFileNameW },
    { "GetStartupInfoW",                       km_GetStartupInfoW },
    { "GetVersionExW",                         km_GetVersionExW },
    { "InitializeCriticalSectionAndSpinCount", km_InitializeCriticalSectionAndSpinCount },
    { "InitializeCriticalSectionEx",           km_InitializeCriticalSectionEx },
    { "SwitchToThread",                        km_SwitchToThread },
    { "GetLogicalProcessorInformation",        km_GetLogicalProcessorInformation },
    { "GetUserDefaultUILanguage",              km_GetUserDefaultUILanguage },
    { "GetCurrentProcessorNumber",             km_GetCurrentProcessorNumber },
    { "GetCurrentPackageId",                   km_GetCurrentPackageId },
    { "GetNumaHighestNodeNumber",              km_GetNumaHighestNodeNumber },
    { "GetMonitorInfoA",                       um_GetMonitorInfoA },
    { "CoInitializeEx",                        om_CoInitializeEx },
    { "CoTaskMemAlloc",                        om_CoTaskMemAlloc },
    { "CoTaskMemFree",                         om_CoTaskMemFree },
    { "CoSetProxyBlanket",                     om_CoSetProxyBlanket },
    { "CoFreeUnusedLibraries",                 om_CoFreeUnusedLibraries },
    { "VariantInit",                           oam_VariantInit },
    { "VariantClear",                          oam_VariantClear },
    { "SysAllocString",                        oam_SysAllocString },
    { "SysFreeString",                         oam_SysFreeString },
    { "oleaut32.dll#2",                        oam_SysAllocString },
    { "oleaut32.dll#6",                        oam_SysFreeString },
    { "oleaut32.dll#9",                        m_ret0_1 },
    { "ImmGetContext",                         m_ret0_1 },
    { "ImmReleaseContext",                     m_ret0_2 },
    { "ImmAssociateContext",                   m_ret0_2 },
    { "ImmGetDefaultIMEWnd",                   m_ret0_1 },
    { "ImmIsIME",                              m_ret0_1 },
    { "ImmGetOpenStatus",                      m_ret0_1 },
    { "ImmGetConversionStatus",                m_ret0_3 },
    { "ImmSetConversionStatus",                m_ret0_3 },
    { "ImmNotifyIME",                          m_ret0_4 },
    { "ImmGetCompositionStringA",              m_ret0_4 },
    { "ImmGetCompositionStringW",              m_ret0_4 },
    { "ImmDisableTextFrameService",            m_ret0_1 },
    { "CryptAcquireContextW",                  m_ret0_5 },
    { "CryptReleaseContext",                   m_ret0_2 },
    { "CryptCreateHash",                       m_ret0_5 },
    { "CryptDestroyHash",                      m_ret0_1 },
    { "CryptHashData",                         m_ret0_4 },
    { "CryptGetHashParam",                     m_ret0_5 },
    { "CryptDeriveKey",                        m_ret0_5 },
    { "CryptImportKey",                        m_ret0_6 },
    { "CryptDestroyKey",                       m_ret0_1 },
    { "CryptEncrypt",                          m_ret0_7 },
    { "CryptDecrypt",                          m_ret0_6 },
    { "ws2_32.dll#115",                        ws_WSAStartup },
    { "ws2_32.dll#116",                        ws_WSACleanup },
    { "ws2_32.dll#111",                        ws_WSAGetLastError },
    { "ws2_32.dll#8",                          ws_htonl },
    { "ws2_32.dll#9",                          ws_htons },
    { "ws2_32.dll#14",                         ws_htonl },
    { "ws2_32.dll#15",                         ws_htons },
    { "getaddrinfo",                           ws_getaddrinfo },
    { "freeaddrinfo",                          ws_freeaddrinfo },
    { NULL, NULL }
};
