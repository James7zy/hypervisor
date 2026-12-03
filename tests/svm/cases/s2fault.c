/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * SVM case "s2fault" (HV-011/HV-012 T3): a guest's own Stage-2 fault must stop
 * that vCPU only, never the pCPU.
 *
 * VM0's vCPU0 reads IPA 0x80000000 — one 1 GB L1 block past the RAM window, so
 * there is no mapping and no MMIO handler behind it. EL2 takes an EC=0x24 data
 * abort, logs `[hv] s2 fault: ...` and parks the vCPU (VCPU_EV_OFF + hv_restore).
 *
 * The scenario runs on the 2x2-on-2 profile (CONFIG_SVM_XVM2): VM1's vCPU0 is
 * affined to the SAME pCPU0 as VM0's vCPU0. VM1 runs the "survivor" case,
 * which prints only at +300 ms, so its line can only appear if the pCPU kept
 * running and picked the other VM after VM0 was parked (H-242: an immediate
 * banner would print before the fault). With the old cpu_arch_halt() the pCPU
 * dies here and the survivor never prints.
 *
 * Run: make test-qemu-s2fault   (included in the `test` aggregate)
 */
#include "../svm_lib.h"

/* The secondary pCPUs print their online lines while this vCPU starts; a
 * character-level interleave would break the fixed-string expect. Let them
 * finish before writing the banner. */
static void settle(void)
{
    unsigned long start, freq, now;

    __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(start) :: "memory");
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
    do {
        __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(now) :: "memory");
    } while (now - start < freq / 20UL);   /* 50 ms */
}

void SVM_ENTRY _start(void)
{
    volatile unsigned long *unmapped = (volatile unsigned long *)0x80000000UL;

    settle();
    svm_puts("SVM: s2fault vm0 reading unmapped IPA\n");
    (void)*unmapped;   /* Stage-2 translation fault → park this vCPU */
    svm_puts("SVM: s2fault vm0 SURVIVED THE FAULT\n");
    svm_done(0);
}
