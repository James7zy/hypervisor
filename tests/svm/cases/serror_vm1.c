/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * SVM case "serror_vm1" (HV-041): VM1's half of the serror scenario. Its
 * vCPU0 shares pCPU0 with the VM0 vCPU0 that takes the SError at ~50 ms.
 * Printing only at +300 ms is the point: with 10 ms time slices an early
 * banner would appear before the SError and prove nothing about pCPU0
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
    svm_puts("SVM: serror vm1 ran after the SError\n");
    svm_done(svm_hvc(PSCI_VERSION, 0));
}
