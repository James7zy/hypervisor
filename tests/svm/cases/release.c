/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * SVM case "release": in the release build the physical PL011 is
 * the Service VM's. This guest (VM0) writes it directly -- its page is a
 * Stage-2 device window, not the vuart trap -- and takes its interrupt,
 * SPI 33, passed through HW=1: the TX interrupt (IMSC.TXIM) fires once the
 * line is unmasked, the handler masks and clears it at the UART, then
 * EOIR/DIR deactivate the virtual INTID and with it the physical one.
 *
 * The gate forbids every hypervisor line: EL2 must not touch the UART.
 */
#include "../svm_lib.h"

#define UART      0x09000000UL
#define UART_IMSC 0x038UL
#define UART_ICR  0x044UL
#define UART_TXI  (1U << 5)
#define UART_SPI  33U
#define GICD      0x08000000UL

static volatile int g_fired;
static volatile unsigned long g_intid;

static void w32(unsigned long a, unsigned int v)
{
    *(volatile unsigned int *)a = v;
}

void svm_irq_handler(void)
{
    unsigned long iar;

    __asm__ volatile("mrs %0, ICC_IAR1_EL1" : "=r"(iar));
    g_intid = iar & 0xFFFFFFUL;
    w32(UART + UART_IMSC, 0U);          /* level line drops at the UART... */
    w32(UART + UART_ICR, UART_TXI);
    __asm__ volatile("dsb sy" ::: "memory");
    __asm__ volatile("msr ICC_EOIR1_EL1, %0" :: "r"(iar));
    __asm__ volatile("msr ICC_DIR_EL1, %0"   :: "r"(iar));  /* ...then the HW=1 deactivate */
    __asm__ volatile("isb");
    g_fired = 1;
}

void SVM_ENTRY _start(void)
{
    /* Nothing at EL2 armed the UART's interrupts (uart_rx_irq_enable). */
    if (*(volatile unsigned int *)(UART + UART_IMSC) == 0U)
        svm_puts("[svm] release: UART IMSC untouched by EL2\n");
    svm_puts("[svm] release: VM0 owns the UART\n");
    svm_gic_el1_init();
    w32(GICD + 0x084UL, 1U << (UART_SPI - 32U));    /* IGROUPR1: Group 1 */
    *(volatile unsigned char *)(GICD + 0x400UL + UART_SPI) = 0xA0U;   /* IPRIORITYR */
    w32(GICD + 0x104UL, 1U << (UART_SPI - 32U));    /* ISENABLER1 */
    __asm__ volatile("dsb sy; isb" ::: "memory");
    __asm__ volatile("msr daifclr, #2");

    w32(UART + UART_IMSC, UART_TXI);    /* the last write left TX pending */
    for (unsigned long n = 0; !g_fired && n < 100000000UL; n++)
        __asm__ volatile("" ::: "memory");

    if (g_fired && g_intid == UART_SPI)
        svm_puts("[svm] release: UART interrupt received (INTID=33)\n");
    else
        svm_puts("[svm] release: no UART interrupt\n");
    svm_done(0);
}
