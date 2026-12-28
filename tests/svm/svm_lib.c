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

static void gic_el1_init(unsigned int ppis)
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

    /* the vGIC now honours the guest's enable/group bits, so a
     * fixture must program them like a real GIC driver: distributor Group-1
     * enable, this vCPU's redistributor awake, SGIs group-1 and enabled. */
    *(volatile unsigned int *)0x08000000UL = 2U;          /* GICD_CTLR.EnableGrp1 (DS=1) */
    unsigned long mpidr;
    __asm__ volatile("mrs %0, mpidr_el1" : "=r"(mpidr));
    volatile unsigned int *rd_base =
        (volatile unsigned int *)(0x080A0000UL + (mpidr & 0xFFUL) * 0x20000UL);
    volatile unsigned int *rd = rd_base + 0x10000U / 4U;   /* SGI_base */
    rd_base[0x14U / 4U] = 0U;       /* GICR_WAKER (RD_base): clear ProcessorSleep */
    while ((rd_base[0x14U / 4U] & 4U) != 0U)   /* until ChildrenAsleep reads 0 */
        ;
    rd[0x80U / 4U] = 0xFFFFU;       /* IGROUPR0: SGIs -> Group 1 */
    rd[0x100U / 4U] = 0xFFFFU | ppis;   /* ISENABLER0: SGIs 0..15 and `ppis` */
    __asm__ volatile("dsb sy; isb" ::: "memory");
}

/* the vtimer's PPI 27 enabled too, as Linux's timer driver does per CPU */
void svm_gic_el1_init(void)
{
    gic_el1_init(1U << 27);
}

/* PPI 27 left as it resets, disabled */
void svm_gic_el1_init_timer_off(void)
{
    gic_el1_init(0U);
}

/* Hand a shared pCPU to the vCPU queued on it: with the CPU interface off
 * nothing here ends a wfi, so the hypervisor yields instead of blocking. */
void svm_yield(void)
{
    unsigned long g;

    __asm__ volatile("mrs %0, ICC_IGRPEN1_EL1\n\tmsr ICC_IGRPEN1_EL1, xzr\n\tisb\n\twfi\n\t"
                     "msr ICC_IGRPEN1_EL1, %0\n\tisb" : "=&r"(g));
}

static void put_field(const char *key, unsigned long v)
{
    char buf[21];
    unsigned int i = sizeof(buf) - 1U;

    buf[i] = '\0';
    do {
        buf[--i] = (char)('0' + (unsigned int)(v % 10UL));
        v /= 10UL;
    } while (v != 0UL);
    svm_puts(key);
    svm_puts(&buf[i]);
}

void svm_perf_report(const char *name, unsigned long *s, unsigned long n)
{
    unsigned long f;

    /* Insertion sort: a few thousand samples, once per metric. */
    for (unsigned long i = 1; i < n; i++) {
        unsigned long v = s[i], j = i;

        for (; j > 0 && s[j - 1] > v; j--)
            s[j] = s[j - 1];
        s[j] = v;
    }
    __asm__ volatile("mrs %0, CNTFRQ_EL0" : "=r"(f));
    svm_puts("PERF ");
    svm_puts(name);
    put_field(" n=", n);
    put_field(" min=", s[0]);
    put_field(" median=", s[n / 2]);
    put_field(" p99=", s[(n * 99 + 99) / 100 - 1]);   /* nearest rank */
    put_field(" freq=", f);
    svm_puts("\n");
}

__attribute__((weak)) void svm_irq_handler(void)
{
    svm_puts("[svm] unexpected IRQ\n");
    for (;;)
        __asm__ volatile("wfi");
}
