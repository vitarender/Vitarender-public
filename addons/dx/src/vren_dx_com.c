/* VitaRenderDX: Generic guest COM vtable builder implementation. */
#include "vren_dx_com.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    const char   *iface;
    int           slot;
    const char   *method;
    int           nargs;
    recomp_func_t stub;
} ComEntry;

static VrenDxLogFn g_log_fn;

void vrenDxSetLogCallback(VrenDxLogFn fn) {
    g_log_fn = fn;
}

void vrenDxComStubLog(const char *name, int nargs, int *count) {
    if (!g_log_fn || *count >= 3) return;
    char msg[256];
    if (++(*count) == 3) {
        snprintf(msg, sizeof(msg), "com: %s: further calls muted", name);
        g_log_fn(msg);
    }
    char args[144] = "";
    size_t k = 0;
    for (int i = 1; i < nargs && i < 7; ++i) {
        k += (size_t)snprintf(args + k, sizeof(args) - k, ", 0x%X", (unsigned)A32(i));
    }
    snprintf(msg, sizeof(msg), "com: stub %s(this=0x%08X%s)", name, (unsigned)A32(0), args);
    g_log_fn(msg);
}

#define VREN_COM_METHOD(I, slot, M, n) \
    static void stub_##I##_##M(void) { static int c; vrenDxComStubLog(#I "::" #M, n, &c); RET(0, n); }
#include "vren_dx_com_methods.h"
#undef VREN_COM_METHOD

static const ComEntry g_entries[] = {
#define VREN_COM_METHOD(I, slot, M, n) { #I, slot, #M, n, stub_##I##_##M },
#include "vren_dx_com_methods.h"
#undef VREN_COM_METHOD
};

uint32_t vrenDxComVtable(const char *iface, const VrenDxComImpl *impls) {
    int n = 0;
    for (size_t i = 0; i < sizeof(g_entries) / sizeof(*g_entries); ++i) {
        if (strcmp(g_entries[i].iface, iface) == 0) n++;
    }
    if (!n) {
        hle_fatal("vrenDxComVtable: unknown interface %s", iface);
    }
    win32hle_shim *shims = (win32hle_shim *)calloc((size_t)n + 1u, sizeof(*shims));
    int k = 0;
    for (size_t i = 0; i < sizeof(g_entries) / sizeof(*g_entries); ++i) {
        const ComEntry *e = &g_entries[i];
        if (strcmp(e->iface, iface) != 0) continue;
        recomp_func_t fn = NULL;
        for (const VrenDxComImpl *m = impls; m && m->method; ++m) {
            if (strcmp(m->method, e->method) == 0) {
                fn = m->fn;
                break;
            }
        }
        if (!fn) {
            if (strcmp(e->method, "QueryInterface") == 0)      fn = hle_com_QueryInterface;
            else if (strcmp(e->method, "AddRef") == 0)         fn = hle_com_AddRef;
            else if (strcmp(e->method, "Release") == 0)        fn = hle_com_Release;
            else                                               fn = e->stub;
        }
        size_t len = strlen(iface) + strlen(e->method) + 3u;
        char *name = (char *)malloc(len);
        snprintf(name, len, "%s::%s", iface, e->method);
        shims[k].name = name;
        shims[k].fn = fn;
        k++;
    }
    return hle_com_vtable(shims);
}

uint32_t vrenDxComNew(uint32_t vtable, uint32_t size) {
    return hle_com_new(vtable, size);
}

void vrenDxComReleaseKeep(void) {
    uint32_t o = A32(0), n = MEM32(o + 4);
    if (n) MEM32(o + 4) = --n;
    RET(n, 1);
}

uint32_t vrenDxComReuse(uint32_t obj) {
    MEM32(obj + 4)++;
    return obj;
}
