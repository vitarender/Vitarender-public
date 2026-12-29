/* VitaRenderDX: Configurable offline steam_api.dll HLE implementation. */
#include "vren_dx_steam.h"

#include <stdlib.h>
#include <string.h>
#include <psp2/apputil.h>
#include <psp2/system_param.h>

static VrenDxSteamConfig g_scfg = { 0u, 0x0110000100001001ULL, "VitaPlayer", NULL };

static uint32_t g_steam_client;
static uint32_t g_steam_user;
static uint32_t g_steam_friends;
static uint32_t g_steam_utils;
static uint32_t g_steam_matchmaking;
static uint32_t g_steam_networking;
static uint32_t g_steam_controller;
static uint32_t g_steam_remote_storage;
static uint32_t g_steam_user_stats;
static uint32_t g_steam_apps;
static uint32_t g_steam_generic;
static uint32_t g_steam_str_lang;
static uint32_t g_steam_str_name;

void vrenDxSteamDefaultConfig(VrenDxSteamConfig *cfg) {
    if (!cfg) return;
    memset(cfg, 0, sizeof(*cfg));
    cfg->steam_id     = 0x0110000100001001ULL;
    cfg->persona_name = "VitaPlayer";
}

void vrenDxSteamConfigure(const VrenDxSteamConfig *cfg) {
    if (!cfg) {
        vrenDxSteamDefaultConfig(&g_scfg);
        return;
    }
    g_scfg = *cfg;
    if (!g_scfg.steam_id) g_scfg.steam_id = 0x0110000100001001ULL;
    if (!g_scfg.persona_name || !g_scfg.persona_name[0]) g_scfg.persona_name = "VitaPlayer";
}

static void steam_vstub_0(void) { RET(0, 0); }
static void steam_ret0_1(void)  { RET(0, 1); }
static void steam_ret0_2(void)  { RET(0, 2); }
static void steam_ret0_3(void)  { RET(0, 3); }
static void steam_ret0_4(void)  { RET(0, 4); }
static void steam_ret0_5(void)  { RET(0, 5); }
static void steam_ret0_6(void)  { RET(0, 6); }
static void steam_ret0_9(void)  { RET(0, 9); }
static void steam_ret1_0(void)  { RET(1, 0); }
static void steam_ret1_1(void)  { RET(1, 1); }
static void steam_ret1_2(void)  { RET(1, 2); }
static void steam_ret_appid(void) { RET(g_scfg.app_id, 0); }

static void steam_ret_str_lang(void)   { RET(g_steam_str_lang, 0); }
static void steam_ret_str_name(void)   { RET(g_steam_str_name, 0); }
static void steam_ret_str_name_2(void) { RET(g_steam_str_name, 2); }

static void steam_get_id_sret(void) {
    uint32_t sret = A32(0);
    if (sret) {
        MEM32(sret + 0) = (uint32_t)(g_scfg.steam_id & 0xFFFFFFFFu);
        MEM32(sret + 4) = (uint32_t)(g_scfg.steam_id >> 32);
    }
    RET(sret, 1);
}

static const char *vitaSteamLang(void) {
    if (g_scfg.language_override && g_scfg.language_override[0])
        return g_scfg.language_override;
    int lang = SCE_SYSTEM_PARAM_LANG_ENGLISH_US;
    sceAppUtilSystemParamGetInt(SCE_SYSTEM_PARAM_ID_LANG, &lang);
    switch (lang) {
        case SCE_SYSTEM_PARAM_LANG_JAPANESE:      return "japanese";
        case SCE_SYSTEM_PARAM_LANG_SPANISH:       return "spanish";
        case SCE_SYSTEM_PARAM_LANG_FRENCH:        return "french";
        case SCE_SYSTEM_PARAM_LANG_GERMAN:        return "german";
        case SCE_SYSTEM_PARAM_LANG_ITALIAN:       return "italian";
        case SCE_SYSTEM_PARAM_LANG_PORTUGUESE_BR:
        case SCE_SYSTEM_PARAM_LANG_PORTUGUESE_PT: return "brazilian";
        case SCE_SYSTEM_PARAM_LANG_KOREAN:        return "koreana";
        case SCE_SYSTEM_PARAM_LANG_CHINESE_S:     return "schinese";
        case SCE_SYSTEM_PARAM_LANG_CHINESE_T:     return "tchinese";
        default:                                  return "english";
    }
}

static uint32_t makeDummyIface(int nslots, recomp_func_t def_fn) {
    win32hle_shim *shims = (win32hle_shim *)calloc((size_t)nslots + 1u, sizeof(*shims));
    if (!shims) return 0u;
    for (int i = 0; i < nslots; ++i) {
        shims[i].name = "vren_steam_stub";
        shims[i].fn   = def_fn;
    }
    return hle_com_new(hle_com_vtable(shims), 16);
}

static void initSteamObjects(void) {
    if (g_steam_generic) return;
    g_steam_str_lang = hle_guest_strdup(vitaSteamLang());
    g_steam_str_name = hle_guest_strdup(g_scfg.persona_name ? g_scfg.persona_name : "VitaPlayer");

    g_steam_generic = makeDummyIface(96, steam_vstub_0);
    g_steam_client  = makeDummyIface(64, steam_vstub_0);
    {
        win32hle_shim *us = (win32hle_shim *)calloc(49, sizeof(*us));
        for (int i = 0; i < 48; ++i) { us[i].name = "vren_steam_stub"; us[i].fn = steam_vstub_0; }
        us[0].name  = "steam_ret1_0";      us[0].fn  = steam_ret1_0;
        us[1].name  = "steam_ret1_0";      us[1].fn  = steam_ret1_0;
        us[2].name  = "steam_user_get_id"; us[2].fn  = steam_get_id_sret;
        us[9].name  = "steam_ret0_3";      us[9].fn  = steam_ret0_3;
        us[10].name = "steam_ret0_9";      us[10].fn = steam_ret0_9;
        g_steam_user = hle_com_new(hle_com_vtable(us), 16);
    }
    {
        win32hle_shim *fs = (win32hle_shim *)calloc(81, sizeof(*fs));
        for (int i = 0; i < 80; ++i) { fs[i].name = "vren_steam_stub"; fs[i].fn = steam_vstub_0; }
        fs[0].name  = "steam_friends_get_name"; fs[0].fn  = steam_ret_str_name;
        fs[7].name  = "steam_friends_fname_2";  fs[7].fn  = steam_ret_str_name_2;
        fs[28].name = "steam_ret0_1";           fs[28].fn = steam_ret0_1;
        fs[29].name = "steam_ret0_3";           fs[29].fn = steam_ret0_3;
        fs[32].name = "steam_ret0_2";           fs[32].fn = steam_ret0_2;
        fs[37].name = "steam_ret0_3";           fs[37].fn = steam_ret0_3;
        fs[43].name = "steam_ret1_2";           fs[43].fn = steam_ret1_2;
        g_steam_friends = hle_com_new(hle_com_vtable(fs), 16);
    }
    {
        win32hle_shim *ut = (win32hle_shim *)calloc(49, sizeof(*ut));
        for (int i = 0; i < 48; ++i) { ut[i].name = "vren_steam_stub"; ut[i].fn = steam_vstub_0; }
        ut[3].name = "steam_utils_lang";      ut[3].fn = steam_ret_str_lang;
        ut[9].name = "steam_utils_get_appid"; ut[9].fn = steam_ret_appid;
        g_steam_utils = hle_com_new(hle_com_vtable(ut), 16);
    }
    {
        win32hle_shim *mm = (win32hle_shim *)calloc(49, sizeof(*mm));
        for (int i = 0; i < 48; ++i) { mm[i].name = "vren_steam_stub"; mm[i].fn = steam_vstub_0; }
        mm[5].name  = "steam_ret0_3"; mm[5].fn  = steam_ret0_3;
        mm[6].name  = "steam_ret0_4"; mm[6].fn  = steam_ret0_4;
        mm[7].name  = "steam_ret0_3"; mm[7].fn  = steam_ret0_3;
        mm[9].name  = "steam_ret0_1"; mm[9].fn  = steam_ret0_1;
        mm[12].name = "steam_ret0_2"; mm[12].fn = steam_ret0_2;
        mm[15].name = "steam_ret0_2"; mm[15].fn = steam_ret0_2;
        mm[17].name = "steam_ret0_2"; mm[17].fn = steam_ret0_2;
        mm[19].name = "steam_ret0_3"; mm[19].fn = steam_ret0_3;
        mm[20].name = "steam_ret0_4"; mm[20].fn = steam_ret0_4;
        mm[21].name = "steam_ret0_2"; mm[21].fn = steam_ret0_2;
        mm[24].name = "steam_ret0_5"; mm[24].fn = steam_ret0_5;
        mm[35].name = "steam_ret0_3"; mm[35].fn = steam_ret0_3;
        g_steam_matchmaking = hle_com_new(hle_com_vtable(mm), 16);
    }
    {
        win32hle_shim *ns = (win32hle_shim *)calloc(49, sizeof(*ns));
        for (int i = 0; i < 48; ++i) { ns[i].name = "vren_steam_stub"; ns[i].fn = steam_vstub_0; }
        ns[0].name = "steam_ret0_6"; ns[0].fn = steam_ret0_6;
        ns[1].name = "steam_ret0_2"; ns[1].fn = steam_ret0_2;
        ns[2].name = "steam_ret0_5"; ns[2].fn = steam_ret0_5;
        ns[3].name = "steam_ret0_2"; ns[3].fn = steam_ret0_2;
        ns[4].name = "steam_ret0_2"; ns[4].fn = steam_ret0_2;
        ns[5].name = "steam_ret0_3"; ns[5].fn = steam_ret0_3;
        ns[6].name = "steam_ret0_3"; ns[6].fn = steam_ret0_3;
        g_steam_networking = hle_com_new(hle_com_vtable(ns), 16);
    }
    g_steam_controller     = makeDummyIface(48, steam_vstub_0);
    g_steam_remote_storage = makeDummyIface(48, steam_vstub_0);
    {
        win32hle_shim *st = (win32hle_shim *)calloc(65, sizeof(*st));
        for (int i = 0; i < 64; ++i) { st[i].name = "vren_steam_stub"; st[i].fn = steam_vstub_0; }
        st[0].name  = "steam_ret1_0"; st[0].fn  = steam_ret1_0;
        st[6].name  = "steam_ret0_2"; st[6].fn  = steam_ret0_2;
        st[7].name  = "steam_ret1_1"; st[7].fn  = steam_ret1_1;
        st[8].name  = "steam_ret1_1"; st[8].fn  = steam_ret1_1;
        st[10].name = "steam_ret1_0"; st[10].fn = steam_ret1_0;
        st[25].name = "steam_ret0_2"; st[25].fn = steam_ret0_2;
        st[30].name = "steam_ret0_6"; st[30].fn = steam_ret0_6;
        g_steam_user_stats = hle_com_new(hle_com_vtable(st), 16);
    }
    {
        win32hle_shim *as = (win32hle_shim *)calloc(49, sizeof(*as));
        for (int i = 0; i < 48; ++i) { as[i].name = "vren_steam_stub"; as[i].fn = steam_vstub_0; }
        as[0].name = "steam_ret1_0";        as[0].fn = steam_ret1_0;
        as[4].name = "steam_apps_get_lang"; as[4].fn = steam_ret_str_lang;
        as[7].name = "steam_ret1_1";        as[7].fn = steam_ret1_1;
        g_steam_apps = hle_com_new(hle_com_vtable(as), 16);
    }
}

static uint32_t resolveSteamIface(const char *ver) {
    initSteamObjects();
    if (!ver) return g_steam_generic;
    if (strstr(ver, "SteamClient"))                                         return g_steam_client;
    if (strstr(ver, "SteamUserStats") || strstr(ver, "STEAMUSERSTATS"))     return g_steam_user_stats;
    if (strstr(ver, "SteamUser"))                                           return g_steam_user;
    if (strstr(ver, "SteamFriends"))                                        return g_steam_friends;
    if (strstr(ver, "SteamUtils"))                                          return g_steam_utils;
    if (strstr(ver, "SteamMatchMaking"))                                    return g_steam_matchmaking;
    if (strstr(ver, "SteamNetworking"))                                     return g_steam_networking;
    if (strstr(ver, "SteamController"))                                     return g_steam_controller;
    if (strstr(ver, "STEAMREMOTESTORAGE"))                                  return g_steam_remote_storage;
    if (strstr(ver, "STEAMAPPS"))                                           return g_steam_apps;
    return g_steam_generic;
}

static void s_SteamAPI_Init(void)                  { initSteamObjects(); RET(1, 0); }
static void s_SteamAPI_RestartAppIfNecessary(void) { RET(0, 0); }
static void s_SteamAPI_Shutdown(void)              { RET(0, 0); }
static void s_SteamAPI_RunCallbacks(void)          { RET(0, 0); }
static void s_SteamAPI_RegisterCallback(void)      { RET(0, 0); }
static void s_SteamAPI_UnregisterCallback(void)    { RET(0, 0); }
static void s_SteamAPI_RegisterCallResult(void)    { RET(0, 0); }
static void s_SteamAPI_UnregisterCallResult(void)  { RET(0, 0); }
static void s_SteamAPI_GetHSteamUser(void)         { initSteamObjects(); RET(1, 0); }
static void s_SteamAPI_GetHSteamPipe(void)         { initSteamObjects(); RET(1, 0); }

static void s_SteamInternal_CreateInterface(void) {
    RET(resolveSteamIface(ASTR(0)), 0);
}

static void s_SteamInternal_FindOrCreateUserInterface(void) {
    RET(resolveSteamIface(ASTR(1)), 0);
}

static void s_SteamInternal_ContextInit(void) {
    initSteamObjects();
    uint32_t data_va = A32(0);
    if (data_va) {
        if (MEM32(data_va + 4) == 0u) {
            MEM32(data_va + 4) = 1u;
            uint32_t cb_va = MEM32(data_va + 0);
            uint32_t ctx   = data_va + 8u;
            if (cb_va) {
                uint32_t args[1] = { ctx };
                hle_call_guest(cb_va, 1, args);
            } else {
                MEM32(ctx +  0) = g_steam_client;
                MEM32(ctx +  4) = g_steam_user;
                MEM32(ctx +  8) = g_steam_friends;
                MEM32(ctx + 12) = g_steam_utils;
                MEM32(ctx + 16) = g_steam_matchmaking;
                MEM32(ctx + 20) = g_steam_user_stats;
                MEM32(ctx + 24) = g_steam_apps;
            }
        }
        RET(data_va + 8u, 0);
    }
    RET(0, 0);
}

static void s_SteamClient(void)        { initSteamObjects(); RET(g_steam_client, 0); }
static void s_SteamUser(void)          { initSteamObjects(); RET(g_steam_user, 0); }
static void s_SteamFriends(void)       { initSteamObjects(); RET(g_steam_friends, 0); }
static void s_SteamUtils(void)         { initSteamObjects(); RET(g_steam_utils, 0); }
static void s_SteamApps(void)          { initSteamObjects(); RET(g_steam_apps, 0); }
static void s_SteamUserStats(void)     { initSteamObjects(); RET(g_steam_user_stats, 0); }
static void s_SteamRemoteStorage(void) { initSteamObjects(); RET(g_steam_remote_storage, 0); }
static void s_SteamMatchmaking(void)   { initSteamObjects(); RET(g_steam_matchmaking, 0); }
static void s_SteamNetworking(void)    { initSteamObjects(); RET(g_steam_networking, 0); }
static void s_SteamController(void)    { initSteamObjects(); RET(g_steam_controller, 0); }

const win32hle_shim vren_dx_steam_shims[] = {
    { "SteamAPI_Init",                           s_SteamAPI_Init },
    { "SteamAPI_RestartAppIfNecessary",          s_SteamAPI_RestartAppIfNecessary },
    { "SteamAPI_Shutdown",                       s_SteamAPI_Shutdown },
    { "SteamAPI_RunCallbacks",                   s_SteamAPI_RunCallbacks },
    { "SteamAPI_RegisterCallback",               s_SteamAPI_RegisterCallback },
    { "SteamAPI_UnregisterCallback",             s_SteamAPI_UnregisterCallback },
    { "SteamAPI_RegisterCallResult",             s_SteamAPI_RegisterCallResult },
    { "SteamAPI_UnregisterCallResult",           s_SteamAPI_UnregisterCallResult },
    { "SteamAPI_GetHSteamUser",                  s_SteamAPI_GetHSteamUser },
    { "SteamAPI_GetHSteamPipe",                  s_SteamAPI_GetHSteamPipe },
    { "SteamInternal_CreateInterface",           s_SteamInternal_CreateInterface },
    { "SteamInternal_FindOrCreateUserInterface", s_SteamInternal_FindOrCreateUserInterface },
    { "SteamInternal_ContextInit",               s_SteamInternal_ContextInit },
    { "SteamClient",                             s_SteamClient },
    { "SteamUser",                               s_SteamUser },
    { "SteamFriends",                            s_SteamFriends },
    { "SteamUtils",                              s_SteamUtils },
    { "SteamApps",                               s_SteamApps },
    { "SteamUserStats",                          s_SteamUserStats },
    { "SteamRemoteStorage",                      s_SteamRemoteStorage },
    { "SteamMatchmaking",                        s_SteamMatchmaking },
    { "SteamNetworking",                         s_SteamNetworking },
    { "SteamController",                         s_SteamController },
    { NULL, NULL }
};
