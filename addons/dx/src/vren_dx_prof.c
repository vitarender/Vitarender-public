/* VitaRenderDX: Lightweight 250 us Core 3 sampling profiler implementation. */
#include "vren_dx_prof.h"
#include "vitarender.h"

#include <stdio.h>
#include <string.h>
#include <psp2/kernel/threadmgr.h>

#define PROF_HT_SIZE 2048u
#define PROF_HT_MASK (PROF_HT_SIZE - 1u)

typedef struct {
    uint32_t va;
    uint32_t hits;
} ProfSlot;

static const char *const k_def_tags[6] = { "game", "state", "unif", "up", "draw", "swap" };

static const volatile uint32_t *g_cur_fn_ptr;
static volatile int             g_prof_on;
static volatile int             g_prof_started;
static ProfSlot                 g_ht[PROF_HT_SIZE];
static volatile uint32_t        g_total_samples;
static volatile uint32_t        g_tag_hits[VREN_DX_PROF_MAX_TAGS];
static volatile int             g_cur_tag;
static const char              *g_tag_names[VREN_DX_PROF_MAX_TAGS];
static int                      g_tag_count = 6;

void vrenDxProfSetTag(int tag) { g_cur_tag = tag; }

void vrenDxProfSetEnabled(bool enable) { g_prof_on = enable ? 1 : 0; }

bool vrenDxProfIsEnabled(void) { return g_prof_on != 0; }

static void recordSample(uint32_t va, int tag) {
    if (tag >= 0 && tag < VREN_DX_PROF_MAX_TAGS) g_tag_hits[tag]++;
    g_total_samples++;
    if (tag != VREN_PROF_TAG_GAME || !va) return;
    uint32_t idx = (va * 2654435761u) >> 21;
    for (uint32_t i = 0; i < 32u; ++i) {
        uint32_t s   = (idx + i) & PROF_HT_MASK;
        uint32_t cur = g_ht[s].va;
        if (cur == va) { g_ht[s].hits++; return; }
        if (cur == 0u) { g_ht[s].va = va; g_ht[s].hits = 1u; return; }
    }
}

static int profThreadFn(SceSize args, void *argp) {
    (void)args; (void)argp;
    for (;;) {
        sceKernelDelayThread(250);
        if (!g_prof_on || !g_cur_fn_ptr) continue;
        recordSample(*g_cur_fn_ptr, g_cur_tag);
    }
    return 0;
}

void vrenDxProfStart(const volatile uint32_t *cur_func_ptr,
                     const char *const *tag_names, int tag_count)
{
    g_cur_fn_ptr = cur_func_ptr;
    if (tag_names && tag_count > 0) {
        if (tag_count > VREN_DX_PROF_MAX_TAGS) tag_count = VREN_DX_PROF_MAX_TAGS;
        g_tag_count = tag_count;
        for (int i = 0; i < tag_count; ++i) {
            g_tag_names[i] = tag_names[i] ? tag_names[i] : "tag";
        }
    } else {
        g_tag_count = 6;
        for (int i = 0; i < 6; ++i) g_tag_names[i] = k_def_tags[i];
    }
    if (!g_prof_on || g_prof_started) return;
    g_prof_started = 1;
    int aff = vrenHasCore3() ? (int)VREN_CPU_MASK_CORE3 : SCE_KERNEL_CPU_MASK_USER_2;
    SceUID t = sceKernelCreateThread("vren_prof", profThreadFn, 0x60, 32 * 1024, 0, aff, NULL);
    if (t < 0 && aff != SCE_KERNEL_CPU_MASK_USER_2) {
        t = sceKernelCreateThread("vren_prof", profThreadFn, 0x60, 32 * 1024, 0,
                                  SCE_KERNEL_CPU_MASK_USER_2, NULL);
    }
    if (t >= 0) sceKernelStartThread(t, 0, NULL);
}

void vrenDxProfDumpAndReset(VrenDxProfLogFn log_fn) {
    if (!g_prof_on || !log_fn) return;
    uint32_t tot = g_total_samples;
    if (tot < 200u) return;

    uint32_t tags[VREN_DX_PROF_MAX_TAGS];
    for (int i = 0; i < VREN_DX_PROF_MAX_TAGS; ++i) {
        tags[i]       = g_tag_hits[i];
        g_tag_hits[i] = 0u;
    }
    g_total_samples = 0u;

    ProfSlot top[12];
    memset(top, 0, sizeof(top));
    for (uint32_t i = 0; i < PROF_HT_SIZE; ++i) {
        uint32_t va = g_ht[i].va;
        uint32_t h  = g_ht[i].hits;
        g_ht[i].va   = 0u;
        g_ht[i].hits = 0u;
        if (!va || !h) continue;
        if (h > top[11].hits) {
            int pos = 11;
            while (pos > 0 && h > top[pos - 1].hits) {
                top[pos] = top[pos - 1];
                --pos;
            }
            top[pos].va   = va;
            top[pos].hits = h;
        }
    }

    char line[384];
    int p = snprintf(line, sizeof(line), "prof: samples=%u", (unsigned)tot);
    for (int i = 0; i < g_tag_count && p < (int)sizeof(line) - 24; ++i) {
        const char *nm = g_tag_names[i] ? g_tag_names[i] : "t";
        p += snprintf(line + p, sizeof(line) - (size_t)p, " %s=%.1f%%",
                      nm, 100.0f * (float)tags[i] / (float)tot);
    }
    log_fn(line);

    p = snprintf(line, sizeof(line), "prof: top");
    for (int i = 0; i < 10 && top[i].hits > 0u && p < (int)sizeof(line) - 24; ++i) {
        p += snprintf(line + p, sizeof(line) - (size_t)p, " %08X:%.1f%%",
                      (unsigned)top[i].va, 100.0f * (float)top[i].hits / (float)tot);
    }
    log_fn(line);
}
