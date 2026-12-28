/* VitaRenderDX: Win32 cooperative Fibers (ARMv7 softfp) for pcrecomp ports. */
#ifndef VREN_DX_FIBER_H
#define VREN_DX_FIBER_H

#include <stdint.h>
#include "win32hle.h"

#ifdef __cplusplus
extern "C" {
#endif

#define VREN_DX_MAX_FIBERS 24u

/* Optional: provide a host stack pool carved from the game thread's kernel stack so
 * every fiber SP stays inside [stack_base, stack_top] on PS Vita hardware (avoids
 * kernel stack-bounds errors during syscalls inside fibers). */
void vrenDxFiberSetStackPool(uint8_t *base, uint32_t slots, uint32_t slot_size);

/* Reset all fiber slots (e.g. before restarting or shutting down). */
void vrenDxFiberReset(void);

/* Kernel32 shims: ConvertThreadToFiber, ConvertFiberToThread, CreateFiber,
 * SwitchToFiber, DeleteFiber, GetCurrentFiber, GetFiberData. */
extern const win32hle_shim vren_dx_fiber_shims[];

#ifdef __cplusplus
}
#endif

#endif /* VREN_DX_FIBER_H */
