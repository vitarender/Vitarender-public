/* VitaRenderDX: Dynamic GDI32 font rasterization via PS Vita ScePvf. */
#ifndef VREN_DX_GDI_FONT_H
#define VREN_DX_GDI_FONT_H

#include "win32hle.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Register before win32hle_gdidc so font handles are tracked while non-font
 * SelectObject / DeleteObject calls forward cleanly to win32hle_gdidc. */
extern const win32hle_shim vren_dx_gdi_font_shims[];

/* Optional persistent glyph bitmap cache (speeds up repeated GDI font boots). */
void vrenDxGdiFontSetCachePath(const char *path);
void vrenDxGdiFontSaveCache(void);

#ifdef __cplusplus
}
#endif

#endif /* VREN_DX_GDI_FONT_H */
