/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * SVM case "pmu": VM1's half of the PMU passthrough profile (svm_pmu),
 * where VM1 is a real-time VM with the PMU passed through. VM0 runs
 * "basic"; the other profiles' traps/undef cases keep checking that a VM
 * without it sees no PMU.
 *
 * VM1 sees PMUVer, reads PMCR_EL0 untrapped, and finds the PMU as reset
 * at its load: counters disabled, the cycle counter zero. Then the cycle
 * counter counts, and event counter 0 counts SW_INCR writes (QEMU's TCG
 * counts instructions only under -icount, so not INST_RETIRED).
 *
 * It runs on cortex-a76 (PMUv3p1), so the VM gets MDCR_EL2.HPMD too.
 *
 * Its overflow interrupt, PPI 23, is linked to the physical one: counter
 * 0 overflows twice in a row, and the second interrupt comes only because
 * the guest's EOI deactivated the first one's physical PPI.
 *
 * Last, the fresh load resets what the last vCPU on a pCPU left: vCPU1
 * dirties its PMU (counters running, SW_INCR counted, a non-zero event
 * type and cycle filter, EL0 access and an overflow interrupt enabled)
 * and powers off; started again on the same
 * pCPU, it finds the PMU as reset.
 */
#include "../svm_lib.h"

#define READ(r) ({ unsigned long __v; __asm__ volatile("mrs %0, " #r : "=r"(__v)); __v; })
#define WRITE(r, v) __asm__ volatile("msr " #r ", %0" :: "r"((unsigned long)(v)))

#define PSCI_CPU_OFF       0x84000002UL
#define PSCI_CPU_ON_64     0xC4000003UL
#define PSCI_AFF_INFO_64   0xC4000004UL

#define PMU_PPI 23UL

static volatile unsigned long pmu_irqs;

void svm_irq_handler(void)
{
    unsigned long iar;

    __asm__ volatile("mrs %0, ICC_IAR1_EL1" : "=r"(iar));
    if ((iar & 0xFFFFFFUL) == PMU_PPI) {
        WRITE(PMOVSCLR_EL0, 1UL);            /* the line drops */
        __asm__ volatile("isb");
        pmu_irqs++;
    }
    if ((iar & 0xFFFFFFUL) < 1020UL)
        __asm__ volatile("msr ICC_EOIR1_EL1, %0" :: "r"(iar));   /* EOImode 0: deactivate too */
}

/* counter 0 (SW_INCR) one step from wrapping, then one step */
static void overflow(void)
{
    WRITE(PMSELR_EL0, 0);
    __asm__ volatile("isb");
    WRITE(PMXEVCNTR_EL0, 0xFFFFFFFFUL);
    __asm__ volatile("isb");
    WRITE(PMSWINC_EL0, 1UL);
    __asm__ volatile("isb");
}

/* exactly n interrupts so far, and no more after a while */
static int wait_irqs(unsigned long n)
{
    unsigned long i = 0;

    while (pmu_irqs < n && i++ < 100000000UL)
        ;
    for (volatile unsigned long j = 0; j < 2000000UL; j++)
        ;
    return pmu_irqs == n;
}

/* this vCPU takes counter 0's overflow interrupt twice in a row, and
 * nothing else (no interrupt a previous load left pending): PPI 23 made
 * Group 1, as Linux's GIC driver sets up every PPI. The first overflow
 * comes while it is still disabled: it shows pending in GICR_ISPENDR0, and
 * arrives as soon as the guest enables it. */
static int irq_twice(void)
{
    unsigned long mpidr;
    int first;

    svm_gic_el1_init();
    __asm__ volatile("mrs %0, mpidr_el1" : "=r"(mpidr));
    volatile unsigned int *sgi = (volatile unsigned int *)
        (0x080A0000UL + (mpidr & 0xFFUL) * 0x20000UL + 0x10000UL);
    sgi[0x80U / 4U] |= 1U << PMU_PPI;        /* GICR_IGROUPR0 */
    pmu_irqs = 0;
    WRITE(PMSELR_EL0, 0);
    __asm__ volatile("isb");
    WRITE(PMXEVTYPER_EL0, 0x00);             /* SW_INCR */
    WRITE(PMINTENSET_EL1, 1UL);
    WRITE(PMCNTENSET_EL0, 1UL);
    WRITE(PMCR_EL0, 1UL);                    /* E */
    __asm__ volatile("isb; msr daifclr, #2");
    first = wait_irqs(0UL);                  /* nothing left from before */
    overflow();
    first = first && wait_irqs(0UL) &&       /* disabled: held, pending */
            (sgi[0x200U / 4U] & (1U << PMU_PPI)) != 0U;   /* GICR_ISPENDR0 */
    sgi[0x100U / 4U] = 1U << PMU_PPI;        /* GICR_ISENABLER0 */
    first = first && wait_irqs(1UL);
    overflow();
    first = first && wait_irqs(2UL);
    __asm__ volatile("msr daifset, #2");
    return first;
}

static volatile unsigned long sec_flag;
static volatile unsigned long sec_dirty;   /* round 1 did dirty it */
static unsigned char sec_stack[0x2000] __attribute__((aligned(16), used));
static void sec_main(unsigned long round) __attribute__((used));

/* entry per the arm64 boot protocol: x0 = the CPU_ON context (the round) */
extern char pmu_sec_entry[];
__asm__(
    ".global pmu_sec_entry\n"
    "pmu_sec_entry:\n"
    "   msr daifset, #0xf\n"
    "   ldr x1, =sec_stack + 0x2000\n"
    "   mov sp, x1\n"
    "   b sec_main\n"
);

static void sec_main(unsigned long round)
{
    if (round == 1UL) {
        WRITE(PMSELR_EL0, 0);
        __asm__ volatile("isb");
        WRITE(PMXEVTYPER_EL0, 0x00);         /* SW_INCR */
        WRITE(PMXEVCNTR_EL0, 0xFFFFFFFFUL);  /* the 2 below overflow it */
        WRITE(PMCNTENSET_EL0, (1UL << 31) | 1UL);
        WRITE(PMINTENSET_EL1, 1UL);
        WRITE(PMUSERENR_EL0, 1UL);
        WRITE(PMCR_EL0, 1UL);                /* E */
        __asm__ volatile("isb");
        WRITE(PMSWINC_EL0, 1UL);
        WRITE(PMSWINC_EL0, 1UL);
        __asm__ volatile("isb");
        WRITE(PMXEVTYPER_EL0, (1UL << 31) | 0x11UL);   /* CPU_CYCLES, not EL1 */
        WRITE(PMCCFILTR_EL0, 1UL << 30);              /* not EL0 */
        __asm__ volatile("isb");
        /* the overflow's PPI 23 fired at EL2 and stays Active there: this
         * vCPU's virtual PPI 23 is disabled, so nothing deactivates it */
        sec_dirty = READ(PMXEVCNTR_EL0) == 1UL && (READ(PMOVSSET_EL0) & 1UL) != 0UL &&
                    READ(PMXEVTYPER_EL0) != 0UL && READ(PMCCFILTR_EL0) != 0UL;
        sec_flag = 1;
        (void)svm_hvc(PSCI_CPU_OFF, 0);      /* no return */
    }
    WRITE(PMSELR_EL0, 0);
    __asm__ volatile("isb");
    if (sec_dirty != 0UL && (READ(PMCR_EL0) & 1UL) == 0UL && READ(PMCNTENSET_EL0) == 0UL &&
        READ(PMINTENSET_EL1) == 0UL && READ(PMUSERENR_EL0) == 0UL &&
        READ(PMCCNTR_EL0) == 0UL && READ(PMXEVCNTR_EL0) == 0UL &&
        READ(PMXEVTYPER_EL0) == 0UL && READ(PMCCFILTR_EL0) == 0UL)
        svm_puts("SVM: VM1 vCPU1 started again finds its PMU as reset\n");
    if (irq_twice())
        svm_puts("SVM: VM1 vCPU1 takes overflow interrupts again after its re-ON\n");
    sec_flag = 2;
    for (;;)
        __asm__ volatile("wfe");
}

void SVM_ENTRY _start(void)
{
    unsigned long dfr0 = READ(ID_AA64DFR0_EL1);

    if (((dfr0 >> 8) & 0xFUL) != 0UL)
        svm_puts("SVM: VM1 sees PMUVer\n");
    unsigned long pmcr = READ(PMCR_EL0);
    unsigned long n = (pmcr >> 11) & 0x1FUL;

    if (n != 0UL && (pmcr & 1UL) == 0UL && READ(PMCNTENSET_EL0) == 0UL &&
        READ(PMCCNTR_EL0) == 0UL)
        svm_puts("SVM: VM1 PMU as reset: N counters, all stopped, cycles zero\n");

    WRITE(PMCCFILTR_EL0, 0);                 /* EL1 and EL0 */
    WRITE(PMSELR_EL0, 0);
    __asm__ volatile("isb");
    WRITE(PMXEVTYPER_EL0, 0x00);             /* SW_INCR */
    WRITE(PMCNTENSET_EL0, (1UL << 31) | 1UL);
    WRITE(PMCR_EL0, (1UL << 6) | 1UL);       /* LC, E */
    __asm__ volatile("isb");
    for (unsigned i = 0; i < 5U; i++)
        WRITE(PMSWINC_EL0, 1UL);
    for (volatile unsigned i = 0; i < 10000U; i++)
        ;
    __asm__ volatile("isb");
    unsigned long cyc = READ(PMCCNTR_EL0);
    WRITE(PMSELR_EL0, 0);
    __asm__ volatile("isb");
    unsigned long sw = READ(PMXEVCNTR_EL0);

    if (cyc != 0UL && sw == 5UL)
        svm_puts("SVM: VM1 cycle counter counts, event counter 0 saw 5 SW_INCR\n");

    (void)svm_hvc4(PSCI_CPU_ON_64, 1UL, (unsigned long)pmu_sec_entry, 1UL);
    while (sec_flag != 1UL)
        ;
    while (svm_hvc4(PSCI_AFF_INFO_64, 1UL, 0UL, 0UL) != 1UL)   /* OFF */
        ;
    (void)svm_hvc4(PSCI_CPU_ON_64, 1UL, (unsigned long)pmu_sec_entry, 2UL);
    while (sec_flag != 2UL)
        ;

    if (irq_twice())
        svm_puts("SVM: VM1 PMU overflow interrupt taken twice\n");
    svm_done(0);
}
