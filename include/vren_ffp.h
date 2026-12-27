#ifndef VREN_FFP_H
#define VREN_FFP_H

/*
 * VitaRender Optional OpenGL ES 1.1 Fixed-Function Pipeline Layer (vren_ffp).
 *
 * Provides matrix stacks (MODELVIEW / PROJECTION / TEXTURE), client/VBO array
 * pointers, TexEnv, Alpha Test, Fog (eye-space linear/exp/exp2 and per-vertex
 * factor), and cached half4 Cg shader variants on top of VitaRender's ES 2.0 core.
 *
 * Uses vrenFfp* symbol names so it never collides with game-local ES1 wrappers
 * and is stripped completely via --gc-sections when unused.
 */

#include <stdbool.h>
#include <stdint.h>
#include "vren_gl.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Standard OpenGL ES 1.1 constants (guarded to avoid conflicts with game headers) */
#ifndef GL_MODELVIEW
#define GL_MODELVIEW            0x1700
#endif
#ifndef GL_PROJECTION
#define GL_PROJECTION           0x1701
#endif
#ifndef GL_TEXTURE
#define GL_TEXTURE              0x1702
#endif

#ifndef GL_VERTEX_ARRAY
#define GL_VERTEX_ARRAY         0x8074
#endif
#ifndef GL_NORMAL_ARRAY
#define GL_NORMAL_ARRAY         0x8075
#endif
#ifndef GL_COLOR_ARRAY
#define GL_COLOR_ARRAY          0x8076
#endif
#ifndef GL_TEXTURE_COORD_ARRAY
#define GL_TEXTURE_COORD_ARRAY  0x8078
#endif

#ifndef GL_ALPHA_TEST
#define GL_ALPHA_TEST           0x0BC0
#endif
#ifndef GL_FOG
#define GL_FOG                  0x0B60
#endif
#ifndef GL_FOG_DENSITY
#define GL_FOG_DENSITY          0x0B62
#endif
#ifndef GL_FOG_START
#define GL_FOG_START            0x0B63
#endif
#ifndef GL_FOG_END
#define GL_FOG_END              0x0B64
#endif
#ifndef GL_FOG_MODE
#define GL_FOG_MODE             0x0B65
#endif
#ifndef GL_FOG_COLOR
#define GL_FOG_COLOR            0x0B66
#endif
#ifndef GL_EXP
#define GL_EXP                  0x0800
#endif
#ifndef GL_EXP2
#define GL_EXP2                 0x0801
#endif

#ifndef GL_TEXTURE_ENV
#define GL_TEXTURE_ENV          0x2300
#endif
#ifndef GL_TEXTURE_ENV_MODE
#define GL_TEXTURE_ENV_MODE     0x2200
#endif
#ifndef GL_TEXTURE_ENV_COLOR
#define GL_TEXTURE_ENV_COLOR    0x2201
#endif
#ifndef GL_MODULATE
#define GL_MODULATE             0x2100
#endif
#ifndef GL_DECAL
#define GL_DECAL                0x2101
#endif
#ifndef GL_ADD
#define GL_ADD                  0x0104
#endif

/* Lifecycle & state synchronization */
void vrenFfpReset(void);
void vrenFfpInvalidateState(void);
void vrenFfpShutdown(void);

/* Matrix stacks (MODELVIEW=16, PROJECTION=4, TEXTURE=4 per unit x 2 units) */
void vrenFfpMatrixMode(GLenum mode);
void vrenFfpPushMatrix(void);
void vrenFfpPopMatrix(void);
void vrenFfpLoadIdentity(void);
void vrenFfpLoadMatrixf(const GLfloat *m);
void vrenFfpMultMatrixf(const GLfloat *m);
void vrenFfpOrthof(GLfloat left, GLfloat right, GLfloat bottom, GLfloat top, GLfloat zNear, GLfloat zFar);
void vrenFfpFrustumf(GLfloat left, GLfloat right, GLfloat bottom, GLfloat top, GLfloat zNear, GLfloat zFar);
void vrenFfpTranslatef(GLfloat x, GLfloat y, GLfloat z);
void vrenFfpRotatef(GLfloat angle_deg, GLfloat x, GLfloat y, GLfloat z);
void vrenFfpScalef(GLfloat x, GLfloat y, GLfloat z);
void vrenFfpGetMatrixf(GLenum mode, GLfloat out16[16]);

/* Optional premultiplied clip-space projection adjustment (pass NULL to disable) */
void vrenFfpSetProjectionAdjust(const GLfloat *m16);

/* Direct precomputed matrix upload (for ES1 wrappers that keep their own matrix stacks
 * for glGet* / CPU skinning; skips internal proj*mv multiplication). */
void vrenFfpSetMvpMatrix(const GLfloat mvp16[16]);
void vrenFfpSetProjMatrix(const GLfloat proj16[16]);
void vrenFfpSetModelViewMatrix(const GLfloat mv16[16]);
void vrenFfpSetTexMatrix0(const GLfloat *tex16); /* NULL = identity */

/* Optional CPU-baked ModelView sprite/quad batcher (default disabled).
 * Coalesces consecutive client-array triangle/strip/fan draws across affine
 * ModelView matrix and constant glColor changes into a single draw call. */
void vrenFfpSetBatching(bool enable);
bool vrenFfpGetBatching(void);
void vrenFfpFlushBatch(void);

/* Fixed-function material/color, texturing, alpha test & fog state */
void vrenFfpColor4f(GLfloat r, GLfloat g, GLfloat b, GLfloat a);
void vrenFfpColor4ub(GLubyte r, GLubyte g, GLubyte b, GLubyte a);
void vrenFfpSetTexture2DEnable(int unit, bool enable);
void vrenFfpClientActiveTexture(GLenum texture);
void vrenFfpTexEnvMode(int unit, GLenum mode);
void vrenFfpTexEnvColor(int unit, const GLfloat rgba[4]);
void vrenFfpSetAlphaTest(bool enable);
void vrenFfpAlphaFunc(GLenum func, GLclampf ref);
void vrenFfpSetFog(bool enable);
void vrenFfpFogf(GLenum pname, GLfloat param);
void vrenFfpFogfv(GLenum pname, const GLfloat *params);

/* Client / VBO vertex array pointers (uses currently bound GL_ARRAY_BUFFER) */
void vrenFfpEnableClientState(GLenum array);
void vrenFfpDisableClientState(GLenum array);
void vrenFfpVertexPointer(GLint size, GLenum type, GLsizei stride, const GLvoid *ptr);
void vrenFfpColorPointer(GLint size, GLenum type, GLsizei stride, const GLvoid *ptr);
void vrenFfpTexCoordPointer(GLint size, GLenum type, GLsizei stride, const GLvoid *ptr);
void vrenFfpNormalPointer(GLenum type, GLsizei stride, const GLvoid *ptr);

/* Bind the matching cached Cg program & upload dirty uniforms (returns false on compile failure).
 * Attribute slots bound by the shader: 0=aPos, 1=aCol, 2=aUv0, 3=aUv1 (or aFog in vtx-fog mode). */
bool vrenFfpPrepareBind(bool has_col, bool has_tex0, bool has_tex1,
                        bool has_vtx_fog, const GLfloat *vtx_fog_rgb);

/* Draw calls using the active FFP state and cached Cg shader variants */
void vrenFfpDrawArrays(GLenum mode, GLint first, GLsizei count);
void vrenFfpDrawElements(GLenum mode, GLsizei count, GLenum type, const GLvoid *indices);

/* Fast path for explicit per-vertex 1D fog factor (0=full fog, 1=no fog) */
void vrenFfpDrawArraysVertexFog(GLenum mode, GLint first, GLsizei count,
                                GLsizei fog_stride, const GLvoid *fog_ptr,
                                const GLfloat fog_rgb[3]);

#ifdef __cplusplus
}
#endif

#endif /* VREN_FFP_H */
