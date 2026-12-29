/* VitaRenderDX: Dynamic GDI32 font rasterizer backed by PS Vita ScePvf (Latin + Japanese). */
#include "vren_dx_gdi_font.h"

#include <math.h>
#include <malloc.h>
#include <stdlib.h>
#include <string.h>
#include <psp2/pvf.h>

#ifndef __ARM_PCS_VFP
typedef ScePvfError (*VrenGdiPvfEmFn)(ScePvfLibId, ScePvfFloat32) __attribute__((pcs("aapcs-vfp")));
typedef ScePvfError (*VrenGdiPvfResFn)(ScePvfLibId, ScePvfFloat32, ScePvfFloat32) __attribute__((pcs("aapcs-vfp")));
typedef ScePvfError (*VrenGdiPvfSizeFn)(ScePvfFontId, ScePvfFloat32, ScePvfFloat32) __attribute__((pcs("aapcs-vfp")));
#define GDI_PVF_SET_EM(lib, v)       ((VrenGdiPvfEmFn)(void *)scePvfSetEM)((lib), (v))
#define GDI_PVF_SET_RES(lib, h, v)   ((VrenGdiPvfResFn)(void *)scePvfSetResolution)((lib), (h), (v))
#define GDI_PVF_SET_SIZE(f, h, v)    ((VrenGdiPvfSizeFn)(void *)scePvfSetCharSize)((f), (h), (v))
#else
#define GDI_PVF_SET_EM(lib, v)       scePvfSetEM((lib), (v))
#define GDI_PVF_SET_RES(lib, h, v)   scePvfSetResolution((lib), (h), (v))
#define GDI_PVF_SET_SIZE(f, h, v)    scePvfSetCharSize((f), (h), (v))
#endif

#define GDI_MAX_FONTS 64
#define GDI_FONT_BASE 0x4F000000u

#define GGO_METRICS      0u
#define GGO_BITMAP       1u
#define GGO_GRAY2_BITMAP 4u
#define GGO_GRAY4_BITMAP 5u
#define GGO_GRAY8_BITMAP 6u
#define GGO_GLYPH_INDEX  0x0080u

typedef struct {
    int   used;
    float px_height;
    float pvf_size;
    int   weight;
    int   ascent;
    int   descent;
    int   height;
    int   ave_w;
    int   max_w;
} GdiFontSlot;

static ScePvfLibId  g_lib;
static ScePvfFontId g_font_latin;
static ScePvfFontId g_font_jpn;
static int          g_pvf_init;
static GdiFontSlot  g_fonts[GDI_MAX_FONTS];
static int          g_sel_font = -1;
static uint32_t     g_sel_handle;

static void *pvfAlloc(void *u, unsigned int sz)             { (void)u; return memalign(4, (sz + 3u) & ~3u); }
static void *pvfRealloc(void *u, void *p, unsigned int sz)  { (void)u; return realloc(p, (sz + 3u) & ~3u); }
static void  pvfFree(void *u, void *p)                      { (void)u; free(p); }

static void ensurePvf(void) {
    if (g_pvf_init) return;
    g_pvf_init = 1;

    ScePvfInitRec init = { NULL, 8, NULL, NULL, pvfAlloc, pvfRealloc, pvfFree };
    ScePvfError err = 0;
    g_lib = scePvfNewLib(&init, &err);
    if (err || !g_lib) return;

    GDI_PVF_SET_EM(g_lib, 72.0f / (10.125f * 128.0f));
    GDI_PVF_SET_RES(g_lib, 128.0f, 128.0f);

    ScePvfFontStyleInfo st;
    memset(&st, 0, sizeof(st));
    st.languageCode = SCE_PVF_LANGUAGE_LATIN;
    st.familyCode   = SCE_PVF_DEFAULT_FAMILY_CODE;
    st.style        = SCE_PVF_DEFAULT_STYLE_CODE;
    ScePvfFontIndex idx = scePvfFindOptimumFont(g_lib, &st, &err);
    if (!err) g_font_latin = scePvfOpen(g_lib, idx, 0, &err);

    memset(&st, 0, sizeof(st));
    st.languageCode = SCE_PVF_LANGUAGE_J;
    st.familyCode   = SCE_PVF_DEFAULT_FAMILY_CODE;
    st.style        = SCE_PVF_DEFAULT_STYLE_CODE;
    idx = scePvfFindOptimumFont(g_lib, &st, &err);
    if (!err) g_font_jpn = scePvfOpen(g_lib, idx, 0, &err);
}

static ScePvfFontId pickFont(uint32_t ch) {
    ensurePvf();
    if (ch >= 0x3000u && g_font_jpn) return g_font_jpn;
    return g_font_latin ? g_font_latin : g_font_jpn;
}

static GdiFontSlot *curFont(void) {
    if (g_sel_font >= 0 && g_sel_font < GDI_MAX_FONTS && g_fonts[g_sel_font].used)
        return &g_fonts[g_sel_font];
    return NULL;
}

static uint32_t createFontCommon(int32_t lf_height, int32_t lf_weight) {
    ensurePvf();
    float px = (float)(lf_height < 0 ? -lf_height : (lf_height > 0 ? lf_height : 24));
    if (px < 8.0f)   px = 8.0f;
    if (px > 128.0f) px = 128.0f;

    int slot = -1;
    for (int i = 0; i < GDI_MAX_FONTS; ++i) {
        if (!g_fonts[i].used) { slot = i; break; }
    }
    if (slot < 0) slot = 0;

    GdiFontSlot *fs = &g_fonts[slot];
    memset(fs, 0, sizeof(*fs));
    fs->used      = 1;
    fs->px_height = px;
    fs->weight    = lf_weight;

    float pvf_sz = px * 0.50f;
    ScePvfFontId f = g_font_latin ? g_font_latin : g_font_jpn;
    if (f) {
        ScePvfCharInfo ciA, ciG;
        for (int pass = 0; pass < 2; ++pass) {
            GDI_PVF_SET_SIZE(f, pvf_sz, pvf_sz);
            if (scePvfGetCharInfo(f, 'A', &ciA) == 0) {
                float cap = ciA.glyphMetrics.horizontalBearingY64 / 64.0f;
                if (cap >= 1.0f) pvf_sz *= (px * 0.72f) / cap;
            }
        }
        GDI_PVF_SET_SIZE(f, pvf_sz, pvf_sz);
        float asc = px * 0.80f, desc = px * 0.20f, adv = px * 0.55f;
        if (scePvfGetCharInfo(f, 'A', &ciA) == 0) {
            asc = ciA.glyphMetrics.horizontalBearingY64 / 64.0f + px * 0.08f;
            adv = ciA.glyphMetrics.horizontalAdvance64 / 64.0f;
        }
        if (scePvfGetCharInfo(f, 'g', &ciG) == 0) {
            float d = (ciG.glyphMetrics.height64 - ciG.glyphMetrics.horizontalBearingY64) / 64.0f;
            if (d > 1.0f) desc = d + 1.0f;
        }
        fs->pvf_size = pvf_sz;
        fs->ascent   = (int)ceilf(asc);
        fs->descent  = (int)ceilf(desc);
        fs->height   = fs->ascent + fs->descent;
        fs->ave_w    = (int)ceilf(adv);
        fs->max_w    = (int)ceilf(px);
    } else {
        fs->pvf_size = pvf_sz;
        fs->ascent   = (int)ceilf(px * 0.8f);
        fs->descent  = (int)ceilf(px * 0.2f);
        fs->height   = (int)ceilf(px);
        fs->ave_w    = (int)ceilf(px * 0.5f);
        fs->max_w    = (int)ceilf(px);
    }
    return GDI_FONT_BASE + (uint32_t)slot;
}

static void g_CreateFontIndirectW(void) {
    const uint8_t *lf = (const uint8_t *)APTR(0);
    int32_t h = lf ? *(const int32_t *)(lf + 0)  : -24;
    int32_t w = lf ? *(const int32_t *)(lf + 16) : 400;
    RET(createFontCommon(h, w), 1);
}

static void g_CreateFontIndirectA(void) {
    const uint8_t *lf = (const uint8_t *)APTR(0);
    int32_t h = lf ? *(const int32_t *)(lf + 0)  : -24;
    int32_t w = lf ? *(const int32_t *)(lf + 16) : 400;
    RET(createFontCommon(h, w), 1);
}

static void g_SelectObject(void) {
    uint32_t h = A32(1);
    if (h >= GDI_FONT_BASE && h < GDI_FONT_BASE + GDI_MAX_FONTS) {
        uint32_t prev = g_sel_handle;
        g_sel_font   = (int)(h - GDI_FONT_BASE);
        g_sel_handle = h;
        RET(prev ? prev : 1u, 2);
    }
    extern const win32hle_shim win32hle_gdidc[];
    for (int i = 0; win32hle_gdidc[i].name; ++i) {
        if (strcmp(win32hle_gdidc[i].name, "SelectObject") == 0) {
            win32hle_gdidc[i].fn();
            return;
        }
    }
    RET(1u, 2);
}

static void g_DeleteObject(void) {
    uint32_t h = A32(0);
    if (h >= GDI_FONT_BASE && h < GDI_FONT_BASE + GDI_MAX_FONTS) {
        int slot = (int)(h - GDI_FONT_BASE);
        g_fonts[slot].used = 0;
        if (g_sel_font == slot) { g_sel_font = -1; g_sel_handle = 0; }
        RET(1u, 1);
    }
    extern const win32hle_shim win32hle_gdidc[];
    for (int i = 0; win32hle_gdidc[i].name; ++i) {
        if (strcmp(win32hle_gdidc[i].name, "DeleteObject") == 0) {
            win32hle_gdidc[i].fn();
            return;
        }
    }
    RET(1u, 1);
}

static void g_GetTextMetricsA(void) {
    uint8_t *tm = (uint8_t *)APTR(1);
    if (!tm) RET(0u, 2);
    memset(tm, 0, 56);
    GdiFontSlot *fs = curFont();
    *(int32_t *)(tm +  0) = fs ? fs->height  : 24;
    *(int32_t *)(tm +  4) = fs ? fs->ascent  : 19;
    *(int32_t *)(tm +  8) = fs ? fs->descent : 5;
    *(int32_t *)(tm + 20) = fs ? fs->ave_w   : 12;
    *(int32_t *)(tm + 24) = fs ? fs->max_w   : 24;
    *(int32_t *)(tm + 28) = fs ? fs->weight  : 400;
    *(int32_t *)(tm + 36) = 96;
    *(int32_t *)(tm + 40) = 96;
    tm[44] = 32;
    tm[45] = 255;
    tm[46] = '?';
    tm[47] = ' ';
    RET(1u, 2);
}

static void g_GetTextMetricsW(void) {
    uint8_t *tm = (uint8_t *)APTR(1);
    if (!tm) RET(0u, 2);
    memset(tm, 0, 60);
    GdiFontSlot *fs = curFont();
    *(int32_t  *)(tm +  0) = fs ? fs->height  : 24;
    *(int32_t  *)(tm +  4) = fs ? fs->ascent  : 19;
    *(int32_t  *)(tm +  8) = fs ? fs->descent : 5;
    *(int32_t  *)(tm + 20) = fs ? fs->ave_w   : 12;
    *(int32_t  *)(tm + 24) = fs ? fs->max_w   : 24;
    *(int32_t  *)(tm + 28) = fs ? fs->weight  : 400;
    *(int32_t  *)(tm + 36) = 96;
    *(int32_t  *)(tm + 40) = 96;
    *(uint16_t *)(tm + 44) = 32u;
    *(uint16_t *)(tm + 46) = 0xFFFFu;
    *(uint16_t *)(tm + 48) = '?';
    *(uint16_t *)(tm + 50) = ' ';
    RET(1u, 2);
}

static void g_GetGlyphIndicesW(void) {
    const uint16_t *str = (const uint16_t *)APTR(1);
    int32_t c           = (int32_t)A32(2);
    uint16_t *gi        = (uint16_t *)APTR(3);
    if (!str || !gi || c <= 0) RET(0u, 5);
    for (int32_t i = 0; i < c; ++i) gi[i] = str[i];
    RET((uint32_t)c, 5);
}

static void g_GetKerningPairs(void) { RET(0u, 3); }

static void g_GetGlyphOutlineW(void) {
    uint32_t ch   = A32(1);
    uint32_t fmt  = A32(2) & ~GGO_GLYPH_INDEX;
    uint8_t *gm   = (uint8_t *)APTR(3);
    uint32_t cbuf = A32(4);
    uint8_t *buf  = (uint8_t *)APTR(5);

    GdiFontSlot *fs = curFont();
    ScePvfFontId f  = pickFont(ch);
    if (!f) {
        if (gm) memset(gm, 0, 20);
        RET(0xFFFFFFFFu, 7);
    }
    float sz = fs ? fs->pvf_size : 12.0f;
    GDI_PVF_SET_SIZE(f, sz, sz);

    ScePvfCharInfo ci;
    if (scePvfGetCharInfo(f, (ScePvfCharCode)ch, &ci) != 0) {
        if (scePvfGetCharInfo(f, ch == ' ' ? ' ' : '?', &ci) != 0) {
            if (gm) memset(gm, 0, 20);
            RET(0xFFFFFFFFu, 7);
        }
    }

    int bw  = (ci.glyphMetrics.width64 + 63) >> 6;
    int bh  = (ci.glyphMetrics.height64 + 63) >> 6;
    int bx  = ci.glyphMetrics.horizontalBearingX64 >> 6;
    int by  = (ci.glyphMetrics.horizontalBearingY64 + 63) >> 6;
    int adv = (ci.glyphMetrics.horizontalAdvance64 + 32) >> 6;

    if (bw < 0) bw = 0;
    if (bh < 0) bh = 0;
    if (bw > 256) bw = 256;
    if (bh > 256) bh = 256;

    if (gm) {
        *(uint32_t *)(gm +  0) = (uint32_t)(bw > 0 ? bw : 1);
        *(uint32_t *)(gm +  4) = (uint32_t)(bh > 0 ? bh : 1);
        *(int32_t  *)(gm +  8) = bx;
        *(int32_t  *)(gm + 12) = by;
        *(int16_t  *)(gm + 16) = (int16_t)adv;
        *(int16_t  *)(gm + 18) = 0;
    }
    if (fmt == GGO_METRICS) RET(0u, 7);

    uint32_t out_w  = (uint32_t)(bw > 0 ? bw : 1);
    uint32_t out_h  = (uint32_t)(bh > 0 ? bh : 1);
    uint32_t stride = (fmt == GGO_BITMAP)
                    ? ((((out_w + 7u) >> 3) + 3u) & ~3u)
                    : ((out_w + 3u) & ~3u);
    uint32_t needed = stride * out_h;

    if (!buf || cbuf == 0u) RET(needed, 7);
    if (cbuf < needed)      RET(0xFFFFFFFFu, 7);

    memset(buf, 0, needed);
    if (bw > 0 && bh > 0) {
        uint8_t *tmp = (uint8_t *)calloc(1, (size_t)bw * (size_t)bh);
        if (tmp) {
            ScePvfUserImageBufferRec img;
            memset(&img, 0, sizeof(img));
            img.pixelFormat  = SCE_PVF_USERIMAGE_DIRECT8;
            img.xPos64       = -(bx << 6);
            img.yPos64       =  (by << 6);
            img.rect.width   = bw;
            img.rect.height  = bh;
            img.bytesPerLine = bw;
            img.buffer       = tmp;
            scePvfGetCharGlyphImage(f, (ScePvfCharCode)ch, &img);

            if (fmt == GGO_BITMAP) {
                for (int y = 0; y < bh; ++y) {
                    uint8_t *drow       = buf + (size_t)y * stride;
                    const uint8_t *srow = tmp + (size_t)y * bw;
                    for (int x = 0; x < bw; ++x) {
                        if (srow[x] >= 128u) drow[x >> 3] |= (uint8_t)(0x80u >> (x & 7));
                    }
                }
            } else {
                uint32_t max_lvl = (fmt == GGO_GRAY8_BITMAP) ? 64u
                                 : (fmt == GGO_GRAY4_BITMAP) ? 16u
                                 : (fmt == GGO_GRAY2_BITMAP) ? 4u : 64u;
                for (int y = 0; y < bh; ++y) {
                    uint8_t *drow       = buf + (size_t)y * stride;
                    const uint8_t *srow = tmp + (size_t)y * bw;
                    for (int x = 0; x < bw; ++x) {
                        drow[x] = (uint8_t)(((uint32_t)srow[x] * max_lvl + 127u) / 255u);
                    }
                }
            }
            free(tmp);
        }
    }
    RET(needed, 7);
}

const win32hle_shim vren_dx_gdi_font_shims[] = {
    { "CreateFontIndirectW", g_CreateFontIndirectW },
    { "CreateFontIndirectA", g_CreateFontIndirectA },
    { "SelectObject",        g_SelectObject },
    { "DeleteObject",        g_DeleteObject },
    { "GetTextMetricsA",     g_GetTextMetricsA },
    { "GetTextMetricsW",     g_GetTextMetricsW },
    { "GetGlyphIndicesW",    g_GetGlyphIndicesW },
    { "GetGlyphOutlineW",    g_GetGlyphOutlineW },
    { "GetKerningPairsA",    g_GetKerningPairs },
    { "GetKerningPairsW",    g_GetKerningPairs },
    { NULL, NULL }
};
