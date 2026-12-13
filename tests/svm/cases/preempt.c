/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * SVM case "preempt" (M11 slice D): time-slice preemption on a SHARED pCPU.
 *
 * Profile svm_ctxsw: both vCPUs of VM0 sit on pCPU0. vCPU0 CPU_ONs vCPU1 and
 * then spins waiting for its flag; neither side executes WFI, so no
 * cooperative yield can ever bring vCPU1 onto the pCPU. Only the EL2 10 ms
 * tick can take the pCPU away from vCPU0 — the shared-pCPU starvation
 * shape (ADR-0019), with caches and console left out.
 *
 * Timeline: vCPU0 spins -> tick #1 takes the pCPU -> vCPU1 spins, prints its
 * marker, raises the go flag, keeps spinning -> tick #2 takes the pCPU ->
 * vCPU0 sees the flag and checks its GPR canaries survived two involuntary
 * switches (the preemption path discards the guest context via hv_restore,
 * so resume has to rebuild it) -> DONE 0.
 *
 * The go flag is raised AFTER vCPU1's print: the UART is shared, so raising
 * it first lets vCPU0's line interleave into vCPU1's.
 *
 * Without the tick vCPU0 exhausts its spin budget and reports that vCPU1
 * never ran: the controlled red in
 * docs/debug/2026-11-07-m11-d-preempt-controlled-red.md.
 *
 * Then the vtimer on the shared pCPU: vCPU0 takes its timer by hand (IAR
 * with IRQs masked, so LR0 is an Active hardware one), pends it again
 * through GICR_ISPENDR0 -- a pending the physical PPI holds -- and spins
 * masked while the tick runs vCPU1. vCPU1 must take no timer interrupt;
 * back on vCPU0, the deactivate must bring the pended one, once, and not
 * again after one more switch.
 *
 * Last, a list register saved by a switch-out: vCPU1 masks IRQs, sends
 * itself SGI 3 (listed in its LR) and is switched out; vCPU0 reads
 * vCPU1's GICR_ISPENDR0 (pending, from the saved list), clears it with
 * GICR_ICPENDR0 (not pending any more), and vCPU1, back and unmasked,
 * must not take SGI 3.
 *
 * Then a vtimer taken before a vCPU's interface is up: vCPU1 turns its
 * Group 1 interface off (ICC_IGRPEN1_EL1 = 0, so VENG1 = 0) and lets its
 * timer fire; EL2 then masks the physical PPI 27 of pCPU0 until vCPU1
 * enables it again, which it never does. vCPU0, on the same pCPU with
 * its PPI 27 enabled long ago, must still take its next timer interrupt.
 *
 * Run: make test-qemu-preempt   (in the `test` aggregate since slice D)
 */
#include "../svm_lib.h"

/* Keep in sync with arch/psci.h (test guest has no access to hv headers). */
#define PSCI_CPU_ON_64  0xC4000003UL

#define V0_SPINS  20000000UL   /* >> one 10 ms quantum of TCG guest time */
#define V1_SPINS  200000UL

#define CANARY(i) ((unsigned long)0xD11E0000UL + (i))

#define VTIMER_INTID 27U
#define SGI_SAVED    3U

static volatile int v1_ran;
static volatile int v1_gic;            /* vCPU1's interface is on */
static volatile int v0_pended;         /* vCPU0 left a hand-pend behind */
static volatile int v1_checked;        /* vCPU1 ran after that */
static volatile int v0_took;           /* vCPU0 took it back */
static volatile int v1_again;          /* vCPU1 ran once more after that */
static volatile int g_t0, g_t1;        /* vtimer interrupts per vCPU */
static volatile int v1_sgi_listed;     /* vCPU1's SGI 3 is in its LR */
static volatile int v0_cleared;        /* vCPU0 cleared it from afar */
static volatile int v1_sgi_done;       /* vCPU1 unmasked and waited */
static volatile int g_s1;              /* SGI 3 taken by vCPU1 */
static volatile int v0_go_mask;        /* vCPU1 may take its timer unready */
static volatile int v1_masked;         /* it has, and disarmed it */
static volatile int v1_swpend;         /* EL2 took the interface-off path */

void svm_irq_handler(void)
{
    unsigned long iar, mpidr;

    __asm__ volatile("mrs %0, ICC_IAR1_EL1" : "=r"(iar));
    if ((iar & 0xFFFFFFUL) == VTIMER_INTID) {
        __asm__ volatile("msr CNTV_CTL_EL0, %0\n\tisb" :: "r"(0UL));
        __asm__ volatile("mrs %0, mpidr_el1" : "=r"(mpidr));
        if ((mpidr & 0xFFUL) == 0UL)
            g_t0++;
        else
            g_t1++;
    }
    if ((iar & 0xFFFFFFUL) == SGI_SAVED)
        g_s1++;
    if ((iar & 0xFFFFFFUL) != 1023UL) {
        __asm__ volatile("msr ICC_EOIR1_EL1, %0" :: "r"(iar));
        __asm__ volatile("msr ICC_DIR_EL1, %0"   :: "r"(iar));
    }
    __asm__ volatile("isb");
}
static volatile unsigned char v1_stack[0x4000] __attribute__((aligned(16), used));

/* Compute-bound by design: after the marker, vCPU0 still has to be preempted
 * a second time to get the pCPU back. `yield` is a HINT, not a trap. */
static void v1_main(void) __attribute__((used, noreturn));
static void v1_main(void)
{
    __asm__ volatile("msr daifclr, #2");
    for (unsigned long i = 0; i < V1_SPINS; i++)
        __asm__ volatile("yield");
    svm_puts("PREEMPT: v1 ran\n");
    v1_ran = 1;
    svm_gic_el1_init();
    v1_gic = 1;
    while (!v0_pended)
        __asm__ volatile("yield");
    for (unsigned long i = 0; i < V1_SPINS; i++)
        __asm__ volatile("yield");      /* room for a stray timer here */
    v1_checked = 1;
    while (!v0_took)
        __asm__ volatile("yield");
    v1_again = 1;

    volatile unsigned int *rd1 = (volatile unsigned int *)(0x080A0000UL + 0x20000UL + 0x10000UL);
    __asm__ volatile("msr daifset, #2\n\tisb");
    __asm__ volatile("msr ICC_SGI1R_EL1, %0\n\tisb"
                     :: "r"(((unsigned long)SGI_SAVED << 24) | (1UL << 1)));
    while ((rd1[0x200U / 4U] & (1U << SGI_SAVED)) == 0U)
        ;                               /* listed for this vCPU */
    v1_sgi_listed = 1;
    while (!v0_cleared)
        __asm__ volatile("yield");      /* masked: the tick switches */
    __asm__ volatile("msr daifclr, #2\n\tisb");
    for (unsigned long i = 0; i < V1_SPINS; i++)
        __asm__ volatile("yield");      /* room for a wrong delivery */
    v1_sgi_done = 1;
    while (!v0_go_mask)
        __asm__ volatile("yield");
    unsigned long freq, tctl, t0, t;
    __asm__ volatile("msr daifset, #2\n\tmsr ICC_IGRPEN1_EL1, xzr\n\tisb");
    __asm__ volatile("mrs %0, CNTFRQ_EL0" : "=r"(freq));
    __asm__ volatile("msr CNTV_TVAL_EL0, %0" :: "r"(freq / 1000UL));
    __asm__ volatile("msr CNTV_CTL_EL0, %0\n\tisb" :: "r"(1UL));
    do
        __asm__ volatile("isb\n\tmrs %0, CNTV_CTL_EL0" : "=r"(tctl));
    while ((tctl & 4UL) == 0UL);
    __asm__ volatile("isb\n\tmrs %0, CNTVCT_EL0" : "=r"(t0));
    do                                  /* 2 ms: EL2 takes the physical PPI */
        __asm__ volatile("isb\n\tmrs %0, CNTVCT_EL0" : "=r"(t));
    while (t - t0 < freq / 500UL);
    __asm__ volatile("msr CNTV_CTL_EL0, %0\n\tisb" :: "r"(0UL));
    /* the interface-off path pends it by software in LR0: ISPENDR0 shows it */
    v1_swpend = (rd1[0x200U / 4U] >> VTIMER_INTID) & 1U;
    v1_masked = 1;
    for (;;)
        __asm__ volatile("yield");
}

extern char preempt_secondary_entry[];    /* asm label below */
__asm__(
    ".global preempt_secondary_entry\n"
    "preempt_secondary_entry:\n"
    "   msr daifset, #0xf\n"
    "   ldr x0, =v1_stack + 0x4000\n"
    "   mov sp, x0\n"
    "   b v1_main\n"
);

void SVM_ENTRY _start(void)
{
    /* Register-asm locals: the compiler tracks them, so it cannot allocate
     * its own values over the canaries (same idiom as ctxsw.c). */
    register unsigned long r19 asm("x19") = CANARY(0);
    register unsigned long r20 asm("x20") = CANARY(1);
    register unsigned long r21 asm("x21") = CANARY(2);
    register unsigned long r22 asm("x22") = CANARY(3);
    register unsigned long r23 asm("x23") = CANARY(4);

    __asm__ volatile("msr daifclr, #2");

    unsigned long ret = svm_hvc4(PSCI_CPU_ON_64, 1UL,
                                 (unsigned long)preempt_secondary_entry, 0UL);
    if (ret != 0) {
        svm_puts("PREEMPT: CPU_ON failed\n");
        svm_done(1);
    }

    unsigned long spins = V0_SPINS;
    while (!v1_ran && spins-- > 0)
        __asm__ volatile("yield");
    if (!v1_ran) {
        svm_puts("PREEMPT: v1 never ran\n");
        svm_done(1);
    }

    if (r19 != CANARY(0) || r20 != CANARY(1) || r21 != CANARY(2) ||
        r22 != CANARY(3) || r23 != CANARY(4)) {
        svm_puts("PREEMPT: v0 canary corrupt\n");
        svm_done(1);
    }
    svm_puts("PREEMPT: v0 observed v1\n");

    __asm__ volatile("msr daifset, #2\n\tisb");
    svm_gic_el1_init();
    volatile unsigned int *rd0 = (volatile unsigned int *)(0x080A0000UL + 0x10000UL);
    unsigned long freq, tctl, iar;
    rd0[0x100U / 4U] = 1U << VTIMER_INTID;            /* ISENABLER0 */
    for (spins = V0_SPINS; !v1_gic && spins-- > 0; )
        __asm__ volatile("yield");
    __asm__ volatile("mrs %0, CNTFRQ_EL0" : "=r"(freq));
    __asm__ volatile("msr CNTV_TVAL_EL0, %0" :: "r"(freq / 1000UL));
    __asm__ volatile("msr CNTV_CTL_EL0, %0\n\tisb" :: "r"(1UL));
    do
        __asm__ volatile("isb\n\tmrs %0, CNTV_CTL_EL0" : "=r"(tctl));
    while ((tctl & 4UL) == 0UL);
    for (spins = V0_SPINS; (rd0[0x200U / 4U] & (1U << VTIMER_INTID)) == 0U && spins-- > 0; )
        ;                                             /* listed in LR0 */
    __asm__ volatile("mrs %0, ICC_IAR1_EL1" : "=r"(iar));
    __asm__ volatile("msr CNTV_CTL_EL0, %0\n\tisb" :: "r"(0UL));
    rd0[0x200U / 4U] = 1U << VTIMER_INTID;            /* ISPENDR0 */
    v0_pended = 1;
    for (spins = V0_SPINS; !v1_checked && spins-- > 0; )
        __asm__ volatile("yield");                    /* the tick runs vCPU1 */
    __asm__ volatile("msr ICC_EOIR1_EL1, %0" :: "r"(iar));
    __asm__ volatile("msr ICC_DIR_EL1, %0" :: "r"(iar));
    __asm__ volatile("msr daifclr, #2\n\tisb");
    for (spins = V0_SPINS; g_t0 == 0 && spins-- > 0; )
        ;
    unsigned int took = g_t0;
    v0_took = 1;
    for (spins = V0_SPINS; !v1_again && spins-- > 0; )
        __asm__ volatile("yield");      /* switched out and back: taken is taken */
    for (volatile unsigned long i = 0; i < V1_SPINS; i++)
        ;                                             /* room for a duplicate */
    if (v1_checked && v1_again && (iar & 0xFFFFFFUL) == VTIMER_INTID &&
        g_t1 == 0 && took == 1U && g_t0 == 1)
        svm_puts("PREEMPT: a vtimer pended while Active stays with v0 across a switch\n");

    volatile unsigned int *rd1 = (volatile unsigned int *)(0x080A0000UL + 0x20000UL + 0x10000UL);
    for (spins = V0_SPINS; !v1_sgi_listed && spins-- > 0; )
        __asm__ volatile("yield");      /* vCPU1 lists SGI 3, then is switched out */
    unsigned int seen = (rd1[0x200U / 4U] >> SGI_SAVED) & 1U;
    rd1[0x280U / 4U] = 1U << SGI_SAVED;                 /* ICPENDR0 */
    unsigned int gone = ((rd1[0x200U / 4U] >> SGI_SAVED) & 1U) == 0U;
    v0_cleared = 1;
    for (spins = V0_SPINS; !v1_sgi_done && spins-- > 0; )
        __asm__ volatile("yield");
    if (v1_sgi_listed && seen == 1U && gone && v1_sgi_done && g_s1 == 0)
        svm_puts("PREEMPT: GICR_ICPENDR0 clears an SGI in a switched-out vCPU's saved LR\n");

    v0_go_mask = 1;
    for (spins = V0_SPINS; !v1_masked && spins-- > 0; )
        __asm__ volatile("yield");      /* the tick runs vCPU1 */
    int before = g_t0;
    unsigned long t0, t;
    __asm__ volatile("msr CNTV_TVAL_EL0, %0" :: "r"(freq / 1000UL));
    __asm__ volatile("msr CNTV_CTL_EL0, %0\n\tisb" :: "r"(1UL));
    __asm__ volatile("isb\n\tmrs %0, CNTVCT_EL0" : "=r"(t0));
    do                                  /* 200 ms: several quanta */
        __asm__ volatile("isb\n\tmrs %0, CNTVCT_EL0" : "=r"(t));
    while (g_t0 == before && t - t0 < freq / 5UL);
    if (v1_masked && v1_swpend && g_t0 == before + 1)
        svm_puts("PREEMPT: a vtimer vCPU1 took with its interface off leaves vCPU0's working\n");
    svm_done(0);
}
