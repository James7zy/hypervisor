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
 * timer fire; it waits in vCPU1's list register, and the physical PPI 27 of
 * pCPU0 stays Active until vCPU1 deactivates it, which it does not here.
 * vCPU0, on the same pCPU, must still take its next timer interrupt.
 *
 * Last, both timers with a 1 ms period. vCPU1's fires with its Group 1 off
 * and vCPU1 loops in WFI: vCPU0's keeps ticking, and vCPU1's does once its
 * group is on, with no write of ISENABLER0. Held the same way again, vCPU1
 * is switched out and back and goes CPU_OFF: vCPU0's keeps ticking, and
 * vCPU1's works after a CPU_ON.
 *
 * And the physical timer: vCPU0, its CNTV off and IRQs masked, waits for
 * CNTP with WFI while vCPU1 spins. PPI 30 is enabled, so the timer ends the
 * WFI on real hardware, although nothing delivers that PPI here. A vCPU0
 * that sleeps on is reported by vCPU1, a second after the deadline.
 *
 * Run: make test-qemu-preempt   (in the `test` aggregate since slice D)
 */
#include "../svm_lib.h"

/* Keep in sync with arch/psci.h (test guest has no access to hv headers). */
#define PSCI_CPU_ON_64  0xC4000003UL
#define PSCI_CPU_OFF_32 0x84000002UL
#define PSCI_AFFINITY_INFO_64 0xC4000004UL

#define V0_SPINS  20000000UL   /* >> one 10 ms quantum of TCG guest time */
#define V1_SPINS  200000UL

#define CANARY(i) ((unsigned long)0xD11E0000UL + (i))

#define VTIMER_INTID 27U
#define PTIMER_INTID 30U
#define PT_WFIS      10UL   /* 20 ms asleep: a spinning wait makes far more */
#define V_TICKS      30     /* wanted within two seconds: 1 ms period */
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
static volatile int v1_pended;         /* it is pending, not taken */
static volatile int g_periodic[2];     /* handler: arm it again, per vCPU */
static volatile int v0_go_hold;        /* vCPU1: let it fire, Group 1 off */
static volatile int v1_held;           /* 1: it pends; -1: it does not */
static volatile unsigned long v1_sleeps;   /* its WFIs since */
static volatile int v0_go_open;        /* vCPU1: Group 1 on */
static volatile int v1_early;          /* taken before that */
static volatile int v1_open;           /* on */
static volatile int v0_go_off;         /* vCPU1: once more, then CPU_OFF */
static volatile int v1_held_off;       /* as v1_held */
static volatile int v1_boots;
static volatile unsigned long pt_due;  /* vCPU0 waits for this CNTPCT; 0: no */
static volatile unsigned long v1_spun; /* vCPU1's last loop */

static unsigned long vct(void)
{
    unsigned long t;

    __asm__ volatile("isb\n\tmrs %0, CNTVCT_EL0" : "=r"(t));
    return t;
}

static unsigned long pct(void)
{
    unsigned long t;

    __asm__ volatile("isb\n\tmrs %0, CNTPCT_EL0" : "=r"(t));
    return t;
}

static unsigned long cntfrq(void)
{
    unsigned long f;

    __asm__ volatile("mrs %0, CNTFRQ_EL0" : "=r"(f));
    return f;
}

static void wait_ms(unsigned long ms)
{
    for (unsigned long t0 = vct(); vct() - t0 < ms * cntfrq() / 1000UL; )
        ;
}

static void arm_1ms(void)
{
    __asm__ volatile("msr CNTV_TVAL_EL0, %0" :: "r"(cntfrq() / 1000UL));
    __asm__ volatile("msr CNTV_CTL_EL0, %0\n\tisb" :: "r"(1UL));
}

/* *p reaches want, within two seconds: far above what a loaded host needs */
static int reaches(volatile int *p, int want)
{
    for (unsigned long t0 = vct(); *p < want && vct() - t0 < 2UL * cntfrq(); )
        __asm__ volatile("yield");
    return *p >= want;
}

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
        if (g_periodic[mpidr & 1UL] != 0)
            arm_1ms();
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

/* vCPU1: timer and list register clean, then its timer fires with Group 1
 * off, IRQs open. 1 if it pends then, -1 if not or if one was left over. */
static int v1_hold(void)
{
    volatile unsigned int *rd1 = (volatile unsigned int *)(0x080A0000UL + 0x20000UL + 0x10000UL);
    int left, pend = 0;

    g_periodic[1] = 0;
    __asm__ volatile("msr CNTV_CTL_EL0, xzr\n\tisb");
    svm_gic_el1_init();                 /* Group 1 on, PPI 27 enabled */
    __asm__ volatile("msr daifclr, #2\n\tisb");
    wait_ms(2UL);                       /* takes what was left over */
    __asm__ volatile("msr ICC_IGRPEN1_EL1, xzr\n\tisb");
    left = (int)((rd1[0x200U / 4U] >> VTIMER_INTID) & 1U);
    g_periodic[1] = 1;
    arm_1ms();
    for (unsigned long t0 = vct(); pend == 0 && vct() - t0 < cntfrq(); )
        pend = (int)((rd1[0x200U / 4U] >> VTIMER_INTID) & 1U);
    return pend != 0 && left == 0 ? 1 : -1;
}

/* Compute-bound by design: after the marker, vCPU0 still has to be preempted
 * a second time to get the pCPU back. `yield` is a HINT, not a trap. */
static void v1_main(void) __attribute__((used, noreturn));
static void v1_main(void)
{
    if (v1_boots++ != 0) {              /* the CPU_ON after its CPU_OFF */
        svm_gic_el1_init();
        g_periodic[1] = 1;
        __asm__ volatile("msr daifclr, #2\n\tisb");
        arm_1ms();
        for (;;) {
            unsigned long due = pt_due;

            v1_spun++;
            if (due != 0UL && pct() > due + cntfrq()) {
                svm_puts("PREEMPT: FAIL: vCPU0 sleeps on in WFI, its physical timer due a second ago\n");
                svm_done(1);
            }
        }
    }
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
    /* it waits in LR0 for the group: ISPENDR0 shows it */
    v1_pended = (rd1[0x200U / 4U] >> VTIMER_INTID) & 1U;
    v1_masked = 1;
    while (!v0_go_hold)
        __asm__ volatile("yield");
    int held = v1_hold(), at = g_t1;
    v1_held = held;
    while (!v0_go_open) {
        __asm__ volatile("wfi");
        v1_sleeps++;
    }
    v1_early = g_t1 != at;
    __asm__ volatile("msr ICC_IGRPEN1_EL1, %0\n\tisb" :: "r"(1UL));
    v1_open = 1;
    while (!v0_go_off)
        __asm__ volatile("yield");
    v1_held_off = v1_hold();
    at = g_t0;
    while (g_t0 == at)                  /* switched out and back holding it */
        __asm__ volatile("yield");
    (void)svm_hvc4(PSCI_CPU_OFF_32, 0UL, 0UL, 0UL);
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

/* vCPU0, IRQs open: vCPU1's timer held by its Group 1 on the shared pCPU */
static void held_neighbour(void)
{
    g_periodic[0] = 1;
    arm_1ms();

    v0_go_hold = 1;
    int held = reaches(&v1_held, 1);
    unsigned long sleeps = v1_sleeps;
    int ticks = reaches(&g_t0, g_t0 + V_TICKS);
    if (held && ticks && v1_sleeps != sleeps)
        svm_puts("PREEMPT: vCPU0's vtimer ticks while vCPU1 sleeps on one held by its Group 1\n");
    else
        svm_puts("PREEMPT: FAIL: vCPU0's vtimer stops beside one held by vCPU1's Group 1\n");

    v0_go_open = 1;
    int open = reaches(&v1_open, 1);
    ticks = reaches(&g_t1, g_t1 + V_TICKS);
    if (held && open && !v1_early && ticks)
        svm_puts("PREEMPT: vCPU1's vtimer ticks once its Group 1 is on\n");
    else
        svm_puts("PREEMPT: FAIL: vCPU1's vtimer stops: it fired before its Group 1 was on\n");

    v0_go_off = 1;
    held = reaches(&v1_held_off, 1);
    int off = 0;
    for (unsigned long t0 = vct(); !off && vct() - t0 < 2UL * cntfrq(); )
        off = svm_hvc4(PSCI_AFFINITY_INFO_64, 1UL, 0UL, 0UL) == 1UL;
    ticks = reaches(&g_t0, g_t0 + V_TICKS);
    if (held && off && ticks)
        svm_puts("PREEMPT: vCPU0's vtimer ticks after vCPU1 went OFF with one held\n");
    else
        svm_puts("PREEMPT: FAIL: vCPU0's vtimer stops after vCPU1 went OFF with one held\n");

    int on = svm_hvc4(PSCI_CPU_ON_64, 1UL, (unsigned long)preempt_secondary_entry, 0UL) == 0UL;
    ticks = reaches(&g_t1, g_t1 + V_TICKS);
    if (off && on && ticks && v1_boots == 2)
        svm_puts("PREEMPT: vCPU1's vtimer ticks after the CPU_ON\n");
    else
        svm_puts("PREEMPT: FAIL: vCPU1 has no vtimer after the CPU_ON\n");
}

/* vCPU0: WFI until its physical timer is due, vCPU1 spinning beside it */
static void ptimer_wfi(void)
{
    volatile unsigned int *rd0 = (volatile unsigned int *)(0x080A0000UL + 0x10000UL);
    unsigned long wfis = 0, ctl, now;

    g_periodic[0] = 0;
    __asm__ volatile("msr CNTV_CTL_EL0, xzr\n\tisb");
    wait_ms(2UL);                       /* takes what was left over */
    __asm__ volatile("msr daifset, #2\n\tisb");
    rd0[0x80U / 4U] |= 1U << PTIMER_INTID;            /* IGROUPR0 */
    rd0[0x100U / 4U] = 1U << PTIMER_INTID;            /* ISENABLER0 */

    unsigned long spun = v1_spun, due = pct() + cntfrq() / 50UL;    /* 20 ms */
    __asm__ volatile("msr CNTP_CVAL_EL0, %0\n\tmsr CNTP_CTL_EL0, %1\n\tisb"
                     :: "r"(due), "r"(1UL));
    pt_due = due;
    do {
        __asm__ volatile("wfi\n\tisb\n\tmrs %0, CNTP_CTL_EL0" : "=r"(ctl));
        wfis++;
    } while ((ctl & 4UL) == 0UL);
    now = pct();
    pt_due = 0;
    __asm__ volatile("msr CNTP_CTL_EL0, xzr\n\tisb");
    if (now >= due && wfis <= PT_WFIS && v1_spun != spun)
        svm_puts("PREEMPT: vCPU0's physical timer ends its WFI beside a busy vCPU1\n");
    else
        svm_puts("PREEMPT: FAIL: vCPU0's WFI for its physical timer did not sleep until it\n");
}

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
    if (v1_masked && v1_pended && g_t0 == before + 1)
        svm_puts("PREEMPT: a vtimer vCPU1 took with its interface off leaves vCPU0's working\n");
    held_neighbour();
    ptimer_wfi();
    svm_done(0);
}
