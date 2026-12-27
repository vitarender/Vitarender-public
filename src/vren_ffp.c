#include "vren_ffp.h"
#include "vren_internal.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * VitaRender Optional OpenGL ES 1.1 Fixed-Function Pipeline Layer.
 * Compiles compact half4 Cg shader variants on demand (cached in memory and
 * via VitaRender's persistent disk .gxp cache) and deduplicates uniform uploads.
 */

#define FFP_MAX_MV_DEPTH     16
#define FFP_MAX_PROJ_DEPTH    4
#define FFP_MAX_TEX_DEPTH     4
#define FFP_MAX_TEX_UNITS     2
#define FFP_MAX_PROGS       128
#define FFP_BATCH_MAX_VERTS 6144u
#define FFP_BATCH_TMP_VERTS 1024u

typedef struct FfpBatchVtx {
    float    x, y, z;
    uint32_t rgba;
    float    u, v;
} FfpBatchVtx;

/* Variant bitmask (all fragment decisions specialized at compile time -> 0 dynamic branches) */
#define FFP_K_VCOL          (1u << 0)
#define FFP_K_TEX0          (1u << 1)
#define FFP_K_TEX1          (1u << 2)
#define FFP_K_TEXMAT0       (1u << 3)
#define FFP_K_EYEFOG        (1u << 4)
#define FFP_K_VTXFOG        (1u << 5)
#define FFP_K_ENV0_SHIFT    6u   /* 2 bits: 0=MODULATE, 1=REPLACE, 2=DECAL, 3=ADD */
#define FFP_K_ENV1_SHIFT    8u   /* 2 bits: 0=MODULATE, 1=REPLACE, 2=DECAL, 3=ADD */
#define FFP_K_ATEST_SHIFT  10u   /* 3 bits: 0=OFF, 1=NEVER, 2=LESS, 3=EQUAL, 4=LEQUAL, 5=GREATER, 6=NOTEQUAL, 7=GEQUAL */
#define FFP_K_FOGM_SHIFT   13u   /* 2 bits: 0=LINEAR, 1=EXP, 2=EXP2 */

static const float k_ident[16] = {
    1.0f, 0.0f, 0.0f, 0.0f,
    0.0f, 1.0f, 0.0f, 0.0f,
    0.0f, 0.0f, 1.0f, 0.0f,
    0.0f, 0.0f, 0.0f, 1.0f
};

typedef struct FfpStack {
    int   depth;
    int   max_depth;
    float m[FFP_MAX_MV_DEPTH][16];
} FfpStack;

typedef struct FfpArray {
    bool        enabled;
    GLint       size;
    GLenum      type;
    GLsizei     stride;
    const void *ptr;
    GLuint      vbo;
} FfpArray;

typedef struct FfpProgEntry {
    bool     used;
    uint32_t key;
    GLuint   prog;
    GLint    u_mvp;
    GLint    u_mv;
    GLint    u_texmat0;
    GLint    u_const_col;
    GLint    u_alpha_ref;
    GLint    u_fog_col;
    GLint    u_fog_params;
    uint32_t mvp_gen;
    uint32_t mv_gen;
    uint32_t tex0_gen;
    bool     mvp_valid;
    bool     col_valid;
    bool     atest_valid;
    bool     fog_valid;
    float    last_mvp[16];
    float    last_col[4];
    float    last_alpha_ref;
    float    last_fog_col[4];
    float    last_fog_params[4];
} FfpProgEntry;

static struct {
    bool     inited;
    GLenum   matrix_mode;
    int      client_tex_unit;
    FfpStack mv;
    FfpStack proj;
    FfpStack tex[FFP_MAX_TEX_UNITS];

    bool     has_proj_adj;
    float    proj_adj[16];

    float    mvp[16];
    bool     mvp_dirty;
    bool     mvp_override;
    uint32_t mvp_gen;
    uint32_t mv_gen;
    uint32_t tex0_gen;
    bool     tex0_is_ident;

    /* Optional CPU-baked MV sprite/quad batcher */
    bool         batch_enabled;
    bool         batch_has_tex0;
    uint32_t     batch_n;
    FfpBatchVtx *batch_verts;
    FfpBatchVtx *batch_tmp;

    float    const_col[4];
    bool     tex_en[FFP_MAX_TEX_UNITS];
    GLenum   tex_env[FFP_MAX_TEX_UNITS];
    float    tex_env_col[FFP_MAX_TEX_UNITS][4];

    bool     atest_en;
    GLenum   atest_func;
    float    atest_ref;

    bool     fog_en;
    GLenum   fog_mode;
    float    fog_density;
    float    fog_start;
    float    fog_end;
    float    fog_col[4];

    FfpArray arr_pos;
    FfpArray arr_col;
    FfpArray arr_nrm;
    FfpArray arr_uv[FFP_MAX_TEX_UNITS];

    GLuint   bound_prog;
    uint8_t  bound_attr_mask;

    FfpProgEntry progs[FFP_MAX_PROGS];
} g_ffp;

static void matMul4(float out[16], const float a[16], const float b[16]) {
    float r[16];
    for (int c = 0; c < 4; ++c) {
        const float b0 = b[c * 4 + 0];
        const float b1 = b[c * 4 + 1];
        const float b2 = b[c * 4 + 2];
        const float b3 = b[c * 4 + 3];
        for (int row = 0; row < 4; ++row) {
            r[c * 4 + row] = a[row] * b0 + a[4 + row] * b1 + a[8 + row] * b2 + a[12 + row] * b3;
        }
    }
    memcpy(out, r, sizeof(r));
}

static bool matIsIdentity(const float m[16]) {
    return memcmp(m, k_ident, sizeof(k_ident)) == 0;
}

static FfpStack *activeStack(void) {
    if (g_ffp.matrix_mode == GL_PROJECTION) return &g_ffp.proj;
    if (g_ffp.matrix_mode == GL_TEXTURE) {
        int u = (g_vren.st.active_tex_unit < FFP_MAX_TEX_UNITS) ? (int)g_vren.st.active_tex_unit : 0;
        return &g_ffp.tex[u];
    }
    return &g_ffp.mv;
}

static void markActiveMatrixDirty(void) {
    if (g_ffp.matrix_mode == GL_TEXTURE) {
        if (g_vren.st.active_tex_unit == 0u) {
            vrenFfpFlushBatch();
            g_ffp.tex0_gen++;
            g_ffp.tex0_is_ident = matIsIdentity(g_ffp.tex[0].m[g_ffp.tex[0].depth]);
        }
    } else if (g_ffp.matrix_mode == GL_PROJECTION) {
        vrenFfpFlushBatch();
        g_ffp.mvp_override = false;
        g_ffp.mvp_dirty    = true;
        g_ffp.mvp_gen++;
    } else {
        /* MODELVIEW changes are baked per-vertex when FFP batching is active */
        g_ffp.mv_gen++;
        g_ffp.mvp_override = false;
        g_ffp.mvp_dirty    = true;
        g_ffp.mvp_gen++;
    }
}

static void ensureFfpInit(void) {
    if (!g_ffp.inited) vrenFfpReset();
}

void vrenFfpReset(void) {
    FfpProgEntry saved_progs[FFP_MAX_PROGS];
    FfpBatchVtx *saved_verts = g_ffp.batch_verts;
    FfpBatchVtx *saved_tmp   = g_ffp.batch_tmp;
    bool         saved_ben   = g_ffp.batch_enabled;
    bool keep_progs = g_ffp.inited;
    if (keep_progs) {
        vrenFfpFlushBatch();
        memcpy(saved_progs, g_ffp.progs, sizeof(saved_progs));
    }
    memset(&g_ffp, 0, sizeof(g_ffp));
    g_ffp.batch_verts   = saved_verts;
    g_ffp.batch_tmp     = saved_tmp;
    g_ffp.batch_enabled = saved_ben;
    if (saved_ben) {
        g_vren.ffp_flush_fn = vrenFfpFlushBatch;
    }
    if (keep_progs) {
        memcpy(g_ffp.progs, saved_progs, sizeof(saved_progs));
        for (int i = 0; i < FFP_MAX_PROGS; ++i) {
            g_ffp.progs[i].mvp_gen     = 0u;
            g_ffp.progs[i].mv_gen      = 0u;
            g_ffp.progs[i].tex0_gen    = 0u;
            g_ffp.progs[i].mvp_valid   = false;
            g_ffp.progs[i].col_valid   = false;
            g_ffp.progs[i].atest_valid = false;
            g_ffp.progs[i].fog_valid   = false;
        }
    }
    g_ffp.inited          = true;
    g_ffp.matrix_mode     = GL_MODELVIEW;
    g_ffp.client_tex_unit = 0;
    g_ffp.bound_attr_mask = 0xFFu;
    g_ffp.mv.max_depth    = FFP_MAX_MV_DEPTH;
    g_ffp.proj.max_depth  = FFP_MAX_PROJ_DEPTH;
    memcpy(g_ffp.mv.m[0],   k_ident, sizeof(k_ident));
    memcpy(g_ffp.proj.m[0], k_ident, sizeof(k_ident));
    for (int u = 0; u < FFP_MAX_TEX_UNITS; ++u) {
        g_ffp.tex[u].max_depth = FFP_MAX_TEX_DEPTH;
        memcpy(g_ffp.tex[u].m[0], k_ident, sizeof(k_ident));
        g_ffp.tex_env[u] = GL_MODULATE;
    }
    g_ffp.tex0_is_ident = true;
    g_ffp.mvp_dirty     = true;
    g_ffp.mvp_gen       = 1u;
    g_ffp.mv_gen        = 1u;
    g_ffp.tex0_gen      = 1u;
    g_ffp.const_col[0]  = 1.0f;
    g_ffp.const_col[1]  = 1.0f;
    g_ffp.const_col[2]  = 1.0f;
    g_ffp.const_col[3]  = 1.0f;
    g_ffp.atest_func    = GL_ALWAYS;
    g_ffp.atest_ref     = 0.0f;
    g_ffp.fog_mode      = GL_EXP;
    g_ffp.fog_density   = 1.0f;
    g_ffp.fog_start     = 0.0f;
    g_ffp.fog_end       = 1.0f;
    g_ffp.arr_pos.size  = 4; g_ffp.arr_pos.type = GL_FLOAT;
    g_ffp.arr_col.size  = 4; g_ffp.arr_col.type = GL_FLOAT;
    g_ffp.arr_nrm.size  = 3; g_ffp.arr_nrm.type = GL_FLOAT;
    for (int u = 0; u < FFP_MAX_TEX_UNITS; ++u) {
        g_ffp.arr_uv[u].size = 2;
        g_ffp.arr_uv[u].type = GL_FLOAT;
    }
}

void vrenFfpInvalidateState(void) {
    vrenFfpFlushBatch();
    g_ffp.bound_prog      = 0u;
    g_ffp.bound_attr_mask = 0xFFu;
}

void vrenFfpShutdown(void) {
    if (g_vren.initialized) {
        vrenFfpFlushBatch();
    }
    g_vren.ffp_batch_pending = false;
    g_vren.ffp_flush_fn      = NULL;
    free(g_ffp.batch_verts);
    free(g_ffp.batch_tmp);
    for (int i = 0; i < FFP_MAX_PROGS; ++i) {
        if (g_ffp.progs[i].used && g_ffp.progs[i].prog != 0u) {
            glDeleteProgram(g_ffp.progs[i].prog);
        }
    }
    memset(&g_ffp, 0, sizeof(g_ffp));
}

/* --- Matrix Stack API --- */

void vrenFfpMatrixMode(GLenum mode) {
    ensureFfpInit();
    if (mode == GL_MODELVIEW || mode == GL_PROJECTION || mode == GL_TEXTURE) {
        g_ffp.matrix_mode = mode;
    }
}

void vrenFfpPushMatrix(void) {
    ensureFfpInit();
    FfpStack *s = activeStack();
    if (s->depth + 1 >= s->max_depth) return;
    memcpy(s->m[s->depth + 1], s->m[s->depth], sizeof(k_ident));
    s->depth++;
}

void vrenFfpPopMatrix(void) {
    ensureFfpInit();
    FfpStack *s = activeStack();
    if (s->depth <= 0) return;
    s->depth--;
    markActiveMatrixDirty();
}

void vrenFfpLoadIdentity(void) {
    ensureFfpInit();
    FfpStack *s = activeStack();
    memcpy(s->m[s->depth], k_ident, sizeof(k_ident));
    markActiveMatrixDirty();
}

void vrenFfpLoadMatrixf(const GLfloat *m) {
    if (!m) return;
    ensureFfpInit();
    FfpStack *s = activeStack();
    memcpy(s->m[s->depth], m, sizeof(k_ident));
    markActiveMatrixDirty();
}

void vrenFfpMultMatrixf(const GLfloat *m) {
    if (!m) return;
    ensureFfpInit();
    FfpStack *s = activeStack();
    matMul4(s->m[s->depth], s->m[s->depth], m);
    markActiveMatrixDirty();
}

void vrenFfpOrthof(GLfloat l, GLfloat r, GLfloat b, GLfloat t, GLfloat n, GLfloat f) {
    if (r == l || t == b || f == n) return;
    float m[16];
    memset(m, 0, sizeof(m));
    m[0]  =  2.0f / (r - l);
    m[5]  =  2.0f / (t - b);
    m[10] = -2.0f / (f - n);
    m[12] = -(r + l) / (r - l);
    m[13] = -(t + b) / (t - b);
    m[14] = -(f + n) / (f - n);
    m[15] =  1.0f;
    vrenFfpMultMatrixf(m);
}

void vrenFfpFrustumf(GLfloat l, GLfloat r, GLfloat b, GLfloat t, GLfloat n, GLfloat f) {
    if (r == l || t == b || f == n || n <= 0.0f || f <= 0.0f) return;
    float m[16];
    memset(m, 0, sizeof(m));
    m[0]  =  2.0f * n / (r - l);
    m[5]  =  2.0f * n / (t - b);
    m[8]  =  (r + l) / (r - l);
    m[9]  =  (t + b) / (t - b);
    m[10] = -(f + n) / (f - n);
    m[11] = -1.0f;
    m[14] = -(2.0f * f * n) / (f - n);
    vrenFfpMultMatrixf(m);
}

void vrenFfpTranslatef(GLfloat x, GLfloat y, GLfloat z) {
    float m[16];
    memcpy(m, k_ident, sizeof(k_ident));
    m[12] = x; m[13] = y; m[14] = z;
    vrenFfpMultMatrixf(m);
}

void vrenFfpRotatef(GLfloat angle_deg, GLfloat x, GLfloat y, GLfloat z) {
    float len = sqrtf(x * x + y * y + z * z);
    if (len < 1e-6f) return;
    float inv = 1.0f / len;
    x *= inv; y *= inv; z *= inv;
    float rad = angle_deg * (3.14159265358979323846f / 180.0f);
    float c = cosf(rad), s = sinf(rad), ic = 1.0f - c;
    float m[16];
    m[0]  = x * x * ic + c;     m[4] = x * y * ic - z * s; m[8]  = x * z * ic + y * s; m[12] = 0.0f;
    m[1]  = y * x * ic + z * s; m[5] = y * y * ic + c;     m[9]  = y * z * ic - x * s; m[13] = 0.0f;
    m[2]  = z * x * ic - y * s; m[6] = z * y * ic + x * s; m[10] = z * z * ic + c;     m[14] = 0.0f;
    m[3]  = 0.0f;               m[7] = 0.0f;               m[11] = 0.0f;               m[15] = 1.0f;
    vrenFfpMultMatrixf(m);
}

void vrenFfpScalef(GLfloat x, GLfloat y, GLfloat z) {
    float m[16];
    memcpy(m, k_ident, sizeof(k_ident));
    m[0] = x; m[5] = y; m[10] = z;
    vrenFfpMultMatrixf(m);
}

void vrenFfpGetMatrixf(GLenum mode, GLfloat out16[16]) {
    if (!out16) return;
    ensureFfpInit();
    if (mode == GL_PROJECTION) {
        memcpy(out16, g_ffp.proj.m[g_ffp.proj.depth], sizeof(k_ident));
    } else if (mode == GL_TEXTURE) {
        int u = (g_vren.st.active_tex_unit < FFP_MAX_TEX_UNITS) ? (int)g_vren.st.active_tex_unit : 0;
        memcpy(out16, g_ffp.tex[u].m[g_ffp.tex[u].depth], sizeof(k_ident));
    } else {
        memcpy(out16, g_ffp.mv.m[g_ffp.mv.depth], sizeof(k_ident));
    }
}

void vrenFfpSetProjectionAdjust(const GLfloat *m16) {
    ensureFfpInit();
    if (m16) {
        if (!g_ffp.has_proj_adj || memcmp(g_ffp.proj_adj, m16, sizeof(k_ident)) != 0) {
            vrenFfpFlushBatch();
            memcpy(g_ffp.proj_adj, m16, sizeof(k_ident));
            g_ffp.has_proj_adj = true;
            g_ffp.mvp_dirty    = true;
            g_ffp.mvp_gen++;
        }
    } else if (g_ffp.has_proj_adj) {
        vrenFfpFlushBatch();
        g_ffp.has_proj_adj = false;
        g_ffp.mvp_dirty    = true;
        g_ffp.mvp_gen++;
    }
}

void vrenFfpSetMvpMatrix(const GLfloat mvp16[16]) {
    if (!mvp16) return;
    ensureFfpInit();
    vrenFfpFlushBatch();
    g_ffp.mvp_override = true;
    if (g_ffp.mvp_dirty || memcmp(g_ffp.mvp, mvp16, sizeof(k_ident)) != 0) {
        memcpy(g_ffp.mvp, mvp16, sizeof(k_ident));
        g_ffp.mvp_dirty = false;
        g_ffp.mvp_gen++;
    }
}

void vrenFfpSetProjMatrix(const GLfloat proj16[16]) {
    if (!proj16) return;
    ensureFfpInit();
    float *dst = g_ffp.proj.m[g_ffp.proj.depth];
    if (g_ffp.mvp_override || memcmp(dst, proj16, sizeof(k_ident)) != 0) {
        vrenFfpFlushBatch();
        memcpy(dst, proj16, sizeof(k_ident));
        g_ffp.mvp_override = false;
        g_ffp.mvp_dirty    = true;
        g_ffp.mvp_gen++;
    }
}

void vrenFfpSetModelViewMatrix(const GLfloat mv16[16]) {
    if (!mv16) return;
    ensureFfpInit();
    memcpy(g_ffp.mv.m[g_ffp.mv.depth], mv16, sizeof(k_ident));
    g_ffp.mv_gen++;
    g_ffp.mvp_override = false;
    g_ffp.mvp_dirty    = true;
    g_ffp.mvp_gen++;
}

void vrenFfpSetTexMatrix0(const GLfloat *tex16) {
    ensureFfpInit();
    if (!tex16 || matIsIdentity(tex16)) {
        if (!g_ffp.tex0_is_ident) {
            vrenFfpFlushBatch();
            memcpy(g_ffp.tex[0].m[g_ffp.tex[0].depth], k_ident, sizeof(k_ident));
            g_ffp.tex0_is_ident = true;
            g_ffp.tex0_gen++;
        }
    } else if (g_ffp.tex0_is_ident || memcmp(g_ffp.tex[0].m[g_ffp.tex[0].depth], tex16, sizeof(k_ident)) != 0) {
        vrenFfpFlushBatch();
        memcpy(g_ffp.tex[0].m[g_ffp.tex[0].depth], tex16, sizeof(k_ident));
        g_ffp.tex0_is_ident = false;
        g_ffp.tex0_gen++;
    }
}

/* --- Fixed-Function State --- */

void vrenFfpColor4f(GLfloat r, GLfloat g, GLfloat b, GLfloat a) {
    ensureFfpInit();
    g_ffp.const_col[0] = r;
    g_ffp.const_col[1] = g;
    g_ffp.const_col[2] = b;
    g_ffp.const_col[3] = a;
}

void vrenFfpColor4ub(GLubyte r, GLubyte g, GLubyte b, GLubyte a) {
    const float inv = 1.0f / 255.0f;
    vrenFfpColor4f((float)r * inv, (float)g * inv, (float)b * inv, (float)a * inv);
}

void vrenFfpSetTexture2DEnable(int unit, bool enable) {
    ensureFfpInit();
    if (unit >= 0 && unit < FFP_MAX_TEX_UNITS) g_ffp.tex_en[unit] = enable;
}

void vrenFfpClientActiveTexture(GLenum texture) {
    ensureFfpInit();
    int u = (int)(texture - GL_TEXTURE0);
    if (u >= 0 && u < FFP_MAX_TEX_UNITS) g_ffp.client_tex_unit = u;
}

void vrenFfpTexEnvMode(int unit, GLenum mode) {
    ensureFfpInit();
    if (unit >= 0 && unit < FFP_MAX_TEX_UNITS && g_ffp.tex_env[unit] != mode) {
        vrenFfpFlushBatch();
        g_ffp.tex_env[unit] = mode;
    }
}

void vrenFfpTexEnvColor(int unit, const GLfloat rgba[4]) {
    ensureFfpInit();
    if (rgba && unit >= 0 && unit < FFP_MAX_TEX_UNITS &&
        memcmp(g_ffp.tex_env_col[unit], rgba, sizeof(float) * 4u) != 0) {
        vrenFfpFlushBatch();
        memcpy(g_ffp.tex_env_col[unit], rgba, sizeof(float) * 4u);
    }
}

void vrenFfpSetAlphaTest(bool enable) {
    ensureFfpInit();
    if (g_ffp.atest_en != enable) {
        vrenFfpFlushBatch();
        g_ffp.atest_en = enable;
    }
}

void vrenFfpAlphaFunc(GLenum func, GLclampf ref) {
    ensureFfpInit();
    float clamped = (ref < 0.0f) ? 0.0f : (ref > 1.0f ? 1.0f : ref);
    if (g_ffp.atest_func != func || g_ffp.atest_ref != clamped) {
        vrenFfpFlushBatch();
        g_ffp.atest_func = func;
        g_ffp.atest_ref  = clamped;
    }
}

void vrenFfpSetFog(bool enable) {
    ensureFfpInit();
    if (g_ffp.fog_en != enable) {
        vrenFfpFlushBatch();
        g_ffp.fog_en = enable;
    }
}

void vrenFfpFogf(GLenum pname, GLfloat param) {
    ensureFfpInit();
    vrenFfpFlushBatch();
    switch (pname) {
        case GL_FOG_MODE:    g_ffp.fog_mode    = (GLenum)(int)param; break;
        case GL_FOG_DENSITY: g_ffp.fog_density = (param < 0.0f) ? 0.0f : param; break;
        case GL_FOG_START:   g_ffp.fog_start   = param; break;
        case GL_FOG_END:     g_ffp.fog_end     = param; break;
        default: break;
    }
}

void vrenFfpFogfv(GLenum pname, const GLfloat *params) {
    if (!params) return;
    ensureFfpInit();
    if (pname == GL_FOG_COLOR) {
        if (memcmp(g_ffp.fog_col, params, sizeof(float) * 4u) != 0) {
            vrenFfpFlushBatch();
            memcpy(g_ffp.fog_col, params, sizeof(float) * 4u);
        }
    } else {
        vrenFfpFogf(pname, params[0]);
    }
}

/* --- Vertex Arrays --- */

void vrenFfpEnableClientState(GLenum array) {
    ensureFfpInit();
    switch (array) {
        case GL_VERTEX_ARRAY:        g_ffp.arr_pos.enabled = true; break;
        case GL_COLOR_ARRAY:         g_ffp.arr_col.enabled = true; break;
        case GL_NORMAL_ARRAY:        g_ffp.arr_nrm.enabled = true; break;
        case GL_TEXTURE_COORD_ARRAY: g_ffp.arr_uv[g_ffp.client_tex_unit].enabled = true; break;
        default: break;
    }
}

void vrenFfpDisableClientState(GLenum array) {
    ensureFfpInit();
    switch (array) {
        case GL_VERTEX_ARRAY:        g_ffp.arr_pos.enabled = false; break;
        case GL_COLOR_ARRAY:         g_ffp.arr_col.enabled = false; break;
        case GL_NORMAL_ARRAY:        g_ffp.arr_nrm.enabled = false; break;
        case GL_TEXTURE_COORD_ARRAY: g_ffp.arr_uv[g_ffp.client_tex_unit].enabled = false; break;
        default: break;
    }
}

void vrenFfpVertexPointer(GLint size, GLenum type, GLsizei stride, const GLvoid *ptr) {
    ensureFfpInit();
    g_ffp.arr_pos.size   = size;
    g_ffp.arr_pos.type   = type;
    g_ffp.arr_pos.stride = stride;
    g_ffp.arr_pos.ptr    = ptr;
    g_ffp.arr_pos.vbo    = g_vren.st.bound_vbo;
}

void vrenFfpColorPointer(GLint size, GLenum type, GLsizei stride, const GLvoid *ptr) {
    ensureFfpInit();
    g_ffp.arr_col.size   = size;
    g_ffp.arr_col.type   = type;
    g_ffp.arr_col.stride = stride;
    g_ffp.arr_col.ptr    = ptr;
    g_ffp.arr_col.vbo    = g_vren.st.bound_vbo;
}

void vrenFfpTexCoordPointer(GLint size, GLenum type, GLsizei stride, const GLvoid *ptr) {
    ensureFfpInit();
    FfpArray *a = &g_ffp.arr_uv[g_ffp.client_tex_unit];
    a->size   = size;
    a->type   = type;
    a->stride = stride;
    a->ptr    = ptr;
    a->vbo    = g_vren.st.bound_vbo;
}

void vrenFfpNormalPointer(GLenum type, GLsizei stride, const GLvoid *ptr) {
    ensureFfpInit();
    g_ffp.arr_nrm.size   = 3;
    g_ffp.arr_nrm.type   = type;
    g_ffp.arr_nrm.stride = stride;
    g_ffp.arr_nrm.ptr    = ptr;
    g_ffp.arr_nrm.vbo    = g_vren.st.bound_vbo;
}

/* --- Cg Shader Variant Compiler & Cache --- */

static uint32_t encodeTexEnv(GLenum mode) {
    switch (mode) {
        case GL_REPLACE: return 1u;
        case GL_DECAL:   return 2u;
        case GL_ADD:     return 3u;
        default:         return 0u; /* GL_MODULATE */
    }
}

static void appendTexEnvCg(char *buf, size_t cap, int *p, int unit, uint32_t env_code) {
    *p += snprintf(buf + *p, cap - (size_t)*p, "  half4 t%d = (half4)tex2D(uTex%d, vUv%d);\n", unit, unit, unit);
    switch (env_code) {
        case 1u: /* REPLACE */
            *p += snprintf(buf + *p, cap - (size_t)*p, "  c = t%d;\n", unit);
            break;
        case 2u: /* DECAL */
            *p += snprintf(buf + *p, cap - (size_t)*p, "  c.rgb = lerp(c.rgb, t%d.rgb, t%d.a);\n", unit, unit);
            break;
        case 3u: /* ADD */
            *p += snprintf(buf + *p, cap - (size_t)*p, "  c.rgb = saturate(c.rgb + t%d.rgb); c.a *= t%d.a;\n", unit, unit);
            break;
        default: /* MODULATE */
            *p += snprintf(buf + *p, cap - (size_t)*p, "  c *= t%d;\n", unit);
            break;
    }
}

static FfpProgEntry *getOrBuildProg(uint32_t key) {
    for (int i = 0; i < FFP_MAX_PROGS; ++i) {
        if (g_ffp.progs[i].used && g_ffp.progs[i].key == key) {
            return g_ffp.progs[i].prog ? &g_ffp.progs[i] : NULL;
        }
    }
    int slot = -1;
    for (int i = 0; i < FFP_MAX_PROGS; ++i) {
        if (!g_ffp.progs[i].used) { slot = i; break; }
    }
    if (slot < 0) return NULL;

    FfpProgEntry *e = &g_ffp.progs[slot];
    memset(e, 0, sizeof(*e));
    e->used = true;
    e->key  = key;

    const bool has_vcol   = (key & FFP_K_VCOL)    != 0u;
    const bool has_tex0   = (key & FFP_K_TEX0)    != 0u;
    const bool has_tex1   = (key & FFP_K_TEX1)    != 0u;
    const bool has_tmat0  = (key & FFP_K_TEXMAT0) != 0u;
    const bool has_eyefog = (key & FFP_K_EYEFOG)  != 0u;
    const bool has_vtxfog = (key & FFP_K_VTXFOG)  != 0u;
    const uint32_t env0   = (key >> FFP_K_ENV0_SHIFT)  & 3u;
    const uint32_t env1   = (key >> FFP_K_ENV1_SHIFT)  & 3u;
    const uint32_t atest  = (key >> FFP_K_ATEST_SHIFT) & 7u;
    const uint32_t fogm   = (key >> FFP_K_FOGM_SHIFT)  & 3u;

    char vs_src[1536];
    char fs_src[1536];
    int vp = 0, fp = 0;

    vp += snprintf(vs_src + vp, sizeof(vs_src) - (size_t)vp,
        "uniform float4x4 uMVP;\n");
    if (has_eyefog) vp += snprintf(vs_src + vp, sizeof(vs_src) - (size_t)vp, "uniform float4x4 uMV;\n");
    if (has_tmat0)  vp += snprintf(vs_src + vp, sizeof(vs_src) - (size_t)vp, "uniform float4x4 uTexMat0;\n");
    if (!has_vcol)  vp += snprintf(vs_src + vp, sizeof(vs_src) - (size_t)vp, "uniform float4 uConstCol;\n");

    vp += snprintf(vs_src + vp, sizeof(vs_src) - (size_t)vp, "void main(\n  float4 aPos");
    if (has_vcol)   vp += snprintf(vs_src + vp, sizeof(vs_src) - (size_t)vp, ",\n  float4 aCol");
    if (has_tex0)   vp += snprintf(vs_src + vp, sizeof(vs_src) - (size_t)vp, ",\n  float2 aUv0");
    if (has_tex1)   vp += snprintf(vs_src + vp, sizeof(vs_src) - (size_t)vp, ",\n  float2 aUv1");
    if (has_vtxfog) vp += snprintf(vs_src + vp, sizeof(vs_src) - (size_t)vp, ",\n  float aFog");
    vp += snprintf(vs_src + vp, sizeof(vs_src) - (size_t)vp,
        ",\n  float4 out vPos : POSITION,\n  float4 out vCol : COLOR0");
    if (has_tex0)   vp += snprintf(vs_src + vp, sizeof(vs_src) - (size_t)vp, ",\n  float2 out vUv0 : TEXCOORD0");
    if (has_tex1)   vp += snprintf(vs_src + vp, sizeof(vs_src) - (size_t)vp, ",\n  float2 out vUv1 : TEXCOORD1");
    if (has_eyefog || has_vtxfog) {
        vp += snprintf(vs_src + vp, sizeof(vs_src) - (size_t)vp, ",\n  float out vFog : TEXCOORD2");
    }
    vp += snprintf(vs_src + vp, sizeof(vs_src) - (size_t)vp, ")\n{\n  vPos = mul(aPos, uMVP);\n");
    vp += snprintf(vs_src + vp, sizeof(vs_src) - (size_t)vp, has_vcol ? "  vCol = aCol;\n" : "  vCol = uConstCol;\n");
    if (has_tex0) {
        if (has_tmat0) vp += snprintf(vs_src + vp, sizeof(vs_src) - (size_t)vp, "  vUv0 = mul(float4(aUv0, 0.0f, 1.0f), uTexMat0).xy;\n");
        else           vp += snprintf(vs_src + vp, sizeof(vs_src) - (size_t)vp, "  vUv0 = aUv0;\n");
    }
    if (has_tex1)   vp += snprintf(vs_src + vp, sizeof(vs_src) - (size_t)vp, "  vUv1 = aUv1;\n");
    if (has_eyefog) vp += snprintf(vs_src + vp, sizeof(vs_src) - (size_t)vp, "  vFog = abs(mul(aPos, uMV).z);\n");
    else if (has_vtxfog) vp += snprintf(vs_src + vp, sizeof(vs_src) - (size_t)vp, "  vFog = aFog;\n");
    vp += snprintf(vs_src + vp, sizeof(vs_src) - (size_t)vp, "}\n");

    if (has_tex0)   fp += snprintf(fs_src + fp, sizeof(fs_src) - (size_t)fp, "uniform sampler2D uTex0;\n");
    if (has_tex1)   fp += snprintf(fs_src + fp, sizeof(fs_src) - (size_t)fp, "uniform sampler2D uTex1;\n");
    if (atest >= 2u) fp += snprintf(fs_src + fp, sizeof(fs_src) - (size_t)fp, "uniform half uAlphaRef;\n");
    if (has_eyefog || has_vtxfog) fp += snprintf(fs_src + fp, sizeof(fs_src) - (size_t)fp, "uniform half4 uFogCol;\n");
    if (has_eyefog) fp += snprintf(fs_src + fp, sizeof(fs_src) - (size_t)fp, "uniform float4 uFogParams;\n");

    fp += snprintf(fs_src + fp, sizeof(fs_src) - (size_t)fp, "half4 main(\n  half4 vCol : COLOR0");
    if (has_tex0)   fp += snprintf(fs_src + fp, sizeof(fs_src) - (size_t)fp, ",\n  float2 vUv0 : TEXCOORD0");
    if (has_tex1)   fp += snprintf(fs_src + fp, sizeof(fs_src) - (size_t)fp, ",\n  float2 vUv1 : TEXCOORD1");
    if (has_eyefog) fp += snprintf(fs_src + fp, sizeof(fs_src) - (size_t)fp, ",\n  float vFog : TEXCOORD2");
    else if (has_vtxfog) fp += snprintf(fs_src + fp, sizeof(fs_src) - (size_t)fp, ",\n  half vFog : TEXCOORD2");
    fp += snprintf(fs_src + fp, sizeof(fs_src) - (size_t)fp, ") : COLOR\n{\n  half4 c = vCol;\n");
    if (has_tex0) appendTexEnvCg(fs_src, sizeof(fs_src), &fp, 0, env0);
    if (has_tex1) appendTexEnvCg(fs_src, sizeof(fs_src), &fp, 1, env1);
    switch (atest) {
        case 1u: fp += snprintf(fs_src + fp, sizeof(fs_src) - (size_t)fp, "  discard;\n"); break;
        case 2u: fp += snprintf(fs_src + fp, sizeof(fs_src) - (size_t)fp, "  if (c.a >= uAlphaRef) discard;\n"); break;
        case 3u: fp += snprintf(fs_src + fp, sizeof(fs_src) - (size_t)fp, "  if (c.a != uAlphaRef) discard;\n"); break;
        case 4u: fp += snprintf(fs_src + fp, sizeof(fs_src) - (size_t)fp, "  if (c.a >  uAlphaRef) discard;\n"); break;
        case 5u: fp += snprintf(fs_src + fp, sizeof(fs_src) - (size_t)fp, "  if (c.a <= uAlphaRef) discard;\n"); break;
        case 6u: fp += snprintf(fs_src + fp, sizeof(fs_src) - (size_t)fp, "  if (c.a == uAlphaRef) discard;\n"); break;
        case 7u: fp += snprintf(fs_src + fp, sizeof(fs_src) - (size_t)fp, "  if (c.a <  uAlphaRef) discard;\n"); break;
        default: break;
    }
    if (has_vtxfog) {
        fp += snprintf(fs_src + fp, sizeof(fs_src) - (size_t)fp,
            "  c.rgb = lerp(uFogCol.rgb, c.rgb, saturate(vFog));\n");
    } else if (has_eyefog) {
        if (fogm == 0u) {
            fp += snprintf(fs_src + fp, sizeof(fs_src) - (size_t)fp,
                "  half ff = (half)saturate((uFogParams.z - vFog) * uFogParams.y);\n"
                "  c.rgb = lerp(uFogCol.rgb, c.rgb, ff);\n");
        } else if (fogm == 1u) {
            fp += snprintf(fs_src + fp, sizeof(fs_src) - (size_t)fp,
                "  half ff = (half)saturate(exp(-uFogParams.x * vFog));\n"
                "  c.rgb = lerp(uFogCol.rgb, c.rgb, ff);\n");
        } else {
            fp += snprintf(fs_src + fp, sizeof(fs_src) - (size_t)fp,
                "  float d = uFogParams.x * vFog;\n"
                "  half ff = (half)saturate(exp(-d * d));\n"
                "  c.rgb = lerp(uFogCol.rgb, c.rgb, ff);\n");
        }
    }
    fp += snprintf(fs_src + fp, sizeof(fs_src) - (size_t)fp, "  return c;\n}\n");

    GLuint vs = glCreateShader(GL_VERTEX_SHADER);
    GLuint fs = glCreateShader(GL_FRAGMENT_SHADER);
    if (!vs || !fs) {
        if (vs) glDeleteShader(vs);
        if (fs) glDeleteShader(fs);
        return NULL;
    }
    const char *vptr = vs_src;
    const char *fptr = fs_src;
    glShaderSource(vs, 1, &vptr, NULL);
    glCompileShader(vs);
    glShaderSource(fs, 1, &fptr, NULL);
    glCompileShader(fs);

    GLint ok_v = 0, ok_f = 0;
    glGetShaderiv(vs, GL_COMPILE_STATUS, &ok_v);
    glGetShaderiv(fs, GL_COMPILE_STATUS, &ok_f);
    if (!ok_v || !ok_f) {
        vrenLog("ffp: shader compile failed (key=0x%X, v=%d, f=%d)", key, ok_v, ok_f);
        glDeleteShader(vs);
        glDeleteShader(fs);
        return NULL;
    }

    GLuint prog = glCreateProgram();
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    glBindAttribLocation(prog, 0, "aPos");
    if (has_vcol)   glBindAttribLocation(prog, 1, "aCol");
    if (has_tex0)   glBindAttribLocation(prog, 2, "aUv0");
    if (has_tex1)   glBindAttribLocation(prog, 3, "aUv1");
    if (has_vtxfog) glBindAttribLocation(prog, 3, "aFog");
    glLinkProgram(prog);
    glDeleteShader(vs);
    glDeleteShader(fs);

    GLint linked = 0;
    glGetProgramiv(prog, GL_LINK_STATUS, &linked);
    if (!linked) {
        glDeleteProgram(prog);
        return NULL;
    }

    e->prog         = prog;
    e->u_mvp        = glGetUniformLocation(prog, "uMVP");
    e->u_mv         = glGetUniformLocation(prog, "uMV");
    e->u_texmat0    = glGetUniformLocation(prog, "uTexMat0");
    e->u_const_col  = glGetUniformLocation(prog, "uConstCol");
    e->u_alpha_ref  = glGetUniformLocation(prog, "uAlphaRef");
    e->u_fog_col    = glGetUniformLocation(prog, "uFogCol");
    e->u_fog_params = glGetUniformLocation(prog, "uFogParams");

    GLuint prev_prog = g_vren.st.active_program;
    glUseProgram(prog);
    GLint ut0 = glGetUniformLocation(prog, "uTex0");
    GLint ut1 = glGetUniformLocation(prog, "uTex1");
    if (ut0 >= 0) glUniform1i(ut0, 0);
    if (ut1 >= 0) glUniform1i(ut1, 1);
    glUseProgram(prev_prog);
    return e;
}

static uint32_t encodeAlphaFunc(GLenum func) {
    switch (func) {
        case GL_NEVER:    return 1u;
        case GL_LESS:     return 2u;
        case GL_EQUAL:    return 3u;
        case GL_LEQUAL:   return 4u;
        case GL_GREATER:  return 5u;
        case GL_NOTEQUAL: return 6u;
        case GL_GEQUAL:   return 7u;
        default:          return 0u; /* GL_ALWAYS -> disabled */
    }
}

static uint32_t encodeFogMode(GLenum mode) {
    if (mode == GL_LINEAR) return 0u;
    if (mode == GL_EXP)    return 1u;
    return 2u; /* GL_EXP2 */
}

static void syncAttrMask(uint8_t want) {
    bool force = (g_ffp.bound_attr_mask == 0xFFu);
    uint8_t diff = force ? 0x0Fu : (uint8_t)(g_ffp.bound_attr_mask ^ want);
    if (!diff) return;
    for (uint32_t i = 0u; i < 4u; ++i) {
        if (diff & (uint8_t)(1u << i)) {
            if (want & (uint8_t)(1u << i)) glEnableVertexAttribArray(i);
            else                           glDisableVertexAttribArray(i);
        }
    }
    g_ffp.bound_attr_mask = want;
}

bool vrenFfpPrepareBind(bool has_col, bool has_tex0, bool has_tex1,
                        bool has_vtx_fog, const GLfloat *vtx_fog_rgb)
{
    ensureFfpInit();
    uint32_t atest_code = g_ffp.atest_en ? encodeAlphaFunc(g_ffp.atest_func) : 0u;
    bool use_vtxfog = has_vtx_fog && !has_tex1;
    bool use_eyefog = g_ffp.fog_en && !use_vtxfog;
    bool use_tmat0  = has_tex0 && !g_ffp.tex0_is_ident;

    uint32_t key = 0u;
    if (has_col)        key |= FFP_K_VCOL;
    if (has_tex0)       key |= FFP_K_TEX0 | (encodeTexEnv(g_ffp.tex_env[0]) << FFP_K_ENV0_SHIFT);
    if (has_tex1)       key |= FFP_K_TEX1 | (encodeTexEnv(g_ffp.tex_env[1]) << FFP_K_ENV1_SHIFT);
    if (use_tmat0)      key |= FFP_K_TEXMAT0;
    if (atest_code)     key |= (atest_code << FFP_K_ATEST_SHIFT);
    if (use_eyefog)     key |= FFP_K_EYEFOG | (encodeFogMode(g_ffp.fog_mode) << FFP_K_FOGM_SHIFT);
    if (use_vtxfog)     key |= FFP_K_VTXFOG;

    FfpProgEntry *ep = getOrBuildProg(key);
    if (!ep) return false;

    if (g_ffp.mvp_dirty) {
        const float *proj = g_ffp.proj.m[g_ffp.proj.depth];
        const float *mv   = g_ffp.mv.m[g_ffp.mv.depth];
        if (g_ffp.has_proj_adj) {
            float tmp[16];
            matMul4(tmp, g_ffp.proj_adj, proj);
            matMul4(g_ffp.mvp, tmp, mv);
        } else {
            matMul4(g_ffp.mvp, proj, mv);
        }
        g_ffp.mvp_dirty = false;
    }

    if (g_ffp.bound_prog != ep->prog || g_vren.st.active_program != ep->prog) {
        glUseProgram(ep->prog);
        g_ffp.bound_prog = ep->prog;
    }

    if (ep->u_mvp >= 0 && (!ep->mvp_valid || memcmp(ep->last_mvp, g_ffp.mvp, sizeof(ep->last_mvp)) != 0)) {
        glUniformMatrix4fv(ep->u_mvp, 1, GL_FALSE, g_ffp.mvp);
        memcpy(ep->last_mvp, g_ffp.mvp, sizeof(ep->last_mvp));
        ep->mvp_valid = true;
        ep->mvp_gen   = g_ffp.mvp_gen;
    }
    if (ep->u_mv >= 0 && ep->mv_gen != g_ffp.mv_gen) {
        glUniformMatrix4fv(ep->u_mv, 1, GL_FALSE, g_ffp.mv.m[g_ffp.mv.depth]);
        ep->mv_gen = g_ffp.mv_gen;
    }
    if (ep->u_texmat0 >= 0 && ep->tex0_gen != g_ffp.tex0_gen) {
        glUniformMatrix4fv(ep->u_texmat0, 1, GL_FALSE, g_ffp.tex[0].m[g_ffp.tex[0].depth]);
        ep->tex0_gen = g_ffp.tex0_gen;
    }
    if (ep->u_const_col >= 0 && (!ep->col_valid || memcmp(ep->last_col, g_ffp.const_col, 16u) != 0)) {
        glUniform4fv(ep->u_const_col, 1, g_ffp.const_col);
        memcpy(ep->last_col, g_ffp.const_col, 16u);
        ep->col_valid = true;
    }
    if (ep->u_alpha_ref >= 0 && (!ep->atest_valid || ep->last_alpha_ref != g_ffp.atest_ref)) {
        glUniform1f(ep->u_alpha_ref, g_ffp.atest_ref);
        ep->last_alpha_ref = g_ffp.atest_ref;
        ep->atest_valid    = true;
    }
    if (ep->u_fog_col >= 0) {
        float fc[4];
        if (use_vtxfog && vtx_fog_rgb) {
            fc[0] = vtx_fog_rgb[0]; fc[1] = vtx_fog_rgb[1]; fc[2] = vtx_fog_rgb[2]; fc[3] = 1.0f;
        } else {
            memcpy(fc, g_ffp.fog_col, 16u);
        }
        float fp[4] = {
            g_ffp.fog_density,
            (g_ffp.fog_end != g_ffp.fog_start) ? (1.0f / (g_ffp.fog_end - g_ffp.fog_start)) : 0.0f,
            g_ffp.fog_end,
            0.0f
        };
        if (!ep->fog_valid || memcmp(ep->last_fog_col, fc, 16u) != 0) {
            glUniform4fv(ep->u_fog_col, 1, fc);
            memcpy(ep->last_fog_col, fc, 16u);
        }
        if (ep->u_fog_params >= 0 && (!ep->fog_valid || memcmp(ep->last_fog_params, fp, 16u) != 0)) {
            glUniform4fv(ep->u_fog_params, 1, fp);
            memcpy(ep->last_fog_params, fp, 16u);
        }
        ep->fog_valid = true;
    }

    uint8_t amask = 1u;
    if (has_col)                  amask |= 2u;
    if (has_tex0)                 amask |= 4u;
    if (has_tex1 || use_vtxfog)   amask |= 8u;
    syncAttrMask(amask);
    return true;
}

/* --- Optional CPU-Baked MV Sprite/Quad Batcher --- */

static inline uint8_t ffpFloatToU8(float v) {
    if (v <= 0.0f) return 0u;
    if (v >= 1.0f) return 255u;
    return (uint8_t)(v * 255.0f + 0.5f);
}

void vrenFfpSetBatching(bool enable) {
    ensureFfpInit();
    if (!enable) {
        vrenFfpFlushBatch();
        g_ffp.batch_enabled = false;
        return;
    }
    if (!g_ffp.batch_verts) {
        g_ffp.batch_verts = (FfpBatchVtx *)malloc(FFP_BATCH_MAX_VERTS * sizeof(FfpBatchVtx));
        g_ffp.batch_tmp   = (FfpBatchVtx *)malloc(FFP_BATCH_TMP_VERTS * sizeof(FfpBatchVtx));
        if (!g_ffp.batch_verts || !g_ffp.batch_tmp) {
            free(g_ffp.batch_verts);
            free(g_ffp.batch_tmp);
            g_ffp.batch_verts = NULL;
            g_ffp.batch_tmp   = NULL;
            return;
        }
    }
    g_vren.ffp_flush_fn = vrenFfpFlushBatch;
    g_ffp.batch_enabled = true;
}

bool vrenFfpGetBatching(void) {
    return g_ffp.batch_enabled;
}

void vrenFfpFlushBatch(void) {
    if (g_ffp.batch_n == 0u) return;

    uint32_t n        = g_ffp.batch_n;
    bool     has_tex0 = g_ffp.batch_has_tex0;
    g_ffp.batch_n            = 0u;
    g_vren.ffp_batch_pending = false;

    /* MV is already baked into batch_verts[].xyz, so upload only effective PROJ */
    const float *proj = g_ffp.proj.m[g_ffp.proj.depth];
    if (g_ffp.has_proj_adj) {
        matMul4(g_ffp.mvp, g_ffp.proj_adj, proj);
    } else {
        memcpy(g_ffp.mvp, proj, sizeof(k_ident));
    }
    g_ffp.mvp_dirty = false;

    if (!vrenFfpPrepareBind(true, has_tex0, false, false, NULL)) {
        g_ffp.mvp_dirty = true;
        return;
    }

    GLuint prev_vbo = g_vren.st.bound_vbo;
    if (prev_vbo != 0u) glBindBuffer(GL_ARRAY_BUFFER, 0u);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, (GLsizei)sizeof(FfpBatchVtx), &g_ffp.batch_verts[0].x);
    glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, (GLsizei)sizeof(FfpBatchVtx), &g_ffp.batch_verts[0].rgba);
    if (has_tex0) {
        glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, (GLsizei)sizeof(FfpBatchVtx), &g_ffp.batch_verts[0].u);
    }

    bool saved_gl_batch  = g_vren.batch_enabled;
    g_vren.batch_enabled = false;
    glDrawArrays(GL_TRIANGLES, 0, (GLsizei)n);
    g_vren.batch_enabled = saved_gl_batch;

    if (prev_vbo != 0u) glBindBuffer(GL_ARRAY_BUFFER, prev_vbo);
    g_ffp.mvp_dirty = true;
}

static bool ffpTryBatchDrawArrays(GLenum mode, GLint first, GLsizei count) {
    if (!g_ffp.batch_enabled || !g_ffp.batch_verts || !g_ffp.batch_tmp) return false;
    if (g_ffp.mvp_override || g_ffp.fog_en) return false;
    if (g_ffp.tex_en[1] && g_ffp.arr_uv[1].enabled) return false;
    if (mode != GL_TRIANGLES && mode != GL_TRIANGLE_STRIP && mode != GL_TRIANGLE_FAN) return false;
    if (count < 3 || (uint32_t)count > FFP_BATCH_TMP_VERTS) return false;

    const FfpArray *ap = &g_ffp.arr_pos;
    if (ap->vbo != 0u || !ap->ptr ||
        (ap->size != 2 && ap->size != 3) ||
        (ap->type != GL_FLOAT && ap->type != GL_SHORT)) {
        return false;
    }

    bool has_col = g_ffp.arr_col.enabled;
    const FfpArray *ac = &g_ffp.arr_col;
    if (has_col && (ac->vbo != 0u || !ac->ptr || ac->size != 4 ||
                    (ac->type != GL_UNSIGNED_BYTE && ac->type != GL_FLOAT))) {
        return false;
    }

    bool has_tex0 = g_ffp.tex_en[0] && g_ffp.arr_uv[0].enabled;
    const FfpArray *at = &g_ffp.arr_uv[0];
    if (has_tex0 && (at->vbo != 0u || !at->ptr || at->size != 2 ||
                     (at->type != GL_FLOAT && at->type != GL_SHORT))) {
        return false;
    }

    /* Require a non-projective 2D/3D affine ModelView matrix */
    const float *m = g_ffp.mv.m[g_ffp.mv.depth];
    if (m[3] != 0.0f || m[7] != 0.0f || m[11] != 0.0f || m[15] != 1.0f) return false;

    uint32_t ntris = (mode == GL_TRIANGLES) ? ((uint32_t)count / 3u) : ((uint32_t)count - 2u);
    uint32_t need  = ntris * 3u;
    if (need == 0u || need > FFP_BATCH_MAX_VERTS) return false;

    if (g_ffp.batch_n > 0u &&
        (g_ffp.batch_has_tex0 != has_tex0 || g_ffp.batch_n + need > FFP_BATCH_MAX_VERTS)) {
        vrenFfpFlushBatch();
    }
    if (g_ffp.batch_n == 0u) {
        g_ffp.batch_has_tex0 = has_tex0;
    }

    bool is_ident = (m[0] == 1.0f && m[5] == 1.0f && m[10] == 1.0f &&
                     m[1] == 0.0f && m[2] == 0.0f && m[4] == 0.0f && m[6] == 0.0f &&
                     m[8] == 0.0f && m[9] == 0.0f && m[12] == 0.0f && m[13] == 0.0f && m[14] == 0.0f);

    const uint8_t *vp     = (const uint8_t *)ap->ptr;
    int            vsz    = ap->size;
    bool           v_is_f = (ap->type == GL_FLOAT);
    size_t         vs     = ap->stride ? (size_t)ap->stride : (size_t)vsz * (v_is_f ? 4u : 2u);

    const uint8_t *cp     = has_col ? (const uint8_t *)ac->ptr : NULL;
    bool           c_is_f = has_col && (ac->type == GL_FLOAT);
    size_t         cs     = ac->stride ? (size_t)ac->stride : (c_is_f ? 16u : 4u);
    uint32_t       const_rgba = (uint32_t)ffpFloatToU8(g_ffp.const_col[0])
                              | ((uint32_t)ffpFloatToU8(g_ffp.const_col[1]) << 8)
                              | ((uint32_t)ffpFloatToU8(g_ffp.const_col[2]) << 16)
                              | ((uint32_t)ffpFloatToU8(g_ffp.const_col[3]) << 24);

    const uint8_t *tp     = has_tex0 ? (const uint8_t *)at->ptr : NULL;
    bool           t_is_f = has_tex0 && (at->type == GL_FLOAT);
    size_t         ts     = at->stride ? (size_t)at->stride : (t_is_f ? 8u : 4u);

    FfpBatchVtx *tmp = g_ffp.batch_tmp;
    for (int i = 0; i < count; ++i) {
        size_t idx = (size_t)(first + i);
        float x, y, z = 0.0f;
        const uint8_t *vsrc = vp + idx * vs;
        if (v_is_f) {
            memcpy(&x, vsrc, 4u);
            memcpy(&y, vsrc + 4, 4u);
            if (vsz == 3) memcpy(&z, vsrc + 8, 4u);
        } else {
            int16_t s[3] = { 0, 0, 0 };
            memcpy(s, vsrc, (size_t)vsz * 2u);
            x = (float)s[0];
            y = (float)s[1];
            z = (float)s[2];
        }
        if (is_ident) {
            tmp[i].x = x;
            tmp[i].y = y;
            tmp[i].z = z;
        } else if (vsz == 2) {
            tmp[i].x = m[0] * x + m[4] * y + m[12];
            tmp[i].y = m[1] * x + m[5] * y + m[13];
            tmp[i].z = m[2] * x + m[6] * y + m[14];
        } else {
            tmp[i].x = m[0] * x + m[4] * y + m[8] * z + m[12];
            tmp[i].y = m[1] * x + m[5] * y + m[9] * z + m[13];
            tmp[i].z = m[2] * x + m[6] * y + m[10] * z + m[14];
        }

        if (!cp) {
            tmp[i].rgba = const_rgba;
        } else if (!c_is_f) {
            memcpy(&tmp[i].rgba, cp + idx * cs, 4u);
        } else {
            float cf[4];
            memcpy(cf, cp + idx * cs, 16u);
            tmp[i].rgba = (uint32_t)ffpFloatToU8(cf[0])
                        | ((uint32_t)ffpFloatToU8(cf[1]) << 8)
                        | ((uint32_t)ffpFloatToU8(cf[2]) << 16)
                        | ((uint32_t)ffpFloatToU8(cf[3]) << 24);
        }

        if (!tp) {
            tmp[i].u = 0.0f;
            tmp[i].v = 0.0f;
        } else if (t_is_f) {
            memcpy(&tmp[i].u, tp + idx * ts, 4u);
            memcpy(&tmp[i].v, tp + idx * ts + 4, 4u);
        } else {
            int16_t st[2];
            memcpy(st, tp + idx * ts, 4u);
            tmp[i].u = (float)st[0];
            tmp[i].v = (float)st[1];
        }
    }

    FfpBatchVtx *dst = &g_ffp.batch_verts[g_ffp.batch_n];
    if (mode == GL_TRIANGLES) {
        memcpy(dst, tmp, (size_t)need * sizeof(FfpBatchVtx));
    } else if (mode == GL_TRIANGLE_STRIP) {
        for (uint32_t i = 0u; i < ntris; ++i) {
            if (i & 1u) {
                *dst++ = tmp[i + 1u];
                *dst++ = tmp[i];
                *dst++ = tmp[i + 2u];
            } else {
                *dst++ = tmp[i];
                *dst++ = tmp[i + 1u];
                *dst++ = tmp[i + 2u];
            }
        }
    } else { /* GL_TRIANGLE_FAN */
        for (uint32_t i = 0u; i < ntris; ++i) {
            *dst++ = tmp[0];
            *dst++ = tmp[i + 1u];
            *dst++ = tmp[i + 2u];
        }
    }

    g_ffp.batch_n           += need;
    g_vren.ffp_batch_pending = true;
    return true;
}

static void bindFfpArray(GLuint slot, const FfpArray *a, GLboolean norm) {
    GLuint prev_vbo = g_vren.st.bound_vbo;
    if (prev_vbo != a->vbo) glBindBuffer(GL_ARRAY_BUFFER, a->vbo);
    glVertexAttribPointer(slot, a->size, a->type, norm, a->stride, a->ptr);
    if (prev_vbo != a->vbo) glBindBuffer(GL_ARRAY_BUFFER, prev_vbo);
}

void vrenFfpDrawArrays(GLenum mode, GLint first, GLsizei count) {
    ensureFfpInit();
    if (!g_ffp.arr_pos.enabled || count <= 0) return;

    if (g_ffp.batch_enabled && ffpTryBatchDrawArrays(mode, first, count)) return;
    vrenFfpFlushBatch();

    bool has_col  = g_ffp.arr_col.enabled;
    bool has_tex0 = g_ffp.tex_en[0] && g_ffp.arr_uv[0].enabled;
    bool has_tex1 = g_ffp.tex_en[1] && g_ffp.arr_uv[1].enabled;
    if (!vrenFfpPrepareBind(has_col, has_tex0, has_tex1, false, NULL)) return;

    bindFfpArray(0, &g_ffp.arr_pos, GL_FALSE);
    if (has_col)  bindFfpArray(1, &g_ffp.arr_col, g_ffp.arr_col.type == GL_UNSIGNED_BYTE ? GL_TRUE : GL_FALSE);
    if (has_tex0) bindFfpArray(2, &g_ffp.arr_uv[0], GL_FALSE);
    if (has_tex1) bindFfpArray(3, &g_ffp.arr_uv[1], GL_FALSE);

    glDrawArrays(mode, first, count);
}

void vrenFfpDrawElements(GLenum mode, GLsizei count, GLenum type, const GLvoid *indices) {
    ensureFfpInit();
    if (!g_ffp.arr_pos.enabled || count <= 0) return;
    vrenFfpFlushBatch();

    bool has_col  = g_ffp.arr_col.enabled;
    bool has_tex0 = g_ffp.tex_en[0] && g_ffp.arr_uv[0].enabled;
    bool has_tex1 = g_ffp.tex_en[1] && g_ffp.arr_uv[1].enabled;
    if (!vrenFfpPrepareBind(has_col, has_tex0, has_tex1, false, NULL)) return;

    bindFfpArray(0, &g_ffp.arr_pos, GL_FALSE);
    if (has_col)  bindFfpArray(1, &g_ffp.arr_col, g_ffp.arr_col.type == GL_UNSIGNED_BYTE ? GL_TRUE : GL_FALSE);
    if (has_tex0) bindFfpArray(2, &g_ffp.arr_uv[0], GL_FALSE);
    if (has_tex1) bindFfpArray(3, &g_ffp.arr_uv[1], GL_FALSE);

    glDrawElements(mode, count, type, indices);
}

void vrenFfpDrawArraysVertexFog(GLenum mode, GLint first, GLsizei count,
                                GLsizei fog_stride, const GLvoid *fog_ptr,
                                const GLfloat fog_rgb[3])
{
    ensureFfpInit();
    if (!g_ffp.arr_pos.enabled || count <= 0 || !fog_ptr || !fog_rgb) return;
    vrenFfpFlushBatch();

    bool has_col  = g_ffp.arr_col.enabled;
    bool has_tex0 = g_ffp.tex_en[0] && g_ffp.arr_uv[0].enabled;
    if (!vrenFfpPrepareBind(has_col, has_tex0, false, true, fog_rgb)) return;

    bindFfpArray(0, &g_ffp.arr_pos, GL_FALSE);
    if (has_col)  bindFfpArray(1, &g_ffp.arr_col, g_ffp.arr_col.type == GL_UNSIGNED_BYTE ? GL_TRUE : GL_FALSE);
    if (has_tex0) bindFfpArray(2, &g_ffp.arr_uv[0], GL_FALSE);

    GLuint prev_vbo = g_vren.st.bound_vbo;
    if (prev_vbo != 0u) glBindBuffer(GL_ARRAY_BUFFER, 0u);
    glVertexAttribPointer(3, 1, GL_FLOAT, GL_FALSE, fog_stride, fog_ptr);
    if (prev_vbo != 0u) glBindBuffer(GL_ARRAY_BUFFER, prev_vbo);

    glDrawArrays(mode, first, count);
}
