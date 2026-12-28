/* VitaRenderMedia: Fullscreen message/error screen via ScePvf (with SceMsgDialog fallback). */
#ifndef VREN_SCREEN_H
#define VREN_SCREEN_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Display a fullscreen message screen until the user presses any button, then return.
 * Uses ScePvf over VitaRender (initializing a minimal VitaRender context if needed);
 * falls back to SceMsgDialog if libshacccg.suprx or ScePvf is unavailable.
 * - title:      header text (NULL -> "Notice")
 * - message:    body text (supports newlines and automatic word wrapping)
 * - footer:     bottom prompt (NULL -> "Press any button to continue.")
 * - accent_rgb: 0xRRGGBB accent color (0 -> default Vita Blue 0x1E90FF) */
void vrenScreenShowMessage(const char *title, const char *message,
                           const char *footer, uint32_t accent_rgb);

/* Show a fatal error screen until a button is pressed, then exit the process cleanly. */
void vrenScreenFatal(const char *title, const char *message) __attribute__((noreturn));

#ifdef __cplusplus
}
#endif

#endif /* VREN_SCREEN_H */
