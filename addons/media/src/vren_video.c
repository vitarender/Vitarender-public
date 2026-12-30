/* VitaRenderMedia: Hardware H.264 + AAC MP4 player over SceAvcdec & SceAudiodec. */
#include "vren_video.h"

#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <psp2/audiodec.h>
#include <psp2/audioout.h>
#include <psp2/gxm.h>
#include <psp2/io/fcntl.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/sysmodule.h>
#include <psp2/videodec.h>

#define VID_PICTURES   3
#define VID_REF_FRAMES 5
#define VID_MAX_W      960u
#define VID_MAX_H      544u
#define VID_AAC_ES_MAX 1536u
#define VID_AAC_PCM    4096u
#define VID_ALIGN(x, a) (((x) + ((a) - 1u)) & ~((a) - 1u))

typedef struct {
    uint32_t at, size;
    uint64_t pts;
} VidSample;

typedef struct {
    VidSample *s;
    uint32_t   n, max_size, timescale, delta;
} VidTrack;

static VrenVideoGlExecFn g_gl_exec;
static volatile int      g_playing;
static volatile int      g_paused;
static int               g_ended;
static int               g_loop;
static SceUID            g_fd = -1;
static uint32_t          g_file_size;
static uint64_t          g_start_us;
static uint64_t          g_pause_us;
static volatile int      g_volume = SCE_AUDIO_VOLUME_0DB;

static VidTrack g_vtrack, g_atrack;
static uint8_t  g_avc_cfg[512];
static uint32_t g_avc_cfg_len;
static int      g_nal_size;
static uint32_t g_width, g_height, g_sample_rate, g_channels;

static int            g_vdec_lib, g_vdec_open, g_vdec_errors;
static SceAvcdecCtrl  g_vdec;
static SceUID         g_vblock = -1;
static uint8_t       *g_vmem, *g_es, *g_pics[VID_PICTURES];
static uint32_t       g_es_max, g_pitch, g_pic_h, g_vmem_size;
static GLuint         g_ptex[VID_PICTURES];
static SceGxmTexture *g_pgxm[VID_PICTURES];
static void          *g_pfallback[VID_PICTURES];
static int            g_pic_next, g_pic_shown = -1;
static uint32_t       g_next_vsample, g_pictures_out;
static int            g_yuv, g_to_yuv;

static int             g_adec_lib, g_adec_open;
static SceAudiodecCtrl g_actrl;
static SceAudiodecInfo g_ainfo;
static uint8_t        *g_aes, *g_apcm;
static volatile int    g_audio_on;
static SceUID          g_audio_thr = -1;

static uint64_t vidNowUs(void) {
    return sceKernelGetProcessTimeWide();
}

static void runOnGlThread(void (*fn)(void *), void *arg) {
    if (g_gl_exec) g_gl_exec(fn, arg);
    else           fn(arg);
}

void vrenVideoSetGlExecCallback(VrenVideoGlExecFn fn) {
    g_gl_exec = fn;
}

static int fileReadAt(void *buf, uint32_t n, uint32_t at) {
    return (g_fd < 0) ? -1 : sceIoPread(g_fd, buf, n, at);
}

static uint32_t rd32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static uint32_t rd16(const uint8_t *p) {
    return ((uint32_t)p[0] << 8) | p[1];
}

static const uint8_t *findBox(const uint8_t *p, const uint8_t *end, const char *type, uint32_t *out_sz) {
    while (p + 8 <= end) {
        uint32_t n = rd32(p);
        if (n < 8u || n > (uint32_t)(end - p)) return NULL;
        if (memcmp(p + 4, type, 4) == 0) {
            *out_sz = n;
            return p;
        }
        p += n;
    }
    return NULL;
}

static int parseAvcC(const uint8_t *c, uint32_t n) {
    if (n < 7u) return 0;
    g_nal_size    = (int)(c[4] & 3u) + 1;
    g_avc_cfg_len = 0;
    uint32_t at   = 5u;
    for (int list = 0; list < 2; ++list) {
        if (at >= n) return 0;
        int count = list ? (int)c[at] : (int)(c[at] & 31u);
        at++;
        for (int i = 0; i < count; ++i) {
            if (at + 2u > n) return 0;
            uint32_t len = rd16(c + at);
            at += 2u;
            if (at + len > n || g_avc_cfg_len + 4u + len > sizeof(g_avc_cfg)) return 0;
            static const uint8_t k_start[4] = { 0, 0, 0, 1 };
            memcpy(g_avc_cfg + g_avc_cfg_len, k_start, 4);
            memcpy(g_avc_cfg + g_avc_cfg_len + 4u, c + at, len);
            g_avc_cfg_len += 4u + len;
            at += len;
        }
    }
    return g_avc_cfg_len > 0u;
}

static void parseTrack(const uint8_t *trak, uint32_t trak_sz) {
    uint32_t n = 0, n2 = 0, n3 = 0;
    const uint8_t *end  = trak + trak_sz;
    const uint8_t *mdia = findBox(trak + 8, end, "mdia", &n);
    if (!mdia) return;
    const uint8_t *mend = mdia + n;
    const uint8_t *hdlr = findBox(mdia + 8, mend, "hdlr", &n);
    if (!hdlr || n < 20u) return;

    int is_vid = (memcmp(hdlr + 16, "vide", 4) == 0);
    if (!is_vid && memcmp(hdlr + 16, "soun", 4) != 0) return;

    VidTrack *t = is_vid ? &g_vtrack : &g_atrack;
    const uint8_t *mdhd = findBox(mdia + 8, mend, "mdhd", &n);
    const uint8_t *minf = findBox(mdia + 8, mend, "minf", &n2);
    const uint8_t *stbl = minf ? findBox(minf + 8, minf + n2, "stbl", &n3) : NULL;
    if (t->s || !mdhd || n < 32u || !stbl) return;

    t->timescale = rd32(mdhd + (mdhd[8] == 1 ? 28 : 20));
    const uint8_t *p    = stbl + 8;
    const uint8_t *send = stbl + n3;

    const uint8_t *stsd = findBox(p, send, "stsd", &n);
    if (!stsd || n < 40u) return;
    const uint8_t *entry = stsd + 16;
    uint32_t esize = rd32(entry);
    if (esize > n - 16u || esize < 36u) return;

    if (is_vid) {
        if (memcmp(entry + 4, "avc1", 4) != 0 || esize < 86u) return;
        g_width  = rd16(entry + 32);
        g_height = rd16(entry + 34);
        const uint8_t *avcc = findBox(entry + 86, entry + esize, "avcC", &n);
        if (!avcc || !parseAvcC(avcc + 8, n - 8u)) return;
    } else {
        if (memcmp(entry + 4, "mp4a", 4) != 0) return;
        g_channels    = rd16(entry + 24);
        g_sample_rate = rd32(entry + 32) >> 16;
    }

    const uint8_t *stts = findBox(p, send, "stts", &n);
    uint32_t stts_n = (stts && n >= 16u) ? rd32(stts + 12) : 0u;
    if (stts && 16u + (uint64_t)stts_n * 8u > n) {
        stts_n = (n > 16u) ? ((n - 16u) / 8u) : 0u;
    }
    t->delta = (stts && stts_n > 0u) ? rd32(stts + 20) : 0u;

    uint32_t nsz = 0, nsc = 0, nco = 0;
    const uint8_t *stsz = findBox(p, send, "stsz", &nsz);
    const uint8_t *stsc = findBox(p, send, "stsc", &nsc);
    const uint8_t *stco = findBox(p, send, "stco", &nco);
    int wide = 0;
    if (!stco) {
        stco = findBox(p, send, "co64", &nco);
        wide = 1;
    }
    if (!stsz || nsz < 20u || !stsc || nsc < 16u || !stco || nco < 16u) return;

    uint32_t fixed    = rd32(stsz + 12);
    uint32_t count    = rd32(stsz + 16);
    uint32_t nentries = rd32(stsc + 12);
    uint32_t nchunks  = rd32(stco + 12);
    if ((!fixed && 20u + (uint64_t)count * 4u > nsz) ||
        16u + (uint64_t)nentries * 12u > nsc ||
        16u + (uint64_t)nchunks * (wide ? 8u : 4u) > nco || !nentries) {
        return;
    }

    t->s = (VidSample *)malloc((size_t)count * sizeof(VidSample));
    if (!t->s) return;
    t->n = t->max_size = 0u;

    uint32_t e = 0u;
    for (uint32_t c = 0; c < nchunks && t->n < count; ++c) {
        while (e + 1u < nentries && rd32(stsc + 16u + (e + 1u) * 12u) <= c + 1u) e++;
        uint32_t per_chunk = rd32(stsc + 16u + e * 12u + 4u);
        uint32_t at = wide ? rd32(stco + 16u + c * 8u + 4u) : rd32(stco + 16u + c * 4u);
        for (uint32_t k = 0; k < per_chunk && t->n < count; ++k) {
            uint32_t sz = fixed ? fixed : rd32(stsz + 20u + t->n * 4u);
            t->s[t->n].at   = at;
            t->s[t->n].size = sz;
            t->s[t->n].pts  = 0u;
            if (sz > t->max_size) t->max_size = sz;
            at += sz;
            t->n++;
        }
    }

    uint64_t cur_pts    = 0u;
    uint32_t si         = 0u;
    uint32_t last_delta = t->delta ? t->delta : 1u;
    for (uint32_t j = 0; j < stts_n && si < t->n; ++j) {
        uint32_t sc = rd32(stts + 16u + j * 8u);
        uint32_t sd = rd32(stts + 20u + j * 8u);
        if (sd) last_delta = sd;
        for (uint32_t k = 0; k < sc && si < t->n; ++k, ++si) {
            t->s[si].pts = cur_pts;
            cur_pts += sd;
        }
    }
    for (; si < t->n; ++si) {
        t->s[si].pts = cur_pts;
        cur_pts += last_delta;
    }
}

static void freeTracks(void) {
    free(g_vtrack.s);
    free(g_atrack.s);
    memset(&g_vtrack, 0, sizeof(g_vtrack));
    memset(&g_atrack, 0, sizeof(g_atrack));
    g_width = g_height = g_sample_rate = g_channels = 0u;
    g_avc_cfg_len = 0u;
    g_nal_size    = 0;
}

static int loadTables(void) {
    freeTracks();
    uint32_t at = 0, moov_at = 0, moov_len = 0;
    uint8_t box[8];
    while (at + 8u <= g_file_size && fileReadAt(box, 8u, at) == 8) {
        uint32_t len = rd32(box);
        if (len < 8u || len > g_file_size - at) break;
        if (memcmp(box + 4, "moov", 4) == 0) {
            moov_at  = at;
            moov_len = len;
        }
        at += len;
    }
    uint8_t *moov = moov_len ? (uint8_t *)malloc(moov_len) : NULL;
    if (!moov || fileReadAt(moov, moov_len, moov_at) != (int)moov_len) {
        free(moov);
        return -1;
    }
    for (const uint8_t *p = moov + 8, *end = moov + moov_len; p + 8 <= end;) {
        uint32_t len = rd32(p);
        if (len < 8u || len > (uint32_t)(end - p)) break;
        if (memcmp(p + 4, "trak", 4) == 0) parseTrack(p, len);
        p += len;
    }
    free(moov);
    if (!g_vtrack.n || !g_vtrack.delta || !g_vtrack.timescale || g_nal_size != 4) return -1;
    return 0;
}

static void initPictureTextures(void) {
    for (int i = 0; i < VID_PICTURES; ++i) {
        sceGxmTextureInitLinear(
            g_pgxm[i], g_pics[i],
            g_yuv ? SCE_GXM_TEXTURE_FORMAT_YUV420P2_CSC0 : SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR,
            g_pitch, g_pic_h, 0);
        sceGxmTextureSetMinFilter(g_pgxm[i], SCE_GXM_TEXTURE_FILTER_LINEAR);
        sceGxmTextureSetMagFilter(g_pgxm[i], SCE_GXM_TEXTURE_FILTER_LINEAR);
    }
}

static void glResetTexCb(void *arg) {
    (void)arg;
    glFinish();
    for (int i = 0; i < VID_PICTURES; ++i) {
        if (g_pgxm[i] && g_pfallback[i]) {
            sceGxmTextureInitLinear(g_pgxm[i], g_pfallback[i],
                                    SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR, 8u, 8u, 0u);
            sceGxmTextureSetMinFilter(g_pgxm[i], SCE_GXM_TEXTURE_FILTER_LINEAR);
            sceGxmTextureSetMagFilter(g_pgxm[i], SCE_GXM_TEXTURE_FILTER_LINEAR);
        }
    }
}

static void glCreateTexCb(void *arg) {
    (void)arg;
    static const uint32_t k_zero_8x8[64] = { 0 };
    glGenTextures(VID_PICTURES, g_ptex);
    for (int i = 0; i < VID_PICTURES; ++i) {
        glBindTexture(GL_TEXTURE_2D, g_ptex[i]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, k_zero_8x8);
        g_pgxm[i]      = vrenGetGxmTexture(GL_TEXTURE_2D);
        g_pfallback[i] = vrenGetTexDataPointer(GL_TEXTURE_2D);
    }
}

static void closePictures(void) {
    if (g_vdec_open) {
        sceAvcdecDeleteDecoder(&g_vdec);
        g_vdec_open = 0;
    }
    if (g_vblock >= 0) {
        runOnGlThread(glResetTexCb, NULL);
        sceGxmUnmapMemory(g_vmem);
        sceKernelFreeMemBlock(g_vblock);
        g_vblock = -1;
        g_vmem   = NULL;
    }
    g_pic_shown = -1;
}

static int openPictures(void) {
    int r;
    if (!g_vdec_lib) {
        sceSysmoduleLoadModule(SCE_SYSMODULE_AVCDEC);
        SceVideodecQueryInitInfoHwAvcdec init;
        memset(&init, 0, sizeof(init));
        init.size           = sizeof(init);
        init.horizontal     = VID_MAX_W;
        init.vertical       = VID_MAX_H;
        init.numOfRefFrames = VID_REF_FRAMES;
        init.numOfStreams   = 1;
        r = sceVideodecInitLibrary(SCE_VIDEODEC_TYPE_HW_AVCDEC, &init);
        if (r < 0) return -1;
        g_vdec_lib = 1;
    }

    g_pitch = VID_ALIGN(g_width, 16u);
    g_pic_h = VID_ALIGN(g_height, 16u);
    if (g_pitch > VID_MAX_W || g_pic_h > VID_MAX_H) return -1;

    SceAvcdecQueryDecoderInfo q = { g_pitch, g_pic_h, VID_REF_FRAMES };
    SceAvcdecDecoderInfo di;
    memset(&di, 0, sizeof(di));
    if (sceAvcdecQueryDecoderMemSize(SCE_VIDEODEC_TYPE_HW_AVCDEC, &q, &di) < 0) return -1;

    uint32_t frame_mem = VID_ALIGN(di.frameMemSize, 256u * 1024u);
    uint32_t pic_size  = VID_ALIGN(g_pitch * g_pic_h * 4u, 256u * 1024u);
    g_es_max           = VID_ALIGN(g_vtrack.max_size + g_avc_cfg_len + 64u, 256u * 1024u);
    g_vmem_size        = VID_ALIGN(frame_mem + g_es_max + VID_PICTURES * pic_size, 1024u * 1024u);

    g_vblock = sceKernelAllocMemBlock("vren_vid", SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, g_vmem_size, NULL);
    if (g_vblock < 0) {
        g_vblock = sceKernelAllocMemBlock("vren_vid", SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW, g_vmem_size, NULL);
    }
    if (g_vblock < 0) return -1;

    void *base = NULL;
    sceKernelGetMemBlockBase(g_vblock, &base);
    g_vmem = (uint8_t *)base;
    sceGxmMapMemory(g_vmem, g_vmem_size, SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE);

    memset(&g_vdec, 0, sizeof(g_vdec));
    g_vdec.frameBuf.pBuf = g_vmem;
    g_vdec.frameBuf.size = frame_mem;
    g_es                 = g_vmem + frame_mem;
    for (int i = 0; i < VID_PICTURES; ++i) {
        g_pics[i] = g_es + g_es_max + (uint32_t)i * pic_size;
        memset(g_pics[i], 0, g_pitch * g_pic_h * 4u);
    }

    r = sceAvcdecCreateDecoder(SCE_VIDEODEC_TYPE_HW_AVCDEC, &g_vdec, &q);
    if (r < 0) {
        closePictures();
        return -1;
    }
    g_vdec_open = 1;
    if (!g_ptex[0]) {
        runOnGlThread(glCreateTexCb, NULL);
    }
    initPictureTextures();
    g_pic_next     = 0;
    g_pic_shown    = -1;
    g_next_vsample = 0u;
    g_pictures_out = 0u;
    g_vdec_errors  = 0;
    return 0;
}

static int decodeOnePicture(void) {
    if (g_next_vsample >= g_vtrack.n) {
        if (!g_loop) return -1;
        g_next_vsample = 0u;
        g_pictures_out = 0u;
        g_start_us     = vidNowUs();
    }
    const VidSample *s = &g_vtrack.s[g_next_vsample++];
    uint32_t at = 0u;
    if (g_next_vsample == 1u) {
        memcpy(g_es, g_avc_cfg, g_avc_cfg_len);
        at = g_avc_cfg_len;
    }
    if (s->size > g_es_max - at || fileReadAt(g_es + at, s->size, s->at) != (int)s->size) {
        g_vdec_errors++;
        return 0;
    }
    uint32_t end = at + s->size;
    for (uint32_t p = at; p < end;) {
        uint32_t rem = end - p;
        if (rem < 4u) {
            g_vdec_errors++;
            return 0;
        }
        uint32_t len = rd32(g_es + p);
        if (len > rem - 4u) {
            g_vdec_errors++;
            return 0;
        }
        g_es[p] = g_es[p + 1u] = g_es[p + 2u] = 0;
        g_es[p + 3u] = 1;
        p += 4u + len;
    }

    SceAvcdecAu au;
    memset(&au, 0, sizeof(au));
    au.pts.upper = au.pts.lower = au.dts.upper = au.dts.lower = 0xFFFFFFFFu;
    au.es.pBuf = g_es;
    au.es.size = at + s->size;

    SceAvcdecPicture pic;
    memset(&pic, 0, sizeof(pic));
    pic.size              = sizeof(pic);
    pic.frame.pixelType   = g_yuv ? SCE_AVCDEC_PIXELFORMAT_YUV420_PACKED_RASTER : SCE_AVCDEC_PIXELFORMAT_RGBA8888;
    pic.frame.framePitch  = g_pitch;
    pic.frame.frameWidth  = g_pitch;
    pic.frame.frameHeight = g_pic_h;
    pic.frame.opt.rgba.alpha = 0xFFu;
    pic.frame.pPicture[0] = g_pics[g_pic_next];
    pic.frame.pPicture[1] = g_pics[g_pic_next] + g_pitch * g_pic_h;

    SceAvcdecPicture *pp = &pic;
    SceAvcdecArrayPicture ap;
    memset(&ap, 0, sizeof(ap));
    ap.numOfElm = 1;
    ap.pPicture = &pp;

    if (sceAvcdecDecode(&g_vdec, &au, &ap) < 0) {
        g_vdec_errors++;
        return 0;
    }
    if (!ap.numOfOutput) return 0;

    if (g_pictures_out < 2u) {
        const uint32_t *px = (const uint32_t *)g_pics[g_pic_next];
        uint32_t sum = 0u;
        for (uint32_t i = 0; i < g_pitch * g_pic_h; i += 97u) sum |= px[i];
        if (!sum && !g_yuv && g_pictures_out == 1u) {
            g_to_yuv = 1;
        }
    }
    g_pic_shown = g_pic_next;
    g_pic_next  = (g_pic_next + 1) % VID_PICTURES;
    g_pictures_out++;
    return 1;
}

static int audioThreadFn(SceSize args, void *argp) {
    (void)args;
    (void)argp;
    int port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_BGM, 1024, (int)g_sample_rate,
                                   (g_channels == 1u) ? SCE_AUDIO_OUT_MODE_MONO : SCE_AUDIO_OUT_MODE_STEREO);
    if (port < 0) return 0;

    int vol_set = -1;
    do {
        for (uint32_t i = 0; g_audio_on && i < g_atrack.n; ++i) {
            while (g_audio_on && g_paused) sceKernelDelayThread(10000);
            if (!g_audio_on) break;
            const VidSample *s = &g_atrack.s[i];
            if (s->size > VID_AAC_ES_MAX || fileReadAt(g_aes, s->size, s->at) != (int)s->size) continue;
            if (sceAudiodecDecode(&g_actrl) < 0) continue;
            if (g_actrl.outputPcmSize != 1024u * 2u * g_channels) continue;
            if (vol_set != g_volume) {
                int v[2] = { g_volume, g_volume };
                vol_set = g_volume;
                sceAudioOutSetVolume(port, SCE_AUDIO_VOLUME_FLAG_L_CH | SCE_AUDIO_VOLUME_FLAG_R_CH, v);
            }
            sceAudioOutOutput(port, g_apcm);
        }
    } while (g_audio_on && g_loop);

    sceAudioOutOutput(port, NULL);
    sceAudioOutReleasePort(port);
    return 0;
}

static void closeAudio(void) {
    if (g_audio_thr >= 0) {
        g_audio_on = 0;
        sceKernelWaitThreadEnd(g_audio_thr, NULL, NULL);
        sceKernelDeleteThread(g_audio_thr);
        g_audio_thr = -1;
    }
    if (g_adec_open) {
        sceAudiodecDeleteDecoder(&g_actrl);
        g_adec_open = 0;
    }
    free(g_aes);
    free(g_apcm);
    g_aes = g_apcm = NULL;
}

static int openAudio(void) {
    if (!g_atrack.n || !g_sample_rate || g_channels < 1u || g_channels > 2u) return -1;
    if (!g_adec_lib) {
        SceAudiodecInitParam ip;
        memset(&ip, 0, sizeof(ip));
        ip.aac.size         = sizeof(ip.aac);
        ip.aac.totalStreams = 1;
        if (sceAudiodecInitLibrary(SCE_AUDIODEC_TYPE_AAC, &ip) < 0) return -1;
        g_adec_lib = 1;
    }
    g_aes  = (uint8_t *)memalign(256, VID_ALIGN(VID_AAC_ES_MAX, 256u));
    g_apcm = (uint8_t *)memalign(256, VID_AAC_PCM);
    if (!g_aes || !g_apcm) {
        closeAudio();
        return -1;
    }
    memset(&g_ainfo, 0, sizeof(g_ainfo));
    g_ainfo.aac.size         = sizeof(g_ainfo.aac);
    g_ainfo.aac.isAdts       = 0;
    g_ainfo.aac.ch           = g_channels;
    g_ainfo.aac.samplingRate = g_sample_rate;
    g_ainfo.aac.isSbr        = 0;

    memset(&g_actrl, 0, sizeof(g_actrl));
    g_actrl.size       = sizeof(g_actrl);
    g_actrl.pEs        = g_aes;
    g_actrl.maxEsSize  = VID_AAC_ES_MAX;
    g_actrl.pPcm       = g_apcm;
    g_actrl.maxPcmSize = VID_AAC_PCM;
    g_actrl.wordLength = 16;
    g_actrl.pInfo      = &g_ainfo;
    if (sceAudiodecCreateDecoder(&g_actrl, SCE_AUDIODEC_TYPE_AAC) < 0) {
        closeAudio();
        return -1;
    }
    g_adec_open = 1;
    g_audio_on  = 1;

    int fb_aff = SCE_KERNEL_CPU_MASK_USER_1;
    int aff    = vrenHasCore3() ? (int)VREN_CPU_MASK_CORE3 : fb_aff;
    g_audio_thr = sceKernelCreateThread("vren_vaud", audioThreadFn, 0x40, 64 * 1024, 0, aff, NULL);
    if (g_audio_thr < 0 && aff != fb_aff) {
        g_audio_thr = sceKernelCreateThread("vren_vaud", audioThreadFn, 0x40, 64 * 1024, 0, fb_aff, NULL);
    }
    if (g_audio_thr >= 0) sceKernelStartThread(g_audio_thr, 0, NULL);
    return 0;
}

static void closeMovie(void) {
    closeAudio();
    closePictures();
    freeTracks();
    if (g_fd >= 0) {
        sceIoClose(g_fd);
        g_fd = -1;
    }
}

bool vrenVideoPlay(const char *path, bool loop) {
    closeMovie();
    g_playing = g_ended = g_paused = 0;
    g_loop    = loop ? 1 : 0;
    if (!path || !*path) return false;

    g_fd = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (g_fd < 0) return false;
    g_file_size = (uint32_t)sceIoLseek(g_fd, 0, SCE_SEEK_END);
    if (loadTables() < 0 || openPictures() < 0) {
        closeMovie();
        return false;
    }
    (void)openAudio();
    g_start_us = vidNowUs();
    g_playing  = 1;
    return true;
}

void vrenVideoStop(void) {
    closeMovie();
    g_playing = 0;
    g_paused  = 0;
}

bool vrenVideoIsPlaying(void) {
    return g_playing != 0;
}

void vrenVideoSetVolume(int vol) {
    if (vol < 0) vol = 0;
    if (vol > SCE_AUDIO_VOLUME_0DB) vol = SCE_AUDIO_VOLUME_0DB;
    g_volume = vol;
}

void vrenVideoSetPause(bool pause) {
    int want = pause ? 1 : 0;
    if (!g_playing || want == g_paused) return;
    if (want) {
        g_pause_us = vidNowUs();
        g_paused   = 1;
    } else {
        uint64_t now = vidNowUs();
        if (now > g_pause_us) g_start_us += now - g_pause_us;
        g_paused = 0;
    }
}

uint32_t vrenVideoElapsedMs(void) {
    if (!g_playing) return 0u;
    uint64_t now = g_paused ? g_pause_us : vidNowUs();
    return (now > g_start_us) ? (uint32_t)((now - g_start_us) / 1000u) : 0u;
}

uint32_t vrenVideoFrameIndex(void) {
    if (!g_playing) return 0u;
    uint64_t now = g_paused ? g_pause_us : vidNowUs();
    uint64_t us  = (now > g_start_us) ? (now - g_start_us) : 0u;
    return (uint32_t)((us * 30000u) / 1001000000u);
}

bool vrenVideoPoll(void) {
    if (!g_playing || !g_ended) return false;
    closeMovie();
    g_playing = 0;
    return true;
}

GLuint vrenVideoGetTexture(int *out_w, int *out_h, bool *out_fresh) {
    if (out_fresh) *out_fresh = false;
    if (!g_playing || g_ended) return 0u;
    if (g_paused && g_pic_shown >= 0) {
        if (out_w) *out_w = (int)g_width;
        if (out_h) *out_h = (int)g_height;
        return g_ptex[g_pic_shown];
    }

    uint64_t now           = g_paused ? g_pause_us : vidNowUs();
    uint64_t us            = (now > g_start_us) ? (now - g_start_us) : 0u;
    uint64_t elapsed_ticks = (us * (uint64_t)g_vtrack.timescale) / 1000000u;
    uint32_t before        = g_pictures_out;

    for (int tries = 0; tries < 8 && !g_to_yuv; ++tries) {
        if (g_next_vsample < g_vtrack.n && g_vtrack.s[g_next_vsample].pts > elapsed_ticks) break;
        if (decodeOnePicture() < 0) {
            g_ended = 1;
            break;
        }
    }
    if (g_to_yuv) {
        g_to_yuv = 0;
        closePictures();
        g_yuv = 1;
        if (openPictures() < 0) g_ended = 1;
        before = g_pictures_out;
    }
    if (!g_ended && g_vdec_errors > 30 && !g_pictures_out) g_ended = 1;
    if (g_pic_shown < 0) return 0u;

    if (out_fresh) *out_fresh = (g_pictures_out != before);
    if (out_w) *out_w = (int)g_width;
    if (out_h) *out_h = (int)g_height;
    return g_ptex[g_pic_shown];
}
