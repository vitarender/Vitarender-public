#include "vren_internal.h"

#include <arm_neon.h>
#include <stdlib.h>
#include <string.h>

/*
 * VitaRender pipeline state machine, buffer objects, uniforms, sampler binding,
 * and draw submission directly targeting SceGxm.
 */

static SceGxmDepthFunc mapDepthFunc(GLenum f) {
    switch (f) {
        case GL_NEVER:    return SCE_GXM_DEPTH_FUNC_NEVER;
        case GL_LESS:     return SCE_GXM_DEPTH_FUNC_LESS;
        case GL_EQUAL:    return SCE_GXM_DEPTH_FUNC_EQUAL;
        case GL_LEQUAL:   return SCE_GXM_DEPTH_FUNC_LESS_EQUAL;
        case GL_GREATER:  return SCE_GXM_DEPTH_FUNC_GREATER;
        case GL_NOTEQUAL: return SCE_GXM_DEPTH_FUNC_NOT_EQUAL;
        case GL_GEQUAL:   return SCE_GXM_DEPTH_FUNC_GREATER_EQUAL;
        case GL_ALWAYS:   return SCE_GXM_DEPTH_FUNC_ALWAYS;
        default:          return SCE_GXM_DEPTH_FUNC_LESS;
    }
}

static SceGxmStencilFunc mapStencilFunc(GLenum f) {
    switch (f) {
        case GL_NEVER:    return SCE_GXM_STENCIL_FUNC_NEVER;
        case GL_LESS:     return SCE_GXM_STENCIL_FUNC_LESS;
        case GL_EQUAL:    return SCE_GXM_STENCIL_FUNC_EQUAL;
        case GL_LEQUAL:   return SCE_GXM_STENCIL_FUNC_LESS_EQUAL;
        case GL_GREATER:  return SCE_GXM_STENCIL_FUNC_GREATER;
        case GL_NOTEQUAL: return SCE_GXM_STENCIL_FUNC_NOT_EQUAL;
        case GL_GEQUAL:   return SCE_GXM_STENCIL_FUNC_GREATER_EQUAL;
        case GL_ALWAYS:
        default:          return SCE_GXM_STENCIL_FUNC_ALWAYS;
    }
}

static SceGxmStencilOp mapStencilOp(GLenum op) {
    switch (op) {
        case GL_ZERO:      return SCE_GXM_STENCIL_OP_ZERO;
        case GL_REPLACE:   return SCE_GXM_STENCIL_OP_REPLACE;
        case GL_INCR:      return SCE_GXM_STENCIL_OP_INCR;
        case GL_DECR:      return SCE_GXM_STENCIL_OP_DECR;
        case GL_INVERT:    return SCE_GXM_STENCIL_OP_INVERT;
        case GL_INCR_WRAP: return SCE_GXM_STENCIL_OP_INCR_WRAP;
        case GL_DECR_WRAP: return SCE_GXM_STENCIL_OP_DECR_WRAP;
        case GL_KEEP:
        default:           return SCE_GXM_STENCIL_OP_KEEP;
    }
}

static SceGxmBlendFactor mapBlendFactor(GLenum f) {
    switch (f) {
        case GL_ZERO:                return SCE_GXM_BLEND_FACTOR_ZERO;
        case GL_ONE:                 return SCE_GXM_BLEND_FACTOR_ONE;
        case GL_SRC_COLOR:           return SCE_GXM_BLEND_FACTOR_SRC_COLOR;
        case GL_ONE_MINUS_SRC_COLOR: return SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
        case GL_SRC_ALPHA:           return SCE_GXM_BLEND_FACTOR_SRC_ALPHA;
        case GL_ONE_MINUS_SRC_ALPHA: return SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        case GL_DST_ALPHA:           return SCE_GXM_BLEND_FACTOR_DST_ALPHA;
        case GL_ONE_MINUS_DST_ALPHA: return SCE_GXM_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
        case GL_DST_COLOR:           return SCE_GXM_BLEND_FACTOR_DST_COLOR;
        case GL_ONE_MINUS_DST_COLOR: return SCE_GXM_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
        case GL_SRC_ALPHA_SATURATE:  return SCE_GXM_BLEND_FACTOR_SRC_ALPHA_SATURATE;
        default:                     return SCE_GXM_BLEND_FACTOR_ONE;
    }
}

static SceGxmBlendFunc mapBlendEq(GLenum eq) {
    switch (eq) {
        case GL_FUNC_ADD:              return SCE_GXM_BLEND_FUNC_ADD;
        case GL_MIN:                   return SCE_GXM_BLEND_FUNC_MIN;
        case GL_MAX:                   return SCE_GXM_BLEND_FUNC_MAX;
        case GL_FUNC_SUBTRACT:         return SCE_GXM_BLEND_FUNC_SUBTRACT;
        case GL_FUNC_REVERSE_SUBTRACT: return SCE_GXM_BLEND_FUNC_REVERSE_SUBTRACT;
        default:                       return SCE_GXM_BLEND_FUNC_ADD;
    }
}

static SceGxmPrimitiveType mapPrimitive(GLenum mode) {
    switch (mode) {
        case GL_POINTS:         return SCE_GXM_PRIMITIVE_POINTS;
        case GL_LINES:          return SCE_GXM_PRIMITIVE_LINES;
        case GL_TRIANGLE_STRIP: return SCE_GXM_PRIMITIVE_TRIANGLE_STRIP;
        case GL_TRIANGLE_FAN:   return SCE_GXM_PRIMITIVE_TRIANGLE_FAN;
        case GL_TRIANGLES:
        default:                return SCE_GXM_PRIMITIVE_TRIANGLES;
    }
}

static SceGxmAttributeFormat mapAttribFormat(GLenum type, GLboolean normalized) {
    switch (type) {
        case GL_FLOAT:          return SCE_GXM_ATTRIBUTE_FORMAT_F32;
        case GL_HALF_FLOAT:     return SCE_GXM_ATTRIBUTE_FORMAT_F16;
        case GL_UNSIGNED_BYTE:  return normalized ? SCE_GXM_ATTRIBUTE_FORMAT_U8N  : SCE_GXM_ATTRIBUTE_FORMAT_U8;
        case GL_BYTE:           return normalized ? SCE_GXM_ATTRIBUTE_FORMAT_S8N  : SCE_GXM_ATTRIBUTE_FORMAT_S8;
        case GL_UNSIGNED_SHORT: return normalized ? SCE_GXM_ATTRIBUTE_FORMAT_U16N : SCE_GXM_ATTRIBUTE_FORMAT_U16;
        case GL_SHORT:          return normalized ? SCE_GXM_ATTRIBUTE_FORMAT_S16N : SCE_GXM_ATTRIBUTE_FORMAT_S16;
        default:                return SCE_GXM_ATTRIBUTE_FORMAT_F32;
    }
}

static uint32_t glTypeSize(GLenum type) {
    switch (type) {
        case GL_BYTE:
        case GL_UNSIGNED_BYTE:  return 1u;
        case GL_SHORT:
        case GL_UNSIGNED_SHORT:
        case GL_HALF_FLOAT:     return 2u;
        case GL_INT:
        case GL_UNSIGNED_INT:
        case GL_FLOAT:
        default:                return 4u;
    }
}

void vrenStateReset(uint32_t fb_w, uint32_t fb_h) {
    VrenState *st = &g_vren.st;
    memset(st, 0, sizeof(*st));
    st->last_error    = GL_NO_ERROR;
    st->vp_x          = 0;
    st->vp_y          = 0;
    st->vp_w          = (GLsizei)fb_w;
    st->vp_h          = (GLsizei)fb_h;
    st->depth_near    = 0.0f;
    st->depth_far     = 1.0f;
    st->sc_x          = 0;
    st->sc_y          = 0;
    st->sc_w          = (GLsizei)fb_w;
    st->sc_h          = (GLsizei)fb_h;
    st->clear_depth   = 1.0f;
    st->clear_stencil = 0;
    st->depth_func     = GL_LESS;
    st->depth_mask     = true;
    st->stencil_test   = false;
    st->stencil_func   = GL_ALWAYS;
    st->stencil_ref    = 0;
    st->stencil_mask   = 0xFFu;
    st->stencil_wmask  = 0xFFu;
    st->stencil_sfail  = GL_KEEP;
    st->stencil_dpfail = GL_KEEP;
    st->stencil_dppass = GL_KEEP;
    st->cull_mode      = GL_BACK;
    st->front_face    = GL_CCW;
    st->polygon_mode  = GL_FILL;
    st->line_width    = 1.0f;
    st->point_size    = 1.0f;
    st->color_mask    = SCE_GXM_COLOR_MASK_ALL;
    st->blend_src_rgb = GL_ONE;
    st->blend_dst_rgb = GL_ZERO;
    st->blend_src_a   = GL_ONE;
    st->blend_dst_a   = GL_ZERO;
    st->blend_eq_rgb  = GL_FUNC_ADD;
    st->blend_eq_a    = GL_FUNC_ADD;
    st->unpack_align  = 4;
    st->pack_align    = 4;
    st->dirty_mask          = VREN_DIRTY_ALL;
    st->blend_dirty         = true;
    st->attrib_layout_dirty = true;
    st->attrib_ptr_gen      = 1u;
    st->attrib_fmt_gen      = 1u;
    g_vren.batch_layout_valid  = false;
    g_vren.cached_vp_valid     = false;
    g_vren.cached_cli_vp_valid = false;
    g_vren.cached_cli_vp       = NULL;
    g_vren.cached_fp           = NULL;
    if (g_vren.tex_bind_gen == 0u) g_vren.tex_bind_gen = 1u;
    vrenGxmInvalidateBindings();
}

void vrenGxmInvalidateBindings(void) {
    g_vren.cur_vp           = NULL;
    g_vren.cur_fp           = NULL;
    g_vren.cur_v_ubuf_prog  = 0;
    g_vren.cur_f_ubuf_prog  = 0;
    g_vren.cur_sampler_prog = 0;
    g_vren.cur_sampler_gen  = 0;
    g_vren.cur_poly_mode    = 0xFFFFFFFFu;
    g_vren.cur_point_line_w = 0u;
    memset(g_vren.cur_frag_tex,   0, sizeof(g_vren.cur_frag_tex));
    memset(g_vren.cur_vtx_tex,    0, sizeof(g_vren.cur_vtx_tex));
    memset(g_vren.cur_stream_ptr, 0, sizeof(g_vren.cur_stream_ptr));
}

/* Fast NEON-accelerated copy from cached CPU memory into uncached GPU-mapped RAM */
static inline void fastCopyUbuf(void *dst_p, const void *src_p, uint32_t bytes) {
    uint8_t       *dst = (uint8_t *)dst_p;
    const uint8_t *src = (const uint8_t *)src_p;
    while (bytes >= 64u) {
        uint32x4_t q0 = vld1q_u32((const uint32_t *)(src +  0));
        uint32x4_t q1 = vld1q_u32((const uint32_t *)(src + 16));
        uint32x4_t q2 = vld1q_u32((const uint32_t *)(src + 32));
        uint32x4_t q3 = vld1q_u32((const uint32_t *)(src + 48));
        vst1q_u32((uint32_t *)(dst +  0), q0);
        vst1q_u32((uint32_t *)(dst + 16), q1);
        vst1q_u32((uint32_t *)(dst + 32), q2);
        vst1q_u32((uint32_t *)(dst + 48), q3);
        src += 64; dst += 64; bytes -= 64u;
    }
    while (bytes >= 16u) {
        vst1q_u32((uint32_t *)dst, vld1q_u32((const uint32_t *)src));
        src += 16; dst += 16; bytes -= 16u;
    }
    if (bytes > 0) memcpy(dst, src, bytes);
}

SceGxmBlendInfo vrenStateBuildBlendInfo(void) {
    VrenState *st = &g_vren.st;
    if (!st->blend_dirty) return st->cached_blend;
    SceGxmBlendInfo bi;
    memset(&bi, 0, sizeof(bi));
    bi.colorMask = st->color_mask;
    if (st->blend_enabled && (g_vren.in_splash || !g_vren.ov.force_opaque)) {
        bi.colorFunc = mapBlendEq(st->blend_eq_rgb);
        bi.alphaFunc = mapBlendEq(st->blend_eq_a);
        bi.colorSrc  = mapBlendFactor(st->blend_src_rgb);
        bi.colorDst  = mapBlendFactor(st->blend_dst_rgb);
        bi.alphaSrc  = mapBlendFactor(st->blend_src_a);
        bi.alphaDst  = mapBlendFactor(st->blend_dst_a);
    } else {
        bi.colorFunc = SCE_GXM_BLEND_FUNC_NONE;
        bi.alphaFunc = SCE_GXM_BLEND_FUNC_NONE;
        bi.colorSrc  = SCE_GXM_BLEND_FACTOR_ONE;
        bi.colorDst  = SCE_GXM_BLEND_FACTOR_ZERO;
        bi.alphaSrc  = SCE_GXM_BLEND_FACTOR_ONE;
        bi.alphaDst  = SCE_GXM_BLEND_FACTOR_ZERO;
    }
    st->cached_blend = bi;
    memcpy(&st->cached_blend_key, &bi, sizeof(st->cached_blend_key));
    st->blend_dirty  = false;
    return bi;
}

static inline bool activeTargetHasDepthStencil(void) {
    return g_vren.scene_has_ds;
}

static inline bool isScissorTileAligned(int x0, int y0, int x1, int y1, uint32_t rt_w, uint32_t rt_h) {
    uint32_t rx1 = (uint32_t)(x1 + 1);
    uint32_t ry1 = (uint32_t)(y1 + 1);
    return (((uint32_t)x0 & 31u) == 0u) &&
           (((uint32_t)y0 & 31u) == 0u) &&
           ((rx1 & 31u) == 0u || rx1 >= rt_w) &&
           ((ry1 & 31u) == 0u || ry1 >= rt_h);
}

static bool emitScissorStencilMask(uint32_t rt_w, uint32_t rt_h, int x0, int y0, int x1, int y1);
static bool clearScissorStencilBit(uint32_t rt_w, uint32_t rt_h);

void vrenStateApplyToGxm(void) {
    VrenState *st = &g_vren.st;
    SceGxmContext *ctx = g_vren.gxm_ctx;
    uint32_t dirty = st->dirty_mask;
    if (!ctx || dirty == 0) return;

    uint32_t rt_w = g_vren.fb_width;
    uint32_t rt_h = g_vren.fb_height;
    bool is_fbo   = false;
    if (dirty & (VREN_DIRTY_VIEWPORT | VREN_DIRTY_SCISSOR | VREN_DIRTY_CULL | VREN_DIRTY_STENCIL)) {
        vrenGxmGetActiveTargetSize(&rt_w, &rt_h, &is_fbo);
    }

    /* Evaluate scissor first: unaligned scissor rects write bit 0x80 into the S8D24 stencil
     * buffer for 1-pixel exact clipping while sceGxmSetRegionClip culls outer 32x32 tiles. */
    if (dirty & (VREN_DIRTY_SCISSOR | VREN_DIRTY_STENCIL)) {
        bool prev_mask_active  = g_vren.scissor_mask_active;
        bool want_scissor_mask = false;
        int  sc_x0 = 0, sc_y0 = 0, sc_x1 = -1, sc_y1 = -1;

        bool stencil_compat = !st->stencil_test ||
                              (st->stencil_func == GL_ALWAYS) ||
                              (st->stencil_func == GL_EQUAL && st->stencil_sfail == GL_KEEP);

        if (st->scissor_enabled) {
            sc_x0 = st->sc_x;
            sc_y0 = is_fbo ? st->sc_y : ((int)rt_h - (st->sc_y + st->sc_h));
            sc_x1 = sc_x0 + st->sc_w - 1;
            sc_y1 = sc_y0 + st->sc_h - 1;
            if (sc_x0 < 0) sc_x0 = 0;
            if (sc_y0 < 0) sc_y0 = 0;
            if (sc_x1 >= (int)rt_w) sc_x1 = (int)rt_w - 1;
            if (sc_y1 >= (int)rt_h) sc_y1 = (int)rt_h - 1;

            if (sc_x1 < sc_x0 || sc_y1 < sc_y0) {
                if (dirty & VREN_DIRTY_SCISSOR) {
                    sceGxmSetRegionClip(ctx, SCE_GXM_REGION_CLIP_ALL, 0, 0, rt_w - 1u, rt_h - 1u);
                }
            } else {
                if (dirty & VREN_DIRTY_SCISSOR) {
                    sceGxmSetRegionClip(ctx, SCE_GXM_REGION_CLIP_OUTSIDE,
                                        (uint32_t)sc_x0, (uint32_t)sc_y0,
                                        (uint32_t)sc_x1, (uint32_t)sc_y1);
                }
                if (stencil_compat && !isScissorTileAligned(sc_x0, sc_y0, sc_x1, sc_y1, rt_w, rt_h)) {
                    if (!g_vren.scene_has_ds && g_vren.scene_fbo != 0 &&
                        g_vren.scene_fbo < VREN_MAX_FBOS && g_vren.fbos[g_vren.scene_fbo].used) {
                        g_vren.fbos[g_vren.scene_fbo].need_aux_ds = true;
                        if (!g_vren.drew_in_scene) {
                            vrenGxmEndCurrentScene();
                            vrenGxmEnsureScene();
                            ctx   = g_vren.gxm_ctx;
                            dirty = st->dirty_mask;
                            sceGxmSetRegionClip(ctx, SCE_GXM_REGION_CLIP_OUTSIDE,
                                                (uint32_t)sc_x0, (uint32_t)sc_y0,
                                                (uint32_t)sc_x1, (uint32_t)sc_y1);
                        }
                    }
                    if (g_vren.scene_has_ds) {
                        want_scissor_mask = true;
                    }
                }
            }
        } else if (dirty & VREN_DIRTY_SCISSOR) {
            sceGxmSetRegionClip(ctx, SCE_GXM_REGION_CLIP_NONE, 0, 0, rt_w - 1u, rt_h - 1u);
        }

        if (want_scissor_mask) {
            bool rect_changed = !g_vren.scissor_mask_valid ||
                                g_vren.scissor_mask_rect[0] != sc_x0 ||
                                g_vren.scissor_mask_rect[1] != sc_y0 ||
                                g_vren.scissor_mask_rect[2] != sc_x1 ||
                                g_vren.scissor_mask_rect[3] != sc_y1;
            if (rect_changed) {
                if (!(dirty & VREN_DIRTY_SCISSOR)) {
                    sceGxmSetRegionClip(ctx, SCE_GXM_REGION_CLIP_OUTSIDE,
                                        (uint32_t)sc_x0, (uint32_t)sc_y0,
                                        (uint32_t)sc_x1, (uint32_t)sc_y1);
                }
                if (emitScissorStencilMask(rt_w, rt_h, sc_x0, sc_y0, sc_x1, sc_y1)) {
                    dirty |= VREN_DIRTY_VIEWPORT | VREN_DIRTY_DEPTH | VREN_DIRTY_CULL |
                             VREN_DIRTY_POLY | VREN_DIRTY_BIAS | VREN_DIRTY_STENCIL;
                    g_vren.scissor_mask_active = true;
                } else {
                    g_vren.scissor_mask_active = false;
                }
            } else {
                g_vren.scissor_mask_active = true;
            }
        } else {
            g_vren.scissor_mask_active = false;
            if (st->stencil_test && g_vren.scissor_bit_dirty && activeTargetHasDepthStencil()) {
                if (clearScissorStencilBit(rt_w, rt_h)) {
                    dirty |= VREN_DIRTY_VIEWPORT | VREN_DIRTY_DEPTH | VREN_DIRTY_CULL |
                             VREN_DIRTY_POLY | VREN_DIRTY_BIAS | VREN_DIRTY_STENCIL;
                    if (st->scissor_enabled) {
                        if (sc_x1 < sc_x0 || sc_y1 < sc_y0) {
                            sceGxmSetRegionClip(ctx, SCE_GXM_REGION_CLIP_ALL, 0, 0, rt_w - 1u, rt_h - 1u);
                        } else {
                            sceGxmSetRegionClip(ctx, SCE_GXM_REGION_CLIP_OUTSIDE,
                                                (uint32_t)sc_x0, (uint32_t)sc_y0,
                                                (uint32_t)sc_x1, (uint32_t)sc_y1);
                        }
                    }
                }
            }
        }

        if (g_vren.scissor_mask_active != prev_mask_active) {
            dirty |= VREN_DIRTY_STENCIL;
        }
    }

    if (dirty & VREN_DIRTY_VIEWPORT) {
        float x_scale = 0.5f * (float)st->vp_w;
        float x_off   = (float)st->vp_x + x_scale;
        float y_scale, y_off;
        if (is_fbo) {
            y_scale = 0.5f * (float)st->vp_h;
            y_off   = (float)st->vp_y + y_scale;
        } else {
            y_scale = -0.5f * (float)st->vp_h;
            y_off   = (float)((int)rt_h - st->vp_y) + y_scale;
        }
        float z_scale = 0.5f * (st->depth_far - st->depth_near);
        float z_off   = 0.5f * (st->depth_far + st->depth_near);

        sceGxmSetViewportEnable(ctx, SCE_GXM_VIEWPORT_ENABLED);
        vrenGxmSetViewportVfp(ctx, x_off, x_scale, y_off, y_scale, z_off, z_scale);
    }

    if (dirty & VREN_DIRTY_DEPTH) {
        bool eff_depth = st->depth_test && (g_vren.in_splash || !g_vren.ov.depth_disable);
        SceGxmDepthFunc df = eff_depth ? mapDepthFunc(st->depth_func) : SCE_GXM_DEPTH_FUNC_ALWAYS;
        SceGxmDepthWriteMode dw = (eff_depth && st->depth_mask) ? SCE_GXM_DEPTH_WRITE_ENABLED : SCE_GXM_DEPTH_WRITE_DISABLED;
        sceGxmSetFrontDepthFunc(ctx, df);
        sceGxmSetBackDepthFunc(ctx, df);
        sceGxmSetFrontDepthWriteEnable(ctx, dw);
        sceGxmSetBackDepthWriteEnable(ctx, dw);
    }

    if (dirty & VREN_DIRTY_CULL) {
        SceGxmCullMode cm = SCE_GXM_CULL_NONE;
        if (st->cull_enabled && (g_vren.in_splash || g_vren.ov.cull_override != 1)) {
            /* GL_FRONT_AND_BACK is handled in submitDraw: GXM cannot cull both faces. */
            if (st->cull_mode != GL_FRONT_AND_BACK) {
                bool cull_back = (st->cull_mode == GL_BACK);
                bool ccw_front = (st->front_face == GL_CCW);
                bool want_cw   = (cull_back == ccw_front);
                if (is_fbo) want_cw = !want_cw;
                if (!g_vren.in_splash && g_vren.ov.cull_override == 2) want_cw = !want_cw;
                cm = want_cw ? SCE_GXM_CULL_CW : SCE_GXM_CULL_CCW;
            }
        }
        sceGxmSetCullMode(ctx, cm);
    }

    if (dirty & VREN_DIRTY_POLY) {
        g_vren.cur_poly_mode    = 0xFFFFFFFFu;
        g_vren.cur_point_line_w = 0u;
        sceGxmSetFrontFragmentProgramEnable(ctx, SCE_GXM_FRAGMENT_PROGRAM_ENABLED);
        sceGxmSetBackFragmentProgramEnable(ctx, SCE_GXM_FRAGMENT_PROGRAM_ENABLED);
    }

    if (dirty & VREN_DIRTY_BIAS) {
        if (st->poly_offset_enabled) {
            sceGxmSetFrontDepthBias(ctx, (int)st->poly_offset_factor, (int)st->poly_offset_units);
            sceGxmSetBackDepthBias(ctx, (int)st->poly_offset_factor, (int)st->poly_offset_units);
        } else {
            sceGxmSetFrontDepthBias(ctx, 0, 0);
            sceGxmSetBackDepthBias(ctx, 0, 0);
        }
    }

    if (dirty & VREN_DIRTY_STENCIL) {
        if (st->stencil_test) {
            SceGxmStencilFunc sf    = mapStencilFunc(st->stencil_func);
            SceGxmStencilOp   op_sf = mapStencilOp(st->stencil_sfail);
            SceGxmStencilOp   op_df = mapStencilOp(st->stencil_dpfail);
            SceGxmStencilOp   op_dp = mapStencilOp(st->stencil_dppass);
            uint8_t cmask = (uint8_t)(st->stencil_mask & 0xFFu);
            uint8_t wmask = (uint8_t)(st->stencil_wmask & 0xFFu);
            uint8_t sref  = (uint8_t)((st->stencil_ref < 0) ? 0 : (st->stencil_ref > 255 ? 255 : st->stencil_ref));
            if (g_vren.scissor_mask_active) {
                wmask &= 0x7Fu;
                if (st->stencil_func == GL_ALWAYS) {
                    sf    = SCE_GXM_STENCIL_FUNC_EQUAL;
                    op_sf = SCE_GXM_STENCIL_OP_KEEP;
                    cmask = 0x80u;
                    sref  = (uint8_t)((sref & 0x7Fu) | 0x80u);
                } else if (st->stencil_func == GL_EQUAL) {
                    sf    = SCE_GXM_STENCIL_FUNC_EQUAL;
                    cmask = (uint8_t)((cmask & 0x7Fu) | 0x80u);
                    sref  = (uint8_t)((sref & 0x7Fu) | 0x80u);
                }
            }
            sceGxmSetFrontStencilFunc(ctx, sf, op_sf, op_df, op_dp, cmask, wmask);
            sceGxmSetBackStencilFunc(ctx,  sf, op_sf, op_df, op_dp, cmask, wmask);
            sceGxmSetFrontStencilRef(ctx, sref);
            sceGxmSetBackStencilRef(ctx,  sref);
        } else if (g_vren.scissor_mask_active) {
            sceGxmSetFrontStencilFunc(ctx, SCE_GXM_STENCIL_FUNC_EQUAL,
                                      SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP,
                                      0x80u, 0x00u);
            sceGxmSetBackStencilFunc(ctx,  SCE_GXM_STENCIL_FUNC_EQUAL,
                                      SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP,
                                      0x80u, 0x00u);
            sceGxmSetFrontStencilRef(ctx, 0x80u);
            sceGxmSetBackStencilRef(ctx,  0x80u);
        } else {
            sceGxmSetFrontStencilFunc(ctx, SCE_GXM_STENCIL_FUNC_ALWAYS,
                                      SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP,
                                      0xFFu, 0x00u);
            sceGxmSetBackStencilFunc(ctx,  SCE_GXM_STENCIL_FUNC_ALWAYS,
                                      SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP,
                                      0xFFu, 0x00u);
            sceGxmSetFrontStencilRef(ctx, 0u);
            sceGxmSetBackStencilRef(ctx,  0u);
        }
    }

    st->dirty_mask = 0;
}

/* --- GL State API --- */

void glEnable(GLenum cap) {
    switch (cap) {
        case GL_DEPTH_TEST:
            if (!g_vren.st.depth_test) { vrenBatchFlushIfPending(); g_vren.st.depth_test = true; g_vren.st.dirty_mask |= VREN_DIRTY_DEPTH; }
            break;
        case GL_STENCIL_TEST:
            if (!g_vren.st.stencil_test) { vrenBatchFlushIfPending(); g_vren.st.stencil_test = true; g_vren.st.dirty_mask |= VREN_DIRTY_STENCIL; }
            break;
        case GL_CULL_FACE:
            if (!g_vren.st.cull_enabled) { vrenBatchFlushIfPending(); g_vren.st.cull_enabled = true; g_vren.st.dirty_mask |= VREN_DIRTY_CULL; }
            break;
        case GL_BLEND:
            if (!g_vren.st.blend_enabled) { vrenBatchFlushIfPending(); g_vren.st.blend_enabled = true; g_vren.st.blend_dirty = true; }
            break;
        case GL_SCISSOR_TEST:
            if (!g_vren.st.scissor_enabled) { vrenBatchFlushIfPending(); g_vren.st.scissor_enabled = true; g_vren.st.dirty_mask |= VREN_DIRTY_SCISSOR; }
            break;
        case GL_POLYGON_OFFSET_FILL:
            if (!g_vren.st.poly_offset_enabled) { vrenBatchFlushIfPending(); g_vren.st.poly_offset_enabled = true; g_vren.st.dirty_mask |= VREN_DIRTY_BIAS; }
            break;
        default: break;
    }
}

void glDisable(GLenum cap) {
    switch (cap) {
        case GL_DEPTH_TEST:
            if (g_vren.st.depth_test) { vrenBatchFlushIfPending(); g_vren.st.depth_test = false; g_vren.st.dirty_mask |= VREN_DIRTY_DEPTH; }
            break;
        case GL_STENCIL_TEST:
            if (g_vren.st.stencil_test) { vrenBatchFlushIfPending(); g_vren.st.stencil_test = false; g_vren.st.dirty_mask |= VREN_DIRTY_STENCIL; }
            break;
        case GL_CULL_FACE:
            if (g_vren.st.cull_enabled) { vrenBatchFlushIfPending(); g_vren.st.cull_enabled = false; g_vren.st.dirty_mask |= VREN_DIRTY_CULL; }
            break;
        case GL_BLEND:
            if (g_vren.st.blend_enabled) { vrenBatchFlushIfPending(); g_vren.st.blend_enabled = false; g_vren.st.blend_dirty = true; }
            break;
        case GL_SCISSOR_TEST:
            if (g_vren.st.scissor_enabled) { vrenBatchFlushIfPending(); g_vren.st.scissor_enabled = false; g_vren.st.dirty_mask |= VREN_DIRTY_SCISSOR; }
            break;
        case GL_POLYGON_OFFSET_FILL:
            if (g_vren.st.poly_offset_enabled) { vrenBatchFlushIfPending(); g_vren.st.poly_offset_enabled = false; g_vren.st.dirty_mask |= VREN_DIRTY_BIAS; }
            break;
        default: break;
    }
}

GLboolean glIsEnabled(GLenum cap) {
    switch (cap) {
        case GL_DEPTH_TEST:          return g_vren.st.depth_test          ? GL_TRUE : GL_FALSE;
        case GL_STENCIL_TEST:        return g_vren.st.stencil_test        ? GL_TRUE : GL_FALSE;
        case GL_CULL_FACE:           return g_vren.st.cull_enabled        ? GL_TRUE : GL_FALSE;
        case GL_BLEND:               return g_vren.st.blend_enabled       ? GL_TRUE : GL_FALSE;
        case GL_SCISSOR_TEST:        return g_vren.st.scissor_enabled     ? GL_TRUE : GL_FALSE;
        case GL_POLYGON_OFFSET_FILL: return g_vren.st.poly_offset_enabled ? GL_TRUE : GL_FALSE;
        default:                     return GL_FALSE;
    }
}

GLenum glGetError(void) {
    GLenum e = g_vren.st.last_error;
    g_vren.st.last_error = GL_NO_ERROR;
    return e;
}

const GLubyte *glGetString(GLenum name) {
    switch (name) {
        case GL_VENDOR:   return (const GLubyte *)"VitaRender";
        case GL_RENDERER: return (const GLubyte *)"VitaRender (PowerVR SGX543MP4+ / SceGxm)";
        case GL_VERSION:  return (const GLubyte *)"OpenGL ES 2.0 VitaRender 0.1.0";
        default:          return (const GLubyte *)"";
    }
}

void glGetIntegerv(GLenum pname, GLint *params) {
    if (!params) return;
    switch (pname) {
        case GL_MAX_TEXTURE_SIZE: *params = 4096; break;
        case GL_PACK_ALIGNMENT: *params = g_vren.st.pack_align; break;
        case GL_UNPACK_ALIGNMENT: *params = g_vren.st.unpack_align; break;
        case GL_VIEWPORT:
            params[0] = g_vren.st.vp_x;
            params[1] = g_vren.st.vp_y;
            params[2] = g_vren.st.vp_w;
            params[3] = g_vren.st.vp_h;
            break;
        default: *params = 0; break;
    }
}

void glPixelStorei(GLenum pname, GLint param) {
    if (pname != GL_PACK_ALIGNMENT && pname != GL_UNPACK_ALIGNMENT) {
        g_vren.st.last_error = GL_INVALID_ENUM;
        return;
    }
    if (param != 1 && param != 2 && param != 4 && param != 8) {
        g_vren.st.last_error = GL_INVALID_VALUE;
        return;
    }
    if (pname == GL_UNPACK_ALIGNMENT) g_vren.st.unpack_align = param;
    else                            g_vren.st.pack_align   = param;
}

void glViewport(GLint x, GLint y, GLsizei width, GLsizei height) {
    if (g_vren.st.vp_x == x && g_vren.st.vp_y == y &&
        g_vren.st.vp_w == width && g_vren.st.vp_h == height) return;
    vrenBatchFlushIfPending();
    g_vren.st.vp_x = x;
    g_vren.st.vp_y = y;
    g_vren.st.vp_w = width;
    g_vren.st.vp_h = height;
    g_vren.st.dirty_mask |= VREN_DIRTY_VIEWPORT;
}

void glScissor(GLint x, GLint y, GLsizei width, GLsizei height) {
    if (g_vren.st.sc_x == x && g_vren.st.sc_y == y &&
        g_vren.st.sc_w == width && g_vren.st.sc_h == height) return;
    vrenBatchFlushIfPending();
    g_vren.st.sc_x = x;
    g_vren.st.sc_y = y;
    g_vren.st.sc_w = width;
    g_vren.st.sc_h = height;
    g_vren.st.dirty_mask |= VREN_DIRTY_SCISSOR;
}

void glDepthRangef(GLclampf zNear, GLclampf zFar) {
    if (g_vren.st.depth_near == zNear && g_vren.st.depth_far == zFar) return;
    vrenBatchFlushIfPending();
    g_vren.st.depth_near = zNear;
    g_vren.st.depth_far  = zFar;
    g_vren.st.dirty_mask |= VREN_DIRTY_VIEWPORT;
}

void glDepthFunc(GLenum func) {
    if (g_vren.st.depth_func == func) return;
    vrenBatchFlushIfPending();
    g_vren.st.depth_func = func;
    g_vren.st.dirty_mask |= VREN_DIRTY_DEPTH;
}

void glDepthMask(GLboolean flag) {
    bool m = (flag != GL_FALSE);
    if (g_vren.st.depth_mask == m) return;
    vrenBatchFlushIfPending();
    g_vren.st.depth_mask = m;
    g_vren.st.dirty_mask |= VREN_DIRTY_DEPTH;
}

void glStencilFunc(GLenum func, GLint ref, GLuint mask) {
    if (g_vren.st.stencil_func == func && g_vren.st.stencil_ref == ref && g_vren.st.stencil_mask == mask) return;
    vrenBatchFlushIfPending();
    g_vren.st.stencil_func = func;
    g_vren.st.stencil_ref  = ref;
    g_vren.st.stencil_mask = mask;
    g_vren.st.dirty_mask  |= VREN_DIRTY_STENCIL;
}

void glStencilOp(GLenum sfail, GLenum dpfail, GLenum dppass) {
    if (g_vren.st.stencil_sfail == sfail && g_vren.st.stencil_dpfail == dpfail && g_vren.st.stencil_dppass == dppass) return;
    vrenBatchFlushIfPending();
    g_vren.st.stencil_sfail  = sfail;
    g_vren.st.stencil_dpfail = dpfail;
    g_vren.st.stencil_dppass = dppass;
    g_vren.st.dirty_mask    |= VREN_DIRTY_STENCIL;
}

void glStencilMask(GLuint mask) {
    if (g_vren.st.stencil_wmask == mask) return;
    vrenBatchFlushIfPending();
    g_vren.st.stencil_wmask = mask;
    g_vren.st.dirty_mask   |= VREN_DIRTY_STENCIL;
}

void glColorMask(GLboolean r, GLboolean g, GLboolean b, GLboolean a) {
    uint8_t m = 0;
    if (r) m |= SCE_GXM_COLOR_MASK_R;
    if (g) m |= SCE_GXM_COLOR_MASK_G;
    if (b) m |= SCE_GXM_COLOR_MASK_B;
    if (a) m |= SCE_GXM_COLOR_MASK_A;
    if (g_vren.st.color_mask != m) {
        vrenBatchFlushIfPending();
        g_vren.st.color_mask  = m;
        g_vren.st.blend_dirty = true;
    }
}

void glCullFace(GLenum mode) {
    if (g_vren.st.cull_mode == mode) return;
    vrenBatchFlushIfPending();
    g_vren.st.cull_mode = mode;
    g_vren.st.dirty_mask |= VREN_DIRTY_CULL;
}

void glFrontFace(GLenum mode) {
    if (g_vren.st.front_face == mode) return;
    vrenBatchFlushIfPending();
    g_vren.st.front_face = mode;
    g_vren.st.dirty_mask |= VREN_DIRTY_CULL;
}

void glPolygonMode(GLenum face, GLenum mode) {
    (void)face;
    if (g_vren.st.polygon_mode == mode) return;
    vrenBatchFlushIfPending();
    g_vren.st.polygon_mode = mode;
    g_vren.st.dirty_mask |= VREN_DIRTY_POLY;
}

void glPolygonOffset(GLfloat factor, GLfloat units) {
    if (g_vren.st.poly_offset_factor == factor && g_vren.st.poly_offset_units == units) return;
    vrenBatchFlushIfPending();
    g_vren.st.poly_offset_factor = factor;
    g_vren.st.poly_offset_units  = units;
    g_vren.st.dirty_mask |= VREN_DIRTY_BIAS;
}

void glLineWidth(GLfloat width) {
    if (width <= 0.0f) { g_vren.st.last_error = GL_INVALID_VALUE; return; }
    if (g_vren.st.line_width == width) return;
    vrenBatchFlushIfPending();
    g_vren.st.line_width = width;
    g_vren.st.dirty_mask |= VREN_DIRTY_POLY;
}

void glPointSize(GLfloat size) {
    if (size <= 0.0f) { g_vren.st.last_error = GL_INVALID_VALUE; return; }
    if (g_vren.st.point_size == size) return;
    vrenBatchFlushIfPending();
    g_vren.st.point_size = size;
    g_vren.st.dirty_mask |= VREN_DIRTY_POLY;
}

void glBlendFunc(GLenum sfactor, GLenum dfactor) {
    if (g_vren.st.blend_src_rgb == sfactor && g_vren.st.blend_dst_rgb == dfactor &&
        g_vren.st.blend_src_a == sfactor && g_vren.st.blend_dst_a == dfactor) return;
    vrenBatchFlushIfPending();
    g_vren.st.blend_src_rgb = g_vren.st.blend_src_a = sfactor;
    g_vren.st.blend_dst_rgb = g_vren.st.blend_dst_a = dfactor;
    g_vren.st.blend_dirty = true;
}

void glBlendFuncSeparate(GLenum srcRGB, GLenum dstRGB, GLenum srcAlpha, GLenum dstAlpha) {
    if (g_vren.st.blend_src_rgb == srcRGB && g_vren.st.blend_dst_rgb == dstRGB &&
        g_vren.st.blend_src_a == srcAlpha && g_vren.st.blend_dst_a == dstAlpha) return;
    vrenBatchFlushIfPending();
    g_vren.st.blend_src_rgb = srcRGB;
    g_vren.st.blend_dst_rgb = dstRGB;
    g_vren.st.blend_src_a   = srcAlpha;
    g_vren.st.blend_dst_a   = dstAlpha;
    g_vren.st.blend_dirty   = true;
}

void glBlendEquation(GLenum mode) {
    if (g_vren.st.blend_eq_rgb == mode && g_vren.st.blend_eq_a == mode) return;
    vrenBatchFlushIfPending();
    g_vren.st.blend_eq_rgb = g_vren.st.blend_eq_a = mode;
    g_vren.st.blend_dirty  = true;
}

void glBlendEquationSeparate(GLenum modeRGB, GLenum modeAlpha) {
    if (g_vren.st.blend_eq_rgb == modeRGB && g_vren.st.blend_eq_a == modeAlpha) return;
    vrenBatchFlushIfPending();
    g_vren.st.blend_eq_rgb = modeRGB;
    g_vren.st.blend_eq_a   = modeAlpha;
    g_vren.st.blend_dirty  = true;
}

void glClearColor(GLclampf r, GLclampf g, GLclampf b, GLclampf a) {
    g_vren.st.clear_color[0] = r;
    g_vren.st.clear_color[1] = g;
    g_vren.st.clear_color[2] = b;
    g_vren.st.clear_color[3] = a;
}

void glClearDepthf(GLclampf depth) {
    g_vren.st.clear_depth = depth;
}

void glClearDepth(GLclampd depth) {
    g_vren.st.clear_depth = (float)depth;
}

void glClearStencil(GLint s) {
    g_vren.st.clear_stencil = s;
}

void glFinish(void) {
    vrenGxmEndCurrentScene();
    vrenFinish();
}

void glFlush(void) {
    vrenBatchFlushIfPending();
    /* Immediate SceGxm context submits per scene */
}

/* --- Buffer Objects --- */

void glGenBuffers(GLsizei n, GLuint *buffers) {
    if (n <= 0 || !buffers) return;
    GLuint hint = (g_vren.next_free_buf >= 1u && g_vren.next_free_buf < VREN_MAX_BUFFERS)
                  ? g_vren.next_free_buf : 1u;
    for (GLsizei k = 0; k < n; ++k) {
        buffers[k] = 0;
        GLuint found = 0u;
        for (GLuint i = hint; i < VREN_MAX_BUFFERS; ++i) {
            if (!g_vren.buffers[i].used) { found = i; break; }
        }
        if (!found) {
            for (GLuint i = 1u; i < hint; ++i) {
                if (!g_vren.buffers[i].used) { found = i; break; }
            }
        }
        if (found) {
            memset(&g_vren.buffers[found], 0, sizeof(VrenBufferObj));
            g_vren.buffers[found].used = true;
            buffers[k]                 = found;
            hint                       = (found + 1u < VREN_MAX_BUFFERS) ? (found + 1u) : 1u;
        }
    }
    g_vren.next_free_buf = hint;
}

void glDeleteBuffers(GLsizei n, const GLuint *buffers) {
    if (n <= 0 || !buffers) return;
    bool deleted_any = false;
    for (GLsizei k = 0; k < n; ++k) {
        GLuint id = buffers[k];
        if (id == 0 || id >= VREN_MAX_BUFFERS || !g_vren.buffers[id].used) continue;
        if (g_vren.buffers[id].data && !g_vren.buffers[id].external) {
            vrenDeferredFree(g_vren.buffers[id].data);
        }
        if (g_vren.st.bound_vbo == id) g_vren.st.bound_vbo = 0;
        if (g_vren.st.bound_ibo == id) g_vren.st.bound_ibo = 0;
        for (int i = 0; i < VREN_MAX_ATTRIBS; ++i) {
            if (g_vren.st.attribs[i].vbo_id == id) {
                g_vren.st.attribs[i].vbo_id  = 0;
                g_vren.st.attribs[i].pointer = NULL;
                if (g_vren.st.attribs[i].enabled) {
                    g_vren.st.client_attr_mask |= (uint16_t)(1u << i);
                }
                g_vren.st.attrib_layout_dirty = true;
                g_vren.st.attrib_ptr_gen++;
                g_vren.st.attrib_fmt_gen++;
            }
        }
        memset(&g_vren.buffers[id], 0, sizeof(VrenBufferObj));
        g_vren.cached_vp_valid = false;
        deleted_any            = true;
        if (g_vren.next_free_buf == 0u || id < g_vren.next_free_buf) {
            g_vren.next_free_buf = id;
        }
    }
    if (deleted_any) {
        memset(g_vren.cur_stream_ptr, 0, sizeof(g_vren.cur_stream_ptr));
    }
}

void glBindBuffer(GLenum target, GLuint buffer) {
    if (buffer >= VREN_MAX_BUFFERS) return;
    if (target == GL_ARRAY_BUFFER)              g_vren.st.bound_vbo = buffer;
    else if (target == GL_ELEMENT_ARRAY_BUFFER) g_vren.st.bound_ibo = buffer;
}

static VrenBufferObj *getBoundBuffer(GLenum target) {
    GLuint id = (target == GL_ARRAY_BUFFER) ? g_vren.st.bound_vbo
              : (target == GL_ELEMENT_ARRAY_BUFFER) ? g_vren.st.bound_ibo : 0;
    if (id == 0 || id >= VREN_MAX_BUFFERS || !g_vren.buffers[id].used) return NULL;
    return &g_vren.buffers[id];
}

void glBufferData(GLenum target, GLsizeiptr size, const GLvoid *data, GLenum usage) {
    VrenBufferObj *b = getBoundBuffer(target);
    if (!b || size < 0) return;

    if (b->data) {
        if (!b->external) vrenDeferredFree(b->data);
        memset(g_vren.cur_stream_ptr, 0, sizeof(g_vren.cur_stream_ptr));
    }
    b->data            = NULL;
    b->size            = 0;
    b->external        = false;
    b->usage           = usage;
    b->last_used_scene = 0u;
    b->last_used_frame = 0u;
    b->cow_this_frame  = 0u;
    if (size == 0) {
        g_vren.cached_vp_valid = false;
        return;
    }

    void *gpu_mem = vrenAlloc((uint32_t)size, VREN_MEM_RAM);
    if (!gpu_mem) {
        g_vren.st.last_error   = GL_OUT_OF_MEMORY;
        g_vren.cached_vp_valid = false;
        return;
    }
    if (data) {
        fastCopyUbuf(gpu_mem, data, (uint32_t)size);
    }
    b->data = gpu_mem;
    b->size = (uint32_t)size;
}

void vrenBufferDataExternal(uint32_t target, void *gpu_ptr, uint32_t size) {
    VrenBufferObj *b = getBoundBuffer((GLenum)target);
    if (!b) return;
    if (b->data) {
        if (!b->external) vrenDeferredFree(b->data);
        memset(g_vren.cur_stream_ptr, 0, sizeof(g_vren.cur_stream_ptr));
    }
    b->data            = gpu_ptr;
    b->size            = size;
    b->external        = true;
    b->last_used_scene = 0u;
    b->last_used_frame = 0u;
    b->cow_this_frame  = 0u;
    if (!gpu_ptr) g_vren.cached_vp_valid = false;
}

void glBufferSubData(GLenum target, GLintptr offset, GLsizeiptr size, const GLvoid *data) {
    VrenBufferObj *b = getBoundBuffer(target);
    if (!b || !b->data || !data || offset < 0 || size <= 0) return;
    if ((uint32_t)offset > b->size || (uint32_t)size > b->size - (uint32_t)offset) return;

    /* Protect deferred SGX543 TBDR draws from mid-scene / in-flight VBO & IBO overwrites */
    if (!b->external && b->size > 0u) {
        if (b->last_used_frame != g_vren.frame_index) {
            b->cow_this_frame = 0u;
        }
        bool is_full       = (offset == 0 && (uint32_t)size == b->size);
        bool in_open_scene = (g_vren.in_scene && b->last_used_scene == g_vren.scene_serial);
        bool in_flight     = in_open_scene ||
                             (b->last_used_frame != 0u &&
                              (g_vren.frame_index - b->last_used_frame) < g_vren.num_buffers);
        uint8_t cow_cap    = (b->size <= (16u << 10)) ? 255u : 16u;
        bool want_cow      = (is_full && in_flight && b->cow_this_frame < cow_cap) ||
                             (!is_full && in_open_scene && b->cow_this_frame < 64u &&
                              (b->size <= (4u << 10) || (offset == 0 && b->size <= (64u << 10))));
        if (want_cow) {
            uint32_t min_headroom = b->size * 2u + (2u << 20);
            if (vrenMemFree(VREN_MEM_RAM) > min_headroom) {
                void *new_mem = vrenAlloc(b->size, VREN_MEM_RAM);
                if (new_mem) {
                    if ((uint32_t)offset > 0u) {
                        vrenFastCopy(new_mem, b->data, (uint32_t)offset);
                    }
                    fastCopyUbuf((uint8_t *)new_mem + offset, data, (uint32_t)size);
                    uint32_t tail_off = (uint32_t)offset + (uint32_t)size;
                    if (tail_off < b->size) {
                        vrenFastCopy((uint8_t *)new_mem + tail_off,
                                     (const uint8_t *)b->data + tail_off,
                                     b->size - tail_off);
                    }
                    vrenDeferredFree(b->data);
                    b->data            = new_mem;
                    b->cow_this_frame++;
                    b->last_used_scene = 0u;
                    b->last_used_frame = 0u;
                    memset(g_vren.cur_stream_ptr, 0, sizeof(g_vren.cur_stream_ptr));
                    return;
                }
            }
        }
    }

    fastCopyUbuf((uint8_t *)b->data + offset, data, (uint32_t)size);
}

/* --- Uniforms (written directly into per-program CPU shadow uniform buffers) --- */

static inline VrenProgramObj *getActiveProgAndSlot(GLint loc, VrenUniformSlot **out_u) {
    GLuint pid = g_vren.st.active_program;
    if (pid == 0 || pid >= VREN_MAX_PROGRAMS || !g_vren.programs[pid].linked) return NULL;
    VrenProgramObj *p = &g_vren.programs[pid];
    if (loc < 0 || (uint32_t)loc >= p->uniform_count) return NULL;
    *out_u = &p->uniforms[loc];
    return p;
}

static inline void writeShadowUniform(VrenProgramObj *p, VrenUniformSlot *u,
                                      uint32_t comp_offset, uint32_t float_count, const float *src)
{
    uint8_t *shadow = u->is_vertex ? p->v_ubuf_shadow : p->f_ubuf_shadow;
    if (!shadow) return;
    bool has_batch     = (g_vren.batch_idx_count != 0u);
    bool already_dirty = u->is_vertex ? p->v_ubuf_dirty : p->f_ubuf_dirty;
    if (u->direct_f32) {
        uint8_t *dst = shadow + u->byte_offset + comp_offset * 4u;
        if (float_count == 4u) {
            uint32x4_t sv = vld1q_u32((const uint32_t *)src);
            if (!already_dirty || has_batch) {
                uint32x4_t dv = vld1q_u32((const uint32_t *)dst);
                uint32x4_t diff = veorq_u32(sv, dv);
                uint32x2_t folded = vorr_u32(vget_low_u32(diff), vget_high_u32(diff));
                if ((vget_lane_u32(folded, 0) | vget_lane_u32(folded, 1)) == 0u) return;
            }
            if (has_batch) vrenFlushBatch();
            vst1q_u32((uint32_t *)dst, sv);
        } else if (float_count == 16u) {
            if ((!already_dirty || has_batch) && memcmp(dst, src, 64u) == 0) return;
            if (has_batch) vrenFlushBatch();
            uint32x4_t q0 = vld1q_u32((const uint32_t *)src + 0);
            uint32x4_t q1 = vld1q_u32((const uint32_t *)src + 4);
            uint32x4_t q2 = vld1q_u32((const uint32_t *)src + 8);
            uint32x4_t q3 = vld1q_u32((const uint32_t *)src + 12);
            vst1q_u32((uint32_t *)dst +  0, q0);
            vst1q_u32((uint32_t *)dst +  4, q1);
            vst1q_u32((uint32_t *)dst +  8, q2);
            vst1q_u32((uint32_t *)dst + 12, q3);
        } else if (float_count == 1u) {
            uint32_t sv;
            memcpy(&sv, src, 4u);
            if (!already_dirty || has_batch) {
                uint32_t dv;
                memcpy(&dv, dst, 4u);
                if (sv == dv) return;
            }
            if (has_batch) vrenFlushBatch();
            memcpy(dst, &sv, 4u);
        } else {
            uint32_t bytes = float_count * 4u;
            /* Large uniform blocks (e.g. D3D9 VS constant banks) almost always changed;
             * skip redundant memcmp and copy directly with 64B NEON bursts. */
            if (bytes < 64u) {
                if ((!already_dirty || has_batch) && memcmp(dst, src, bytes) == 0) return;
                if (has_batch) vrenFlushBatch();
                memcpy(dst, src, bytes);
            } else {
                if (has_batch) vrenFlushBatch();
                uint8_t       *d8 = (uint8_t *)dst;
                const uint8_t *s8 = (const uint8_t *)src;
                uint32_t rem = bytes;
                while (rem >= 64u) {
                    uint32x4_t q0 = vld1q_u32((const uint32_t *)(s8 +  0));
                    uint32x4_t q1 = vld1q_u32((const uint32_t *)(s8 + 16));
                    uint32x4_t q2 = vld1q_u32((const uint32_t *)(s8 + 32));
                    uint32x4_t q3 = vld1q_u32((const uint32_t *)(s8 + 48));
                    vst1q_u32((uint32_t *)(d8 +  0), q0);
                    vst1q_u32((uint32_t *)(d8 + 16), q1);
                    vst1q_u32((uint32_t *)(d8 + 32), q2);
                    vst1q_u32((uint32_t *)(d8 + 48), q3);
                    s8 += 64; d8 += 64; rem -= 64u;
                }
                while (rem >= 16u) {
                    vst1q_u32((uint32_t *)d8, vld1q_u32((const uint32_t *)s8));
                    s8 += 16; d8 += 16; rem -= 16u;
                }
                if (rem > 0) memcpy(d8, s8, rem);
            }
        }
    } else {
        if (has_batch) vrenFlushBatch();
        sceGxmSetUniformDataF(shadow, u->param, comp_offset, float_count, src);
    }
    if (u->is_vertex) p->v_ubuf_dirty = true;
    else              p->f_ubuf_dirty = true;
}

void glUniform1i(GLint location, GLint v0) {
    VrenUniformSlot *u = NULL;
    VrenProgramObj *p = getActiveProgAndSlot(location, &u);
    if (!p) return;
    if (u->is_sampler) {
        int unit = (v0 >= 0 && v0 < VREN_MAX_TEX_UNITS) ? v0 : 0;
        if (u->sampler_unit != unit) {
            vrenBatchFlushIfPending();
            u->sampler_unit = unit;
            g_vren.tex_bind_gen++;
        }
    } else if (u->total_floats >= 1u) {
        float fv = (float)v0;
        writeShadowUniform(p, u, 0u, 1u, &fv);
    }
}

void glUniform1f(GLint location, GLfloat v0) {
    VrenUniformSlot *u = NULL;
    VrenProgramObj *p = getActiveProgAndSlot(location, &u);
    if (!p || u->is_sampler || u->total_floats < 1u) return;
    writeShadowUniform(p, u, 0u, 1u, &v0);
}

void glUniform2f(GLint location, GLfloat v0, GLfloat v1) {
    VrenUniformSlot *u = NULL;
    VrenProgramObj *p = getActiveProgAndSlot(location, &u);
    if (!p || u->is_sampler || u->total_floats < 2u) return;
    float tmp[2] = { v0, v1 };
    writeShadowUniform(p, u, 0u, 2u, tmp);
}

void glUniform3f(GLint location, GLfloat v0, GLfloat v1, GLfloat v2) {
    VrenUniformSlot *u = NULL;
    VrenProgramObj *p = getActiveProgAndSlot(location, &u);
    if (!p || u->is_sampler || u->total_floats < 3u) return;
    float tmp[3] = { v0, v1, v2 };
    writeShadowUniform(p, u, 0u, 3u, tmp);
}

void glUniform4f(GLint location, GLfloat v0, GLfloat v1, GLfloat v2, GLfloat v3) {
    VrenUniformSlot *u = NULL;
    VrenProgramObj *p = getActiveProgAndSlot(location, &u);
    if (!p || u->is_sampler || u->total_floats < 4u) return;
    float tmp[4] = { v0, v1, v2, v3 };
    writeShadowUniform(p, u, 0u, 4u, tmp);
}

void glUniform2fv(GLint location, GLsizei count, const GLfloat *value) {
    VrenUniformSlot *u = NULL;
    VrenProgramObj *p = getActiveProgAndSlot(location, &u);
    if (!p || u->is_sampler || !value || count <= 0) return;
    uint32_t n = (uint32_t)count * 2u;
    if (n > u->total_floats) n = u->total_floats;
    writeShadowUniform(p, u, 0u, n, value);
}

void glUniform3fv(GLint location, GLsizei count, const GLfloat *value) {
    VrenUniformSlot *u = NULL;
    VrenProgramObj *p = getActiveProgAndSlot(location, &u);
    if (!p || u->is_sampler || !value || count <= 0) return;
    uint32_t n = (uint32_t)count * 3u;
    if (n > u->total_floats) n = u->total_floats;
    writeShadowUniform(p, u, 0u, n, value);
}

void glUniform4fv(GLint location, GLsizei count, const GLfloat *value) {
    VrenUniformSlot *u = NULL;
    VrenProgramObj *p = getActiveProgAndSlot(location, &u);
    if (!p || u->is_sampler || !value || count <= 0) return;
    uint32_t n = (uint32_t)count * 4u;
    if (n > u->total_floats) n = u->total_floats;
    writeShadowUniform(p, u, 0u, n, value);
}

void glUniformMatrix4fv(GLint location, GLsizei count, GLboolean transpose, const GLfloat *value) {
    VrenUniformSlot *u = NULL;
    VrenProgramObj *p = getActiveProgAndSlot(location, &u);
    if (!p || u->is_sampler || !value || count <= 0) return;
    uint32_t max_mats = u->total_floats / 16u;
    uint32_t mats = (uint32_t)count;
    if (mats > max_mats) mats = max_mats;
    if (!transpose) {
        writeShadowUniform(p, u, 0u, mats * 16u, value);
        return;
    }
    for (uint32_t m = 0; m < mats; ++m) {
        const float *src = value + m * 16u;
        float tmp[16];
        for (int r = 0; r < 4; ++r) {
            for (int c = 0; c < 4; ++c) {
                tmp[r * 4 + c] = src[c * 4 + r];
            }
        }
        writeShadowUniform(p, u, m * 16u, 16u, tmp);
    }
}

/* --- Vertex Attributes --- */

void glEnableVertexAttribArray(GLuint index) {
    if (index < VREN_MAX_ATTRIBS && !g_vren.st.attribs[index].enabled) {
        g_vren.st.attribs[index].enabled = true;
        if (g_vren.st.attribs[index].vbo_id == 0) g_vren.st.client_attr_mask |= (uint16_t)(1u << index);
        g_vren.st.attrib_layout_dirty = true;
        g_vren.st.attrib_ptr_gen++;
        g_vren.st.attrib_fmt_gen++;
    }
}

void glDisableVertexAttribArray(GLuint index) {
    if (index < VREN_MAX_ATTRIBS && g_vren.st.attribs[index].enabled) {
        g_vren.st.attribs[index].enabled = false;
        g_vren.st.client_attr_mask &= (uint16_t)~(1u << index);
        g_vren.st.attrib_layout_dirty = true;
        g_vren.st.attrib_ptr_gen++;
        g_vren.st.attrib_fmt_gen++;
    }
}

void glVertexAttribPointer(GLuint index, GLint size, GLenum type, GLboolean normalized,
                           GLsizei stride, const GLvoid *pointer) {
    if (index >= VREN_MAX_ATTRIBS) return;
    VrenAttribState *a = &g_vren.st.attribs[index];
    GLuint vbo = g_vren.st.bound_vbo;
    if (a->size == size && a->type == type && a->normalized == normalized &&
        a->stride == stride && a->pointer == pointer && a->vbo_id == vbo) {
        return;
    }
    bool format_changed = (a->size != size || a->type != type ||
                           a->normalized != normalized || a->stride != stride);
    if (format_changed) {
        a->size       = size;
        a->type       = type;
        a->normalized = normalized;
        a->stride     = stride;
        a->eff_stride = (stride > 0) ? (uint32_t)stride : ((uint32_t)size * glTypeSize(type));
        a->gxm_fmt    = (uint8_t)mapAttribFormat(type, normalized);
    }
    bool ptr_same = (a->pointer == pointer);
    bool vbo_same = (a->vbo_id == vbo);
    a->pointer = pointer;
    a->vbo_id  = vbo;
    g_vren.st.attrib_ptr_gen++;
    if (format_changed || !vbo_same) {
        g_vren.st.attrib_fmt_gen++;
    }
    if (a->enabled) {
        if (vbo == 0) g_vren.st.client_attr_mask |= (uint16_t)(1u << index);
        else          g_vren.st.client_attr_mask &= (uint16_t)~(1u << index);
    }
    /* Fast path: swapping only the stream-0 VBO handle with identical layout keeps cached VP */
    if (!format_changed && ptr_same && vbo != 0 &&
        g_vren.cached_vp_valid && g_vren.cached_stream_count == 1u &&
        g_vren.st.client_attr_mask == 0u) {
        bool all_same_vbo = true;
        for (int i = 0; i < VREN_MAX_ATTRIBS; ++i) {
            if (g_vren.st.attribs[i].enabled && g_vren.st.attribs[i].vbo_id != vbo) {
                all_same_vbo = false;
                break;
            }
        }
        if (all_same_vbo) {
            g_vren.cached_stream_vbo[0] = vbo;
            return;
        }
    }
    g_vren.st.attrib_layout_dirty = true;
}

void vrenRebindStream0Vbo(uint32_t vbo) {
    if (vbo == 0 || vbo >= VREN_MAX_BUFFERS) return;
    g_vren.st.bound_vbo = vbo;
    for (int i = 0; i < VREN_MAX_ATTRIBS; ++i) {
        if (g_vren.st.attribs[i].enabled) {
            g_vren.st.attribs[i].vbo_id = vbo;
        }
    }
    g_vren.st.client_attr_mask = 0u;
    g_vren.st.attrib_ptr_gen++;
    g_vren.st.attrib_fmt_gen++;
    if (g_vren.cached_vp_valid && g_vren.cached_stream_count == 1u) {
        g_vren.cached_stream_vbo[0] = vbo;
    } else {
        g_vren.st.attrib_layout_dirty = true;
    }
}

/* --- Program Variant Patching & Draw Execution --- */

/* Fast word-wise 64-bit hash for SceGxmVertexAttribute / SceGxmVertexStream layouts */
static inline uint64_t hashLayout64(const SceGxmVertexAttribute *attrs, uint32_t attr_count,
                                    const SceGxmVertexStream *streams, uint32_t stream_count)
{
    uint64_t h = ((uint64_t)attr_count << 32) | (uint64_t)stream_count;
    const uint32_t *ap = (const uint32_t *)attrs;
    uint32_t awords = (attr_count * (uint32_t)sizeof(SceGxmVertexAttribute)) >> 2;
    for (uint32_t i = 0; i < awords; ++i) {
        h ^= ap[i];
        h *= 0x9E3779B97F4A7C15ULL;
    }
    const uint32_t *sp = (const uint32_t *)streams;
    uint32_t swords = (stream_count * (uint32_t)sizeof(SceGxmVertexStream)) >> 2;
    for (uint32_t i = 0; i < swords; ++i) {
        h ^= sp[i];
        h *= 0xBF58476D1CE4E5B9ULL;
    }
    return h;
}

static SceGxmVertexProgram *resolvePatchedVP(VrenProgramObj *prog,
                                             const SceGxmVertexAttribute *attrs, uint32_t attr_count,
                                             const SceGxmVertexStream *streams, uint32_t stream_count)
{
    uint64_t h = hashLayout64(attrs, attr_count, streams, stream_count);

    /* O(1) MRU check */
    int last = prog->last_vp_idx;
    if (prog->vp_cache[last].valid && prog->vp_cache[last].layout_hash == h) {
        return prog->vp_cache[last].program;
    }
    for (int i = 0; i < VREN_MAX_VP_CACHE; ++i) {
        if (prog->vp_cache[i].valid && prog->vp_cache[i].layout_hash == h) {
            prog->last_vp_idx = i;
            return prog->vp_cache[i].program;
        }
    }

    SceGxmVertexProgram *vp = NULL;
    VrenShaderObj *vs = &g_vren.shaders[prog->vs_id];
    g_vren.frame_vp_misses++;
    int r = sceGxmShaderPatcherCreateVertexProgram(g_vren.patcher, vs->patcher_id,
                                                   attrs, attr_count,
                                                   streams, stream_count,
                                                   &vp);
    if (r != 0 || !vp) {
        vrenLog("draw: CreateVertexProgram failed: 0x%08X", r);
        return NULL;
    }

    int slot = -1;
    for (int i = 0; i < VREN_MAX_VP_CACHE; ++i) {
        if (!prog->vp_cache[i].valid) { slot = i; break; }
    }
    if (slot < 0) {
        slot = prog->next_vp_evict % VREN_MAX_VP_CACHE;
        if (slot == prog->last_vp_idx) slot = (slot + 1) % VREN_MAX_VP_CACHE;
        prog->next_vp_evict = (slot + 1) % VREN_MAX_VP_CACHE;
    }
    if (prog->vp_cache[slot].valid && prog->vp_cache[slot].program) {
        SceGxmVertexProgram *old_vp = prog->vp_cache[slot].program;
        if (g_vren.cur_vp == old_vp)        g_vren.cur_vp = NULL;
        if (g_vren.cached_vp == old_vp)     { g_vren.cached_vp = NULL; g_vren.cached_vp_valid = false; }
        if (g_vren.cached_cli_vp == old_vp) { g_vren.cached_cli_vp = NULL; g_vren.cached_cli_vp_valid = false; }
        if (g_vren.batch_vp == old_vp)      { g_vren.batch_vp  = NULL; }
        vrenDeferredReleaseVP(old_vp);
    }
    prog->vp_cache[slot].valid       = true;
    prog->vp_cache[slot].layout_hash = h;
    prog->vp_cache[slot].program     = vp;
    prog->last_vp_idx                = slot;
    return vp;
}

static inline SceGxmMultisampleMode activeTargetMsaa(void) {
    GLuint fid = g_vren.scene_fbo;
    if (fid != 0 && fid < VREN_MAX_FBOS && g_vren.fbos[fid].rt_valid) {
        return g_vren.fbos[fid].msaa_mode;
    }
    if (g_vren.cfg.msaa == VREN_MSAA_4X)      return SCE_GXM_MULTISAMPLE_4X;
    else if (g_vren.cfg.msaa == VREN_MSAA_2X) return SCE_GXM_MULTISAMPLE_2X;
    return SCE_GXM_MULTISAMPLE_NONE;
}

static SceGxmFragmentProgram *resolvePatchedFP(VrenProgramObj *prog, const SceGxmBlendInfo *blend,
                                               SceGxmMultisampleMode msaa) {
    uint32_t bkey = 0;
    memcpy(&bkey, blend, sizeof(bkey));
    const SceGxmProgram *vgxp = (const SceGxmProgram *)g_vren.shaders[prog->vs_id].gxp_data;

    /* O(1) MRU check */
    int last = prog->last_fp_idx;
    if (prog->fp_cache[last].valid &&
        prog->fp_cache[last].blend_key == bkey &&
        prog->fp_cache[last].msaa_mode == (uint8_t)msaa &&
        prog->fp_cache[last].vp_gxp == vgxp) {
        return prog->fp_cache[last].program;
    }
    for (int i = 0; i < VREN_MAX_FP_CACHE; ++i) {
        if (prog->fp_cache[i].valid &&
            prog->fp_cache[i].blend_key == bkey &&
            prog->fp_cache[i].msaa_mode == (uint8_t)msaa &&
            prog->fp_cache[i].vp_gxp == vgxp) {
            prog->last_fp_idx = i;
            return prog->fp_cache[i].program;
        }
    }

    SceGxmFragmentProgram *fp = NULL;
    VrenShaderObj *fs = &g_vren.shaders[prog->fs_id];
    g_vren.frame_fp_misses++;
    int r = sceGxmShaderPatcherCreateFragmentProgram(g_vren.patcher, fs->patcher_id,
                                                     SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
                                                     msaa, blend, vgxp, &fp);
    if (r != 0 || !fp) {
        vrenLog("draw: CreateFragmentProgram failed: 0x%08X", r);
        return NULL;
    }

    int slot = -1;
    for (int i = 0; i < VREN_MAX_FP_CACHE; ++i) {
        if (!prog->fp_cache[i].valid) { slot = i; break; }
    }
    if (slot < 0) {
        slot = prog->next_fp_evict % VREN_MAX_FP_CACHE;
        if (slot == prog->last_fp_idx) slot = (slot + 1) % VREN_MAX_FP_CACHE;
        prog->next_fp_evict = (slot + 1) % VREN_MAX_FP_CACHE;
    }
    if (prog->fp_cache[slot].valid && prog->fp_cache[slot].program) {
        SceGxmFragmentProgram *old_fp = prog->fp_cache[slot].program;
        if (g_vren.cur_fp == old_fp)    g_vren.cur_fp = NULL;
        if (g_vren.cached_fp == old_fp) g_vren.cached_fp = NULL;
        vrenDeferredReleaseFP(old_fp);
    }
    prog->fp_cache[slot].valid     = true;
    prog->fp_cache[slot].blend_key = bkey;
    prog->fp_cache[slot].msaa_mode = (uint8_t)msaa;
    prog->fp_cache[slot].vp_gxp    = vgxp;
    prog->fp_cache[slot].program   = fp;
    prog->last_fp_idx              = slot;
    return fp;
}

static inline void bindProgramUniformsAndSamplers(GLuint pid, VrenProgramObj *prog,
                                                  bool vp_changed, bool fp_changed)
{
    SceGxmContext *ctx = g_vren.gxm_ctx;

    if (prog->v_ubuf_size > 0 && (vp_changed || prog->v_ubuf_dirty || g_vren.cur_v_ubuf_prog != pid)) {
        void *v_ubuf = NULL;
        if (sceGxmReserveVertexDefaultUniformBuffer(ctx, &v_ubuf) == 0 && v_ubuf) {
            fastCopyUbuf(v_ubuf, prog->v_ubuf_shadow, prog->v_ubuf_size);
            g_vren.frame_ubuf_bytes += prog->v_ubuf_size;
        }
        prog->v_ubuf_dirty     = false;
        g_vren.cur_v_ubuf_prog = pid;
    }

    if (prog->f_ubuf_size > 0 && (fp_changed || prog->f_ubuf_dirty || g_vren.cur_f_ubuf_prog != pid)) {
        void *f_ubuf = NULL;
        if (sceGxmReserveFragmentDefaultUniformBuffer(ctx, &f_ubuf) == 0 && f_ubuf) {
            fastCopyUbuf(f_ubuf, prog->f_ubuf_shadow, prog->f_ubuf_size);
            g_vren.frame_ubuf_bytes += prog->f_ubuf_size;
        }
        prog->f_ubuf_dirty     = false;
        g_vren.cur_f_ubuf_prog = pid;
    }

    if (prog->sampler_count == 0u) return;
    if (g_vren.cur_sampler_prog == pid && g_vren.cur_sampler_gen == g_vren.tex_bind_gen) {
        return;
    }

    for (uint32_t i = 0; i < prog->sampler_count; ++i) {
        VrenUniformSlot *u = &prog->uniforms[prog->sampler_slots[i]];
        uint32_t unit = (u->sampler_unit >= 0 && u->sampler_unit < VREN_MAX_TEX_UNITS)
                        ? (uint32_t)u->sampler_unit : 0u;
        GLuint tid = u->is_cube ? g_vren.st.bound_tex_cube[unit] : g_vren.st.bound_tex[unit];
        const SceGxmTexture *gxm_tex = u->is_cube ? &g_vren.fallback_cube_tex : &g_vren.fallback_tex;
        if (tid != 0 && tid < VREN_MAX_TEXTURES && g_vren.textures[tid].valid &&
            g_vren.textures[tid].is_cube == u->is_cube) {
            VrenTextureObj *tobj = &g_vren.textures[tid];
            if (tobj->last_used_frame != g_vren.frame_index) {
                tobj->last_used_frame = g_vren.frame_index;
                tobj->cow_this_frame  = 0u;
            }
            tobj->last_used_scene = g_vren.scene_serial;
            gxm_tex = &tobj->gxm_tex;
        }
        if (u->is_vertex) {
            if (u->res_index < VREN_MAX_TEX_UNITS) {
                if (g_vren.cur_vtx_tex[u->res_index] != gxm_tex) {
                    sceGxmSetVertexTexture(ctx, u->res_index, gxm_tex);
                    g_vren.cur_vtx_tex[u->res_index] = gxm_tex;
                }
            } else {
                sceGxmSetVertexTexture(ctx, u->res_index, gxm_tex);
            }
        } else if (u->res_index < VREN_MAX_TEX_UNITS) {
            if (g_vren.cur_frag_tex[u->res_index] != gxm_tex) {
                sceGxmSetFragmentTexture(ctx, u->res_index, gxm_tex);
                g_vren.cur_frag_tex[u->res_index] = gxm_tex;
            }
        } else {
            sceGxmSetFragmentTexture(ctx, u->res_index, gxm_tex);
        }
    }
    g_vren.cur_sampler_prog = pid;
    g_vren.cur_sampler_gen  = g_vren.tex_bind_gen;
}

static void submitDraw(GLenum mode, SceGxmIndexFormat idx_fmt, const void *idx_gpu,
                       uint32_t idx_count, uint32_t client_first, uint32_t client_count)
{
    GLuint pid = g_vren.st.active_program;
    if (pid == 0 || pid >= VREN_MAX_PROGRAMS || !g_vren.programs[pid].linked) return;
    if (idx_count == 0 || !idx_gpu) return;
    if (g_vren.st.cull_enabled && g_vren.st.cull_mode == GL_FRONT_AND_BACK &&
        (g_vren.in_splash || g_vren.ov.cull_override != 1) &&
        (mode == GL_TRIANGLES || mode == GL_TRIANGLE_STRIP || mode == GL_TRIANGLE_FAN)) return;

    vrenGxmEnsureScene();
    if (!g_vren.in_scene) return;
    if (g_vren.st.dirty_mask) {
        vrenStateApplyToGxm();
    }

    SceGxmMultisampleMode cur_msaa = activeTargetMsaa();
    VrenProgramObj *prog = &g_vren.programs[pid];

    SceGxmIndexSource idx_src = (idx_fmt == SCE_GXM_INDEX_FORMAT_U32)
                                ? SCE_GXM_INDEX_SOURCE_INDEX_32BIT
                                : SCE_GXM_INDEX_SOURCE_INDEX_16BIT;

    const void *stream_ptrs[SCE_GXM_MAX_VERTEX_STREAMS];
    uint32_t    stream_count = 0;
    SceGxmVertexProgram *vp  = NULL;

    /* VBO fast path: skip attribute reflection, layout hashing, and VP cache lookup when layout is unchanged */
    if (!g_vren.st.attrib_layout_dirty && g_vren.cached_vp_valid &&
        g_vren.cached_vp_prog == pid && g_vren.cached_vp_idx_src == (uint8_t)idx_src) {
        stream_count = g_vren.cached_stream_count;
        bool ok = true;
        for (uint32_t s = 0; s < stream_count; ++s) {
            VrenBufferObj *vb = &g_vren.buffers[g_vren.cached_stream_vbo[s]];
            if (!vb->data) { ok = false; break; }
            if (vb->last_used_frame != g_vren.frame_index) {
                vb->last_used_frame = g_vren.frame_index;
                vb->cow_this_frame  = 0u;
            }
            vb->last_used_scene = g_vren.scene_serial;
            stream_ptrs[s] = (const uint8_t *)vb->data + g_vren.cached_stream_base_off[s]
                           + (size_t)client_first * g_vren.cached_stream_stride[s];
        }
        if (ok) {
            vp = g_vren.cached_vp;
        }
    } else if (g_vren.st.client_attr_mask != 0u && client_count > 0u &&
               g_vren.cached_cli_vp_valid &&
               g_vren.cached_cli_vp_prog == pid &&
               g_vren.cached_cli_vp_idx_src == (uint8_t)idx_src &&
               g_vren.cached_cli_fmt_gen == g_vren.st.attrib_fmt_gen) {
        /* Client-array fast path: verify relative attribute offsets, stage streams, and reuse cached VP */
        uint32_t  sc = g_vren.cached_cli_stream_count;
        uintptr_t lead_ptrs[SCE_GXM_MAX_VERTEX_STREAMS];
        bool ok = (sc > 0u && sc <= SCE_GXM_MAX_VERTEX_STREAMS);
        for (uint32_t s = 0; ok && s < sc; ++s) {
            uintptr_t bp = (uintptr_t)g_vren.st.attribs[g_vren.cached_cli_stream_lead_loc[s]].pointer;
            if (!bp) { ok = false; break; }
            for (uint32_t p = 0; p < s; ++p) {
                if (g_vren.cached_cli_stream_stride[p] == g_vren.cached_cli_stream_stride[s] &&
                    bp >= lead_ptrs[p] && (bp - lead_ptrs[p]) < g_vren.cached_cli_stream_stride[p]) {
                    ok = false;
                    break;
                }
            }
            lead_ptrs[s] = bp;
        }
        for (uint32_t k = 0; ok && k < g_vren.cached_cli_attr_count; ++k) {
            uint32_t  loc = g_vren.cached_cli_attr_loc[k];
            uint32_t  s   = g_vren.cached_cli_attr_stream[k];
            uintptr_t ptr = (uintptr_t)g_vren.st.attribs[loc].pointer;
            if (ptr < lead_ptrs[s] || (ptr - lead_ptrs[s]) != g_vren.cached_cli_attr_off[k]) {
                ok = false;
                break;
            }
        }
        if (ok) {
            for (uint32_t s = 0; s < sc; ++s) {
                uint32_t stride = g_vren.cached_cli_stream_stride[s];
                uint32_t bytes  = client_count * stride;
                void *staged = vrenAllocScratch(bytes, 16u);
                if (!staged) return;
                fastCopyUbuf(staged, (const uint8_t *)lead_ptrs[s] + (size_t)client_first * stride, bytes);
                stream_ptrs[s] = staged;
            }
            stream_count           = sc;
            g_vren.cached_vp_valid = false;
            vp                     = g_vren.cached_cli_vp;
        }
    }

    if (!vp) {
        SceGxmVertexAttribute attrs[SCE_GXM_MAX_VERTEX_ATTRIBUTES];
        SceGxmVertexStream    streams[SCE_GXM_MAX_VERTEX_STREAMS];
        uint32_t              stream_vbo[SCE_GXM_MAX_VERTEX_STREAMS];
        uintptr_t             stream_base_off[SCE_GXM_MAX_VERTEX_STREAMS];
        uintptr_t             stream_cpu_base[SCE_GXM_MAX_VERTEX_STREAMS];
        uint8_t               stream_lead_loc[SCE_GXM_MAX_VERTEX_STREAMS];
        uint8_t               attr_locs[SCE_GXM_MAX_VERTEX_ATTRIBUTES];
        uint32_t              attr_count = 0;
        bool                  vbo_only   = true;
        bool                  all_client = true;
        stream_count = 0;

        for (uint32_t i = 0; i < prog->reflected_attr_count && attr_count < SCE_GXM_MAX_VERTEX_ATTRIBUTES; ++i) {
            uint32_t loc = prog->reflected_attrs[i].loc;
            if (!g_vren.st.attribs[loc].enabled) continue;

            VrenAttribState *as = &g_vren.st.attribs[loc];
            uint32_t stride = as->eff_stride;

            if (as->vbo_id != 0) {
                all_client = false;
                if (as->vbo_id >= VREN_MAX_BUFFERS || !g_vren.buffers[as->vbo_id].data) return;
                VrenBufferObj *vb = &g_vren.buffers[as->vbo_id];
                if (vb->last_used_frame != g_vren.frame_index) {
                    vb->last_used_frame = g_vren.frame_index;
                    vb->cow_this_frame  = 0u;
                }
                vb->last_used_scene = g_vren.scene_serial;
                uintptr_t raw_off = (uintptr_t)as->pointer;
                int found_stream = -1;
                for (uint32_t s = 0; s < stream_count; ++s) {
                    if (stream_vbo[s] == as->vbo_id && streams[s].stride == stride &&
                        raw_off >= stream_base_off[s] && (raw_off - stream_base_off[s]) < 256u) {
                        found_stream = (int)s;
                        break;
                    }
                }
                if (found_stream >= 0) {
                    attrs[attr_count].streamIndex = (uint16_t)found_stream;
                    attrs[attr_count].offset      = (uint16_t)(raw_off - stream_base_off[found_stream]);
                } else {
                    if (stream_count >= SCE_GXM_MAX_VERTEX_STREAMS) return;
                    uint32_t sidx = stream_count++;
                    streams[sidx].stride      = (uint16_t)stride;
                    streams[sidx].indexSource = (uint16_t)idx_src;
                    if (raw_off < 256u) {
                        stream_base_off[sidx]    = 0;
                        stream_ptrs[sidx]        = (const uint8_t *)vb->data + (size_t)client_first * stride;
                        attrs[attr_count].offset = (uint16_t)raw_off;
                    } else {
                        stream_base_off[sidx]    = raw_off;
                        stream_ptrs[sidx]        = (const uint8_t *)vb->data + raw_off + (size_t)client_first * stride;
                        attrs[attr_count].offset = 0;
                    }
                    stream_vbo[sidx]      = as->vbo_id;
                    stream_cpu_base[sidx] = 0;
                    stream_lead_loc[sidx] = (uint8_t)loc;
                    attrs[attr_count].streamIndex = (uint16_t)sidx;
                }
            } else {
                /* Client-side array: coalesce interleaved attributes sharing one struct into a single scratch copy */
                vbo_only = false;
                if (!as->pointer || client_count == 0u) return;
                uintptr_t ptr_val = (uintptr_t)as->pointer;
                int found_stream = -1;
                for (uint32_t s = 0; s < stream_count; ++s) {
                    if (stream_vbo[s] == 0 && streams[s].stride == stride &&
                        ptr_val >= stream_cpu_base[s] && (ptr_val - stream_cpu_base[s]) < stride) {
                        found_stream = (int)s;
                        break;
                    }
                }
                if (found_stream >= 0) {
                    attrs[attr_count].streamIndex = (uint16_t)found_stream;
                    attrs[attr_count].offset      = (uint16_t)(ptr_val - stream_cpu_base[found_stream]);
                } else {
                    if (stream_count >= SCE_GXM_MAX_VERTEX_STREAMS) return;
                    uint32_t bytes = client_count * stride;
                    void *staged = vrenAllocScratch(bytes, 16u);
                    if (!staged) return;
                    fastCopyUbuf(staged, (const uint8_t *)as->pointer + (size_t)client_first * stride, bytes);

                    uint32_t sidx = stream_count++;
                    streams[sidx].stride      = (uint16_t)stride;
                    streams[sidx].indexSource = (uint16_t)idx_src;
                    stream_base_off[sidx]     = 0;
                    stream_ptrs[sidx]         = staged;
                    stream_vbo[sidx]          = 0;
                    stream_cpu_base[sidx]     = ptr_val;
                    stream_lead_loc[sidx]     = (uint8_t)loc;
                    attrs[attr_count].streamIndex = (uint16_t)sidx;
                    attrs[attr_count].offset      = 0;
                }
            }

            attr_locs[attr_count]            = (uint8_t)loc;
            attrs[attr_count].format         = as->gxm_fmt;
            attrs[attr_count].componentCount = (uint8_t)as->size;
            attrs[attr_count].regIndex       = prog->reflected_attrs[i].reg_index;
            attr_count++;
        }

        vp = resolvePatchedVP(prog, attrs, attr_count, streams, stream_count);
        if (!vp) return;

        if (vbo_only && stream_count > 0) {
            g_vren.cached_vp_valid     = true;
            g_vren.cached_vp_prog      = pid;
            g_vren.cached_vp_idx_src   = (uint8_t)idx_src;
            g_vren.cached_vp           = vp;
            g_vren.cached_stream_count = stream_count;
            for (uint32_t s = 0; s < stream_count; ++s) {
                g_vren.cached_stream_vbo[s]      = stream_vbo[s];
                g_vren.cached_stream_stride[s]   = streams[s].stride;
                g_vren.cached_stream_base_off[s] = stream_base_off[s];
            }
            g_vren.st.attrib_layout_dirty = false;
        } else {
            g_vren.cached_vp_valid = false;
            if (all_client && stream_count > 0 && attr_count > 0) {
                g_vren.cached_cli_vp_valid     = true;
                g_vren.cached_cli_vp_prog      = pid;
                g_vren.cached_cli_vp_idx_src   = (uint8_t)idx_src;
                g_vren.cached_cli_fmt_gen      = g_vren.st.attrib_fmt_gen;
                g_vren.cached_cli_vp           = vp;
                g_vren.cached_cli_stream_count = stream_count;
                for (uint32_t s = 0; s < stream_count; ++s) {
                    g_vren.cached_cli_stream_stride[s]   = streams[s].stride;
                    g_vren.cached_cli_stream_lead_loc[s] = stream_lead_loc[s];
                }
                g_vren.cached_cli_attr_count = (uint8_t)attr_count;
                for (uint32_t k = 0; k < attr_count; ++k) {
                    g_vren.cached_cli_attr_loc[k]    = attr_locs[k];
                    g_vren.cached_cli_attr_stream[k] = (uint8_t)attrs[k].streamIndex;
                    g_vren.cached_cli_attr_off[k]    = attrs[k].offset;
                }
            }
        }
    }

    SceGxmFragmentProgram *fp = NULL;
    if (!g_vren.st.blend_dirty && g_vren.cached_fp &&
        g_vren.cached_fp_prog == pid && g_vren.cached_fp_msaa == (uint8_t)cur_msaa) {
        fp = g_vren.cached_fp;
    } else {
        SceGxmBlendInfo blend = vrenStateBuildBlendInfo();
        fp = resolvePatchedFP(prog, &blend, cur_msaa);
        if (!fp) return;
        g_vren.cached_fp      = fp;
        g_vren.cached_fp_prog = pid;
        g_vren.cached_fp_msaa = (uint8_t)cur_msaa;
    }

    SceGxmContext *ctx = g_vren.gxm_ctx;
    bool vp_changed = (vp != g_vren.cur_vp);
    bool fp_changed = (fp != g_vren.cur_fp);
    if (vp_changed) {
        sceGxmSetVertexProgram(ctx, vp);
        g_vren.cur_vp = vp;
    }
    if (fp_changed) {
        sceGxmSetFragmentProgram(ctx, fp);
        g_vren.cur_fp = fp;
    }
    bindProgramUniformsAndSamplers(pid, prog, vp_changed, fp_changed);

    for (uint32_t s = 0; s < stream_count; ++s) {
        if (g_vren.cur_stream_ptr[s] != stream_ptrs[s]) {
            sceGxmSetVertexStream(ctx, s, stream_ptrs[s]);
            g_vren.cur_stream_ptr[s] = stream_ptrs[s];
        }
    }

    if (mode == GL_LINES) {
        idx_count &= ~1u;
        if (idx_count == 0u) return;
    }

    /* GXM requires matching polygon mode for lines/points (TRIANGLE_FILL fails with INVALID_POLYGON_MODE) */
    SceGxmPolygonMode want_pm;
    unsigned int want_w = 0u;
    if (mode == GL_LINES) {
        want_pm = SCE_GXM_POLYGON_MODE_LINE;
        int iw = (int)(g_vren.st.line_width + 0.5f);
        want_w = (unsigned int)(iw < 1 ? 1 : (iw > 16 ? 16 : iw));
    } else if (mode == GL_POINTS) {
        want_pm = SCE_GXM_POLYGON_MODE_POINT;
        int iw = (int)(g_vren.st.point_size + 0.5f);
        want_w = (unsigned int)(iw < 1 ? 1 : (iw > 16 ? 16 : iw));
    } else {
        want_pm = SCE_GXM_POLYGON_MODE_TRIANGLE_FILL;
        if (!g_vren.in_splash && g_vren.ov.wireframe)      want_pm = SCE_GXM_POLYGON_MODE_TRIANGLE_LINE;
        else if (g_vren.st.polygon_mode == GL_LINE)        want_pm = SCE_GXM_POLYGON_MODE_TRIANGLE_LINE;
        else if (g_vren.st.polygon_mode == GL_POINT)       want_pm = SCE_GXM_POLYGON_MODE_TRIANGLE_POINT;
        if (want_pm != SCE_GXM_POLYGON_MODE_TRIANGLE_FILL) {
            float w = (want_pm == SCE_GXM_POLYGON_MODE_TRIANGLE_POINT) ? g_vren.st.point_size : g_vren.st.line_width;
            int iw = (int)(w + 0.5f);
            want_w = (unsigned int)(iw < 1 ? 1 : (iw > 16 ? 16 : iw));
        }
    }
    if (g_vren.cur_poly_mode != (uint32_t)want_pm) {
        sceGxmSetFrontPolygonMode(ctx, want_pm);
        sceGxmSetBackPolygonMode(ctx, want_pm);
        g_vren.cur_poly_mode = (uint32_t)want_pm;
    }
    if (want_w != 0u && g_vren.cur_point_line_w != want_w) {
        sceGxmSetFrontPointLineWidth(ctx, want_w);
        sceGxmSetBackPointLineWidth(ctx, want_w);
        g_vren.cur_point_line_w = want_w;
    }

    if (g_vren.cached_vp_valid) g_vren.frame_vbo_draws++;
    else                        g_vren.frame_client_draws++;
    if (!g_vren.ov.null_gpu || g_vren.in_splash) {
        sceGxmDraw(ctx, mapPrimitive(mode), idx_fmt, idx_gpu, idx_count);
    }
    g_vren.drew_in_scene = true;
    if (g_vren.st.stencil_test && g_vren.scene_fbo != 0 && g_vren.scene_fbo < VREN_MAX_FBOS) {
        GLuint rbid = g_vren.fbos[g_vren.scene_fbo].depth_rbo;
        if (rbid != 0 && rbid < VREN_MAX_RBOS) g_vren.rbos[rbid].stencil_written = true;
    }
    g_vren.frame_draws++;
    if (g_vren.last_draw_prog != pid) {
        g_vren.last_draw_prog = pid;
        g_vren.frame_prog_switches++;
    }
    uint32_t tris = 0;
    if (mode == GL_TRIANGLES)                          tris = (uint32_t)(((uint64_t)idx_count * 0xAAAAAAABULL) >> 33);
    else if (mode == GL_TRIANGLE_STRIP || mode == GL_TRIANGLE_FAN) tris = (idx_count >= 3u) ? (idx_count - 2u) : 0u;
    g_vren.frame_tris += tris;
    if (g_vren.ov.dump_active) {
        vrenOverlayOnDraw(mode, idx_count, tris);
    }
}

/* GXM supports 16- and 32-bit indices, not GLES byte indices or line loops. */
static uint32_t readDrawIndex(const void *src, GLenum type, uint32_t i) {
    if (!src) return i; /* Sequential indices for glDrawArrays. */
    if (type == GL_UNSIGNED_BYTE) return ((const uint8_t *)src)[i];
    if (type == GL_UNSIGNED_SHORT) return ((const uint16_t *)src)[i];
    return ((const uint32_t *)src)[i];
}

static void *stageLineIndices(GLenum mode, const void *src, GLenum type,
                              uint32_t count, SceGxmIndexFormat fmt,
                              uint32_t *out_count, uint32_t *out_max_idx) {
    if (count < 2u) return NULL;
    uint32_t segs = mode == GL_LINE_LOOP ? count : count - 1u;
    uint32_t index_size = fmt == SCE_GXM_INDEX_FORMAT_U32 ? 4u : 2u;
    if (segs > UINT32_MAX / (2u * index_size)) {
        g_vren.st.last_error = GL_OUT_OF_MEMORY;
        return NULL;
    }
    *out_count = segs * 2u;
    void *dst = vrenAllocScratch(*out_count * index_size, 4u);
    if (!dst) return NULL;
    uint32_t max_i = 0u;
    for (uint32_t i = 0; i < segs; ++i) {
        uint32_t a = readDrawIndex(src, type, i);
        uint32_t b = readDrawIndex(src, type, i + 1u == count ? 0u : i + 1u);
        if (a > max_i) max_i = a;
        if (b > max_i) max_i = b;
        if (fmt == SCE_GXM_INDEX_FORMAT_U16) {
            ((uint16_t *)dst)[i * 2u] = (uint16_t)a;
            ((uint16_t *)dst)[i * 2u + 1u] = (uint16_t)b;
        } else {
            ((uint32_t *)dst)[i * 2u] = a;
            ((uint32_t *)dst)[i * 2u + 1u] = b;
        }
    }
    if (out_max_idx) *out_max_idx = max_i;
    return dst;
}

/* --- Optional Client-Array Auto-Batcher (off by default; zero cost when disabled) --- */

#define VREN_BATCH_MAX_VERTS   4096u
#define VREN_BATCH_MAX_INDICES 12288u
#define VREN_BATCH_MAX_STRIDE  64u

void vrenSetAutoBatching(bool enable) {
    if (!enable && g_vren.batch_idx_count != 0u) {
        vrenFlushBatch();
    }
    g_vren.batch_enabled = enable;
}

void vrenBatchShutdown(void) {
    g_vren.ffp_batch_pending  = false;
    g_vren.ffp_flush_fn       = NULL;
    g_vren.batch_layout_valid = false;
    g_vren.batch_idx_kind     = 0u;
    g_vren.batch_idx_count    = 0u;
    g_vren.batch_vtx_count    = 0u;
    g_vren.batch_vp           = NULL;
    g_vren.batch_vp_prog      = 0u;
    free(g_vren.batch_verts);
    free(g_vren.batch_indices);
    g_vren.batch_verts   = NULL;
    g_vren.batch_indices = NULL;
}

void vrenFlushBatch(void) {
    if (__builtin_expect(g_vren.ffp_batch_pending, 0)) {
        if (g_vren.ffp_flush_fn) g_vren.ffp_flush_fn();
    }
    uint32_t nidx = g_vren.batch_idx_count;
    if (nidx == 0u) return;

    uint32_t nvtx   = g_vren.batch_vtx_count;
    uint32_t stride = g_vren.batch_stride;
    uint16_t mask   = g_vren.batch_attr_mask;
    uint8_t  ikind  = g_vren.batch_idx_kind;
    GLuint   bprog  = g_vren.batch_prog;

    g_vren.batch_idx_kind  = 0u;
    g_vren.batch_idx_count = 0u;
    g_vren.batch_vtx_count = 0u;

    if (!g_vren.batch_verts || (ikind == 0u && !g_vren.batch_indices) || bprog == 0 || nvtx == 0u) return;
    if (bprog >= VREN_MAX_PROGRAMS || !g_vren.programs[bprog].linked) return;
    if (g_vren.st.cull_enabled && g_vren.st.cull_mode == GL_FRONT_AND_BACK &&
        (g_vren.in_splash || g_vren.ov.cull_override != 1)) return;

    vrenGxmEnsureScene();
    if (!g_vren.in_scene) return;
    if (g_vren.st.dirty_mask) {
        vrenStateApplyToGxm();
    }

    uint32_t        vbytes  = VREN_ALIGN_UP(nvtx * stride, 16u);
    uint8_t        *staged  = NULL;
    const uint16_t *gpu_idx = NULL;
    if (ikind == 1u && g_vren.seq_idx_u16) {
        staged = (uint8_t *)vrenAllocScratch(vbytes, 16u);
        if (!staged) return;
        fastCopyUbuf(staged, g_vren.batch_verts, nvtx * stride);
        gpu_idx = g_vren.seq_idx_u16;
    } else if (ikind == 2u && g_vren.seq_quad_idx_u16) {
        staged = (uint8_t *)vrenAllocScratch(vbytes, 16u);
        if (!staged) return;
        fastCopyUbuf(staged, g_vren.batch_verts, nvtx * stride);
        gpu_idx = g_vren.seq_quad_idx_u16;
    } else {
        uint32_t ibytes = nidx * sizeof(uint16_t);
        staged = (uint8_t *)vrenAllocScratch(vbytes + ibytes, 16u);
        if (!staged) return;
        uint16_t *dst_idx = (uint16_t *)(staged + vbytes);
        fastCopyUbuf(staged,  g_vren.batch_verts,   nvtx * stride);
        fastCopyUbuf(dst_idx, g_vren.batch_indices, ibytes);
        gpu_idx = dst_idx;
    }

    VrenProgramObj *prog = &g_vren.programs[bprog];

    uint64_t bhash = ((uint64_t)bprog << 32) | ((uint64_t)stride << 16) | (uint64_t)mask;
    for (uint32_t loc = 0u; loc < VREN_MAX_ATTRIBS; ++loc) {
        if (!(mask & (uint16_t)(1u << loc))) continue;
        uint64_t w = (uint64_t)g_vren.batch_attr_size[loc]
                   | ((uint64_t)g_vren.batch_attr_off[loc] << 8)
                   | ((uint64_t)g_vren.batch_attr_norm[loc] << 24)
                   | ((uint64_t)g_vren.batch_attr_type[loc] << 32);
        bhash ^= w;
        bhash *= 0x9E3779B97F4A7C15ULL;
    }

    SceGxmVertexProgram *vp = NULL;
    if (g_vren.batch_vp &&
        g_vren.batch_vp_prog == bprog &&
        g_vren.batch_vp_stride == stride &&
        g_vren.batch_vp_mask == mask &&
        g_vren.batch_vp_hash == bhash) {
        vp = g_vren.batch_vp;
    } else {
        SceGxmVertexAttribute attrs[SCE_GXM_MAX_VERTEX_ATTRIBUTES];
        SceGxmVertexStream    stream;
        uint32_t attr_count = 0u;
        stream.stride      = (uint16_t)stride;
        stream.indexSource = SCE_GXM_INDEX_SOURCE_INDEX_16BIT;
        for (uint32_t i = 0u; i < prog->reflected_attr_count && attr_count < SCE_GXM_MAX_VERTEX_ATTRIBUTES; ++i) {
            uint32_t loc = prog->reflected_attrs[i].loc;
            if (!(mask & (uint16_t)(1u << loc))) continue;
            attrs[attr_count].streamIndex    = 0u;
            attrs[attr_count].offset         = g_vren.batch_attr_off[loc];
            attrs[attr_count].format         = (uint8_t)mapAttribFormat(g_vren.batch_attr_type[loc],
                                                                        g_vren.batch_attr_norm[loc]);
            attrs[attr_count].componentCount = g_vren.batch_attr_size[loc];
            attrs[attr_count].regIndex       = prog->reflected_attrs[i].reg_index;
            attr_count++;
        }
        vp = resolvePatchedVP(prog, attrs, attr_count, &stream, 1u);
        if (!vp) return;
        g_vren.batch_vp        = vp;
        g_vren.batch_vp_prog   = bprog;
        g_vren.batch_vp_stride = stride;
        g_vren.batch_vp_mask   = mask;
        g_vren.batch_vp_hash   = bhash;
    }

    SceGxmMultisampleMode cur_msaa = activeTargetMsaa();
    SceGxmFragmentProgram *fp = NULL;
    if (!g_vren.st.blend_dirty && g_vren.cached_fp &&
        g_vren.cached_fp_prog == bprog && g_vren.cached_fp_msaa == (uint8_t)cur_msaa) {
        fp = g_vren.cached_fp;
    } else {
        SceGxmBlendInfo blend = vrenStateBuildBlendInfo();
        fp = resolvePatchedFP(prog, &blend, cur_msaa);
        if (!fp) return;
        g_vren.cached_fp      = fp;
        g_vren.cached_fp_prog = bprog;
        g_vren.cached_fp_msaa = (uint8_t)cur_msaa;
    }

    SceGxmContext *ctx = g_vren.gxm_ctx;
    bool vp_changed = (vp != g_vren.cur_vp);
    bool fp_changed = (fp != g_vren.cur_fp);
    if (vp_changed) {
        sceGxmSetVertexProgram(ctx, vp);
        g_vren.cur_vp = vp;
    }
    if (fp_changed) {
        sceGxmSetFragmentProgram(ctx, fp);
        g_vren.cur_fp = fp;
    }
    bindProgramUniformsAndSamplers(bprog, prog, vp_changed, fp_changed);

    if (g_vren.cur_stream_ptr[0] != staged) {
        sceGxmSetVertexStream(ctx, 0, staged);
        g_vren.cur_stream_ptr[0] = staged;
    }

    SceGxmPolygonMode want_pm = SCE_GXM_POLYGON_MODE_TRIANGLE_FILL;
    unsigned int want_w = 0u;
    if (!g_vren.in_splash && g_vren.ov.wireframe) want_pm = SCE_GXM_POLYGON_MODE_TRIANGLE_LINE;
    else if (g_vren.st.polygon_mode == GL_LINE)   want_pm = SCE_GXM_POLYGON_MODE_TRIANGLE_LINE;
    else if (g_vren.st.polygon_mode == GL_POINT)  want_pm = SCE_GXM_POLYGON_MODE_TRIANGLE_POINT;
    if (want_pm != SCE_GXM_POLYGON_MODE_TRIANGLE_FILL) {
        float w = (want_pm == SCE_GXM_POLYGON_MODE_TRIANGLE_POINT) ? g_vren.st.point_size : g_vren.st.line_width;
        int iw = (int)(w + 0.5f);
        want_w = (unsigned int)(iw < 1 ? 1 : (iw > 16 ? 16 : iw));
    }
    if (g_vren.cur_poly_mode != (uint32_t)want_pm) {
        sceGxmSetFrontPolygonMode(ctx, want_pm);
        sceGxmSetBackPolygonMode(ctx, want_pm);
        g_vren.cur_poly_mode = (uint32_t)want_pm;
    }
    if (want_w != 0u && g_vren.cur_point_line_w != want_w) {
        sceGxmSetFrontPointLineWidth(ctx, want_w);
        sceGxmSetBackPointLineWidth(ctx, want_w);
        g_vren.cur_point_line_w = want_w;
    }

    g_vren.frame_client_draws++;
    if (!g_vren.ov.null_gpu || g_vren.in_splash) {
        sceGxmDraw(ctx, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, gpu_idx, nidx);
    }
    g_vren.drew_in_scene = true;
    if (g_vren.st.stencil_test && g_vren.scene_fbo != 0 && g_vren.scene_fbo < VREN_MAX_FBOS) {
        GLuint rbid = g_vren.fbos[g_vren.scene_fbo].depth_rbo;
        if (rbid != 0 && rbid < VREN_MAX_RBOS) g_vren.rbos[rbid].stencil_written = true;
    }
    g_vren.frame_draws++;
    if (g_vren.last_draw_prog != bprog) {
        g_vren.last_draw_prog = bprog;
        g_vren.frame_prog_switches++;
    }
    uint32_t tris = (uint32_t)(((uint64_t)nidx * 0xAAAAAAABULL) >> 33);
    g_vren.frame_tris += tris;
    if (g_vren.ov.dump_active) {
        vrenOverlayOnDraw(GL_TRIANGLES, nidx, tris);
    }
}

static bool ensureBatchClientLayout(GLuint pid, uint32_t *out_stride, uintptr_t *out_min_ptr) {
    if (!g_vren.batch_verts) {
        g_vren.batch_verts   = (uint8_t *)malloc(VREN_BATCH_MAX_VERTS * VREN_BATCH_MAX_STRIDE);
        g_vren.batch_indices = (uint16_t *)malloc(VREN_BATCH_MAX_INDICES * sizeof(uint16_t));
        if (!g_vren.batch_verts || !g_vren.batch_indices) {
            vrenBatchShutdown();
            return false;
        }
    }

    /* O(1) fast path: program and client-array attribute pointers/formats are unchanged */
    if (g_vren.batch_layout_valid &&
        g_vren.batch_prog == pid &&
        g_vren.batch_ptr_gen == g_vren.st.attrib_ptr_gen) {
        *out_stride  = g_vren.batch_stride;
        *out_min_ptr = g_vren.batch_min_ptr;
        return true;
    }

    VrenProgramObj *prog   = &g_vren.programs[pid];
    uint32_t        rcount = prog->reflected_attr_count;
    uintptr_t       min_ptr = UINTPTR_MAX;
    uint32_t        stride  = 0u;
    uint16_t        amask   = 0u;
    bool            layout_same = false;

    /* Fast pointer-shift path: same program, formats, strides & VBO=0, only pointers moved */
    if (g_vren.batch_layout_valid &&
        g_vren.batch_prog == pid &&
        g_vren.batch_fmt_gen == g_vren.st.attrib_fmt_gen) {
        stride = g_vren.batch_stride;
        amask  = g_vren.batch_attr_mask;
        for (uint32_t i = 0u; i < rcount; ++i) {
            uint32_t loc = prog->reflected_attrs[i].loc;
            if (!(amask & (uint16_t)(1u << loc))) continue;
            const void *ptr = g_vren.st.attribs[loc].pointer;
            if (!ptr) return false;
            uintptr_t p = (uintptr_t)ptr;
            if (p < min_ptr) min_ptr = p;
        }
        if (min_ptr == UINTPTR_MAX) return false;
        layout_same = true;
        for (uint32_t i = 0u; i < rcount; ++i) {
            uint32_t loc = prog->reflected_attrs[i].loc;
            if (!(amask & (uint16_t)(1u << loc))) continue;
            if ((uintptr_t)g_vren.st.attribs[loc].pointer - min_ptr != g_vren.batch_attr_off[loc]) {
                layout_same = false;
                break;
            }
        }
        if (layout_same) {
            g_vren.batch_min_ptr = min_ptr;
            g_vren.batch_ptr_gen = g_vren.st.attrib_ptr_gen;
            *out_stride          = stride;
            *out_min_ptr         = min_ptr;
            return true;
        }
    }

    stride  = 0u;
    min_ptr = UINTPTR_MAX;
    amask   = 0u;
    for (uint32_t i = 0u; i < rcount; ++i) {
        uint32_t loc = prog->reflected_attrs[i].loc;
        const VrenAttribState *a = &g_vren.st.attribs[loc];
        if (!a->enabled) continue;
        if (a->vbo_id != 0u || !a->pointer) return false;
        if (stride != 0u && a->eff_stride != stride) return false;
        stride = a->eff_stride;
        uintptr_t p = (uintptr_t)a->pointer;
        if (p < min_ptr) min_ptr = p;
        amask |= (uint16_t)(1u << loc);
    }
    if (amask == 0u || stride == 0u || stride > VREN_BATCH_MAX_STRIDE || (stride & 3u) != 0u) {
        return false;
    }

    uint8_t   asize[VREN_MAX_ATTRIBS];
    uint16_t  aoff[VREN_MAX_ATTRIBS];
    GLenum    atype[VREN_MAX_ATTRIBS];
    GLboolean anorm[VREN_MAX_ATTRIBS];
    bool cmp = (g_vren.batch_layout_valid &&
                g_vren.batch_prog == pid &&
                g_vren.batch_stride == stride &&
                g_vren.batch_attr_mask == amask);
    for (uint32_t i = 0u; i < rcount; ++i) {
        uint32_t loc = prog->reflected_attrs[i].loc;
        if (!(amask & (uint16_t)(1u << loc))) continue;
        const VrenAttribState *a = &g_vren.st.attribs[loc];
        uintptr_t off = (uintptr_t)a->pointer - min_ptr;
        uint32_t  ab  = (uint32_t)a->size * glTypeSize(a->type);
        if (off + ab > stride) return false;
        asize[loc] = (uint8_t)a->size;
        aoff[loc]  = (uint16_t)off;
        atype[loc] = a->type;
        anorm[loc] = a->normalized;
        if (cmp && (g_vren.batch_attr_size[loc] != asize[loc] ||
                    g_vren.batch_attr_off[loc]  != aoff[loc]  ||
                    g_vren.batch_attr_type[loc] != atype[loc] ||
                    g_vren.batch_attr_norm[loc] != anorm[loc])) {
            cmp = false;
        }
    }

    if (!cmp) {
        if (g_vren.batch_idx_count != 0u) {
            vrenFlushBatch();
        }
        g_vren.batch_prog      = pid;
        g_vren.batch_stride    = stride;
        g_vren.batch_attr_mask = amask;
        for (uint32_t i = 0u; i < rcount; ++i) {
            uint32_t loc = prog->reflected_attrs[i].loc;
            if (!(amask & (uint16_t)(1u << loc))) continue;
            g_vren.batch_attr_size[loc] = asize[loc];
            g_vren.batch_attr_off[loc]  = aoff[loc];
            g_vren.batch_attr_type[loc] = atype[loc];
            g_vren.batch_attr_norm[loc] = anorm[loc];
        }
    }
    g_vren.batch_min_ptr      = min_ptr;
    g_vren.batch_ptr_gen      = g_vren.st.attrib_ptr_gen;
    g_vren.batch_fmt_gen      = g_vren.st.attrib_fmt_gen;
    g_vren.batch_layout_valid = true;
    *out_stride               = stride;
    *out_min_ptr              = min_ptr;
    return true;
}

static inline void copyBatchVerts(uint8_t *dst_vtx, const uint8_t *src_vtx, size_t vbytes) {
    if (vbytes == 96u) {
        uint8x16_t q0 = vld1q_u8(src_vtx +  0), q1 = vld1q_u8(src_vtx + 16), q2 = vld1q_u8(src_vtx + 32);
        uint8x16_t q3 = vld1q_u8(src_vtx + 48), q4 = vld1q_u8(src_vtx + 64), q5 = vld1q_u8(src_vtx + 80);
        vst1q_u8(dst_vtx +  0, q0); vst1q_u8(dst_vtx + 16, q1); vst1q_u8(dst_vtx + 32, q2);
        vst1q_u8(dst_vtx + 48, q3); vst1q_u8(dst_vtx + 64, q4); vst1q_u8(dst_vtx + 80, q5);
    } else if (vbytes == 128u) {
        uint8x16_t q0 = vld1q_u8(src_vtx +  0), q1 = vld1q_u8(src_vtx + 16), q2 = vld1q_u8(src_vtx + 32), q3 = vld1q_u8(src_vtx + 48);
        uint8x16_t q4 = vld1q_u8(src_vtx + 64), q5 = vld1q_u8(src_vtx + 80), q6 = vld1q_u8(src_vtx + 96), q7 = vld1q_u8(src_vtx + 112);
        vst1q_u8(dst_vtx +  0, q0); vst1q_u8(dst_vtx + 16, q1); vst1q_u8(dst_vtx + 32, q2); vst1q_u8(dst_vtx +  48, q3);
        vst1q_u8(dst_vtx + 64, q4); vst1q_u8(dst_vtx + 80, q5); vst1q_u8(dst_vtx + 96, q6); vst1q_u8(dst_vtx + 112, q7);
    } else if (vbytes == 80u) {
        uint8x16_t q0 = vld1q_u8(src_vtx +  0), q1 = vld1q_u8(src_vtx + 16), q2 = vld1q_u8(src_vtx + 32);
        uint8x16_t q3 = vld1q_u8(src_vtx + 48), q4 = vld1q_u8(src_vtx + 64);
        vst1q_u8(dst_vtx +  0, q0); vst1q_u8(dst_vtx + 16, q1); vst1q_u8(dst_vtx + 32, q2);
        vst1q_u8(dst_vtx + 48, q3); vst1q_u8(dst_vtx + 64, q4);
    } else if (vbytes == 64u) {
        uint8x16_t q0 = vld1q_u8(src_vtx +  0), q1 = vld1q_u8(src_vtx + 16);
        uint8x16_t q2 = vld1q_u8(src_vtx + 32), q3 = vld1q_u8(src_vtx + 48);
        vst1q_u8(dst_vtx +  0, q0); vst1q_u8(dst_vtx + 16, q1);
        vst1q_u8(dst_vtx + 32, q2); vst1q_u8(dst_vtx + 48, q3);
    } else {
        vrenFastCopy(dst_vtx, src_vtx, vbytes);
    }
}

static inline void demoteBatchIndicesToCustom(void) {
    if (g_vren.batch_idx_count > 0u) {
        if (g_vren.batch_idx_kind == 1u && g_vren.seq_idx_u16) {
            memcpy(g_vren.batch_indices, g_vren.seq_idx_u16, g_vren.batch_idx_count * sizeof(uint16_t));
        } else if (g_vren.batch_idx_kind == 2u && g_vren.seq_quad_idx_u16) {
            memcpy(g_vren.batch_indices, g_vren.seq_quad_idx_u16, g_vren.batch_idx_count * sizeof(uint16_t));
        }
    }
    g_vren.batch_idx_kind = 0u;
}

static bool tryBatchDrawArrays(GLenum mode, GLint first, GLsizei count) {
    if (!g_vren.batch_enabled || count < 3) return false;
    if (mode != GL_TRIANGLES && mode != GL_TRIANGLE_STRIP && mode != GL_TRIANGLE_FAN) return false;

    GLuint pid = g_vren.st.active_program;
    if (pid == 0 || pid >= VREN_MAX_PROGRAMS || !g_vren.programs[pid].linked) return false;

    uint32_t nv   = (uint32_t)count;
    uint32_t nidx = (mode == GL_TRIANGLES) ? nv : ((nv - 2u) * 3u);
    if (nv > VREN_BATCH_MAX_VERTS || nidx > VREN_BATCH_MAX_INDICES) return false;

    uint32_t  stride  = 0u;
    uintptr_t min_ptr = 0u;
    if (!ensureBatchClientLayout(pid, &stride, &min_ptr)) return false;

    if (g_vren.batch_idx_count != 0u &&
        (g_vren.batch_vtx_count + nv > VREN_BATCH_MAX_VERTS ||
         g_vren.batch_idx_count + nidx > VREN_BATCH_MAX_INDICES)) {
        vrenFlushBatch();
    }

    uint32_t base_v = g_vren.batch_vtx_count;
    copyBatchVerts(g_vren.batch_verts + (size_t)base_v * stride,
                   (const uint8_t *)min_ptr + (size_t)first * stride,
                   (size_t)nv * stride);

    uint8_t want_kind = 0u;
    if (mode == GL_TRIANGLES && g_vren.seq_idx_u16) {
        want_kind = 1u;
    } else if (mode == GL_TRIANGLE_STRIP && nv == 4u && g_vren.seq_quad_idx_u16) {
        want_kind = 2u;
    }

    if (base_v == 0u) {
        g_vren.batch_idx_kind = want_kind;
    } else if (g_vren.batch_idx_kind != 0u && g_vren.batch_idx_kind != want_kind) {
        demoteBatchIndicesToCustom();
    }

    if (g_vren.batch_idx_kind == 0u) {
        uint16_t *o = g_vren.batch_indices + g_vren.batch_idx_count;
        uint16_t  v = (uint16_t)base_v;
        if (nv == 4u && mode != GL_TRIANGLES) {
            if (mode == GL_TRIANGLE_STRIP) {
                o[0] = v;                  o[1] = (uint16_t)(v + 1u); o[2] = (uint16_t)(v + 2u);
                o[3] = (uint16_t)(v + 2u); o[4] = (uint16_t)(v + 1u); o[5] = (uint16_t)(v + 3u);
            } else { /* GL_TRIANGLE_FAN */
                o[0] = v; o[1] = (uint16_t)(v + 1u); o[2] = (uint16_t)(v + 2u);
                o[3] = v; o[4] = (uint16_t)(v + 2u); o[5] = (uint16_t)(v + 3u);
            }
        } else if (mode == GL_TRIANGLES) {
            for (uint32_t i = 0u; i < nv; ++i) o[i] = (uint16_t)(v + i);
        } else if (mode == GL_TRIANGLE_STRIP) {
            for (uint32_t i = 0u; i < nv - 2u; ++i, o += 3) {
                o[0] = (uint16_t)(v + i + (i & 1u));
                o[1] = (uint16_t)(v + i + 1u - (i & 1u));
                o[2] = (uint16_t)(v + i + 2u);
            }
        } else { /* GL_TRIANGLE_FAN */
            for (uint32_t i = 0u; i < nv - 2u; ++i, o += 3) {
                o[0] = v;
                o[1] = (uint16_t)(v + i + 1u);
                o[2] = (uint16_t)(v + i + 2u);
            }
        }
    }

    g_vren.batch_vtx_count += nv;
    g_vren.batch_idx_count += nidx;
    return true;
}

static bool tryBatchDrawElements(GLenum mode, GLsizei count, GLenum type, const void *src_idx) {
    if (!g_vren.batch_enabled || count < 3 || count > 96 || !src_idx) return false;
    if (mode != GL_TRIANGLES && mode != GL_TRIANGLE_STRIP && mode != GL_TRIANGLE_FAN) return false;
    if (type != GL_UNSIGNED_SHORT && type != GL_UNSIGNED_BYTE) return false;

    GLuint pid = g_vren.st.active_program;
    if (pid == 0 || pid >= VREN_MAX_PROGRAMS || !g_vren.programs[pid].linked) return false;

    uint32_t icnt  = (uint32_t)count;
    uint32_t min_i = 0xFFFFFFFFu;
    uint32_t max_i = 0u;
    if (type == GL_UNSIGNED_SHORT) {
        const uint16_t *p16 = (const uint16_t *)src_idx;
        for (uint32_t i = 0u; i < icnt; ++i) {
            uint32_t v = p16[i];
            if (v < min_i) min_i = v;
            if (v > max_i) max_i = v;
        }
    } else {
        const uint8_t *p8 = (const uint8_t *)src_idx;
        for (uint32_t i = 0u; i < icnt; ++i) {
            uint32_t v = p8[i];
            if (v < min_i) min_i = v;
            if (v > max_i) max_i = v;
        }
    }
    uint32_t nv   = max_i - min_i + 1u;
    uint32_t nidx = (mode == GL_TRIANGLES) ? icnt : ((icnt - 2u) * 3u);
    if (nv > 64u || nv > VREN_BATCH_MAX_VERTS || nidx > VREN_BATCH_MAX_INDICES) return false;

    uint32_t  stride  = 0u;
    uintptr_t min_ptr = 0u;
    if (!ensureBatchClientLayout(pid, &stride, &min_ptr)) return false;

    if (g_vren.batch_idx_count != 0u &&
        (g_vren.batch_vtx_count + nv > VREN_BATCH_MAX_VERTS ||
         g_vren.batch_idx_count + nidx > VREN_BATCH_MAX_INDICES)) {
        vrenFlushBatch();
    }

    uint32_t base_v = g_vren.batch_vtx_count;
    copyBatchVerts(g_vren.batch_verts + (size_t)base_v * stride,
                   (const uint8_t *)min_ptr + (size_t)min_i * stride,
                   (size_t)nv * stride);

    if (base_v == 0u) {
        g_vren.batch_idx_kind = 0u;
    } else if (g_vren.batch_idx_kind != 0u) {
        demoteBatchIndicesToCustom();
    }

    uint16_t *o    = g_vren.batch_indices + g_vren.batch_idx_count;
    uint32_t  bias = base_v - min_i;
    if (type == GL_UNSIGNED_SHORT) {
        const uint16_t *p16 = (const uint16_t *)src_idx;
        if (mode == GL_TRIANGLES) {
            for (uint32_t i = 0u; i < icnt; ++i) o[i] = (uint16_t)(p16[i] + bias);
        } else if (mode == GL_TRIANGLE_STRIP) {
            for (uint32_t i = 0u; i < icnt - 2u; ++i, o += 3) {
                o[0] = (uint16_t)(p16[i + (i & 1u)] + bias);
                o[1] = (uint16_t)(p16[i + 1u - (i & 1u)] + bias);
                o[2] = (uint16_t)(p16[i + 2u] + bias);
            }
        } else {
            uint16_t v0 = (uint16_t)(p16[0] + bias);
            for (uint32_t i = 0u; i < icnt - 2u; ++i, o += 3) {
                o[0] = v0;
                o[1] = (uint16_t)(p16[i + 1u] + bias);
                o[2] = (uint16_t)(p16[i + 2u] + bias);
            }
        }
    } else {
        const uint8_t *p8 = (const uint8_t *)src_idx;
        if (mode == GL_TRIANGLES) {
            for (uint32_t i = 0u; i < icnt; ++i) o[i] = (uint16_t)(p8[i] + bias);
        } else if (mode == GL_TRIANGLE_STRIP) {
            for (uint32_t i = 0u; i < icnt - 2u; ++i, o += 3) {
                o[0] = (uint16_t)(p8[i + (i & 1u)] + bias);
                o[1] = (uint16_t)(p8[i + 1u - (i & 1u)] + bias);
                o[2] = (uint16_t)(p8[i + 2u] + bias);
            }
        } else {
            uint16_t v0 = (uint16_t)(p8[0] + bias);
            for (uint32_t i = 0u; i < icnt - 2u; ++i, o += 3) {
                o[0] = v0;
                o[1] = (uint16_t)(p8[i + 1u] + bias);
                o[2] = (uint16_t)(p8[i + 2u] + bias);
            }
        }
    }

    g_vren.batch_vtx_count += nv;
    g_vren.batch_idx_count += nidx;
    return true;
}

void glDrawArrays(GLenum mode, GLint first, GLsizei count) {
    if (mode > GL_TRIANGLE_FAN) {
        g_vren.st.last_error = GL_INVALID_ENUM;
        return;
    }
    if (count < 0 || first < 0) {
        g_vren.st.last_error = GL_INVALID_VALUE;
        return;
    }
    if (count == 0) return;

    if (__builtin_expect(g_vren.ffp_batch_pending, 0)) {
        if (g_vren.ffp_flush_fn) g_vren.ffp_flush_fn();
    }
    if (tryBatchDrawArrays(mode, first, count)) return;
    vrenBatchFlushIfPending();

    if (mode == GL_LINE_STRIP || mode == GL_LINE_LOOP) {
        SceGxmIndexFormat fmt = (uint32_t)count <= 65535u
                              ? SCE_GXM_INDEX_FORMAT_U16 : SCE_GXM_INDEX_FORMAT_U32;
        uint32_t lcnt;
        void *idx = stageLineIndices(mode, NULL, GL_UNSIGNED_INT, (uint32_t)count, fmt, &lcnt, NULL);
        if (!idx) return;
        submitDraw(GL_LINES, fmt, idx, lcnt, (uint32_t)first, (uint32_t)count);
        return;
    }

    /* Both VBO and client streams shift their base pointer by first * stride, so indices always run 0..count-1 */
    if ((uint32_t)count <= 64000u && g_vren.seq_idx_u16) {
        submitDraw(mode, SCE_GXM_INDEX_FORMAT_U16, g_vren.seq_idx_u16,
                   (uint32_t)count, (uint32_t)first, (uint32_t)count);
    } else {
        if ((uint32_t)count > UINT32_MAX / sizeof(uint32_t)) {
            g_vren.st.last_error = GL_OUT_OF_MEMORY;
            return;
        }
        uint32_t *idx = (uint32_t *)vrenAllocScratch((uint32_t)count * sizeof(uint32_t), 4u);
        if (!idx) return;
        for (GLsizei i = 0; i < count; ++i) idx[i] = (uint32_t)i;
        submitDraw(mode, SCE_GXM_INDEX_FORMAT_U32, idx,
                   (uint32_t)count, (uint32_t)first, (uint32_t)count);
    }
}

static void drawElementsImpl(GLenum mode, GLsizei count, GLenum type,
                             const GLvoid *indices, uint32_t basevertex) {
    if (mode > GL_TRIANGLE_FAN ||
        (type != GL_UNSIGNED_BYTE && type != GL_UNSIGNED_SHORT && type != GL_UNSIGNED_INT)) {
        g_vren.st.last_error = GL_INVALID_ENUM;
        return;
    }
    if (count < 0) {
        g_vren.st.last_error = GL_INVALID_VALUE;
        return;
    }
    if (count == 0) return;
    if (__builtin_expect(g_vren.ffp_batch_pending, 0)) {
        if (g_vren.ffp_flush_fn) g_vren.ffp_flush_fn();
    }
    bool has_ibo = g_vren.st.bound_ibo != 0 && g_vren.st.bound_ibo < VREN_MAX_BUFFERS
                   && g_vren.buffers[g_vren.st.bound_ibo].data;
    if (!has_ibo && basevertex == 0u && tryBatchDrawElements(mode, count, type, indices)) {
        return;
    }
    vrenBatchFlushIfPending();

    if (has_ibo) {
        VrenBufferObj *ib = &g_vren.buffers[g_vren.st.bound_ibo];
        if (ib->last_used_frame != g_vren.frame_index) {
            ib->last_used_frame = g_vren.frame_index;
            ib->cow_this_frame  = 0u;
        }
        ib->last_used_scene = g_vren.scene_serial;
    }

    SceGxmIndexFormat fmt = (type == GL_UNSIGNED_INT) ? SCE_GXM_INDEX_FORMAT_U32 : SCE_GXM_INDEX_FORMAT_U16;
    uint32_t idx_size = (fmt == SCE_GXM_INDEX_FORMAT_U32) ? 4u : 2u;
    const void *gpu_idx = NULL;
    const void *scan_idx = NULL;
    uint32_t draw_count = (uint32_t)count;
    uint32_t scan_count = (uint32_t)count;
    uint32_t client_count = draw_count;
    bool have_client_count = false;
    const void *src_idx = has_ibo
        ? (const uint8_t *)g_vren.buffers[g_vren.st.bound_ibo].data + (uintptr_t)indices
        : indices;
    if (!src_idx) return;

    if (mode == GL_LINE_STRIP || mode == GL_LINE_LOOP) {
        uint32_t max_i = 0u;
        gpu_idx = stageLineIndices(mode, src_idx, type, draw_count, fmt, &draw_count, &max_i);
        if (!gpu_idx) return;
        client_count = max_i + 1u;
        have_client_count = true;
        mode = GL_LINES;
    } else if (type == GL_UNSIGNED_BYTE) {
        if (draw_count > UINT32_MAX / sizeof(uint16_t)) {
            g_vren.st.last_error = GL_OUT_OF_MEMORY;
            return;
        }
        uint16_t *staged = (uint16_t *)vrenAllocScratch(draw_count * sizeof(uint16_t), 4u);
        if (!staged) return;
        const uint8_t *s8 = (const uint8_t *)src_idx;
        uint32_t max_i = 0u;
        for (uint32_t i = 0; i < draw_count; ++i) {
            uint8_t v = s8[i];
            staged[i] = v;
            if (v > max_i) max_i = v;
        }
        gpu_idx = staged;
        client_count = max_i + 1u;
        have_client_count = true;
    } else if (has_ibo) {
        gpu_idx  = src_idx;
        scan_idx = src_idx;
    } else {
        if (draw_count > UINT32_MAX / idx_size) {
            g_vren.st.last_error = GL_OUT_OF_MEMORY;
            return;
        }
        void *staged = vrenAllocScratch(draw_count * idx_size, 4u);
        if (!staged) return;
        fastCopyUbuf(staged, src_idx, draw_count * idx_size);
        gpu_idx  = staged;
        scan_idx = src_idx; /* Scan CPU-cached source instead of uncached scratch RAM */
    }

    /* O(1) check: only compute max_index when any enabled attribute uses client memory (vbo_id == 0) */
    if (g_vren.st.client_attr_mask != 0u && !have_client_count && scan_idx) {
        uint32_t max_i = 0;
        if (fmt == SCE_GXM_INDEX_FORMAT_U16) {
            const uint16_t *p16 = (const uint16_t *)scan_idx;
            for (uint32_t i = 0; i < scan_count; ++i) {
                if (p16[i] > max_i) max_i = p16[i];
            }
        } else {
            const uint32_t *p32 = (const uint32_t *)scan_idx;
            for (uint32_t i = 0; i < scan_count; ++i) {
                if (p32[i] > max_i) max_i = p32[i];
            }
        }
        client_count = max_i + 1u;
    }

    submitDraw(mode, fmt, gpu_idx, draw_count, basevertex, client_count);
}

void glDrawElements(GLenum mode, GLsizei count, GLenum type, const GLvoid *indices) {
    drawElementsImpl(mode, count, type, indices, 0u);
}

void vrenDrawElementsBaseVertex(uint32_t mode, int32_t count, uint32_t type,
                                const void *indices, uint32_t basevertex) {
    drawElementsImpl((GLenum)mode, (GLsizei)count, (GLenum)type, indices, basevertex);
}

/* --- Hardware 1-Pixel Scissor Stencil Mask (bit 0x80 on existing S8D24 surface) --- */

static bool emitScissorStencilMask(uint32_t rt_w, uint32_t rt_h, int x0, int y0, int x1, int y1) {
    if (!g_vren.clear_ready || !g_vren.gxm_ctx || rt_w == 0 || rt_h == 0) return false;

    VrenProgramObj *cprog = &g_vren.programs[g_vren.clear_prog];
    if (!cprog->linked) return false;

    SceGxmVertexAttribute va;
    va.streamIndex    = 0;
    va.offset         = 0;
    va.format         = SCE_GXM_ATTRIBUTE_FORMAT_F32;
    va.componentCount = 2;
    va.regIndex       = g_vren.clear_pos_reg;

    SceGxmVertexStream vs;
    vs.stride      = sizeof(float) * 2u;
    vs.indexSource = SCE_GXM_INDEX_SOURCE_INDEX_16BIT;

    SceGxmBlendInfo bi;
    memset(&bi, 0, sizeof(bi));
    bi.colorMask = SCE_GXM_COLOR_MASK_NONE;
    bi.colorFunc = SCE_GXM_BLEND_FUNC_NONE;
    bi.alphaFunc = SCE_GXM_BLEND_FUNC_NONE;
    bi.colorSrc  = SCE_GXM_BLEND_FACTOR_ONE;
    bi.colorDst  = SCE_GXM_BLEND_FACTOR_ZERO;
    bi.alphaSrc  = SCE_GXM_BLEND_FACTOR_ONE;
    bi.alphaDst  = SCE_GXM_BLEND_FACTOR_ZERO;

    SceGxmVertexProgram   *vp = resolvePatchedVP(cprog, &va, 1, &vs, 1);
    SceGxmFragmentProgram *fp = resolvePatchedFP(cprog, &bi, activeTargetMsaa());
    if (!vp || !fp) return false;

    /* Stage exact 1-pixel quad in top-left screen NDC: sx = 0.5*rt_w*(1 + nx), sy = 0.5*rt_h*(1 + ny) */
    uint8_t *raw = (uint8_t *)vrenAllocScratch(sizeof(float) * 8u + sizeof(uint16_t) * 6u, 4u);
    if (!raw) return false;
    float    *qverts = (float *)raw;
    uint16_t *qidx   = (uint16_t *)(raw + sizeof(float) * 8u);

    const float inv_w = 2.0f / (float)rt_w;
    const float inv_h = 2.0f / (float)rt_h;
    const float nx0   = (float)x0 * inv_w - 1.0f;
    const float ny0   = (float)y0 * inv_h - 1.0f;
    const float nx1   = (float)(x1 + 1) * inv_w - 1.0f;
    const float ny1   = (float)(y1 + 1) * inv_h - 1.0f;

    qverts[0] = nx0; qverts[1] = ny0;
    qverts[2] = nx1; qverts[3] = ny0;
    qverts[4] = nx0; qverts[5] = ny1;
    qverts[6] = nx1; qverts[7] = ny1;
    qidx[0] = 0; qidx[1] = 1; qidx[2] = 2;
    qidx[3] = 2; qidx[4] = 1; qidx[5] = 3;

    SceGxmContext *ctx = g_vren.gxm_ctx;
    GLuint saved_prog  = g_vren.st.active_program;

    sceGxmSetViewportEnable(ctx, SCE_GXM_VIEWPORT_ENABLED);
    vrenGxmSetViewportVfp(ctx,
                         0.5f * (float)rt_w, 0.5f * (float)rt_w,
                         0.5f * (float)rt_h, 0.5f * (float)rt_h,
                         0.5f, 0.5f);
    sceGxmSetCullMode(ctx, SCE_GXM_CULL_NONE);
    sceGxmSetFrontPolygonMode(ctx, SCE_GXM_POLYGON_MODE_TRIANGLE_FILL);
    sceGxmSetBackPolygonMode(ctx, SCE_GXM_POLYGON_MODE_TRIANGLE_FILL);
    sceGxmSetFrontFragmentProgramEnable(ctx, SCE_GXM_FRAGMENT_PROGRAM_ENABLED);
    sceGxmSetBackFragmentProgramEnable(ctx, SCE_GXM_FRAGMENT_PROGRAM_ENABLED);
    sceGxmSetFrontDepthFunc(ctx, SCE_GXM_DEPTH_FUNC_ALWAYS);
    sceGxmSetBackDepthFunc(ctx, SCE_GXM_DEPTH_FUNC_ALWAYS);
    sceGxmSetFrontDepthWriteEnable(ctx, SCE_GXM_DEPTH_WRITE_DISABLED);
    sceGxmSetBackDepthWriteEnable(ctx, SCE_GXM_DEPTH_WRITE_DISABLED);
    sceGxmSetFrontDepthBias(ctx, 0, 0);
    sceGxmSetBackDepthBias(ctx, 0, 0);

    g_vren.st.active_program = g_vren.clear_prog;
    glUniform1f(g_vren.clear_u_depth, 0.0f);

    sceGxmSetVertexProgram(ctx, vp);
    sceGxmSetFragmentProgram(ctx, fp);
    bindProgramUniformsAndSamplers(g_vren.clear_prog, cprog, true, true);

    /* Pass 1: Clear bit 0x80 inside the active coarse 32x32 RegionClip tiles (bits 0..6 preserved). */
    sceGxmSetFrontStencilFunc(ctx, SCE_GXM_STENCIL_FUNC_ALWAYS,
                              SCE_GXM_STENCIL_OP_ZERO, SCE_GXM_STENCIL_OP_ZERO, SCE_GXM_STENCIL_OP_ZERO,
                              0xFFu, 0x80u);
    sceGxmSetBackStencilFunc(ctx, SCE_GXM_STENCIL_FUNC_ALWAYS,
                             SCE_GXM_STENCIL_OP_ZERO, SCE_GXM_STENCIL_OP_ZERO, SCE_GXM_STENCIL_OP_ZERO,
                             0xFFu, 0x80u);
    sceGxmSetFrontStencilRef(ctx, 0x00u);
    sceGxmSetBackStencilRef(ctx, 0x00u);
    sceGxmSetVertexStream(ctx, 0, g_vren.clear_vtx_gpu);
    sceGxmDraw(ctx, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, g_vren.clear_idx_gpu, 3);

    /* Pass 2: Set bit 0x80 on the exact 1-pixel scissor rectangle [x0..x1, y0..y1]. */
    sceGxmSetFrontStencilFunc(ctx, SCE_GXM_STENCIL_FUNC_ALWAYS,
                              SCE_GXM_STENCIL_OP_REPLACE, SCE_GXM_STENCIL_OP_REPLACE, SCE_GXM_STENCIL_OP_REPLACE,
                              0xFFu, 0x80u);
    sceGxmSetBackStencilFunc(ctx, SCE_GXM_STENCIL_FUNC_ALWAYS,
                             SCE_GXM_STENCIL_OP_REPLACE, SCE_GXM_STENCIL_OP_REPLACE, SCE_GXM_STENCIL_OP_REPLACE,
                             0xFFu, 0x80u);
    sceGxmSetFrontStencilRef(ctx, 0x80u);
    sceGxmSetBackStencilRef(ctx, 0x80u);
    sceGxmSetVertexStream(ctx, 0, qverts);
    sceGxmDraw(ctx, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, qidx, 6);

    g_vren.st.active_program    = saved_prog;
    g_vren.scissor_mask_valid   = true;
    g_vren.scissor_bit_dirty    = true;
    g_vren.scissor_mask_rect[0] = x0;
    g_vren.scissor_mask_rect[1] = y0;
    g_vren.scissor_mask_rect[2] = x1;
    g_vren.scissor_mask_rect[3] = y1;
    vrenGxmInvalidateBindings();
    return true;
}

static bool clearScissorStencilBit(uint32_t rt_w, uint32_t rt_h) {
    if (!g_vren.clear_ready || !g_vren.gxm_ctx || rt_w == 0 || rt_h == 0) return false;

    VrenProgramObj *cprog = &g_vren.programs[g_vren.clear_prog];
    if (!cprog->linked) return false;

    SceGxmVertexAttribute va;
    va.streamIndex    = 0;
    va.offset         = 0;
    va.format         = SCE_GXM_ATTRIBUTE_FORMAT_F32;
    va.componentCount = 2;
    va.regIndex       = g_vren.clear_pos_reg;

    SceGxmVertexStream vs;
    vs.stride      = sizeof(float) * 2u;
    vs.indexSource = SCE_GXM_INDEX_SOURCE_INDEX_16BIT;

    SceGxmBlendInfo bi;
    memset(&bi, 0, sizeof(bi));
    bi.colorMask = SCE_GXM_COLOR_MASK_NONE;
    bi.colorFunc = SCE_GXM_BLEND_FUNC_NONE;
    bi.alphaFunc = SCE_GXM_BLEND_FUNC_NONE;
    bi.colorSrc  = SCE_GXM_BLEND_FACTOR_ONE;
    bi.colorDst  = SCE_GXM_BLEND_FACTOR_ZERO;
    bi.alphaSrc  = SCE_GXM_BLEND_FACTOR_ONE;
    bi.alphaDst  = SCE_GXM_BLEND_FACTOR_ZERO;

    SceGxmVertexProgram   *vp = resolvePatchedVP(cprog, &va, 1, &vs, 1);
    SceGxmFragmentProgram *fp = resolvePatchedFP(cprog, &bi, activeTargetMsaa());
    if (!vp || !fp) return false;

    SceGxmContext *ctx = g_vren.gxm_ctx;
    GLuint saved_prog  = g_vren.st.active_program;

    sceGxmSetRegionClip(ctx, SCE_GXM_REGION_CLIP_NONE, 0, 0, rt_w - 1u, rt_h - 1u);
    sceGxmSetViewportEnable(ctx, SCE_GXM_VIEWPORT_ENABLED);
    vrenGxmSetViewportVfp(ctx,
                         0.5f * (float)rt_w, 0.5f * (float)rt_w,
                         0.5f * (float)rt_h, 0.5f * (float)rt_h,
                         0.5f, 0.5f);
    sceGxmSetCullMode(ctx, SCE_GXM_CULL_NONE);
    sceGxmSetFrontPolygonMode(ctx, SCE_GXM_POLYGON_MODE_TRIANGLE_FILL);
    sceGxmSetBackPolygonMode(ctx, SCE_GXM_POLYGON_MODE_TRIANGLE_FILL);
    sceGxmSetFrontFragmentProgramEnable(ctx, SCE_GXM_FRAGMENT_PROGRAM_ENABLED);
    sceGxmSetBackFragmentProgramEnable(ctx, SCE_GXM_FRAGMENT_PROGRAM_ENABLED);
    sceGxmSetFrontDepthFunc(ctx, SCE_GXM_DEPTH_FUNC_ALWAYS);
    sceGxmSetBackDepthFunc(ctx, SCE_GXM_DEPTH_FUNC_ALWAYS);
    sceGxmSetFrontDepthWriteEnable(ctx, SCE_GXM_DEPTH_WRITE_DISABLED);
    sceGxmSetBackDepthWriteEnable(ctx, SCE_GXM_DEPTH_WRITE_DISABLED);
    sceGxmSetFrontDepthBias(ctx, 0, 0);
    sceGxmSetBackDepthBias(ctx, 0, 0);

    uint8_t bg_bit = (uint8_t)(g_vren.scene_bg_stencil & 0x80u);
    sceGxmSetFrontStencilFunc(ctx, SCE_GXM_STENCIL_FUNC_ALWAYS,
                              SCE_GXM_STENCIL_OP_REPLACE, SCE_GXM_STENCIL_OP_REPLACE, SCE_GXM_STENCIL_OP_REPLACE,
                              0xFFu, 0x80u);
    sceGxmSetBackStencilFunc(ctx, SCE_GXM_STENCIL_FUNC_ALWAYS,
                             SCE_GXM_STENCIL_OP_REPLACE, SCE_GXM_STENCIL_OP_REPLACE, SCE_GXM_STENCIL_OP_REPLACE,
                             0xFFu, 0x80u);
    sceGxmSetFrontStencilRef(ctx, bg_bit);
    sceGxmSetBackStencilRef(ctx, bg_bit);

    g_vren.st.active_program = g_vren.clear_prog;
    glUniform1f(g_vren.clear_u_depth, 0.0f);

    sceGxmSetVertexProgram(ctx, vp);
    sceGxmSetFragmentProgram(ctx, fp);
    bindProgramUniformsAndSamplers(g_vren.clear_prog, cprog, true, true);
    sceGxmSetVertexStream(ctx, 0, g_vren.clear_vtx_gpu);
    sceGxmDraw(ctx, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, g_vren.clear_idx_gpu, 3);

    g_vren.st.active_program  = saved_prog;
    g_vren.scissor_mask_valid = false;
    g_vren.scissor_bit_dirty  = false;
    vrenGxmInvalidateBindings();
    return true;
}

/* --- Clear Implementation (Hardware tile-clear for depth/stencil + fullscreen Cg pass) --- */

void glClear(GLbitfield mask) {
    if (!g_vren.initialized || mask == 0) return;
    vrenBatchFlushIfPending();

    bool want_color   = (mask & GL_COLOR_BUFFER_BIT) != 0;
    bool want_depth   = (mask & GL_DEPTH_BUFFER_BIT) != 0;
    bool want_stencil = (mask & GL_STENCIL_BUFFER_BIT) != 0;
    bool scissored    = g_vren.st.scissor_enabled;
    bool same_scene   = g_vren.in_scene && (g_vren.scene_fbo == g_vren.st.bound_fbo);

    /* Fast path: start-of-scene unscissored depth+stencil clear uses free GXM tile clear */
    bool hw_ds_clear = false;
    if (!same_scene && !scissored && (want_depth || want_stencil)) {
        GLuint fid = g_vren.st.bound_fbo;
        if (fid == 0) {
            /* Main display depth surface always starts fresh per scene */
            hw_ds_clear = true;
        } else if (fid < VREN_MAX_FBOS && g_vren.fbos[fid].used) {
            GLuint rbid = g_vren.fbos[fid].depth_rbo;
            if (rbid != 0 && rbid < VREN_MAX_RBOS && g_vren.rbos[rbid].valid) {
                if ((want_depth && (want_stencil || !g_vren.rbos[rbid].stencil_written)) ||
                    g_vren.rbos[rbid].clear_on_next_load) {
                    g_vren.rbos[rbid].clear_on_next_load = true;
                    g_vren.rbos[rbid].stencil_written    = false;
                    hw_ds_clear = true;
                }
            }
        }
    }

    bool need_quad_depth   = want_depth && !hw_ds_clear &&
                             (scissored || !same_scene || g_vren.drew_in_scene || g_vren.scene_bg_depth != g_vren.st.clear_depth);
    bool need_quad_stencil = want_stencil && !hw_ds_clear &&
                             (scissored || !same_scene || g_vren.drew_in_scene || g_vren.scene_bg_stencil != (uint8_t)(g_vren.st.clear_stencil & 0xFF));

    vrenGxmEnsureScene();
    if (!g_vren.in_scene) return;
    if (!want_color && !need_quad_depth && !need_quad_stencil) return;
    if (!g_vren.clear_ready) return;

    uint32_t rt_w = g_vren.fb_width;
    uint32_t rt_h = g_vren.fb_height;
    bool is_fbo   = false;
    vrenGxmGetActiveTargetSize(&rt_w, &rt_h, &is_fbo);

    SceGxmContext *ctx = g_vren.gxm_ctx;
    bool use_clear_scissor_mask = false;
    if (scissored) {
        int x0 = g_vren.st.sc_x;
        int y0 = is_fbo ? g_vren.st.sc_y : ((int)rt_h - (g_vren.st.sc_y + g_vren.st.sc_h));
        int x1 = x0 + g_vren.st.sc_w - 1;
        int y1 = y0 + g_vren.st.sc_h - 1;
        if (x0 < 0) x0 = 0;
        if (y0 < 0) y0 = 0;
        if (x1 >= (int)rt_w) x1 = (int)rt_w - 1;
        if (y1 >= (int)rt_h) y1 = (int)rt_h - 1;
        if (x1 < x0 || y1 < y0) return;
        sceGxmSetRegionClip(ctx, SCE_GXM_REGION_CLIP_OUTSIDE, (uint32_t)x0, (uint32_t)y0, (uint32_t)x1, (uint32_t)y1);
        if (!need_quad_stencil && activeTargetHasDepthStencil() &&
            !isScissorTileAligned(x0, y0, x1, y1, rt_w, rt_h)) {
            bool rect_changed = !g_vren.scissor_mask_valid ||
                                g_vren.scissor_mask_rect[0] != x0 ||
                                g_vren.scissor_mask_rect[1] != y0 ||
                                g_vren.scissor_mask_rect[2] != x1 ||
                                g_vren.scissor_mask_rect[3] != y1;
            if (!rect_changed || emitScissorStencilMask(rt_w, rt_h, x0, y0, x1, y1)) {
                use_clear_scissor_mask = true;
            }
        }
    } else {
        sceGxmSetRegionClip(ctx, SCE_GXM_REGION_CLIP_NONE, 0, 0, rt_w - 1u, rt_h - 1u);
    }

    GLuint saved_prog = g_vren.st.active_program;

    sceGxmSetViewportEnable(ctx, SCE_GXM_VIEWPORT_ENABLED);
    vrenGxmSetViewportVfp(ctx,
                         0.5f * (float)rt_w, 0.5f * (float)rt_w,
                         0.5f * (float)rt_h, is_fbo ? (0.5f * (float)rt_h) : (-0.5f * (float)rt_h),
                         0.5f, 0.5f);
    sceGxmSetCullMode(ctx, SCE_GXM_CULL_NONE);
    sceGxmSetFrontPolygonMode(ctx, SCE_GXM_POLYGON_MODE_TRIANGLE_FILL);
    sceGxmSetBackPolygonMode(ctx, SCE_GXM_POLYGON_MODE_TRIANGLE_FILL);
    sceGxmSetFrontDepthFunc(ctx, SCE_GXM_DEPTH_FUNC_ALWAYS);
    sceGxmSetBackDepthFunc(ctx, SCE_GXM_DEPTH_FUNC_ALWAYS);
    sceGxmSetFrontDepthBias(ctx, 0, 0);
    sceGxmSetBackDepthBias(ctx, 0, 0);
    sceGxmSetFrontDepthWriteEnable(ctx, need_quad_depth ? SCE_GXM_DEPTH_WRITE_ENABLED : SCE_GXM_DEPTH_WRITE_DISABLED);
    sceGxmSetBackDepthWriteEnable(ctx,  need_quad_depth ? SCE_GXM_DEPTH_WRITE_ENABLED : SCE_GXM_DEPTH_WRITE_DISABLED);

    if (need_quad_stencil) {
        if (g_vren.scene_fbo != 0 && g_vren.scene_fbo < VREN_MAX_FBOS) {
            GLuint rbid = g_vren.fbos[g_vren.scene_fbo].depth_rbo;
            if (rbid != 0 && rbid < VREN_MAX_RBOS) g_vren.rbos[rbid].stencil_written = true;
        }
        uint8_t wmask = (uint8_t)(g_vren.st.stencil_wmask & 0xFFu);
        uint8_t sref  = (uint8_t)(g_vren.st.clear_stencil & 0xFF);
        g_vren.scissor_mask_valid  = false;
        g_vren.scissor_mask_active = false;
        if (!scissored && (wmask & 0x80u)) {
            g_vren.scissor_bit_dirty = false;
            g_vren.scene_bg_stencil  = sref;
        }
        sceGxmSetFrontStencilFunc(ctx, SCE_GXM_STENCIL_FUNC_ALWAYS,
                                  SCE_GXM_STENCIL_OP_REPLACE, SCE_GXM_STENCIL_OP_REPLACE, SCE_GXM_STENCIL_OP_REPLACE,
                                  0xFFu, wmask);
        sceGxmSetBackStencilFunc(ctx,  SCE_GXM_STENCIL_FUNC_ALWAYS,
                                  SCE_GXM_STENCIL_OP_REPLACE, SCE_GXM_STENCIL_OP_REPLACE, SCE_GXM_STENCIL_OP_REPLACE,
                                  0xFFu, wmask);
        sceGxmSetFrontStencilRef(ctx, sref);
        sceGxmSetBackStencilRef(ctx,  sref);
    } else if (use_clear_scissor_mask) {
        sceGxmSetFrontStencilFunc(ctx, SCE_GXM_STENCIL_FUNC_EQUAL,
                                  SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP,
                                  0x80u, 0x00u);
        sceGxmSetBackStencilFunc(ctx,  SCE_GXM_STENCIL_FUNC_EQUAL,
                                  SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP,
                                  0x80u, 0x00u);
        sceGxmSetFrontStencilRef(ctx, 0x80u);
        sceGxmSetBackStencilRef(ctx,  0x80u);
    } else {
        sceGxmSetFrontStencilFunc(ctx, SCE_GXM_STENCIL_FUNC_ALWAYS,
                                  SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP,
                                  0xFFu, 0x00u);
        sceGxmSetBackStencilFunc(ctx,  SCE_GXM_STENCIL_FUNC_ALWAYS,
                                  SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP,
                                  0xFFu, 0x00u);
    }

    VrenProgramObj *cprog = &g_vren.programs[g_vren.clear_prog];

    SceGxmVertexAttribute va;
    va.streamIndex    = 0;
    va.offset         = 0;
    va.format         = SCE_GXM_ATTRIBUTE_FORMAT_F32;
    va.componentCount = 2;
    va.regIndex       = g_vren.clear_pos_reg;

    SceGxmVertexStream vs;
    vs.stride      = sizeof(float) * 2u;
    vs.indexSource = SCE_GXM_INDEX_SOURCE_INDEX_16BIT;

    SceGxmBlendInfo bi;
    memset(&bi, 0, sizeof(bi));
    bi.colorMask = want_color ? g_vren.st.color_mask : SCE_GXM_COLOR_MASK_NONE;
    bi.colorFunc = SCE_GXM_BLEND_FUNC_NONE;
    bi.alphaFunc = SCE_GXM_BLEND_FUNC_NONE;
    bi.colorSrc  = SCE_GXM_BLEND_FACTOR_ONE;
    bi.colorDst  = SCE_GXM_BLEND_FACTOR_ZERO;
    bi.alphaSrc  = SCE_GXM_BLEND_FACTOR_ONE;
    bi.alphaDst  = SCE_GXM_BLEND_FACTOR_ZERO;

    SceGxmVertexProgram   *vp = resolvePatchedVP(cprog, &va, 1, &vs, 1);
    SceGxmFragmentProgram *fp = resolvePatchedFP(cprog, &bi, activeTargetMsaa());
    if (vp && fp) {
        g_vren.st.active_program = g_vren.clear_prog;
        glUniform4f(g_vren.clear_u_color,
                    g_vren.st.clear_color[0], g_vren.st.clear_color[1],
                    g_vren.st.clear_color[2], g_vren.st.clear_color[3]);
        glUniform1f(g_vren.clear_u_depth, g_vren.st.clear_depth * 2.0f - 1.0f);

        sceGxmSetVertexProgram(ctx, vp);
        sceGxmSetFragmentProgram(ctx, fp);
        bindProgramUniformsAndSamplers(g_vren.clear_prog, cprog, true, true);
        sceGxmSetVertexStream(ctx, 0, g_vren.clear_vtx_gpu);
        sceGxmDraw(ctx, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, g_vren.clear_idx_gpu, 3);
        g_vren.frame_draws++;
    }

    g_vren.st.active_program = saved_prog;
    g_vren.st.dirty_mask = VREN_DIRTY_ALL;
    vrenGxmInvalidateBindings();
}
