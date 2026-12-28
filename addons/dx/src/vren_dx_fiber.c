/* VitaRenderDX: Win32 cooperative Fibers (ConvertThreadToFiber / CreateFiber /
 * SwitchToFiber / DeleteFiber) for x86 static recompilation on PS Vita.
 *
 * Updates NtCurrentTeb()->FiberData (MEM32(g_fs_base + 0x10)) on every switch so
 * inline Win32 GetFiberData() reads work identically to Windows. Automatically
 * supports both RECOMP_X87_RING and standard g_st builds at run time. */
#include "vren_dx_fiber.h"

#include <stdlib.h>
#include <string.h>
#include <malloc.h>
#include <vitarender.h>
#include "recomp_types.h"

#define VREN_FIBER_HOST_STACK (192u << 10)  /* 192 KiB native C stack per fiber */
#define VREN_FIBER_MIN_GSTACK (64u << 10)   /* 64 KiB minimum guest x86 stack   */
#define VREN_FIBER_MAX_GSTACK (512u << 10)  /* 512 KiB maximum guest x86 stack  */
#define VREN_FIBER_MAGIC      0x56464942u   /* "VFIB" */

typedef struct __attribute__((aligned(8))) {
    uint32_t gpr[10];   /* r4..r11, sp, lr */
    uint64_t vfp[8];    /* d8..d15 */
} VrenArmCtx;

typedef struct VrenDxFiber {
    int          active;
    int          is_main;
    uint32_t     slot;
    uint32_t     handle_va;       /* guest VA: [0]=lpParameter, [4]=magic, [8]=slot */
    uint32_t     start_va;
    uint32_t     param;
    uint32_t     guest_stack_va;
    uint32_t     guest_stack_sz;
    uint8_t     *host_stack;
    int          hstack_pool_idx; /* >=0 if carved from thread stack pool, -1 if heap */
    VrenArmCtx   arm;
    recomp_cpu_t cpu;
    double       st[8];
    int64_t      sti64[8];
    int          fp_top;
    uint64_t     mm[8];
} VrenDxFiber;

extern void vren_dx_fiber_swap(VrenArmCtx *old_ctx, VrenArmCtx *new_ctx);
extern void vren_dx_fiber_trampoline_asm(void);

/* Weak hook: present when the consumer executable is compiled with RECOMP_X87_RING. */
__attribute__((weak)) extern void recomp_x87_recentre(void);
extern volatile int hle_in_shim_main;

static uint8_t     *g_hstack_pool;
static uint32_t     g_hstack_slots;
static uint32_t     g_hstack_size;
static uint8_t      g_hstack_used[VREN_DX_MAX_FIBERS];
static VrenDxFiber  g_fibers[VREN_DX_MAX_FIBERS];
static VrenDxFiber *g_cur_fiber;
static VrenDxFiber *g_main_fiber;

void vrenDxFiberSetStackPool(uint8_t *base, uint32_t slots, uint32_t slot_size) {
    g_hstack_pool  = base;
    g_hstack_slots = (slots > VREN_DX_MAX_FIBERS) ? VREN_DX_MAX_FIBERS : slots;
    g_hstack_size  = slot_size;
    memset(g_hstack_used, 0, sizeof(g_hstack_used));
}

void vrenDxFiberReset(void) {
    for (uint32_t i = 0; i < VREN_DX_MAX_FIBERS; ++i) {
        VrenDxFiber *f = &g_fibers[i];
        if (!f->active) continue;
        if (!f->is_main && f->hstack_pool_idx < 0 && f->host_stack) {
            free(f->host_stack);
        }
        memset(f, 0, sizeof(*f));
    }
    memset(g_hstack_used, 0, sizeof(g_hstack_used));
    g_cur_fiber  = NULL;
    g_main_fiber = NULL;
}

static void fiberSaveGuest(VrenDxFiber *f) {
    f->cpu = g_cpu;
    if (g_cpu.stp) {
        memcpy(f->st, g_cpu.stp, sizeof(f->st));
        if (g_cpu.sti64p) memcpy(f->sti64, g_cpu.sti64p, sizeof(f->sti64));
    } else {
        memcpy(f->st, g_st, sizeof(f->st));
    }
    f->fp_top = g_fp_top;
    memcpy(f->mm, g_mm, sizeof(f->mm));
}

static void fiberLoadGuest(const VrenDxFiber *f) {
    g_cpu = f->cpu;
    if (g_cpu.stp) {
        if (recomp_x87_recentre) recomp_x87_recentre();
        memcpy(g_cpu.stp, f->st, sizeof(f->st));
        if (g_cpu.sti64p) memcpy(g_cpu.sti64p, f->sti64, sizeof(f->sti64));
    } else {
        memcpy(g_st, f->st, sizeof(f->st));
    }
    g_fp_top = f->fp_top;
    memcpy(g_mm, f->mm, sizeof(f->mm));
    if (g_fs_base) MEM32(g_fs_base + 0x10u) = f->handle_va;
}

static VrenDxFiber *fiberFromHandle(uint32_t va) {
    if (!va) return NULL;
    if (MEM32(va + 4u) != VREN_FIBER_MAGIC) return NULL;
    uint32_t slot = MEM32(va + 8u);
    if (slot >= VREN_DX_MAX_FIBERS || !g_fibers[slot].active) return NULL;
    return &g_fibers[slot];
}

void vren_dx_fiber_entry(VrenDxFiber *f) {
    recomp_func_t fn = recomp_resolve(f->start_va);
    if (!fn) {
        vrenLog("fiber: unresolved start VA 0x%08X", f->start_va);
        hle_fatal("fiber: unresolved start VA 0x%08X", f->start_va);
    }
    fn();
    /* If a fiber function returns instead of switching, fall back to main fiber */
    if (g_main_fiber && g_main_fiber != f) {
        VrenDxFiber *dst = g_main_fiber;
        fiberSaveGuest(f);
        g_cur_fiber = dst;
        fiberLoadGuest(dst);
        vren_dx_fiber_swap(&f->arm, &dst->arm);
    }
    hle_fatal("fiber: returned with no main fiber");
}

/* LPVOID WINAPI ConvertThreadToFiber(LPVOID lpParameter) */
static void k_ConvertThreadToFiber(void) {
    uint32_t param = A32(0);
    if (g_main_fiber && g_main_fiber->active) {
        g_main_fiber->param = param;
        MEM32(g_main_fiber->handle_va + 0u) = param;
        if (g_fs_base) MEM32(g_fs_base + 0x10u) = g_main_fiber->handle_va;
        RET(g_main_fiber->handle_va, 1);
    }
    uint32_t slot = 0u;
    VrenDxFiber *f = &g_fibers[slot];
    memset(f, 0, sizeof(*f));
    void *h = hle_heap_alloc(16, 1);
    if (!h) RET(0, 1);
    uint32_t hva = hle_va(h);
    MEM32(hva + 0u) = param;
    MEM32(hva + 4u) = VREN_FIBER_MAGIC;
    MEM32(hva + 8u) = slot;
    f->active    = 1;
    f->is_main   = 1;
    f->slot      = slot;
    f->handle_va = hva;
    f->param     = param;
    g_main_fiber = f;
    g_cur_fiber  = f;
    if (g_fs_base) MEM32(g_fs_base + 0x10u) = hva;
    vrenLog("fiber: ConvertThreadToFiber -> 0x%08X (param=0x%08X)", hva, param);
    RET(hva, 1);
}

/* BOOL WINAPI ConvertFiberToThread(void) */
static void k_ConvertFiberToThread(void) {
    if (g_cur_fiber && g_cur_fiber->is_main) {
        if (g_fs_base) MEM32(g_fs_base + 0x10u) = 0u;
        if (g_cur_fiber->handle_va) {
            MEM32(g_cur_fiber->handle_va + 4u) = 0u;
            hle_heap_free(hle_ptr(g_cur_fiber->handle_va));
        }
        memset(g_cur_fiber, 0, sizeof(*g_cur_fiber));
        g_main_fiber = NULL;
        g_cur_fiber  = NULL;
        RET(1, 0);
    }
    RET(0, 0);
}

/* LPVOID WINAPI CreateFiber(SIZE_T dwStackSize, LPFIBER_START_ROUTINE lpStartAddress, LPVOID lpParameter) */
static void k_CreateFiber(void) {
    uint32_t req_sz   = A32(0);
    uint32_t start_va = A32(1);
    uint32_t param    = A32(2);

    uint32_t slot = 0xFFFFFFFFu;
    for (uint32_t i = 1u; i < VREN_DX_MAX_FIBERS; ++i) {
        if (!g_fibers[i].active) { slot = i; break; }
    }
    if (slot == 0xFFFFFFFFu) {
        vrenLog("fiber: CreateFiber table full");
        RET(0, 3);
    }

    uint32_t gsz = (req_sz < VREN_FIBER_MIN_GSTACK)
                 ? VREN_FIBER_MIN_GSTACK
                 : ((req_sz + 4095u) & ~4095u);
    if (gsz > VREN_FIBER_MAX_GSTACK) gsz = VREN_FIBER_MAX_GSTACK;

    void *h      = hle_heap_alloc(16, 1);
    void *gstack = hle_heap_alloc(gsz, 0);
    int pool_idx = -1;
    uint8_t *hstack    = NULL;
    uint32_t hstack_sz = VREN_FIBER_HOST_STACK;
    if (g_hstack_pool && g_hstack_size >= (64u << 10)) {
        for (uint32_t i = 0u; i < g_hstack_slots; ++i) {
            if (!g_hstack_used[i]) {
                g_hstack_used[i] = 1u;
                pool_idx         = (int)i;
                hstack           = g_hstack_pool + i * g_hstack_size;
                hstack_sz        = g_hstack_size;
                break;
            }
        }
    }
    if (!hstack) hstack = (uint8_t *)memalign(16, VREN_FIBER_HOST_STACK);
    if (!h || !gstack || !hstack) {
        if (h) hle_heap_free(h);
        if (gstack) hle_heap_free(gstack);
        if (pool_idx >= 0) g_hstack_used[pool_idx] = 0u;
        else if (hstack) free(hstack);
        vrenLog("fiber: CreateFiber OOM (gsz=%u)", gsz);
        RET(0, 3);
    }

    uint32_t hva = hle_va(h);
    uint32_t gva = hle_va(gstack);
    MEM32(hva + 0u) = param;
    MEM32(hva + 4u) = VREN_FIBER_MAGIC;
    MEM32(hva + 8u) = slot;

    VrenDxFiber *f = &g_fibers[slot];
    memset(f, 0, sizeof(*f));
    f->active          = 1;
    f->is_main         = 0;
    f->slot            = slot;
    f->handle_va       = hva;
    f->start_va        = start_va;
    f->param           = param;
    f->guest_stack_va  = gva;
    f->guest_stack_sz  = gsz;
    f->host_stack      = hstack;
    f->hstack_pool_idx = pool_idx;

    /* Initial ARM context: r4 = f, sp = top of host stack (16-byte aligned), lr = trampoline */
    uintptr_t htop = ((uintptr_t)(hstack + hstack_sz)) & ~(uintptr_t)15u;
    f->arm.gpr[0]  = (uint32_t)(uintptr_t)f;                           /* r4 */
    f->arm.gpr[8]  = (uint32_t)htop;                                   /* sp */
    f->arm.gpr[9]  = (uint32_t)(uintptr_t)vren_dx_fiber_trampoline_asm;/* lr */

    /* Initial guest x86 context: stdcall(lpParameter) on new guest stack */
    f->cpu = g_cpu;
    f->cpu.r_eax = 0u; f->cpu.r_ecx = 0u; f->cpu.r_edx = 0u;
    f->cpu.r_ebx = 0u; f->cpu.r_esi = 0u; f->cpu.r_edi = 0u; f->cpu.r_ebp = 0u;
    f->cpu.cur_func    = start_va;
    f->cpu.alias_entry = 0u;
    f->cpu.fpu_cw      = 0x027Fu;
    uint32_t gtop = (gva + gsz - 16u) & ~15u;
    MEM32(gtop + 0u) = 0xDEADF1BEu;
    MEM32(gtop + 4u) = param;
    f->cpu.r_esp = gtop;
    f->fp_top    = 0;

    RET(hva, 3);
}

/* VOID WINAPI SwitchToFiber(LPVOID lpFiber) */
static void k_SwitchToFiber(void) {
    uint32_t target_va = A32(0);
    VrenDxFiber *dst = fiberFromHandle(target_va);
    VrenDxFiber *cur = g_cur_fiber;
    if (!dst || !cur) {
        vrenLog("fiber: SwitchToFiber invalid target=0x%08X", target_va);
        RETV(1);
    }
    if (dst != cur) {
        int saved_shim = hle_in_shim_main;
        hle_in_shim_main = -1;
        fiberSaveGuest(cur);
        g_cur_fiber = dst;
        fiberLoadGuest(dst);
        vren_dx_fiber_swap(&cur->arm, &dst->arm);
        hle_in_shim_main = saved_shim;
    }
    RETV(1);
}

/* VOID WINAPI DeleteFiber(LPVOID lpFiber) */
static void k_DeleteFiber(void) {
    uint32_t va = A32(0);
    VrenDxFiber *f = fiberFromHandle(va);
    if (f && !f->is_main && f != g_cur_fiber) {
        MEM32(f->handle_va + 4u) = 0u;
        if (f->hstack_pool_idx >= 0) g_hstack_used[f->hstack_pool_idx] = 0u;
        else if (f->host_stack) free(f->host_stack);
        if (f->guest_stack_va) hle_heap_free(hle_ptr(f->guest_stack_va));
        if (f->handle_va) hle_heap_free(hle_ptr(f->handle_va));
        memset(f, 0, sizeof(*f));
    }
    RETV(1);
}

static void k_GetCurrentFiber(void) {
    RET(g_cur_fiber ? g_cur_fiber->handle_va : 0u, 0);
}

static void k_GetFiberData(void) {
    RET(g_cur_fiber ? g_cur_fiber->param : 0u, 0);
}

const win32hle_shim vren_dx_fiber_shims[] = {
    { "ConvertThreadToFiber", k_ConvertThreadToFiber },
    { "ConvertFiberToThread", k_ConvertFiberToThread },
    { "CreateFiber",          k_CreateFiber },
    { "SwitchToFiber",        k_SwitchToFiber },
    { "DeleteFiber",          k_DeleteFiber },
    { "GetCurrentFiber",      k_GetCurrentFiber },
    { "GetFiberData",         k_GetFiberData },
    { NULL, NULL }
};
