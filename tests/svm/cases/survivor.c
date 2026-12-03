/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * SVM case "survivor" (HV-041, H-242): VM1's half of the scenarios where
 * VM0's vCPU0 takes a fatal exception (a Stage-2 fault at once or at
 * ~50 ms, an SError at ~50 ms) on the pCPU0 that VM1's vCPU0 shares.
 * Printing only at +300 ms is the point: with 10 ms time slices an early
 * banner would appear before the fault and prove nothing about pCPU0
 * surviving it.
 */
#include "../svm_lib.h"

void SVM_ENTRY _start(void)
{
    unsigned long start, freq, now;

    __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(start) :: "memory");
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
    do {
        __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(now) :: "memory");
    } while (now - start < freq / 10UL * 3UL);   /* 300 ms */
    svm_puts("SVM: survivor ran after VM0's fault\n");
    svm_done(svm_hvc(PSCI_VERSION, 0));
}
