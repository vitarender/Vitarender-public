/* VitaRenderDX: ARMv7 softfp cooperative fiber context switch. */
.syntax unified
.arm
.align 4

/* void vren_dx_fiber_swap(void *old_ctx, void *new_ctx)
 * Context layout (104 bytes, 8-byte aligned):
 *   +0..39  : r4, r5, r6, r7, r8, r9, r10, r11, sp, lr
 *   +40..103: d8..d15 (callee-saved VFP registers) */
.global vren_dx_fiber_swap
.type vren_dx_fiber_swap, %function
vren_dx_fiber_swap:
    stmia   r0!, {r4-r11, sp, lr}
    vstmia  r0!, {d8-d15}
    ldmia   r1!, {r4-r11, sp, lr}
    vldmia  r1!, {d8-d15}
    bx      lr
.size vren_dx_fiber_swap, .-vren_dx_fiber_swap

/* Initial trampoline entered by newly created fibers (r4 = VrenDxFiber *). */
.global vren_dx_fiber_trampoline_asm
.type vren_dx_fiber_trampoline_asm, %function
vren_dx_fiber_trampoline_asm:
    mov     r0, r4
    bl      vren_dx_fiber_entry
1:  b       1b
.size vren_dx_fiber_trampoline_asm, .-vren_dx_fiber_trampoline_asm
