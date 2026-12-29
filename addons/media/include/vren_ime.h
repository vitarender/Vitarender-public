/* VitaRenderMedia: Native PS Vita on-screen keyboard helper (SceImeDialog). */
#ifndef VREN_IME_H
#define VREN_IME_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Open the native PS Vita system keyboard (UTF-8 title & initial text).
 * Automatically enables common-dialog presentation during vrenSwapBuffers().
 * Returns false if already open or if sceImeDialogInit fails. */
bool vrenImeOpen(const char *title_utf8, const char *initial_utf8, uint32_t max_chars);

/* Poll keyboard status:
 *   0 = dialog still open (keep calling vrenSwapBuffers each frame)
 *   1 = user confirmed input (UTF-8 result written to out_utf8)
 *  -1 = canceled, aborted, or not active */
int vrenImePoll(char *out_utf8, size_t out_cap);

bool vrenImeIsActive(void);
void vrenImeClose(void);

#ifdef __cplusplus
}
#endif

#endif /* VREN_IME_H */
