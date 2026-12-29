/* VitaRenderDX: Configurable offline steam_api.dll HLE stubs for PS Vita. */
#ifndef VREN_DX_STEAM_H
#define VREN_DX_STEAM_H

#include <stdint.h>
#include "win32hle.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct VrenDxSteamConfig {
    uint32_t    app_id;            /* Steam AppID returned by ISteamUtils::GetAppID */
    uint64_t    steam_id;          /* Optional CSteamID (0 = default offline ID) */
    const char *persona_name;      /* Persona name (NULL = "VitaPlayer") */
    const char *language_override; /* Optional language (NULL = auto from PS Vita OS) */
} VrenDxSteamConfig;

void vrenDxSteamDefaultConfig(VrenDxSteamConfig *cfg);
void vrenDxSteamConfigure(const VrenDxSteamConfig *cfg);

extern const win32hle_shim vren_dx_steam_shims[];

#ifdef __cplusplus
}
#endif

#endif /* VREN_DX_STEAM_H */
