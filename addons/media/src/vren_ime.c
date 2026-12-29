/* VitaRenderMedia: Native PS Vita on-screen keyboard helper (SceImeDialog). */
#include "vren_ime.h"

#include <string.h>
#include <vitarender.h>
#include <psp2/ime_dialog.h>
#include <psp2/common_dialog.h>

static bool        g_ime_active;
static SceWChar16  g_ime_title[SCE_IME_DIALOG_MAX_TITLE_LENGTH + 1];
static SceWChar16  g_ime_init[SCE_IME_DIALOG_MAX_TEXT_LENGTH + 1];
static SceWChar16  g_ime_buf[SCE_IME_DIALOG_MAX_TEXT_LENGTH + 1];

static void utf8ToUtf16(const char *src, SceWChar16 *dst, size_t max_chars) {
    if (!dst || max_chars == 0u) return;
    size_t out = 0u;
    if (src) {
        const uint8_t *p = (const uint8_t *)src;
        while (*p && out + 1u < max_chars) {
            uint32_t cp = 0u;
            if (*p < 0x80u) {
                cp = *p++;
            } else if ((*p & 0xE0u) == 0xC0u && p[1]) {
                cp = ((uint32_t)(p[0] & 0x1Fu) << 6) | (uint32_t)(p[1] & 0x3Fu);
                p += 2;
            } else if ((*p & 0xF0u) == 0xE0u && p[1] && p[2]) {
                cp = ((uint32_t)(p[0] & 0x0Fu) << 12)
                   | ((uint32_t)(p[1] & 0x3Fu) << 6)
                   | (uint32_t)(p[2] & 0x3Fu);
                p += 3;
            } else if ((*p & 0xF8u) == 0xF0u && p[1] && p[2] && p[3]) {
                cp = ((uint32_t)(p[0] & 0x07u) << 18)
                   | ((uint32_t)(p[1] & 0x3Fu) << 12)
                   | ((uint32_t)(p[2] & 0x3Fu) << 6)
                   | (uint32_t)(p[3] & 0x3Fu);
                p += 4;
                if (cp >= 0x10000u && out + 2u < max_chars) {
                    cp -= 0x10000u;
                    dst[out++] = (SceWChar16)(0xD800u | (cp >> 10));
                    dst[out++] = (SceWChar16)(0xDC00u | (cp & 0x3FFu));
                    continue;
                }
                cp = '?';
            } else {
                cp = '?';
                ++p;
            }
            dst[out++] = (SceWChar16)(cp & 0xFFFFu);
        }
    }
    dst[out] = 0u;
}

static void utf16ToUtf8(const SceWChar16 *src, char *dst, size_t cap) {
    if (!dst || cap == 0u) return;
    size_t out = 0u;
    if (src) {
        for (size_t i = 0u; src[i] != 0u; ++i) {
            uint32_t cp = src[i];
            if (cp >= 0xD800u && cp <= 0xDBFFu &&
                src[i + 1u] >= 0xDC00u && src[i + 1u] <= 0xDFFFu) {
                cp = 0x10000u + (((cp - 0xD800u) << 10) | ((uint32_t)src[i + 1u] - 0xDC00u));
                ++i;
            }
            if (cp < 0x80u) {
                if (out + 1u >= cap) break;
                dst[out++] = (char)cp;
            } else if (cp < 0x800u) {
                if (out + 2u >= cap) break;
                dst[out++] = (char)(0xC0u | (cp >> 6));
                dst[out++] = (char)(0x80u | (cp & 0x3Fu));
            } else if (cp < 0x10000u) {
                if (out + 3u >= cap) break;
                dst[out++] = (char)(0xE0u | (cp >> 12));
                dst[out++] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
                dst[out++] = (char)(0x80u | (cp & 0x3Fu));
            } else {
                if (out + 4u >= cap) break;
                dst[out++] = (char)(0xF0u | (cp >> 18));
                dst[out++] = (char)(0x80u | ((cp >> 12) & 0x3Fu));
                dst[out++] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
                dst[out++] = (char)(0x80u | (cp & 0x3Fu));
            }
        }
    }
    dst[out] = '\0';
}

bool vrenImeOpen(const char *title_utf8, const char *initial_utf8, uint32_t max_chars) {
    if (g_ime_active) return false;
    if (max_chars == 0u || max_chars > SCE_IME_DIALOG_MAX_TEXT_LENGTH) {
        max_chars = 64u;
    }

    memset(g_ime_title, 0, sizeof(g_ime_title));
    memset(g_ime_init,  0, sizeof(g_ime_init));
    memset(g_ime_buf,   0, sizeof(g_ime_buf));
    utf8ToUtf16(title_utf8 ? title_utf8 : "", g_ime_title, SCE_IME_DIALOG_MAX_TITLE_LENGTH + 1u);
    utf8ToUtf16(initial_utf8 ? initial_utf8 : "", g_ime_init, max_chars + 1u);

    SceImeDialogParam param;
    sceImeDialogParamInit(&param);
    param.supportedLanguages = 0u;
    param.languagesForced    = SCE_FALSE;
    param.type               = SCE_IME_TYPE_DEFAULT;
    param.option             = 0u;
    param.dialogMode         = SCE_IME_DIALOG_DIALOG_MODE_WITH_CANCEL;
    param.textBoxMode        = SCE_IME_DIALOG_TEXTBOX_MODE_WITH_CLEAR;
    param.title              = g_ime_title;
    param.maxTextLength      = max_chars;
    param.initialText        = g_ime_init;
    param.inputTextBuffer    = g_ime_buf;

    if (sceImeDialogInit(&param) < 0) {
        return false;
    }
    g_ime_active = true;
    vrenSetCommonDialogActive(true);
    return true;
}

int vrenImePoll(char *out_utf8, size_t out_cap) {
    if (!g_ime_active) return -1;

    SceCommonDialogStatus st = sceImeDialogGetStatus();
    if (st == SCE_COMMON_DIALOG_STATUS_RUNNING) {
        return 0;
    }

    int rc = -1;
    if (st == SCE_COMMON_DIALOG_STATUS_FINISHED) {
        SceImeDialogResult res;
        memset(&res, 0, sizeof(res));
        sceImeDialogGetResult(&res);
        if (res.result == SCE_COMMON_DIALOG_RESULT_OK) {
            if (out_utf8 && out_cap > 0u) {
                utf16ToUtf8(g_ime_buf, out_utf8, out_cap);
            }
            rc = 1;
        }
    }

    sceImeDialogTerm();
    g_ime_active = false;
    vrenSetCommonDialogActive(false);
    return rc;
}

bool vrenImeIsActive(void) {
    return g_ime_active;
}

void vrenImeClose(void) {
    if (!g_ime_active) return;
    sceImeDialogAbort();
    sceImeDialogTerm();
    g_ime_active = false;
    vrenSetCommonDialogActive(false);
}
