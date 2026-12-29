/* VitaRenderMedia: Fullscreen message/error screen using ScePvf over VitaRender,
 * with automatic fallback to SceMsgDialog when libshacccg.suprx is absent. */
#include "vren_screen.h"

#include <math.h>
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vitarender.h>
#include <vren_gl.h>
#include <psp2/ctrl.h>
#include <psp2/pvf.h>
#include <psp2/message_dialog.h>
#include <psp2/common_dialog.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>

#define VREN_SCR_W         960
#define VREN_SCR_H         544
#define VREN_SCR_CAP_PX    17.0f
#define VREN_SCR_TEXT_X    70.0f
#define VREN_SCR_TEXT_W    820.0f
#define VREN_SCR_MAX_LINES 18

/* ScePvf float parameters use ARM AAPCS-VFP even when built with vitasdk-softfp */
#ifndef __ARM_PCS_VFP
typedef ScePvfError (*VrenPvfEmFn)(ScePvfLibId, ScePvfFloat32) __attribute__((pcs("aapcs-vfp")));
typedef ScePvfError (*VrenPvfResFn)(ScePvfLibId, ScePvfFloat32, ScePvfFloat32) __attribute__((pcs("aapcs-vfp")));
typedef ScePvfError (*VrenPvfSizeFn)(ScePvfFontId, ScePvfFloat32, ScePvfFloat32) __attribute__((pcs("aapcs-vfp")));
#define VREN_PVF_SET_EM(lib, v)         ((VrenPvfEmFn)(void *)scePvfSetEM)((lib), (v))
#define VREN_PVF_SET_RES(lib, h, v)     ((VrenPvfResFn)(void *)scePvfSetResolution)((lib), (h), (v))
#define VREN_PVF_SET_SIZE(f, h, v)      ((VrenPvfSizeFn)(void *)scePvfSetCharSize)((f), (h), (v))
#else
#define VREN_PVF_SET_EM(lib, v)         scePvfSetEM((lib), (v))
#define VREN_PVF_SET_RES(lib, h, v)     scePvfSetResolution((lib), (h), (v))
#define VREN_PVF_SET_SIZE(f, h, v)      scePvfSetCharSize((f), (h), (v))
#endif

typedef struct VrenLineTex {
    GLuint tex;
    int    w;
    int    h;
} VrenLineTex;

static ScePvfLibId  g_pvf_lib;
static ScePvfFontId g_pvf_font;
static float        g_pvf_ascender;
static float        g_pvf_line;
static GLuint       g_scr_prog;
static GLuint       g_scr_white;

static void *pvfAlloc(void *u, unsigned int size) { (void)u; return memalign(4, (size + 3u) & ~3u); }
static void *pvfRealloc(void *u, void *p, unsigned int size) { (void)u; return realloc(p, size); }
static void  pvfFree(void *u, void *p) { (void)u; free(p); }

static int fileExists(const char *path) {
    SceIoStat st;
    return sceIoGetstat(path, &st) >= 0;
}

static bool pvfInit(void) {
    if (g_pvf_font) return true;
    ScePvfInitRec init = { NULL, 4, NULL, NULL, pvfAlloc, pvfRealloc, pvfFree };
    ScePvfError err = 0;
    g_pvf_lib = scePvfNewLib(&init, &err);
    if (err) return false;
    VREN_PVF_SET_EM(g_pvf_lib, 72.0f / (10.125f * 128.0f));
    VREN_PVF_SET_RES(g_pvf_lib, 128.0f, 128.0f);

    ScePvfFontStyleInfo style;
    memset(&style, 0, sizeof(style));
    style.languageCode = SCE_PVF_LANGUAGE_LATIN;
    style.familyCode   = SCE_PVF_DEFAULT_FAMILY_CODE;
    style.style        = SCE_PVF_DEFAULT_STYLE_CODE;
    ScePvfFontIndex idx = scePvfFindOptimumFont(g_pvf_lib, &style, &err);
    if (err) return false;
    g_pvf_font = scePvfOpen(g_pvf_lib, idx, 0, &err);
    if (err || !g_pvf_font) return false;

    /* Solve for char size matching VREN_SCR_CAP_PX height in two passes */
    float size = 10.125f;
    ScePvfCharInfo a, g;
    for (int pass = 0; pass < 2; ++pass) {
        VREN_PVF_SET_SIZE(g_pvf_font, size, size);
        if (scePvfGetCharInfo(g_pvf_font, 'A', &a) != 0) return false;
        float cap = a.glyphMetrics.horizontalBearingY64 / 64.0f;
        if (cap < 1.0f) return false;
        size *= VREN_SCR_CAP_PX / cap;
    }
    VREN_PVF_SET_SIZE(g_pvf_font, size, size);
    if (scePvfGetCharInfo(g_pvf_font, 'A', &a) != 0 ||
        scePvfGetCharInfo(g_pvf_font, 'g', &g) != 0) {
        return false;
    }
    g_pvf_ascender = a.glyphMetrics.horizontalBearingY64 / 64.0f + 3.0f;
    g_pvf_line     = g_pvf_ascender + (g.glyphMetrics.height64 - g.glyphMetrics.horizontalBearingY64) / 64.0f + 8.0f;
    return true;
}

static float measureText(const char *s, int n) {
    float pen = 0.0f;
    for (int i = 0; i < n && s[i]; ++i) {
        ScePvfCharInfo ci;
        if (scePvfGetCharInfo(g_pvf_font, (unsigned char)s[i], &ci) == 0) {
            pen += ci.glyphMetrics.horizontalAdvance64 / 64.0f;
        }
    }
    return pen;
}

static VrenLineTex buildLineTex(const char *s, int n) {
    VrenLineTex t;
    t.tex = 0u;
    t.w   = (int)ceilf(measureText(s, n)) + 4;
    t.h   = (int)ceilf(g_pvf_line);
    if (t.w <= 0 || t.h <= 0) return t;
    uint8_t *buf = (uint8_t *)calloc(1, (size_t)t.w * (size_t)t.h);
    if (!buf) return t;

    float x = 2.0f;
    for (int i = 0; i < n && s[i]; ++i) {
        ScePvfCharInfo ci;
        if (scePvfGetCharInfo(g_pvf_font, (unsigned char)s[i], &ci) != 0) continue;
        ScePvfUserImageBufferRec img;
        memset(&img, 0, sizeof(img));
        img.pixelFormat  = SCE_PVF_USERIMAGE_DIRECT8;
        img.xPos64       = (int)(x * 64.0f);
        img.yPos64       = (int)(g_pvf_ascender * 64.0f);
        img.rect.width   = t.w;
        img.rect.height  = t.h;
        img.bytesPerLine = t.w;
        img.buffer       = buf;
        scePvfGetCharGlyphImage(g_pvf_font, (unsigned char)s[i], &img);
        x += ci.glyphMetrics.horizontalAdvance64 / 64.0f;
    }

    glGenTextures(1, &t.tex);
    glBindTexture(GL_TEXTURE_2D, t.tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_ALPHA, t.w, t.h, 0, GL_ALPHA, GL_UNSIGNED_BYTE, buf);
    free(buf);
    return t;
}

static int layoutLines(const char *msg, VrenLineTex *out, int max_lines) {
    int n = 0;
    const char *p = msg ? msg : "";
    while (*p && n < max_lines) {
        const char *end = strchr(p, '\n');
        if (!end) end = p + strlen(p);
        if (end == p) {
            out[n++] = (VrenLineTex){ 0u, 0, 0 };
        }
        while (p < end && n < max_lines) {
            const char *fit = NULL;
            for (const char *w = p; w <= end; ++w) {
                if (w != end && *w != ' ') continue;
                if (fit && measureText(p, (int)(w - p)) > VREN_SCR_TEXT_W) break;
                fit = w;
            }
            if (!fit || fit == p) fit = end;
            out[n++] = buildLineTex(p, (int)(fit - p));
            p = fit;
            while (p < end && *p == ' ') ++p;
        }
        p = *end ? end + 1 : end;
    }
    return n;
}

static bool shaderInit(void) {
    if (g_scr_prog) return true;
    static const char *vs_src =
        "void main(\n"
        "  float2 aPos,\n"
        "  half4  aCol,\n"
        "  float2 aUv,\n"
        "  float4 out vPos : POSITION,\n"
        "  half4  out vCol : COLOR0,\n"
        "  float2 out vUv  : TEXCOORD0)\n"
        "{\n"
        "  vPos = float4(aPos.x * (2.0 / 960.0) - 1.0, 1.0 - aPos.y * (2.0 / 544.0), 0.0, 1.0);\n"
        "  vCol = aCol;\n"
        "  vUv  = aUv;\n"
        "}\n";
    /* Sample alpha channel only so both U8_R000 (ES 2.0) and U8_R111 (ES 1.1) render identically */
    static const char *fs_src =
        "half4 main(\n"
        "  half4  vCol : COLOR0,\n"
        "  float2 vUv  : TEXCOORD0,\n"
        "  uniform sampler2D uTex) : COLOR\n"
        "{\n"
        "  half a = (half)tex2D(uTex, vUv).a;\n"
        "  return half4(vCol.rgb, vCol.a * a);\n"
        "}\n";

    GLuint vs = glCreateShader(GL_VERTEX_SHADER);
    GLuint fs = glCreateShader(GL_FRAGMENT_SHADER);
    if (!vs || !fs) return false;
    GLint ok = 0;
    glShaderSource(vs, 1, &vs_src, NULL);
    glCompileShader(vs);
    glGetShaderiv(vs, GL_COMPILE_STATUS, &ok);
    if (!ok) { glDeleteShader(vs); glDeleteShader(fs); return false; }

    glShaderSource(fs, 1, &fs_src, NULL);
    glCompileShader(fs);
    glGetShaderiv(fs, GL_COMPILE_STATUS, &ok);
    if (!ok) { glDeleteShader(vs); glDeleteShader(fs); return false; }

    GLuint p = glCreateProgram();
    glAttachShader(p, vs);
    glAttachShader(p, fs);
    glBindAttribLocation(p, 0, "aPos");
    glBindAttribLocation(p, 1, "aCol");
    glBindAttribLocation(p, 2, "aUv");
    glLinkProgram(p);
    glDeleteShader(vs);
    glDeleteShader(fs);
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) { glDeleteProgram(p); return false; }

    GLint u_tex = glGetUniformLocation(p, "uTex");
    glUseProgram(p);
    if (u_tex >= 0) glUniform1i(u_tex, 0);
    glUseProgram(0);

    static const uint8_t white[4] = { 255, 255, 255, 255 };
    glGenTextures(1, &g_scr_white);
    glBindTexture(GL_TEXTURE_2D, g_scr_white);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, white);
    g_scr_prog = p;
    return true;
}

static void drawQuad(float x, float y, float w, float h, bool textured, uint32_t rgba) {
    const float v[8] = { x, y, x + w, y, x, y + h, x + w, y + h };
    static const float uv[8] = { 0, 0, 1, 0, 0, 1, 1, 1 };
    uint8_t c[16];
    for (int i = 0; i < 4; ++i) {
        c[i * 4 + 0] = (uint8_t)(rgba >> 24);
        c[i * 4 + 1] = (uint8_t)(rgba >> 16);
        c[i * 4 + 2] = (uint8_t)(rgba >> 8);
        c[i * 4 + 3] = (uint8_t)rgba;
    }
    if (!textured) glBindTexture(GL_TEXTURE_2D, g_scr_white);
    glUseProgram(g_scr_prog);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, v);
    glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, 0, c);
    glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, 0, uv);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

static void showSystemDialog(const char *text) {
    SceMsgDialogUserMessageParam user;
    memset(&user, 0, sizeof(user));
    user.buttonType = SCE_MSG_DIALOG_BUTTON_TYPE_OK;
    user.msg        = (SceChar8 *)text;
    SceMsgDialogParam param;
    sceMsgDialogParamInit(&param);
    param.mode         = SCE_MSG_DIALOG_MODE_USER_MSG;
    param.userMsgParam = &user;
    if (sceMsgDialogInit(&param) >= 0) {
        while (sceMsgDialogGetStatus() != SCE_COMMON_DIALOG_STATUS_FINISHED) {
            glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
            glClear(GL_COLOR_BUFFER_BIT);
            vrenSwapBuffersEx(true, true);
        }
        sceMsgDialogTerm();
    }
}

void vrenScreenShowMessage(const char *title, const char *message,
                           const char *footer, uint32_t accent_rgb)
{
    if (!title || !title[0])   title   = "Notice";
    if (!message)              message = "";
    if (!footer || !footer[0]) footer  = "Press any button to continue.";
    if (!accent_rgb)           accent_rgb = 0x1E90FFu;

    if (!vrenIsInitialized()) {
        VrenConfig cfg;
        vrenDefaultConfig(&cfg);
        cfg.width                  = VREN_SCR_W;
        cfg.height                 = VREN_SCR_H;
        cfg.display_buffers        = 3u;
        cfg.msaa                   = VREN_MSAA_NONE;
        cfg.wait_vblank            = true;
        cfg.ram_reserve_bytes      = 16u << 20;
        cfg.scratch_size_per_frame = 1u << 20;
        cfg.show_splash            = false;
        cfg.enable_overlay         = false;
        cfg.log_path               = "";
        vrenInit(&cfg);
    }

    char fallback[1200];
    snprintf(fallback, sizeof(fallback), "%s\n\n%s", title, message);

    if (!vrenIsShaderCompilerReady() &&
        !fileExists("ur0:data/libshacccg.suprx") &&
        !fileExists("ur0:data/external/libshacccg.suprx")) {
        showSystemDialog(fallback);
        return;
    }
    if (!pvfInit() || !shaderInit()) {
        showSystemDialog(fallback);
        return;
    }

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    glActiveTexture(GL_TEXTURE0);
    glViewport(0, 0, VREN_SCR_W, VREN_SCR_H);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_SCISSOR_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    for (GLuint i = 3; i < 8; ++i) glDisableVertexAttribArray(i);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glEnableVertexAttribArray(2);

    VrenLineTex title_tex[1] = { { 0u, 0, 0 } };
    VrenLineTex body_tex[VREN_SCR_MAX_LINES];
    VrenLineTex foot_tex[1]  = { { 0u, 0, 0 } };
    memset(body_tex, 0, sizeof(body_tex));

    layoutLines(title, title_tex, 1);
    int n = layoutLines(message, body_tex, VREN_SCR_MAX_LINES);
    layoutLines(footer, foot_tex, 1);

    uint32_t bar_rgba   = ((accent_rgb & 0xFFFFFFu) << 8) | 0xFFu;
    uint32_t title_rgba = ((((accent_rgb >> 16) & 0xFFu) + 255u) / 2u << 24)
                        | ((((accent_rgb >>  8) & 0xFFu) + 255u) / 2u << 16)
                        | ((((accent_rgb >>  0) & 0xFFu) + 255u) / 2u <<  8)
                        | 0xFFu;

    sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG_WIDE);
    int armed = 0;
    for (;;) {
        SceCtrlData c;
        memset(&c, 0, sizeof(c));
        sceCtrlPeekBufferPositive(0, &c, 1);
        if (!c.buttons) armed = 1;
        else if (armed) break;

        drawQuad(0.0f, 0.0f, (float)VREN_SCR_W, (float)VREN_SCR_H, false, 0x000000FFu);
        drawQuad(40.0f, 30.0f, (float)(VREN_SCR_W - 80), (float)(VREN_SCR_H - 60), false, 0x081020FFu);
        drawQuad(40.0f, 30.0f, (float)(VREN_SCR_W - 80), 2.0f, false, bar_rgba);
        drawQuad(40.0f, (float)(VREN_SCR_H - 32), (float)(VREN_SCR_W - 80), 2.0f, false, bar_rgba);

        float y = 50.0f;
        if (title_tex[0].tex) {
            glBindTexture(GL_TEXTURE_2D, title_tex[0].tex);
            drawQuad(VREN_SCR_TEXT_X - 2.0f, y, (float)title_tex[0].w, (float)title_tex[0].h, true, title_rgba);
        }
        y += g_pvf_line * 1.6f;
        for (int i = 0; i < n; ++i, y += g_pvf_line) {
            if (!body_tex[i].tex) continue;
            glBindTexture(GL_TEXTURE_2D, body_tex[i].tex);
            drawQuad(VREN_SCR_TEXT_X - 2.0f, y, (float)body_tex[i].w, (float)body_tex[i].h, true, 0xFFFFFFFFu);
        }
        if (foot_tex[0].tex) {
            glBindTexture(GL_TEXTURE_2D, foot_tex[0].tex);
            drawQuad(VREN_SCR_TEXT_X - 2.0f, (float)VREN_SCR_H - 40.0f - g_pvf_line,
                     (float)foot_tex[0].w, (float)foot_tex[0].h, true, 0x999999FFu);
        }
        vrenSwapBuffers(true);
    }

    if (title_tex[0].tex) glDeleteTextures(1, &title_tex[0].tex);
    for (int i = 0; i < n; ++i) {
        if (body_tex[i].tex) glDeleteTextures(1, &body_tex[i].tex);
    }
    if (foot_tex[0].tex) glDeleteTextures(1, &foot_tex[0].tex);
}

void vrenScreenFatal(const char *title, const char *message) {
    static int g_busy;
    if (g_busy++) {
        sceKernelExitProcess(0);
        for (;;) sceKernelDelayThread(1000000);
    }
    vrenScreenShowMessage(title, message, "Press any button to quit.", 0x1E90FFu);
    sceKernelExitProcess(0);
    for (;;) sceKernelDelayThread(1000000);
}
