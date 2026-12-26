/* VitaRenderDX: Generic guest COM vtable builder and stdcall stub generator. */
#ifndef VREN_DX_COM_H
#define VREN_DX_COM_H

#include <stdint.h>
#include "win32hle.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct VrenDxComImpl {
    const char   *method;
    recomp_func_t fn;
} VrenDxComImpl;

typedef void (*VrenDxLogFn)(const char *msg);
void vrenDxSetLogCallback(VrenDxLogFn fn);

uint32_t vrenDxComVtable(const char *iface, const VrenDxComImpl *impls);
uint32_t vrenDxComNew(uint32_t vtable, uint32_t size);
void     vrenDxComStubLog(const char *name, int nargs, int *count);
void     vrenDxComReleaseKeep(void);
uint32_t vrenDxComReuse(uint32_t obj);

#define VREN_DX_COM_HOST(T, obj) ((T *)hle_ptr(obj))

#ifdef __cplusplus
}
#endif

#endif /* VREN_DX_COM_H */
