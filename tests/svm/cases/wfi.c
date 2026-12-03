/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * SVM case "wfi" (HV-034): idle passthrough. This vCPU is alone on its
 * pCPU, so its wfi is not trapped: 20 times it arms the virtual timer for
 * 1 ms and waits in wfi for the (HW-forwarded) interrupt. The hypervisor's
 * completion line reports how many wfi exits it took: 0.
 */
#include "../svm_lib.h"

#define VTIMER_INTID 27U
#define ROUNDS       20

static volatile unsigned int g_fired;

void svm_irq_handler(void)
{
    unsigned long iar;

    __asm__ volatile("mrs %0, ICC_IAR1_EL1" : "=r"(iar));
    __asm__ volatile("msr CNTV_CTL_EL0, %0" :: "r"(0UL));    /* line drops */
    __asm__ volatile("isb");
    __asm__ volatile("msr ICC_EOIR1_EL1, %0" :: "r"(iar));
    __asm__ volatile("msr ICC_DIR_EL1, %0"   :: "r"(iar));
    __asm__ volatile("isb");
    if ((iar & 0xFFFFFFUL) == VTIMER_INTID)
        g_fired++;
}

void SVM_ENTRY _start(void)
{
    unsigned long freq;

    svm_gic_el1_init();
    __asm__ volatile("mrs %0, CNTFRQ_EL0" : "=r"(freq));
    __asm__ volatile("msr daifclr, #2");
    for (unsigned int i = 0; i < ROUNDS; i++) {
        __asm__ volatile("msr CNTV_TVAL_EL0, %0" :: "r"(freq / 1000UL));
        __asm__ volatile("msr CNTV_CTL_EL0, %0"  :: "r"(1UL));
        __asm__ volatile("isb");
        while (g_fired == i)
            __asm__ volatile("wfi");
    }
    svm_puts("[svm] wfi: 20 timer wakeups\n");
    svm_done(g_fired);
}
