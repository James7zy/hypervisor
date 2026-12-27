/* SPDX-License-Identifier: BSD-3-Clause */
/* Force-included before every source of stage2_race_test. The arm64
 * instructions of the product's inline asm become assembler macros, each
 * one call of s2hw() in the test, so the test runs the product's own
 * sequences: change one and the model sees it. An instruction with no
 * macro here does not assemble. Needs -fno-toplevel-reorder. */
#ifndef STAGE2_RACE_ASM_H
#define STAGE2_RACE_ASM_H

__asm__(
".macro s2hw txt:req, val=$0, out=0\n"
".pushsection .rodata.s2hw,\"a\"\n771: .asciz \"\\txt\"\n.popsection\n"
"lea -128(%rsp),%rsp\n"                 /* the red zone */
"pushq \\val\n"
"push %rax\nlea 771b(%rip),%rax\nxchg %rax,(%rsp)\n"
"call s2hw_entry\n"                     /* keeps every register */
"lea 8(%rsp),%rsp\n"
".if \\out\npopq \\val\n.else\nlea 8(%rsp),%rsp\n.endif\n"
"lea 128(%rsp),%rsp\n"
".endm\n"
".macro mrs d:req, s:req\ns2hw \"mrs \\s\", \\d, 1\n.endm\n"
".macro msr s:req, v:req\ns2hw \"msr \\s\", \\v\n.endm\n"
".macro dsb o:req\ns2hw \"dsb \\o\"\n.endm\n"
".macro isb\ns2hw \"isb\"\n.endm\n"
".macro tlbi o:req, x\ns2hw \"tlbi \\o\"\n.endm\n");

/* <arch/spinlock.h>: a waiter yields (as yield_spinlock.h), and every
 * spin_lock is a step of the model, where a directed case can stop: the
 * table lock is static in stage2.c, so no address to compare with. */
#define HV_ARCH_SPINLOCK_H
#include <types.h>

int sched_yield(void);
void s2_lock_step(void);

static inline u32 atomic_arch_fetch_inc_u32(u32 *p)
{
    s2_lock_step();
    return __atomic_fetch_add(p, 1, __ATOMIC_SEQ_CST);
}

static inline void cpu_arch_relax(void)
{
    (void)sched_yield();
}

#endif /* STAGE2_RACE_ASM_H */
