/* SPDX-License-Identifier: BSD-3-Clause */
/* EL2 vector table. EL2's own faults panic; a lower EL's park its vCPU. */
#include <percpu.h>   /* NR_CPUS, PERCPU_SIZE */
#include "../mmu/el2_pt.h"   /* EL2_STACK_SLOT */

    /* bhb=1: Arm's branch-history loop first (Linux's
     * mitigate_spectre_bhb_loop, Xen's bpi.S; k=24 for Cortex-A76), so the
     * guest's branch history cannot steer EL2's first indirect branches.
     * x0/x1 go to SP_EL2 and come back as they were. */
    .macro VECTOR_ENTRY label, bhb=0
    .align 7                    /* each entry is 128 bytes (1 << 7) */
    .if \bhb
    stp     x0, x1, [sp, #-16]!
    mov     x0, #24
1:  b       . + 4
    subs    x0, x0, #1
    b.ne    1b
    dsb     nsh                 /* sb's fallback: the A76 has no FEAT_SB */
    isb
    ldp     x0, x1, [sp], #16
    .endif
    b   \label
    .endm

    /* bhb applies to the lower-EL entries only: an EL2 entry follows EL2's
     * own code, not a guest's. */
    .macro VECTOR_TABLE name, bhb
    .align 11                   /* table must be 2048-byte aligned */
    .globl \name
\name:
    /* Current EL with SP_EL0 */
    VECTOR_ENTRY panic_vector
    VECTOR_ENTRY panic_vector
    VECTOR_ENTRY panic_vector
    VECTOR_ENTRY panic_vector
    /* Current EL with SP_ELx. IRQ (2nd slot) is live since M11 B2: an EL2 C
     * context (the scheduler loop's cpu_arch_idle nap, interrupts briefly
     * unmasked) takes physical IRQs here — the blocked-vCPU wake path. The
     * rest stay panics: nothing at EL2 C may sync-abort or take FIQ. */
    VECTOR_ENTRY panic_vector
    VECTOR_ENTRY el2_irq_entry
    VECTOR_ENTRY panic_vector
    VECTOR_ENTRY panic_vector
    /* Lower EL, AArch64. An SError (HCR_EL2.AMO routes it here) is
     * the guest's own to die of -- park its vCPU, not the pCPU. FIQ stays a
     * panic: Group 0 is EL2's to configure, no guest can raise one. */
    VECTOR_ENTRY el1_sync_handler, \bhb
    VECTOR_ENTRY el1_irq_handler_asm, \bhb
    VECTOR_ENTRY panic_vector, \bhb
    VECTOR_ENTRY lower_el_park_entry, \bhb
    /* Lower EL, AArch32: unreachable while HCR_EL2.RW = 1; parked if not. */
    VECTOR_ENTRY lower_el_park_entry, \bhb
    VECTOR_ENTRY lower_el_park_entry, \bhb
    VECTOR_ENTRY lower_el_park_entry, \bhb
    VECTOR_ENTRY lower_el_park_entry, \bhb
    .org \name + 0x800         /* no entry outgrew its 128 bytes */
    .endm

    .section .text.vectors, "ax"
    VECTOR_TABLE hv_vectors, 0
    /* chosen per pCPU by head.S (hv_vbar_install) */
    VECTOR_TABLE hv_vectors_bhb, 1

    .section .text
    .globl panic_vector
panic_vector:
    /* A fault on a stack's guard page would fault again on the same
     * stack: restart this pCPU's stack from its top first -- the panic
     * never returns, so the frames there are dead and no memory is spent
     * on a separate one. pCPU = (TPIDR_EL2 - percpu) / PERCPU_SIZE, 0 if
     * that is out of range (TPIDR_EL2 not yet set). */
    mov     x3, sp
    mrs     x0, tpidr_el2
    ldr     x1, =percpu
    sub     x0, x0, x1
    mov     x1, #PERCPU_SIZE
    udiv    x0, x0, x1
    cmp     x0, #NR_CPUS
    csel    x0, x0, xzr, lo
    add     x0, x0, #1
    mov     x1, #EL2_STACK_SLOT
    mul     x0, x0, x1
    ldr     x1, =hv_stacks
    add     sp, x1, x0
    mrs     x0, esr_el2
    mrs     x1, elr_el2
    mrs     x2, far_el2
    bl      el2_panic
1:  wfi
    b       1b

/* no frame save -- the vCPU is parked, and CPU_ON rebuilds it. */
    .globl lower_el_park_entry
lower_el_park_entry:
    dsb     nsh                 /* as el1_sync_handler's */
    mrs     x0, esr_el2
    mrs     x1, elr_el2
    b       handle_lower_park

/* ------------------------------------------------------------------ */
/*  el2_irq_entry — current-EL (SP_ELx) IRQ                            */
/* ------------------------------------------------------------------ */
    .section .text
    .globl el2_irq_entry
el2_irq_entry:
    /* Interrupted context is EL2 C on this pCPU's own stack. Save the
     * caller-saved frame the C handler is allowed to clobber, plus the
     * exception-return pair; callee-saved regs are the handler's job per
     * the ABI. It returns with IRQs masked: a window (cpu_arch_irq_enable)
     * takes a kick and one other interrupt at most, so vCPUs that kick this
     * pCPU as fast as they can do not keep it from its run loop. */
    stp     x29, x30, [sp, #-16]!
    stp     x0,  x1,  [sp, #-16]!
    stp     x2,  x3,  [sp, #-16]!
    stp     x4,  x5,  [sp, #-16]!
    stp     x6,  x7,  [sp, #-16]!
    stp     x8,  x9,  [sp, #-16]!
    stp     x10, x11, [sp, #-16]!
    stp     x12, x13, [sp, #-16]!
    stp     x14, x15, [sp, #-16]!
    stp     x16, x17, [sp, #-16]!
    stp     x18, x19, [sp, #-16]!
    stp     x20, x21, [sp, #-16]!
    stp     x22, x23, [sp, #-16]!
    stp     x24, x25, [sp, #-16]!
    stp     x26, x27, [sp, #-16]!
    stp     x28, xzr, [sp, #-16]!
    mrs     x9,  elr_el2
    mrs     x10, spsr_el2
    stp     x9,  x10, [sp, #-16]!

    bl      el2_irq_handler

    ldp     x9,  x10, [sp], #16
    orr     x10, x10, #(1 << 7)     /* SPSR_EL2.I */
    msr     elr_el2, x9
    msr     spsr_el2, x10
    ldp     x28, xzr, [sp], #16
    ldp     x26, x27, [sp], #16
    ldp     x24, x25, [sp], #16
    ldp     x22, x23, [sp], #16
    ldp     x20, x21, [sp], #16
    ldp     x18, x19, [sp], #16
    ldp     x16, x17, [sp], #16
    ldp     x14, x15, [sp], #16
    ldp     x12, x13, [sp], #16
    ldp     x10, x11, [sp], #16
    ldp     x8,  x9,  [sp], #16
    ldp     x6,  x7,  [sp], #16
    ldp     x4,  x5,  [sp], #16
    ldp     x2,  x3,  [sp], #16
    ldp     x0,  x1,  [sp], #16
    ldp     x29, x30, [sp], #16
    eret
