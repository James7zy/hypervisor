/* SPDX-License-Identifier: BSD-3-Clause */
#include "svm_lib.h"

#define UART_BASE     0x09000000UL
#define UART_DR       0x00U
#define UART_FR       0x18U
#define UART_FR_TXFF  (1U << 5)

static void svm_putc(char c)
{
    volatile unsigned int *fr = (volatile unsigned int *)(UART_BASE + UART_FR);
    volatile unsigned int *dr = (volatile unsigned int *)(UART_BASE + UART_DR);
    while (*fr & UART_FR_TXFF)
        ;
    *dr = (unsigned int)(unsigned char)c;
}

void svm_puts(const char *s)
{
    while (*s)
        svm_putc(*s++);
}

unsigned long svm_hvc(unsigned long x0, unsigned long x1)
{
    register unsigned long r0 __asm__("x0") = x0;
    register unsigned long r1 __asm__("x1") = x1;
    __asm__ volatile("hvc #0" : "+r"(r0), "+r"(r1) :: "memory");
    return r0;
}

unsigned long svm_smc(unsigned long x0, unsigned long x1)
{
    register unsigned long r0 __asm__("x0") = x0;
    register unsigned long r1 __asm__("x1") = x1;
    __asm__ volatile("smc #0" : "+r"(r0), "+r"(r1) :: "memory");
    return r0;
}

unsigned long svm_hvc4(unsigned long x0, unsigned long x1,
                       unsigned long x2, unsigned long x3)
{
    register unsigned long r0 __asm__("x0") = x0;
    register unsigned long r1 __asm__("x1") = x1;
    register unsigned long r2 __asm__("x2") = x2;
    register unsigned long r3 __asm__("x3") = x3;
    __asm__ volatile("hvc #0" : "+r"(r0), "+r"(r1), "+r"(r2), "+r"(r3)
                             :: "memory");
    return r0;
}

void svm_done(unsigned long result)
{
    svm_hvc(SVM_HC(HC_GUEST_DONE), result);
    for (;;)
        __asm__ volatile("wfi");
}

void svm_gic_el1_init(void)
{
    extern char svm_vectors[];

    /* Point EL1 exceptions at the shared vector table. */
    __asm__ volatile("msr vbar_el1, %0" :: "r"(svm_vectors));
    __asm__ volatile("isb");

    /* Enable the EL1 ICC_* system-register interface and Group-1 IRQs.
     * These succeed only once the hypervisor sets ICC_SRE_EL2.Enable=1. */
    __asm__ volatile("msr ICC_SRE_EL1, %0"     :: "r"(7UL));   /* SRE|DFB|DIB */
    __asm__ volatile("isb");
    __asm__ volatile("msr ICC_PMR_EL1, %0"     :: "r"(0xFFUL)); /* allow all prios */
    __asm__ volatile("msr ICC_IGRPEN1_EL1, %0" :: "r"(1UL));
    __asm__ volatile("isb");

    /* HV-018a: the vGIC now honours the guest's enable/group bits, so a
     * fixture must program them like a real GIC driver: distributor Group-1
     * enable, this vCPU's redistributor awake, SGIs group-1 and enabled. */
    *(volatile unsigned int *)0x08000000UL = 1U;          /* GICD_CTLR */
    unsigned long mpidr;
    __asm__ volatile("mrs %0, mpidr_el1" : "=r"(mpidr));
    volatile unsigned int *rd =
        (volatile unsigned int *)(0x080A0000UL +
                                  (mpidr & 0xFFUL) * 0x20000UL + 0x10000UL);
    rd[0x14U / 4U] = 0U;            /* GICR_WAKER: clear ProcessorSleep */
    rd[0x80U / 4U] = 0xFFFFU;       /* IGROUPR0: SGIs -> Group 1 */
    rd[0x100U / 4U] = 0xFFFFU;      /* ISENABLER0: SGIs 0..15 enabled */
    __asm__ volatile("dsb sy; isb" ::: "memory");
}

__attribute__((weak)) void svm_irq_handler(void)
{
    svm_puts("[svm] unexpected IRQ\n");
    for (;;)
        __asm__ volatile("wfi");
}
