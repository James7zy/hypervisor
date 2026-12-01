/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * SVM case "serror" (HV-041): a guest's SError must stop that vCPU only,
 * never the pCPU. QEMU models no physical SError, so the svm_serror profile's
 * EL2 hook (tests/svm/serror_hook.h) turns the test HVC below into a jump to
 * the real lower-EL SError vector slot with ESR_EL2 = SError.
 *
 * Same layout as s2fault (2x2-on-2): VM1's vCPU0 (serror_vm1.c) shares
 * pCPU0 with this vCPU and prints only at +300 ms, so its line proves the
 * pCPU kept running after the park.
 *
 * Run: make test-qemu-serror   (in the `test` aggregate)
 */
#include "../svm_lib.h"

#define SVM_SERROR_HVC 0x8700FFFEUL

/* Let the secondaries' online lines finish (see s2fault.c). */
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
    settle();
    svm_puts("SVM: serror vm0 raising SError\n");
    (void)svm_hvc(SVM_SERROR_HVC, 0);
    svm_puts("SVM: serror SURVIVED\n");
    svm_done(0);
}
