/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * SVM case "sysoff_peer" (HV-033), VM1 of the svm_dual profile: outlives
 * VM0's power-off by 300 ms, says so, then powers off as the last VM --
 * which powers the platform off (QEMU exits).
 */
#include "../svm_lib.h"

#define PSCI_SYSTEM_OFF 0x84000008UL

static unsigned long now(void)
{
    unsigned long t;

    __asm__ volatile("isb; mrs %0, cntvct_el0" : "=r"(t) :: "memory");
    return t;
}

void SVM_ENTRY _start(void)
{
    unsigned long freq, end;

    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
    end = now() + freq * 3UL / 10UL;
    while (now() < end)
        ;
    svm_puts("[svm] sysoff: VM1 still on after VM0 off\n");
    svm_hvc(PSCI_SYSTEM_OFF, 0UL);
    svm_puts("[svm] sysoff: VM1 SYSTEM_OFF returned\n");
    svm_done(1);
}
