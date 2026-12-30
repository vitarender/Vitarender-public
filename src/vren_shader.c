#include "vren_internal.h"

#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>

/*
 * Runtime Cg -> GXP compiler backed directly by SceShaccCg_stub
 * (loaded from ur0:data/libshacccg.suprx) and SceGxmShaderPatcher.
 * Direct integration with zero external shader wrappers.
 */

static SceShaccCgSourceFile g_mem_src_file;

static void *vrenShaccMalloc(unsigned int size) {
    return malloc((size_t)size);
}

static void vrenShaccFree(void *ptr) {
    free(ptr);
}

static SceShaccCgSourceFile *vrenShaccOpenFile(
    const char *file_name,
    const SceShaccCgSourceLocation *included_from,
    const SceShaccCgCompileOptions *compile_options,
    const char **error_string)
{
    (void)file_name;
    (void)included_from;
    (void)compile_options;
    (void)error_string;
    return &g_mem_src_file;
}

static void vrenShaccReleaseFile(
    const SceShaccCgSourceFile *file,
    const SceShaccCgCompileOptions *compile_options)
{
    (void)file;
    (void)compile_options;
}

bool vrenInitShaderCompiler(const char *module_path) {
    if (g_vren.shacccg_ready) return true;

    const char *candidates[4] = {
        module_path,
        "ur0:data/libshacccg.suprx",
        "ux0:data/libshacccg.suprx",
        "app0:module/libshacccg.suprx"
    };

    SceUID mod = -1;
    for (int i = 0; i < 4; ++i) {
        if (!candidates[i] || !candidates[i][0]) continue;
        mod = sceKernelLoadStartModule(candidates[i], 0, NULL, 0, NULL, NULL);
        if (mod >= 0 || mod == (SceUID)0x8002D013 /* already loaded */) {
            vrenLog("shader: loaded SceShaccCg from %s (res=0x%08X)", candidates[i], mod);
            g_vren.shacccg_modid = mod;
            break;
        }
    }

    if (mod < 0 && mod != (SceUID)0x8002D013) {
        vrenLog("shader: failed to load libshacccg.suprx (last=0x%08X)", mod);
        return false;
    }

    int r = sceShaccCgSetDefaultAllocator(vrenShaccMalloc, vrenShaccFree);
    if (r < 0) {
        vrenLog("shader: sceShaccCgSetDefaultAllocator failed: 0x%08X", r);
        return false;
    }

    g_vren.shacccg_ready = true;
    const char *ver = sceShaccCgGetVersionString();
    vrenLog("shader: SceShaccCg ready (%s)", ver ? ver : "unknown");
    return true;
}

bool vrenIsShaderCompilerReady(void) {
    return g_vren.shacccg_ready;
}

/* Dual 64-bit hash (FNV-1a + splitmix-mixed second lane) for 128-bit .gxp cache keys */
static void vrenHashShaderKey(const char *src, uint32_t src_len, GLenum stage,
                              uint64_t *out_h1, uint64_t *out_h2)
{
    uint64_t h1 = 14695981039346656037ULL ^ (uint64_t)stage;
    uint64_t h2 = 0x9E3779B97F4A7C15ULL   ^ ((uint64_t)src_len << 32) ^ (uint64_t)stage;
    const uint8_t *p = (const uint8_t *)src;
    /* Mix format version tag so future compiler option changes invalidate cleanly */
    static const uint8_t k_tag[] = "VREN_GXP_V2";
    for (size_t i = 0; i < sizeof(k_tag) - 1u; ++i) {
        h1 ^= k_tag[i];
        h1 *= 1099511628211ULL;
        h2 ^= (uint64_t)k_tag[i] + 0x9E3779B97F4A7C15ULL + (h2 << 6) + (h2 >> 2);
    }
    for (uint32_t i = 0; i < src_len; ++i) {
        uint8_t b = p[i];
        h1 ^= b;
        h1 *= 1099511628211ULL;
        h2 = (h2 ^ b) * 0x100000001B3ULL;
        h2 ^= (h2 >> 31);
    }
    *out_h1 = h1;
    *out_h2 = h2;
}

static bool s_common_cache_dir_ready = false;

static bool vrenBuildShaderCachePath(const char *src, uint32_t src_len, GLenum stage,
                                     char *out_path, size_t out_cap)
{
    if (!g_vren.cfg.enable_shader_cache || g_vren.skip_shader_disk_cache) {
        return false;
    }
    bool use_common = g_vren.use_common_shader_cache || g_vren.in_splash;
    const char *tid = use_common
                    ? "COMMON"
                    : (g_vren.ov.title_id[0] ? g_vren.ov.title_id : "DEFAULT");
    bool *dir_ready = use_common ? &s_common_cache_dir_ready : &g_vren.shader_cache_dir_ready;
    if (!(*dir_ready)) {
        char dir[128];
        sceIoMkdir("ux0:data", 0777);
        sceIoMkdir("ux0:data/vitarender", 0777);
        sceIoMkdir("ux0:data/vitarender/cache", 0777);
        snprintf(dir, sizeof(dir), "ux0:data/vitarender/cache/%s", tid);
        sceIoMkdir(dir, 0777);
        *dir_ready = true;
    }
    uint64_t h1 = 0, h2 = 0;
    vrenHashShaderKey(src, src_len, stage, &h1, &h2);
    char st_ch = (stage == GL_VERTEX_SHADER) ? 'v' : 'f';
    snprintf(out_path, out_cap, "ux0:data/vitarender/cache/%s/%016llx%016llx_%c.gxp",
             tid, (unsigned long long)h1, (unsigned long long)h2, st_ch);
    return true;
}

static bool vrenLoadCachedGxp(const char *path, void **out_gxp, uint32_t *out_size) {
    SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (fd < 0) return false;

    SceOff sz = sceIoLseek(fd, 0, SCE_SEEK_END);
    if (sz < 64 || sz > (SceOff)(2u << 20)) {
        sceIoClose(fd);
        sceIoRemove(path);
        return false;
    }
    sceIoLseek(fd, 0, SCE_SEEK_SET);

    void *buf = memalign(16, (size_t)sz);
    if (!buf) {
        sceIoClose(fd);
        return false;
    }
    int rd = sceIoRead(fd, buf, (SceSize)sz);
    sceIoClose(fd);

    if (rd != (int)sz || sceGxmProgramCheck((const SceGxmProgram *)buf) != 0) {
        free(buf);
        sceIoRemove(path);
        return false;
    }

    *out_gxp  = buf;
    *out_size = (uint32_t)sz;
    return true;
}

static void vrenSaveCachedGxp(const char *path, const void *gxp_buf, uint32_t gxp_sz) {
    if (!path || !path[0] || !gxp_buf || gxp_sz < 64u || gxp_sz > (2u << 20)) return;
    char tmp_path[192];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", path);

    SceUID fd = sceIoOpen(tmp_path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    if (fd < 0) return;
    int wr = sceIoWrite(fd, gxp_buf, gxp_sz);
    sceIoClose(fd);

    if (wr == (int)gxp_sz) {
        sceIoRemove(path);
        if (sceIoRename(tmp_path, path) < 0) {
            sceIoRemove(tmp_path);
        }
    } else {
        sceIoRemove(tmp_path);
    }
}

bool vrenCompileCgToGxp(const char *src, uint32_t src_len, GLenum stage,
                       void **out_gxp, uint32_t *out_size,
                       char *log_buf, uint32_t log_cap)
{
    if (!src || src_len == 0) {
        if (log_buf && log_cap) log_buf[0] = '\0';
        return false;
    }

    /* Fast path: persistent disk .gxp cache (skips runtime Cg compilation completely) */
    char cache_path[180];
    bool use_cache = vrenBuildShaderCachePath(src, src_len, stage, cache_path, sizeof(cache_path));
    if (use_cache && vrenLoadCachedGxp(cache_path, out_gxp, out_size)) {
        if (log_buf && log_cap) log_buf[0] = '\0';
        g_vren.shader_cache_hits++;
        vrenLog("shader: disk cache hit #%u (%s, %u B)",
                g_vren.shader_cache_hits,
                (stage == GL_VERTEX_SHADER) ? "VS" : "FS", *out_size);
        return true;
    }

    if (!g_vren.shacccg_ready) {
        if (log_buf && log_cap) log_buf[0] = '\0';
        return false;
    }

    g_mem_src_file.fileName = "<vren_memory>";
    g_mem_src_file.text     = src;
    g_mem_src_file.size     = src_len;

    SceShaccCgCallbackList cbs;
    sceShaccCgInitializeCallbackList(&cbs, SCE_SHACCCG_TRIVIAL);
    cbs.openFile    = vrenShaccOpenFile;
    cbs.releaseFile = vrenShaccReleaseFile;

    SceShaccCgCompileOptions opts;
    memset(&opts, 0, sizeof(opts));
    sceShaccCgInitializeCompileOptions(&opts);
    opts.mainSourceFile    = g_mem_src_file.fileName;
    opts.targetProfile     = (stage == GL_VERTEX_SHADER) ? SCE_SHACCCG_PROFILE_VP : SCE_SHACCCG_PROFILE_FP;
    opts.entryFunctionName = "main";
    opts.locale            = SCE_SHACCCG_ENGLISH;
    opts.useFx             = 0;
    opts.noStdlib          = 0;
    opts.optimizationLevel = 3;
    /* Keep full IEEE F32 + exact 32-bit int indexing on vertex shaders (SGX543 fastint/fastprecision
     * breaks dynamic uniform-array indexing and blended skinning on real Vita hardware). */
    opts.useFastmath       = (stage == GL_FRAGMENT_SHADER) ? 1 : 0;
    opts.useFastprecision  = (stage == GL_FRAGMENT_SHADER) ? 1 : 0;
    opts.useFastint        = (stage == GL_FRAGMENT_SHADER) ? 1 : 0;
    opts.warningLevel      = 1;
    opts.pedantic          = 0;

    const SceShaccCgCompileOutput *out = sceShaccCgCompileProgram(&opts, &cbs, 0);
    if (!out) {
        if (log_buf && log_cap) snprintf(log_buf, log_cap, "sceShaccCgCompileProgram returned NULL");
        return false;
    }

    if (log_buf && log_cap) {
        log_buf[0] = '\0';
        uint32_t off = 0;
        for (int i = 0; i < out->diagnosticCount && off + 4 < log_cap; ++i) {
            const SceShaccCgDiagnosticMessage *d = &out->diagnostics[i];
            const char *lvl = (d->level == SCE_SHACCCG_DIAGNOSTIC_LEVEL_ERROR) ? "ERR"
                            : (d->level == SCE_SHACCCG_DIAGNOSTIC_LEVEL_WARNING) ? "WRN" : "INF";
            uint32_t line = d->location ? d->location->lineNumber : 0;
            int n = snprintf(log_buf + off, log_cap - off, "[%s L%u] %s\n",
                             lvl, line, d->message ? d->message : "");
            if (n > 0) off += (uint32_t)n;
        }
    }

    if (!out->programData || out->programSize == 0) {
        vrenLog("shader: Cg compile failed (stage=%s): %s",
               (stage == GL_VERTEX_SHADER) ? "VS" : "FS",
               (log_buf && log_buf[0]) ? log_buf : "no diagnostics");
        sceShaccCgDestroyCompileOutput(out);
        return false;
    }

    /* Copy GXP binary into 16-byte aligned heap buffer */
    void *gxp_buf = memalign(16, out->programSize);
    if (!gxp_buf) {
        sceShaccCgDestroyCompileOutput(out);
        return false;
    }
    memcpy(gxp_buf, out->programData, out->programSize);
    uint32_t gxp_sz = out->programSize;
    sceShaccCgDestroyCompileOutput(out);

    int chk = sceGxmProgramCheck((const SceGxmProgram *)gxp_buf);
    if (chk != 0) {
        vrenLog("shader: sceGxmProgramCheck failed: 0x%08X", chk);
        free(gxp_buf);
        return false;
    }

    if (use_cache) {
        vrenSaveCachedGxp(cache_path, gxp_buf, gxp_sz);
        g_vren.shader_cache_misses++;
        vrenLog("shader: disk cache miss #%u -> saved (%s, %u B)",
                g_vren.shader_cache_misses,
                (stage == GL_VERTEX_SHADER) ? "VS" : "FS", gxp_sz);
    }

    *out_gxp  = gxp_buf;
    *out_size = gxp_sz;
    return true;
}

/* Built-in fullscreen clear shader (Cg) */
static const char k_clear_vs_cg[] =
    "uniform float u_depth;\n"
    "float4 main(float2 a_pos : POSITION) : POSITION {\n"
    "    return float4(a_pos, u_depth, 1.0f);\n"
    "}\n";

static const char k_clear_fs_cg[] =
    "uniform float4 u_color;\n"
    "float4 main() : COLOR {\n"
    "    return u_color;\n"
    "}\n";

bool vrenShaderInitInternalClear(void) {
    if (g_vren.clear_ready) return true;

    g_vren.use_common_shader_cache = true;
    GLuint vs = glCreateShader(GL_VERTEX_SHADER);
    GLuint fs = glCreateShader(GL_FRAGMENT_SHADER);
    const char *vsrc = k_clear_vs_cg;
    const char *fsrc = k_clear_fs_cg;
    glShaderSource(vs, 1, &vsrc, NULL);
    glShaderSource(fs, 1, &fsrc, NULL);
    glCompileShader(vs);
    glCompileShader(fs);
    g_vren.use_common_shader_cache = false;

    GLint ok_v = 0, ok_f = 0;
    glGetShaderiv(vs, GL_COMPILE_STATUS, &ok_v);
    glGetShaderiv(fs, GL_COMPILE_STATUS, &ok_f);
    if (!ok_v || !ok_f) {
        vrenLog("shader: failed to compile internal clear shader");
        glDeleteShader(vs);
        glDeleteShader(fs);
        return false;
    }

    GLuint prog = glCreateProgram();
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    glBindAttribLocation(prog, 0, "a_pos");
    glLinkProgram(prog);
    glDeleteShader(vs);
    glDeleteShader(fs);

    GLint linked = 0;
    glGetProgramiv(prog, GL_LINK_STATUS, &linked);
    if (!linked) {
        vrenLog("shader: failed to link internal clear program");
        glDeleteProgram(prog);
        return false;
    }

    /* Fullscreen overscan triangle in clip space */
    static const float k_fs_tri[6] = {
        -1.0f, -1.0f,
         3.0f, -1.0f,
        -1.0f,  3.0f
    };
    static const uint16_t k_fs_idx[3] = { 0, 1, 2 };

    g_vren.clear_vtx_gpu = vrenAlloc(sizeof(k_fs_tri), VREN_MEM_RAM);
    g_vren.clear_idx_gpu = vrenAlloc(sizeof(k_fs_idx), VREN_MEM_RAM);
    if (!g_vren.clear_vtx_gpu || !g_vren.clear_idx_gpu) {
        glDeleteProgram(prog);
        return false;
    }
    memcpy(g_vren.clear_vtx_gpu, k_fs_tri, sizeof(k_fs_tri));
    memcpy(g_vren.clear_idx_gpu, k_fs_idx, sizeof(k_fs_idx));

    g_vren.clear_prog    = prog;
    g_vren.clear_u_color = glGetUniformLocation(prog, "u_color");
    g_vren.clear_u_depth = glGetUniformLocation(prog, "u_depth");
    {
        const SceGxmProgram *vgxp = (const SceGxmProgram *)g_vren.shaders[g_vren.programs[prog].vs_id].gxp_data;
        const SceGxmProgramParameter *p_pos = sceGxmProgramFindParameterByName(vgxp, "a_pos");
        g_vren.clear_pos_reg = p_pos ? (uint16_t)sceGxmProgramParameterGetResourceIndex(p_pos) : 0;
    }
    g_vren.clear_ready   = true;
    vrenLog("shader: internal clear pipeline ready (prog=%u)", prog);
    return true;
}

static void freeProgramUniforms(VrenProgramObj *p) {
    free(p->v_ubuf_shadow);
    free(p->f_ubuf_shadow);
    p->v_ubuf_shadow = NULL;
    p->f_ubuf_shadow = NULL;
    p->v_ubuf_size   = 0;
    p->f_ubuf_size   = 0;
    p->v_ubuf_dirty  = false;
    p->f_ubuf_dirty  = false;
    p->uniform_count = 0;
    p->sampler_count = 0;
}

static void releaseProgramVariants(VrenProgramObj *p, bool defer) {
    if (!g_vren.patcher) return;
    for (int i = 0; i < VREN_MAX_VP_CACHE; ++i) {
        if (p->vp_cache[i].valid && p->vp_cache[i].program) {
            SceGxmVertexProgram *vp = p->vp_cache[i].program;
            if (g_vren.cur_vp == vp)        g_vren.cur_vp = NULL;
            if (g_vren.cached_vp == vp)     { g_vren.cached_vp = NULL; g_vren.cached_vp_valid = false; }
            if (g_vren.cached_cli_vp == vp) { g_vren.cached_cli_vp = NULL; g_vren.cached_cli_vp_valid = false; }
            if (g_vren.batch_vp == vp)      { g_vren.batch_vp  = NULL; }
            if (defer) vrenDeferredReleaseVP(vp);
            else       sceGxmShaderPatcherReleaseVertexProgram(g_vren.patcher, vp);
        }
        p->vp_cache[i].valid   = false;
        p->vp_cache[i].program = NULL;
    }
    for (int i = 0; i < VREN_MAX_FP_CACHE; ++i) {
        if (p->fp_cache[i].valid && p->fp_cache[i].program) {
            SceGxmFragmentProgram *fp = p->fp_cache[i].program;
            if (g_vren.cur_fp == fp)    g_vren.cur_fp = NULL;
            if (g_vren.cached_fp == fp) g_vren.cached_fp = NULL;
            if (defer) vrenDeferredReleaseFP(fp);
            else       sceGxmShaderPatcherReleaseFragmentProgram(g_vren.patcher, fp);
        }
        p->fp_cache[i].valid   = false;
        p->fp_cache[i].program = NULL;
    }
}

static bool isShaderAttached(GLuint shader) {
    for (int i = 1; i < VREN_MAX_PROGRAMS; ++i) {
        if (g_vren.programs[i].used &&
            (g_vren.programs[i].vs_id == shader || g_vren.programs[i].fs_id == shader)) {
            return true;
        }
    }
    return false;
}

static void destroyShaderSlot(GLuint shader, bool defer) {
    if (shader == 0 || shader >= VREN_MAX_SHADERS) return;
    VrenShaderObj *s = &g_vren.shaders[shader];
    if (!s->used) return;
    if (s->patcher_id && g_vren.patcher) {
        if (defer) vrenDeferredUnregisterShader(s->patcher_id);
        else       sceGxmShaderPatcherUnregisterProgram(g_vren.patcher, s->patcher_id);
    }
    if (s->gxp_data) {
        if (defer) vrenDeferredHeapFree(s->gxp_data);
        else       free(s->gxp_data);
    }
    free(s->source);
    memset(s, 0, sizeof(*s));
}

void vrenShaderDestroyAll(void) {
    for (int i = 1; i < VREN_MAX_PROGRAMS; ++i) {
        if (g_vren.programs[i].used) {
            releaseProgramVariants(&g_vren.programs[i], false);
            freeProgramUniforms(&g_vren.programs[i]);
            g_vren.programs[i].used = false;
        }
    }
    for (int i = 1; i < VREN_MAX_SHADERS; ++i) {
        if (g_vren.shaders[i].used) {
            destroyShaderSlot((GLuint)i, false);
        }
    }
    if (g_vren.clear_vtx_gpu) { vrenFree(g_vren.clear_vtx_gpu); g_vren.clear_vtx_gpu = NULL; }
    if (g_vren.clear_idx_gpu) { vrenFree(g_vren.clear_idx_gpu); g_vren.clear_idx_gpu = NULL; }
    g_vren.clear_ready       = false;
    s_common_cache_dir_ready = false;

    if (g_vren.shacccg_ready) {
        sceShaccCgReleaseCompiler();
        g_vren.shacccg_ready = false;
    }
}

/* --- GL Shader & Program API --- */

GLuint glCreateShader(GLenum type) {
    if (type != GL_VERTEX_SHADER && type != GL_FRAGMENT_SHADER) {
        g_vren.st.last_error = GL_INVALID_ENUM;
        return 0;
    }
    for (GLuint i = 1; i < VREN_MAX_SHADERS; ++i) {
        if (!g_vren.shaders[i].used) {
            memset(&g_vren.shaders[i], 0, sizeof(VrenShaderObj));
            g_vren.shaders[i].used = true;
            g_vren.shaders[i].type = type;
            return i;
        }
    }
    g_vren.st.last_error = GL_OUT_OF_MEMORY;
    return 0;
}

void glDeleteShader(GLuint shader) {
    if (shader == 0 || shader >= VREN_MAX_SHADERS) return;
    VrenShaderObj *s = &g_vren.shaders[shader];
    if (!s->used) return;
    /* GLES2 spec: defer deletion until detached from all programs */
    if (isShaderAttached(shader)) {
        s->delete_pending = true;
        return;
    }
    destroyShaderSlot(shader, true);
}

void glShaderSource(GLuint shader, GLsizei count, const GLchar *const *string, const GLint *length) {
    if (shader == 0 || shader >= VREN_MAX_SHADERS || !g_vren.shaders[shader].used || count <= 0 || !string) {
        g_vren.st.last_error = GL_INVALID_VALUE;
        return;
    }
    VrenShaderObj *s = &g_vren.shaders[shader];
    uint32_t total = 0;
    for (GLsizei i = 0; i < count; ++i) {
        if (!string[i]) continue;
        total += (length && length[i] >= 0) ? (uint32_t)length[i] : (uint32_t)strlen(string[i]);
    }
    char *buf = (char *)malloc(total + 1u);
    if (!buf) {
        g_vren.st.last_error = GL_OUT_OF_MEMORY;
        return;
    }
    uint32_t off = 0;
    for (GLsizei i = 0; i < count; ++i) {
        if (!string[i]) continue;
        uint32_t l = (length && length[i] >= 0) ? (uint32_t)length[i] : (uint32_t)strlen(string[i]);
        memcpy(buf + off, string[i], l);
        off += l;
    }
    buf[total] = '\0';

    free(s->source);
    s->source     = buf;
    s->source_len = total;
}

void glShaderBinary(GLsizei n, const GLuint *shaders, GLenum binaryformat, const void *binary, GLsizei length) {
    (void)binaryformat;
    if (n <= 0 || !shaders || !binary || length <= 0) {
        g_vren.st.last_error = GL_INVALID_VALUE;
        return;
    }
    for (GLsizei i = 0; i < n; ++i) {
        GLuint id = shaders[i];
        if (id == 0 || id >= VREN_MAX_SHADERS || !g_vren.shaders[id].used) continue;
        VrenShaderObj *s = &g_vren.shaders[id];
        if (s->patcher_id && g_vren.patcher) {
            vrenDeferredUnregisterShader(s->patcher_id);
            s->patcher_id = NULL;
        }
        if (s->gxp_data) {
            vrenDeferredHeapFree(s->gxp_data);
            s->gxp_data = NULL;
        }
        s->gxp_data = memalign(16, (size_t)length);
        if (!s->gxp_data) continue;
        memcpy(s->gxp_data, binary, (size_t)length);
        s->gxp_size = (uint32_t)length;
        if (sceGxmProgramCheck((const SceGxmProgram *)s->gxp_data) == 0 &&
            sceGxmShaderPatcherRegisterProgram(g_vren.patcher, (const SceGxmProgram *)s->gxp_data, &s->patcher_id) == 0) {
            s->compiled = true;
        }
    }
}

void glCompileShader(GLuint shader) {
    if (shader == 0 || shader >= VREN_MAX_SHADERS || !g_vren.shaders[shader].used) {
        g_vren.st.last_error = GL_INVALID_VALUE;
        return;
    }
    VrenShaderObj *s = &g_vren.shaders[shader];
    s->compiled = false;
    if (s->patcher_id && g_vren.patcher) {
        vrenDeferredUnregisterShader(s->patcher_id);
        s->patcher_id = NULL;
    }
    if (s->gxp_data) {
        vrenDeferredHeapFree(s->gxp_data);
        s->gxp_data = NULL;
    }
    s->gxp_size = 0;

    if (!vrenCompileCgToGxp(s->source, s->source_len, s->type,
                           &s->gxp_data, &s->gxp_size,
                           s->info_log, sizeof(s->info_log))) {
        return;
    }

    int r = sceGxmShaderPatcherRegisterProgram(g_vren.patcher, (const SceGxmProgram *)s->gxp_data, &s->patcher_id);
    if (r != 0) {
        snprintf(s->info_log, sizeof(s->info_log), "sceGxmShaderPatcherRegisterProgram failed: 0x%08X", r);
        vrenLog("shader: %s", s->info_log);
        free(s->gxp_data);
        s->gxp_data = NULL;
        return;
    }
    s->compiled = true;
}

void glGetShaderiv(GLuint shader, GLenum pname, GLint *params) {
    if (!params || shader == 0 || shader >= VREN_MAX_SHADERS || !g_vren.shaders[shader].used) return;
    VrenShaderObj *s = &g_vren.shaders[shader];
    switch (pname) {
        case GL_COMPILE_STATUS:  *params = s->compiled ? GL_TRUE : GL_FALSE; break;
        case GL_INFO_LOG_LENGTH: *params = (GLint)strlen(s->info_log) + 1; break;
        default:                 *params = 0; break;
    }
}

void glGetShaderInfoLog(GLuint shader, GLsizei bufSize, GLsizei *length, GLchar *infoLog) {
    if (shader == 0 || shader >= VREN_MAX_SHADERS || !g_vren.shaders[shader].used) return;
    const char *msg = g_vren.shaders[shader].info_log;
    size_t len = strlen(msg);
    if (infoLog && bufSize > 0) {
        size_t copy = (len < (size_t)bufSize - 1u) ? len : ((size_t)bufSize - 1u);
        memcpy(infoLog, msg, copy);
        infoLog[copy] = '\0';
        if (length) *length = (GLsizei)copy;
    } else if (length) {
        *length = 0;
    }
}

GLuint glCreateProgram(void) {
    for (GLuint i = 1; i < VREN_MAX_PROGRAMS; ++i) {
        if (!g_vren.programs[i].used) {
            memset(&g_vren.programs[i], 0, sizeof(VrenProgramObj));
            g_vren.programs[i].used = true;
            return i;
        }
    }
    g_vren.st.last_error = GL_OUT_OF_MEMORY;
    return 0;
}

void glDeleteProgram(GLuint program) {
    if (program == 0 || program >= VREN_MAX_PROGRAMS || !g_vren.programs[program].used) return;
    if (g_vren.batch_prog == program) {
        vrenBatchFlushIfPending();
        g_vren.batch_layout_valid = false;
        g_vren.batch_vp           = NULL;
        g_vren.batch_vp_prog      = 0;
    }
    if (g_vren.st.active_program == program) g_vren.st.active_program = 0;
    GLuint vs_id = g_vren.programs[program].vs_id;
    GLuint fs_id = g_vren.programs[program].fs_id;
    releaseProgramVariants(&g_vren.programs[program], true);
    freeProgramUniforms(&g_vren.programs[program]);
    g_vren.programs[program].vs_id  = 0;
    g_vren.programs[program].fs_id  = 0;
    g_vren.programs[program].linked = false;
    g_vren.programs[program].used   = false;
    g_vren.cached_vp_valid     = false;
    g_vren.cached_cli_vp_valid = false;
    g_vren.cached_cli_vp       = NULL;
    g_vren.cached_fp           = NULL;
    if (vs_id != 0 && vs_id < VREN_MAX_SHADERS && g_vren.shaders[vs_id].delete_pending && !isShaderAttached(vs_id)) {
        destroyShaderSlot(vs_id, true);
    }
    if (fs_id != 0 && fs_id < VREN_MAX_SHADERS && g_vren.shaders[fs_id].delete_pending && !isShaderAttached(fs_id)) {
        destroyShaderSlot(fs_id, true);
    }
}

void glAttachShader(GLuint program, GLuint shader) {
    if (program == 0 || program >= VREN_MAX_PROGRAMS || !g_vren.programs[program].used) return;
    if (shader  == 0 || shader  >= VREN_MAX_SHADERS  || !g_vren.shaders[shader].used)   return;
    if (g_vren.shaders[shader].type == GL_VERTEX_SHADER)   g_vren.programs[program].vs_id = shader;
    else                                                  g_vren.programs[program].fs_id = shader;
}

void glBindAttribLocation(GLuint program, GLuint index, const GLchar *name) {
    if (program == 0 || program >= VREN_MAX_PROGRAMS || !g_vren.programs[program].used) return;
    if (index >= VREN_MAX_ATTRIBS || !name) return;
    VrenAttribBind *b = &g_vren.programs[program].attrib_binds[index];
    b->bound = true;
    b->index = index;
    snprintf(b->name, sizeof(b->name), "%s", name);
}

static void reflectStageUniforms(VrenProgramObj *prog, const SceGxmProgram *gxp, bool is_vertex) {
    unsigned int n = sceGxmProgramGetParameterCount(gxp);
    for (unsigned int i = 0; i < n && prog->uniform_count < VREN_MAX_UNIFORMS; ++i) {
        const SceGxmProgramParameter *param = sceGxmProgramGetParameter(gxp, i);
        if (!param) continue;
        SceGxmParameterCategory cat = sceGxmProgramParameterGetCategory(param);
        if (cat != SCE_GXM_PARAMETER_CATEGORY_UNIFORM &&
            cat != SCE_GXM_PARAMETER_CATEGORY_SAMPLER) {
            continue;
        }
        const char *name = sceGxmProgramParameterGetName(param);
        if (!name || !name[0]) continue;

        VrenUniformSlot *slot = &prog->uniforms[prog->uniform_count++];
        memset(slot, 0, sizeof(*slot));
        slot->param      = param;
        slot->is_vertex  = is_vertex;
        slot->is_sampler = (cat == SCE_GXM_PARAMETER_CATEGORY_SAMPLER);
        snprintf(slot->name, sizeof(slot->name), "%s", name);

        if (slot->is_sampler) {
            slot->is_cube      = sceGxmProgramParameterIsSamplerCube(param) ? true : false;
            slot->res_index    = sceGxmProgramParameterGetResourceIndex(param);
            slot->sampler_unit = (slot->res_index < VREN_MAX_TEX_UNITS) ? (int)slot->res_index : 0;
            if (prog->sampler_count < VREN_MAX_SAMPLERS) {
                prog->sampler_slots[prog->sampler_count++] = (uint8_t)(prog->uniform_count - 1u);
            }
        } else {
            slot->component_count = sceGxmProgramParameterGetComponentCount(param);
            slot->array_size      = sceGxmProgramParameterGetArraySize(param);
            if (slot->component_count == 0) slot->component_count = 1;
            if (slot->array_size == 0)      slot->array_size      = 1;
            slot->total_floats = slot->component_count * slot->array_size;
        }
    }
}

void glLinkProgram(GLuint program) {
    if (program == 0 || program >= VREN_MAX_PROGRAMS || !g_vren.programs[program].used) return;
    if (g_vren.batch_prog == program) {
        vrenBatchFlushIfPending();
        g_vren.batch_layout_valid = false;
        g_vren.batch_vp           = NULL;
        g_vren.batch_vp_prog      = 0;
    }
    VrenProgramObj *p = &g_vren.programs[program];
    p->linked = false;
    releaseProgramVariants(p, true);
    freeProgramUniforms(p);

    if (p->vs_id == 0 || p->fs_id == 0 ||
        !g_vren.shaders[p->vs_id].compiled ||
        !g_vren.shaders[p->fs_id].compiled) {
        snprintf(p->info_log, sizeof(p->info_log), "Missing compiled vertex or fragment shader");
        return;
    }

    const SceGxmProgram *vgxp = (const SceGxmProgram *)g_vren.shaders[p->vs_id].gxp_data;
    const SceGxmProgram *fgxp = (const SceGxmProgram *)g_vren.shaders[p->fs_id].gxp_data;

    reflectStageUniforms(p, vgxp, true);
    reflectStageUniforms(p, fgxp, false);

    /* Allocate CPU shadow uniform buffers matching SceGxm's exact hardware layout */
    p->v_ubuf_size = sceGxmProgramGetDefaultUniformBufferSize(vgxp);
    p->f_ubuf_size = sceGxmProgramGetDefaultUniformBufferSize(fgxp);
    if (p->v_ubuf_size > 0) {
        uint32_t alloc_sz = VREN_ALIGN_UP(p->v_ubuf_size, 64u);
        p->v_ubuf_shadow = (uint8_t *)memalign(64, alloc_sz);
        if (p->v_ubuf_shadow) memset(p->v_ubuf_shadow, 0, alloc_sz);
        p->v_ubuf_dirty  = true;
    }
    if (p->f_ubuf_size > 0) {
        uint32_t alloc_sz = VREN_ALIGN_UP(p->f_ubuf_size, 64u);
        p->f_ubuf_shadow = (uint8_t *)memalign(64, alloc_sz);
        if (p->f_ubuf_shadow) memset(p->f_ubuf_shadow, 0, alloc_sz);
        p->f_ubuf_dirty  = true;
    }
    /* Probe direct F32 byte offsets inside shadow buffers once at link time */
    for (uint32_t i = 0; i < p->uniform_count; ++i) {
        VrenUniformSlot *u = &p->uniforms[i];
        u->direct_f32  = false;
        u->byte_offset = 0;
        if (u->is_sampler || !u->param || u->total_floats == 0) continue;
        if (sceGxmProgramParameterGetType(u->param) != SCE_GXM_PARAMETER_TYPE_F32) continue;

        uint32_t ubuf_sz = u->is_vertex ? p->v_ubuf_size : p->f_ubuf_size;
        uint8_t *shadow  = u->is_vertex ? p->v_ubuf_shadow : p->f_ubuf_shadow;
        if (!shadow || ubuf_sz < u->total_floats * 4u) continue;

        /* Probe element 0 and last element with distinct sentinel bit patterns */
        const float m0 = 13579.25f;
        const float m1 = -24680.5f;
        uint32_t b0 = 0, b1 = 0;
        memcpy(&b0, &m0, 4);
        memcpy(&b1, &m1, 4);

        memset(shadow, 0, ubuf_sz);
        sceGxmSetUniformDataF(shadow, u->param, 0u, 1u, &m0);
        uint32_t off0 = 0xFFFFFFFFu;
        for (uint32_t off = 0; off + 4u <= ubuf_sz; off += 4u) {
            uint32_t v = 0;
            memcpy(&v, shadow + off, 4);
            if (v == b0) { off0 = off; break; }
        }
        bool ok = (off0 != 0xFFFFFFFFu && off0 + u->total_floats * 4u <= ubuf_sz);
        if (ok && u->total_floats > 1u) {
            sceGxmSetUniformDataF(shadow, u->param, u->total_floats - 1u, 1u, &m1);
            uint32_t v1 = 0;
            memcpy(&v1, shadow + off0 + (u->total_floats - 1u) * 4u, 4);
            if (v1 != b1) ok = false;
        }
        memset(shadow, 0, ubuf_sz);
        if (ok) {
            u->direct_f32  = true;
            u->byte_offset = off0;
        }
    }

    p->last_vp_idx   = 0;
    p->last_fp_idx   = 0;
    p->next_vp_evict = 0;
    p->next_fp_evict = 0;

    /* Pre-reflect vertex shader attributes once at link time for fast per-draw submission */
    p->reflected_attr_count = 0;
    unsigned int pcount = sceGxmProgramGetParameterCount(vgxp);
    uint32_t seq_attr_idx = 0;
    for (unsigned int i = 0; i < pcount && p->reflected_attr_count < VREN_MAX_ATTRIBS; ++i) {
        const SceGxmProgramParameter *param = sceGxmProgramGetParameter(vgxp, i);
        if (!param || sceGxmProgramParameterGetCategory(param) != SCE_GXM_PARAMETER_CATEGORY_ATTRIBUTE) continue;

        const char *aname = sceGxmProgramParameterGetName(param);
        uint32_t loc = seq_attr_idx++;
        for (int b = 0; b < VREN_MAX_ATTRIBS; ++b) {
            if (p->attrib_binds[b].bound && aname && strcmp(p->attrib_binds[b].name, aname) == 0) {
                loc = p->attrib_binds[b].index;
                break;
            }
        }
        if (loc >= VREN_MAX_ATTRIBS) continue;
        p->reflected_attrs[p->reflected_attr_count].loc       = loc;
        p->reflected_attrs[p->reflected_attr_count].reg_index = (uint16_t)sceGxmProgramParameterGetResourceIndex(param);
        p->reflected_attr_count++;
    }

    p->linked = true;
    p->info_log[0] = '\0';
    g_vren.cached_vp_valid     = false;
    g_vren.cached_cli_vp_valid = false;
    g_vren.cached_cli_vp       = NULL;
    g_vren.cached_fp           = NULL;
}

void glUseProgram(GLuint program) {
    if (program >= VREN_MAX_PROGRAMS) {
        g_vren.st.last_error = GL_INVALID_VALUE;
        return;
    }
    if (g_vren.st.active_program != program) {
        vrenBatchFlushIfPending();
        g_vren.st.active_program = program;
    }
}

void glGetProgramiv(GLuint program, GLenum pname, GLint *params) {
    if (!params || program == 0 || program >= VREN_MAX_PROGRAMS || !g_vren.programs[program].used) return;
    VrenProgramObj *p = &g_vren.programs[program];
    switch (pname) {
        case GL_LINK_STATUS:     *params = p->linked ? GL_TRUE : GL_FALSE; break;
        case GL_INFO_LOG_LENGTH: *params = (GLint)strlen(p->info_log) + 1; break;
        default:                 *params = 0; break;
    }
}

void glGetProgramInfoLog(GLuint program, GLsizei bufSize, GLsizei *length, GLchar *infoLog) {
    if (program == 0 || program >= VREN_MAX_PROGRAMS || !g_vren.programs[program].used) return;
    const char *msg = g_vren.programs[program].info_log;
    size_t len = strlen(msg);
    if (infoLog && bufSize > 0) {
        size_t copy = (len < (size_t)bufSize - 1u) ? len : ((size_t)bufSize - 1u);
        memcpy(infoLog, msg, copy);
        infoLog[copy] = '\0';
        if (length) *length = (GLsizei)copy;
    } else if (length) {
        *length = 0;
    }
}

GLint glGetAttribLocation(GLuint program, const GLchar *name) {
    if (program == 0 || program >= VREN_MAX_PROGRAMS || !g_vren.programs[program].linked || !name) return -1;
    VrenProgramObj *p = &g_vren.programs[program];
    for (int i = 0; i < VREN_MAX_ATTRIBS; ++i) {
        if (p->attrib_binds[i].bound && strcmp(p->attrib_binds[i].name, name) == 0) {
            return (GLint)p->attrib_binds[i].index;
        }
    }
    const SceGxmProgram *vgxp = (const SceGxmProgram *)g_vren.shaders[p->vs_id].gxp_data;
    unsigned int n = sceGxmProgramGetParameterCount(vgxp);
    GLint attr_idx = 0;
    for (unsigned int i = 0; i < n; ++i) {
        const SceGxmProgramParameter *param = sceGxmProgramGetParameter(vgxp, i);
        if (sceGxmProgramParameterGetCategory(param) != SCE_GXM_PARAMETER_CATEGORY_ATTRIBUTE) continue;
        const char *pname = sceGxmProgramParameterGetName(param);
        if (pname && strcmp(pname, name) == 0) return attr_idx;
        attr_idx++;
    }
    return -1;
}

GLint glGetUniformLocation(GLuint program, const GLchar *name) {
    if (program == 0 || program >= VREN_MAX_PROGRAMS || !g_vren.programs[program].linked || !name) return -1;
    VrenProgramObj *p = &g_vren.programs[program];
    for (uint32_t i = 0; i < p->uniform_count; ++i) {
        if (strcmp(p->uniforms[i].name, name) == 0) return (GLint)i;
    }
    return -1;
}
