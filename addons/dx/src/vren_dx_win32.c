/* VitaRenderDX: Common Win32 HLE extras implementation. */
#include "vren_dx_win32.h"

#include <string.h>
#include <psp2/io/stat.h>

static VrenDxWin32Config g_wcfg = { 960u, 544u, "C:\\Save", NULL, NULL };

void vrenDxWin32DefaultConfig(VrenDxWin32Config *cfg) {
    if (!cfg) return;
    memset(cfg, 0, sizeof(*cfg));
    cfg->display_width  = 960u;
    cfg->display_height = 544u;
    cfg->save_folder    = "C:\\Save";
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
}

static void k_CreateFileW(void) {
    const uint16_t *w = (const uint16_t *)APTR(0);
    char a[520];
    int i = 0;
    for (; w && w[i] && i < 519; ++i) a[i] = (w[i] < 0x80u) ? (char)w[i] : '_';
    a[i] = '\0';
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
