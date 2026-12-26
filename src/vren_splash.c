#include "vren_internal.h"
#include "vren_splash_logo.h"
#include "vren_splash_audio.h"

#include <psp2/audioout.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <malloc.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

/*
 * VitaRender Built-in 3.0-Second Minimalist 2D Engine Card
 *
 * Clean, flat OLED studio card at locked 60 FPS:
 *   - Pure dark studio canvas with a subtle themed ambient vignette and
 *     an expanding 1px accent hairline.
 *   - Centered 2x-supersampled Inter.ttf "VitaRender" wordmark ("Vita" in the
 *     active UI theme color, "Render" in pure white) with a single subtle
 *     diagonal specular sheen sweep.
 *
 * Releases 100% of GPU resources and restores clean GL state before returning.
 */

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define SPLASH_DURATION_US 3000000ULL

static float spClamp01(float x) {
    return (x < 0.0f) ? 0.0f : ((x > 1.0f) ? 1.0f : x);
}

static float spEaseOutCubic(float t) {
    float u = 1.0f - spClamp01(t);
    return 1.0f - u * u * u;
}

static float spEaseOutExpo(float t) {
    float x = spClamp01(t);
    return (x >= 1.0f) ? 1.0f : (1.0f - powf(2.0f, -10.0f * x));
}

/* ============================================================================
 * SGX543 half4 (fp16) Minimalist 2D Engine Card Shaders
 * ============================================================================ */

static const char k_sp_bg_vs[] =
    "void main(float2 a_pos : POSITION, float4 out v_pos : POSITION, half2 out v_uv : TEXCOORD0) {\n"
    "    v_pos = float4(a_pos, 0.0f, 1.0f);\n"
    "    v_uv  = (half2)(a_pos * 0.5f + 0.5f);\n"
    "}\n";

static const char k_sp_bg_fs[] =
    "uniform half4 u_accent;\n"
    "uniform half2 u_line;\n"
    "half4 main(half2 v_uv : TEXCOORD0) : COLOR {\n"
    "    half2 d = (v_uv - half2(0.50h, 0.50h)) * half2(1.55h, 1.15h);\n"
    "    half vig = exp(-dot(d, d) * 3.0h);\n"
    "    half3 base = half3(0.005h, 0.006h, 0.010h)\n"
    "               + half3(0.014h, 0.018h, 0.028h) * vig\n"
    "               + u_accent.rgb * (vig * vig * 0.055h);\n"
    "    half dy = abs(v_uv.y - 0.395h);\n"
    "    half dx = abs(v_uv.x - 0.50h);\n"
    "    half hw = max(u_line.x, 0.001h);\n"
    "    half span = saturate(1.0h - max(dx - hw * 0.72h, 0.0h) / (hw * 0.30h + 0.001h));\n"
    "    half line_core = exp(-dy * 520.0h) * span;\n"
    "    half line_halo = exp(-dy * 64.0h) * span * 0.09h;\n"
    "    half3 line_c = lerp(u_accent.rgb, half3(1.0h, 1.0h, 1.0h), 0.30h);\n"
    "    half3 col = (base + line_c * (line_core * 0.72h + line_halo) * u_line.y) * u_accent.a;\n"
    "    return half4(col, 1.0h);\n"
    "}\n";

static const char k_sp_word_vs[] =
    "uniform float4 u_rect;\n"
    "void main(\n"
    "    float2 a_pos : POSITION,\n"
    "    float2 a_uv  : TEXCOORD0,\n"
    "    float4 out v_pos : POSITION,\n"
    "    half2  out v_uv  : TEXCOORD0)\n"
    "{\n"
    "    float2 p = u_rect.xy + a_pos * u_rect.zw;\n"
    "    v_pos = float4(p, 0.0f, 1.0f);\n"
    "    v_uv  = (half2)a_uv;\n"
    "}\n";

static const char k_sp_word_fs[] =
    "uniform sampler2D u_tex;\n"
    "uniform half4 u_accent;\n"
    "uniform half  u_split_u;\n"
    "uniform half2 u_sheen;\n"
    "half4 main(half2 v_uv : TEXCOORD0) : COLOR {\n"
    "    half a = (half)tex2D(u_tex, float2(v_uv)).a;\n"
    "    half is_render = smoothstep(u_split_u - 0.004h, u_split_u + 0.004h, v_uv.x);\n"
    "    half3 vita_c = lerp(u_accent.rgb, half3(1.0h, 1.0h, 1.0h), 0.06h);\n"
    "    half3 col = lerp(vita_c, half3(0.97h, 0.98h, 1.00h), is_render);\n"
    "    half diag = (v_uv.x * 1.15h - v_uv.y * 0.25h) - u_sheen.x;\n"
    "    half sweep = exp(-diag * diag * 44.0h) * u_sheen.y;\n"
    "    col += half3(1.0h, 1.0h, 1.0h) * (sweep * 0.36h);\n"
    "    return half4(col, a * u_accent.a);\n"
    "}\n";

/* ============================================================================
 * Shader & Texture Helpers
 * ============================================================================ */

typedef struct {
    GLuint prog, vs, fs;
} SpProg;

static SpProg spCompileProg(const char *vs_src, const char *fs_src,
                            const char *a0, const char *a1)
{
    SpProg out = { 0, 0, 0 };
    GLuint vs = glCreateShader(GL_VERTEX_SHADER);
    GLuint fs = glCreateShader(GL_FRAGMENT_SHADER);
    glShaderSource(vs, 1, &vs_src, NULL);
    glShaderSource(fs, 1, &fs_src, NULL);
    glCompileShader(vs);
    glCompileShader(fs);

    GLint ok_v = 0, ok_f = 0;
    glGetShaderiv(vs, GL_COMPILE_STATUS, &ok_v);
    glGetShaderiv(fs, GL_COMPILE_STATUS, &ok_f);
    if (!ok_v || !ok_f) {
        glDeleteShader(vs);
        glDeleteShader(fs);
        return out;
    }

    GLuint prog = glCreateProgram();
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    if (a0) glBindAttribLocation(prog, 0, a0);
    if (a1) glBindAttribLocation(prog, 1, a1);
    glLinkProgram(prog);

    out.prog = prog;
    out.vs   = vs;
    out.fs   = fs;
    return out;
}

static void spDestroyProg(SpProg *p) {
    if (p->prog) { glDeleteProgram(p->prog); p->prog = 0; }
    if (p->vs)   { glDeleteShader(p->vs);    p->vs   = 0; }
    if (p->fs)   { glDeleteShader(p->fs);    p->fs   = 0; }
}

static GLuint spCreateWordmarkTex(void) {
    const uint32_t npix = VREN_SPLASH_LOGO_W * VREN_SPLASH_LOGO_H;
    uint8_t *alpha_px = (uint8_t *)malloc(npix);
    if (!alpha_px) return 0;

    for (uint32_t i = 0; i < npix; i += 2u) {
        uint8_t b = k_vren_splash_logo_nibble[i >> 1];
        alpha_px[i + 0u] = (uint8_t)((b & 0x0Fu) * 17u);
        alpha_px[i + 1u] = (uint8_t)((b >> 4)    * 17u);
    }

    GLuint tex = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_ALPHA,
                 (GLsizei)VREN_SPLASH_LOGO_W, (GLsizei)VREN_SPLASH_LOGO_H,
                 0, GL_ALPHA, GL_UNSIGNED_BYTE, alpha_px);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glBindTexture(GL_TEXTURE_2D, 0);
    free(alpha_px);
    return tex;
}

/* ============================================================================
 * Embedded QOA (Quite OK Audio) 3.0s Stereo 48 kHz Boot Sound Decoder
 * ============================================================================ */

#define SP_AUD_RATE   VREN_SPLASH_AUD_RATE
#define SP_AUD_CHUNK  1024u /* Hardware-verified BGM/MAIN grain (21.3 ms/chunk) */
#define SP_AUD_FRAMES VREN_SPLASH_AUD_FRAMES

typedef struct {
    volatile int go;
    volatile int stop;
} SpAudioState;

static inline uint32_t spReadBE32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  |  (uint32_t)p[3];
}

static inline uint64_t spReadBE64(const uint8_t *p) {
    return ((uint64_t)spReadBE32(p) << 32) | (uint64_t)spReadBE32(p + 4);
}

static inline int16_t spReadBE16S(const uint8_t *p) {
    return (int16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static uint32_t spDecodeQoa(const uint8_t *src, uint32_t src_len,
                            int16_t *dst, uint32_t max_frames)
{
    static const int16_t k_dequant[16][8] = {
        {    1,    -1,    3,    -3,    5,    -5,     7,     -7 },
        {    5,    -5,   18,   -18,   32,   -32,    49,    -49 },
        {   16,   -16,   53,   -53,   95,   -95,   147,   -147 },
        {   34,   -34,  113,  -113,  203,  -203,   315,   -315 },
        {   63,   -63,  210,  -210,  378,  -378,   588,   -588 },
        {  104,  -104,  345,  -345,  621,  -621,   966,   -966 },
        {  158,  -158,  528,  -528,  950,  -950,  1477,  -1477 },
        {  228,  -228,  760,  -760, 1368, -1368,  2128,  -2128 },
        {  316,  -316, 1053, -1053, 1895, -1895,  2947,  -2947 },
        {  422,  -422, 1405, -1405, 2529, -2529,  3934,  -3934 },
        {  548,  -548, 1828, -1828, 3290, -3290,  5117,  -5117 },
        {  696,  -696, 2320, -2320, 4176, -4176,  6496,  -6496 },
        {  868,  -868, 2893, -2893, 5207, -5207,  8099,  -8099 },
        { 1064, -1064, 3548, -3548, 6386, -6386,  9933,  -9933 },
        { 1286, -1286, 4288, -4288, 7718, -7718, 12005, -12005 },
        { 1536, -1536, 5120, -5120, 9216, -9216, 14336, -14336 }
    };

    if (src_len < 8u || src[0] != 'q' || src[1] != 'o' || src[2] != 'a' || src[3] != 'f') {
        return 0u;
    }

    uint32_t pos = 8u;
    uint32_t out_frames = 0u;

    while (pos + 8u <= src_len && out_frames < max_frames) {
        uint64_t hdr = spReadBE64(src + pos);
        pos += 8u;

        uint32_t ch   = (uint32_t)((hdr >> 56) & 0xFFu);
        uint32_t flen = (uint32_t)((hdr >> 16) & 0xFFFFu);
        if (ch != 2u || flen == 0u) break;
        if (pos + ch * 16u > src_len) break;

        int32_t h[2][4], w[2][4];
        for (uint32_t c = 0; c < 2u; ++c) {
            for (int k = 0; k < 4; ++k) { h[c][k] = spReadBE16S(src + pos); pos += 2u; }
            for (int k = 0; k < 4; ++k) { w[c][k] = spReadBE16S(src + pos); pos += 2u; }
        }

        for (uint32_t s_off = 0; s_off < flen; s_off += 20u) {
            uint32_t slen = flen - s_off;
            if (slen > 20u) slen = 20u;
            if (pos + 16u > src_len) return out_frames;

            for (uint32_t c = 0; c < 2u; ++c) {
                uint64_t sl = spReadBE64(src + pos);
                pos += 8u;
                uint32_t sf = (uint32_t)((sl >> 60) & 0xFu);
                const int16_t *dq_row = k_dequant[sf];
                int32_t h0 = h[c][0], h1 = h[c][1], h2 = h[c][2], h3 = h[c][3];
                int32_t w0 = w[c][0], w1 = w[c][1], w2 = w[c][2], w3 = w[c][3];

                for (uint32_t i = 0; i < slen; ++i) {
                    int32_t pred = (h0 * w0 + h1 * w1 + h2 * w2 + h3 * w3) >> 13;
                    uint32_t q   = (uint32_t)((sl >> (57u - i * 3u)) & 7u);
                    int32_t dq   = dq_row[q];
                    int32_t rec  = pred + dq;
                    if (rec < -32768) rec = -32768;
                    else if (rec > 32767) rec = 32767;

                    uint32_t dst_f = out_frames + s_off + i;
                    if (dst_f < max_frames) dst[dst_f * 2u + c] = (int16_t)rec;

                    int32_t delta = dq >> 4;
                    w0 += (h0 < 0) ? -delta : delta;
                    w1 += (h1 < 0) ? -delta : delta;
                    w2 += (h2 < 0) ? -delta : delta;
                    w3 += (h3 < 0) ? -delta : delta;
                    h0 = h1; h1 = h2; h2 = h3; h3 = rec;
                }
                h[c][0] = h0; h[c][1] = h1; h[c][2] = h2; h[c][3] = h3;
                w[c][0] = w0; w[c][1] = w1; w[c][2] = w2; w[c][3] = w3;
            }
        }
        out_frames += flen;
    }
    return (out_frames > max_frames) ? max_frames : out_frames;
}

static int spBootAudioThread(SceSize args, void *argp) {
    (void)args;
    SpAudioState *st = *(SpAudioState **)argp;

    /* Decode entire embedded QOA clip into a 64-byte-aligned buffer on Core 1 (~1 ms)
     * with one trailing silent chunk for click-free DMA drain. */
    const uint32_t padded_frames = VREN_ALIGN_UP(SP_AUD_FRAMES, SP_AUD_CHUNK);
    const uint32_t total_frames  = padded_frames + SP_AUD_CHUNK;
    const size_t   pcm_bytes     = (size_t)total_frames * 2u * sizeof(int16_t);
    int16_t *pcm = (int16_t *)memalign(64, pcm_bytes);
    if (!pcm) return 0;
    memset(pcm, 0, pcm_bytes);

    uint32_t nframes = spDecodeQoa(k_vren_splash_audio_qoa, VREN_SPLASH_AUD_QOA_SIZE,
                                   pcm, SP_AUD_FRAMES);
    if (nframes == 0u) {
        free(pcm);
        return 0;
    }

    /* Open port before Frame 0 release; prefer dedicated BGM streaming port (1024, ALC off)
     * with automatic fallback to MAIN(1024) -> MAIN(512) so port open never fails. */
    uint32_t chunk = SP_AUD_CHUNK;
    int port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_BGM, (int)chunk,
                                   (int)SP_AUD_RATE, SCE_AUDIO_OUT_MODE_STEREO);
    if (port >= 0) {
        sceAudioOutSetAlcMode(SCE_AUDIO_ALC_OFF);
    } else {
        port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_MAIN, (int)chunk,
                                   (int)SP_AUD_RATE, SCE_AUDIO_OUT_MODE_STEREO);
        if (port < 0) {
            chunk = 512u;
            port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_MAIN, (int)chunk,
                                       (int)SP_AUD_RATE, SCE_AUDIO_OUT_MODE_STEREO);
        }
    }
    if (port < 0) {
        free(pcm);
        return 0;
    }

    int vol = (SCE_AUDIO_VOLUME_0DB * 85) / 100; /* Clean studio level (-5.4 dBFS peak, zero DAC clip) */
    int vols[2] = { vol, vol };
    sceAudioOutSetVolume(port, SCE_AUDIO_VOLUME_FLAG_L_CH | SCE_AUDIO_VOLUME_FLAG_R_CH, vols);

    /* Wait until splash Frame 0 is ready so audio starts tightly synced to visual fade-in */
    while (st && !st->go && !st->stop) {
        sceKernelDelayThread(1000);
    }
    if (st && st->stop) {
        sceAudioOutReleasePort(port);
        free(pcm);
        return 0;
    }

    /* Zero-CPU read-only DMA playback: 64-byte-aligned slices */
    for (uint32_t base = 0; base < padded_frames; base += chunk) {
        if (st && st->stop) break;
        sceAudioOutOutput(port, pcm + base * 2u);
    }

    /* Drain final DMA chunk cleanly with trailing zero chunk before releasing the port */
    sceAudioOutOutput(port, pcm + padded_frames * 2u);
    sceAudioOutOutput(port, NULL);

    sceAudioOutReleasePort(port);
    free(pcm);
    return 0;
}

/* ============================================================================
 * Public Internal Entry Point Called by vrenInit()
 * ============================================================================ */

void vrenSplashRun(void) {
    if (!g_vren.initialized || !g_vren.shacccg_ready) return;

    vrenLog("splash: starting 3.0s VitaRender 2D engine card");

    bool saved_wait_vb     = g_vren.cfg.wait_vblank;
    g_vren.cfg.wait_vblank = true;
    g_vren.in_splash       = true;

    /* Start decoding the boot chime on Core 3 (or Core 1 fallback) in parallel with shader compilation */
    SpAudioState aud_state = { 0, 0 };
    SceUID aud_thid = -1;
    if (g_vren.ov.splash_sound) {
        int aff = vrenBgCpuAffinity(SCE_KERNEL_CPU_MASK_USER_1);
        aud_thid = sceKernelCreateThread("VREN_SFX", spBootAudioThread,
                                         0x40, 0x10000, 0, aff, NULL);
        if (aud_thid < 0 && aff != SCE_KERNEL_CPU_MASK_USER_1) {
            aud_thid = sceKernelCreateThread("VREN_SFX", spBootAudioThread,
                                             0x40, 0x10000, 0, SCE_KERNEL_CPU_MASK_USER_1, NULL);
        }
        if (aud_thid >= 0) {
            SpAudioState *aud_arg = &aud_state;
            if (sceKernelStartThread(aud_thid, sizeof(aud_arg), &aud_arg) < 0) {
                sceKernelDeleteThread(aud_thid);
                aud_thid = -1;
            }
        }
    }

    SpProg bg_p   = spCompileProg(k_sp_bg_vs,   k_sp_bg_fs,   "a_pos", NULL);
    SpProg word_p = spCompileProg(k_sp_word_vs, k_sp_word_fs, "a_pos", "a_uv");

    if (!bg_p.prog || !word_p.prog) {
        vrenLog("splash: shader compilation failed, skipping intro");
        if (aud_thid >= 0) {
            aud_state.stop = 1;
            SceUInt timeout = 500000u;
            sceKernelWaitThreadEnd(aud_thid, NULL, &timeout);
            sceKernelDeleteThread(aud_thid);
        }
        spDestroyProg(&bg_p);
        spDestroyProg(&word_p);
        g_vren.in_splash       = false;
        g_vren.cfg.wait_vblank = saved_wait_vb;
        return;
    }

    GLuint word_tex = spCreateWordmarkTex();
    if (!word_tex) {
        if (aud_thid >= 0) {
            aud_state.stop = 1;
            SceUInt timeout = 500000u;
            sceKernelWaitThreadEnd(aud_thid, NULL, &timeout);
            sceKernelDeleteThread(aud_thid);
        }
        spDestroyProg(&bg_p);
        spDestroyProg(&word_p);
        g_vren.in_splash       = false;
        g_vren.cfg.wait_vblank = saved_wait_vb;
        return;
    }

    GLint u_bg_accent   = glGetUniformLocation(bg_p.prog,   "u_accent");
    GLint u_bg_line     = glGetUniformLocation(bg_p.prog,   "u_line");

    GLint u_word_rect   = glGetUniformLocation(word_p.prog, "u_rect");
    GLint u_word_tex    = glGetUniformLocation(word_p.prog, "u_tex");
    GLint u_word_accent = glGetUniformLocation(word_p.prog, "u_accent");
    GLint u_word_split  = glGetUniformLocation(word_p.prog, "u_split_u");
    GLint u_word_sheen  = glGetUniformLocation(word_p.prog, "u_sheen");

    glUseProgram(word_p.prog);
    if (u_word_tex >= 0) glUniform1i(u_word_tex, 0);

    static const float bg_quad[12] = {
        -1.0f, -1.0f,  1.0f, -1.0f,  1.0f,  1.0f,
        -1.0f, -1.0f,  1.0f,  1.0f, -1.0f,  1.0f
    };

    /* Unit quad [0..1]x[0..1] with top-down texture UV */
    static const float word_quad[24] = {
        0.0f, 0.0f,  0.0f, 1.0f,
        1.0f, 0.0f,  1.0f, 1.0f,
        1.0f, 1.0f,  1.0f, 0.0f,
        0.0f, 0.0f,  0.0f, 1.0f,
        1.0f, 1.0f,  1.0f, 0.0f,
        0.0f, 1.0f,  0.0f, 0.0f
    };

    /* Active theme color (game default or user's selected UI theme) */
    float ar, ag, ab;
    vrenOverlayGetThemeRgb(&ar, &ag, &ab);

    /* Base centered wordmark size on 960x544: 448x112 (exact 4:1 aspect of 512x128) */
    const float base_w_ndc = (448.0f / 960.0f) * 2.0f;
    const float base_h_ndc = (112.0f / 544.0f) * 2.0f;

    /* Release pre-decoded audio playback locked to Frame 0 */
    aud_state.go = 1;

    uint64_t t_start = sceKernelGetProcessTimeWide();

    for (;;) {
        uint64_t elapsed_us = sceKernelGetProcessTimeWide() - t_start;
        if (elapsed_us >= SPLASH_DURATION_US) break;
        float t = (float)elapsed_us * 1e-6f;

        /* Smooth Engine Card fade-in (0.00..0.45s), long perceptual fade-out (2.00..2.80s),
         * and pure OLED black hold (2.80..3.00s) so no faint logo ghost lingers while game loads */
        float fade_in  = spEaseOutCubic(t / 0.45f);
        float fade_out = 1.0f;
        if (t >= 2.80f) {
            fade_out = 0.0f;
        } else if (t > 2.00f) {
            float u = spClamp01((t - 2.00f) / 0.80f);
            float c = cosf(u * ((float)M_PI * 0.5f));
            fade_out = c * c;
        }
        float master_a = fade_in * fade_out;

        /* Subtle scale breathe-in (0.965 -> 1.000) */
        float scale = 0.965f + 0.035f * spEaseOutCubic(t / 0.55f);
        float w_ndc = base_w_ndc * scale;
        float h_ndc = base_h_ndc * scale;
        float x_ndc = -w_ndc * 0.5f;
        float y_ndc = -h_ndc * 0.5f + 0.03f;

        /* Thin minimalist accent hairline below VitaRender */
        float line_hw = 0.165f * spEaseOutExpo((t - 0.16f) / 0.58f);
        float line_a  = spEaseOutCubic((t - 0.14f) / 0.30f);

        /* Single subtle diagonal sheen sweep (0.95..1.75s) */
        float sheen_t   = spClamp01((t - 0.95f) / 0.80f);
        float sheen_env = (t >= 0.95f && t <= 1.78f) ? sinf(sheen_t * (float)M_PI) : 0.0f;
        float sheen_pos = -0.25f + 1.50f * sheen_t;

        glViewport(0, 0, (GLsizei)g_vren.fb_width, (GLsizei)g_vren.fb_height);
        glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);

        if (master_a > 0.002f) {
            glDisable(GL_DEPTH_TEST);
            glDepthMask(GL_FALSE);
            glDisable(GL_CULL_FACE);

            /* 1. Pure OLED dark studio card + minimalist accent hairline */
            glDisable(GL_BLEND);
            glUseProgram(bg_p.prog);
            glUniform4f(u_bg_accent, ar, ag, ab, master_a);
            glUniform2f(u_bg_line, line_hw, line_a);
            glBindBuffer(GL_ARRAY_BUFFER, 0);
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
            glEnableVertexAttribArray(0);
            glDisableVertexAttribArray(1);
            glDisableVertexAttribArray(2);
            glDisableVertexAttribArray(3);
            glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, bg_quad);
            glDrawArrays(GL_TRIANGLES, 0, 6);

            /* 2. Centered "VitaRender" typography */
            glEnable(GL_BLEND);
            glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
            glUseProgram(word_p.prog);
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, word_tex);
            glUniform4f(u_word_rect, x_ndc, y_ndc, w_ndc, h_ndc);
            glUniform4f(u_word_accent, ar, ag, ab, master_a);
            glUniform1f(u_word_split, VREN_SPLASH_LOGO_VITA_U);
            glUniform2f(u_word_sheen, sheen_pos, sheen_env);
            glEnableVertexAttribArray(0);
            glEnableVertexAttribArray(1);
            glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), &word_quad[0]);
            glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), &word_quad[2]);
            glDrawArrays(GL_TRIANGLES, 0, 6);
        }

        vrenSwapBuffers(true);
    }

    /* Flush all swapchain display buffers to pure OLED black before handing off to game load */
    for (uint32_t i = 0; i < g_vren.num_buffers; ++i) {
        glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        vrenSwapBuffers(true);
    }

    /* Ensure boot audio thread releases its SceAudioOut port cleanly before game audio inits */
    if (aud_thid >= 0) {
        aud_state.stop = 1;
        SceUInt timeout = 500000u;
        sceKernelWaitThreadEnd(aud_thid, NULL, &timeout);
        sceKernelDeleteThread(aud_thid);
    }

    vrenFinish();
    glDeleteTextures(1, &word_tex);
    spDestroyProg(&bg_p);
    spDestroyProg(&word_p);

    vrenGcFlushAll();
    vrenStateReset(g_vren.fb_width, g_vren.fb_height);

    g_vren.frame_draws         = 0;
    g_vren.frame_tris          = 0;
    g_vren.frame_fbo_switches  = 0;
    g_vren.frame_prog_switches = 0;
    g_vren.last_draw_prog      = 0;
    g_vren.in_splash           = false;
    g_vren.cfg.wait_vblank     = saved_wait_vb;

    vrenLog("splash: finished cleanly (VRAM free=%u KiB, RAM free=%u KiB)",
            vrenMemFree(VREN_MEM_VRAM) / 1024u, vrenMemFree(VREN_MEM_RAM) / 1024u);
}
