/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * SVM case "mmio_isv0_hold" (HV-023a): VM0's role in the dual-VM check.
 *
 * It does no MMIO itself; it only keeps VM0 alive so VM1 (whose SVM RAM sits
 * at PA 0xC0200000, inside EL2's L1[3] fetch mapping) can run the ISV=0 case.
 * If VM1 parks, this VM ends the run after two seconds without the expected
 * VM1 lines, so the scenario fails instead of hitting the QEMU timeout.
 */
#include "../svm_lib.h"

void SVM_ENTRY _start(void)
{
    unsigned long start, freq;

    __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(start) :: "memory");
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
    for (;;) {
        unsigned long now;

        __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(now) :: "memory");
        if (now - start >= freq * 2UL)
            break;
    }
    svm_done(0);
}
