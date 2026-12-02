/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_ARCH_PERCPU_H
#define HV_ARCH_PERCPU_H

/* Included by <percpu.h> after struct percpu is defined; not on its own. */

#ifdef CONFIG_ARCH_X86
/*
 * XL-019: GS base points at this pCPU's slot, which holds &percpu[id]
 * (arch/x86/common/cpu.c). VMRUN / VMLOAD replace GS: the SVM run path
 * (HV-052) must restore the host's with VMSAVE / VMLOAD.
 */
static inline struct percpu *cpu_arch_this_percpu(void)
{
    struct percpu *pc;

    __asm__ volatile("movq %%gs:0, %0" : "=r"(pc));
    return pc;
}

void x86_set_this_percpu(struct percpu *pc);

static inline void cpu_arch_set_this_percpu(struct percpu *pc)
{
    x86_set_this_percpu(pc);
}
#else
/* Host tests build generic code with these headers and set the one slot
 * themselves. */
extern struct percpu *x86_this_percpu;

static inline struct percpu *cpu_arch_this_percpu(void)
{
    return x86_this_percpu;
}

static inline void cpu_arch_set_this_percpu(struct percpu *pc)
{
    x86_this_percpu = pc;
}
#endif

#endif /* HV_ARCH_PERCPU_H */
