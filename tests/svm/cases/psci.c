/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * SVM case "psci" (m11-pre-b): the completed PSCI/SMCCC interface surface,
 * asserted from the guest over the hvc conduit.
 *
 * Flow: the smc conduit, SMCCC probe (version + ARCH_FEATURES), then the new PSCI functions'
 * return codes (AFFINITY_INFO both paths, MIGRATE_INFO_TYPE, FEATURES).
 * CPU_SUSPEND(standby) is exercised with the virtual timer pre-armed: the
 * call sleeps at EL2, the timer PPI (INTID 27) wakes it through the existing
 * HW-forward path, and the guest IRQ handler disarms/EOIs it (vtimer case
 * skeleton). CPU_SUSPEND(power_down) then asserts the retention contract:
 * the caller's local state survives the call.
 *
 * Run: SVM_BIN=build/svm/svm-psci.bin make run   (HV_GUEST=svm build)
 */
#include "../svm_lib.h"

/* Keep in sync with arch/psci.h (test guest has no access to hv headers). */
#define PSCI_CPU_SUSPEND_32     0x84000001UL
#define PSCI_CPU_OFF            0x84000002UL
#define PSCI_AFFINITY_INFO_32   0x84000004UL
#define PSCI_AFFINITY_INFO_64   0xC4000004UL
#define PSCI_MIGRATE_INFO_TYPE  0x84000006UL
#define PSCI_FEATURES           0x8400000AUL
#define PSCI_CPU_ON_32          0x84000003UL
#define PSCI_CPU_ON_64          0xC4000003UL
#define PSCI_SYSTEM_RESET2_32   0x84000012UL
#define PSCI_SYSTEM_RESET2_64   0xC4000012UL
#define PSCI_STATE_TYPE_POWERDOWN (1UL << 30)
#define PSCI_RET_ALREADY_ON     (~3UL)   /* -4 */
#define PSCI_AFF_LEVEL_OFF      1UL

#define SMCCC_VERSION_FN        0x80000000UL
#define SMCCC_ARCH_FEATURES_FN  0x80000001UL

/* one ID of each class the smc route must not answer locally. */
#define SIP_FN                  0x82000000UL
#define OEM_FN                  0x83000000UL
#define TOS_FAST_FN             0xB2000000UL
#define TOS_YIELD_FN            0x32000002UL   /* OP-TEE CALL_WITH_REGD_ARG: refused */
#define NOT_SUPPORTED           (~0UL)

#define VTIMER_INTID    27U
#define OFF_SPI         41U   /* left in vCPU1's LR when it goes off */
#define SELF_SPI        42U   /* the same, but still routed to vCPU1 */
#define EN_SPI          43U   /* pended disabled at blocked vCPU1, then enabled */
#define CLR_SPI         44U   /* listed at running vCPU1, unpended by vCPU0 */
#define ACT_SPI         46U   /* acked by running vCPU1, deactivated by vCPU0 */
#define SYNC_SPI        47U   /* deactivated by running vCPU1 with no exit after */
#define SLEEP_SGI       8U    /* vCPU0 to itself, masked, before a CPU_SUSPEND */
#define SYNC_SGI        11U   /* the same, an SGI vCPU1 sends itself */
#define GICD            0x08000000UL
#define RET_INVALID_PARAMETERS  (~1UL)   /* -2 */

static volatile int g_fired;
static volatile int g_off_spi;
static volatile int g_self_spi;
static volatile int g_sleep_sgi;   /* SLEEP_SGI taken */
static volatile int g_stray_sgi;   /* SGI 6: sent only at a foreign affinity */
static volatile unsigned long g_off_cpu, g_self_cpu;   /* Aff0 that took it */
static volatile unsigned long sec_flag;   /* handshake, see psci_secondary_main */
static volatile unsigned long g_t1_ack;   /* vCPU1's hand-acked vtimer INTID */
static volatile int g_t1_timer;           /* vtimer interrupts vCPU1 took */
static volatile int g_clr_taken;          /* CLR_SPI taken by vCPU1 */
static volatile int g_act_res;            /* ACT_SPI: 1 acked, 2 then inactive */
static volatile int g_clr_listed;
static volatile int g_sync_ok;             /* SYNC_SPI and SYNC_SGI both acked */         /* CLR_SPI seen in vCPU1's list */

void svm_irq_handler(void)
{
    unsigned long iar, intid;

    __asm__ volatile("mrs %0, ICC_IAR1_EL1" : "=r"(iar));
    intid = iar & 0xFFFFFFUL;

    if (intid == OFF_SPI || intid == SELF_SPI) {
        unsigned long mpidr;

        __asm__ volatile("mrs %0, mpidr_el1" : "=r"(mpidr));
        if (intid == OFF_SPI) {
            g_off_cpu = mpidr & 0xFFUL;
            g_off_spi++;
        } else {
            g_self_cpu = mpidr & 0xFFUL;
            g_self_spi++;
        }
    }

    if (intid == SLEEP_SGI)
        g_sleep_sgi++;

    if (intid == 6U)
        g_stray_sgi++;

    if (intid == 5U) {                 /* B2 T5 wake SGI */
        svm_puts("SVM: vCPU1 took the SGI\n");
        sec_flag = 4;
    }

    if (intid == 7U)                   /* pended through vCPU1's GICR frame */
        sec_flag = 12;

    if (intid == EN_SPI)               /* enabled by vCPU0 while we blocked */
        sec_flag = 15;

    if (intid == CLR_SPI)
        g_clr_taken++;

    if (intid == VTIMER_INTID) {
        unsigned long mpidr;

        __asm__ volatile("mrs %0, mpidr_el1" : "=r"(mpidr));
        if ((mpidr & 0xFFUL) == 1UL)
            g_t1_timer++;
        __asm__ volatile("msr CNTV_CTL_EL0, %0" :: "r"(0UL));
        __asm__ volatile("isb");
        if ((mpidr & 0xFFUL) != 1UL)
            svm_puts("SVM: timer woke the suspended CPU\n");
    }

    __asm__ volatile("msr ICC_EOIR1_EL1, %0" :: "r"(iar));
    __asm__ volatile("msr ICC_DIR_EL1, %0"   :: "r"(iar));
    __asm__ volatile("isb");
    g_fired = 1;
}

static void check(int cond, const char *what)
{
    svm_puts(cond ? what : "SVM: CHECK FAILED\n");
}

/* ---- vCPU-granularity assertions (M11 slice A) ------------------------- */

/* Referenced only from the asm entry stub below — keep the symbols. */
static unsigned char psci_sec_stack[0x4000]
    __attribute__((aligned(16), used));
static void psci_secondary_main(void) __attribute__((used));
/* Flag protocol (B2 T5): 1 alive; 2 go-block (vCPU0 → vCPU1);
 * 3 blocking-imminent (vCPU1 → vCPU0, right before the blocking wfi);
 * 4 SGI taken (handler → vCPU0); 10 go-block again (vCPU0 → vCPU1);
 * 11 blocking again; 12 SGI 7 taken; 13 go-block a third time; 14 blocking;
 * 15 SPI 43 taken; 16 SPI 44 pended for us; 17 it is listed here; 18 vCPU0
 * unpended it; 19 not taken after unmask; 20 SPI 46 pended; 21 acked here;
 * 22 vCPU0 deactivated it; 23 it reads inactive here; 5 go-off; 6 off done;
 * 9 re-on done; 24 go off armed; 25 armed, CPU_OFF imminent; 26 the armed
 * re-ON checked; 32 PPI 27 disabled from vCPU0; 33 our timer expired since;
 * 34 the timer never expired. */
static void psci_secondary_main(void)
{
    svm_puts("SVM: vCPU1 alive\n");
    sec_flag = 1;
    while (sec_flag != 2)
        ;
    /* Enable our vGIC interface + unmask IRQs BEFORE blocking: the SGI
     * wake arrives as a virtual interrupt — a masked PSTATE.I would leave
     * it pending forever and the handshake stalls (first-cut bug). */
    svm_gic_el1_init();
    __asm__ volatile("msr daifclr, #2");
    svm_puts("SVM: vCPU1 blocking\n");
    sec_flag = 3;
    /* BLOCK: alone on pCPU1, nothing pending. CPU_SUSPEND, since a wfi
     * alone on its pCPU is not trapped. */
    (void)svm_hvc4(PSCI_CPU_SUSPEND_32, 0UL, 0UL, 0UL);
    /* Resumed by the SGI wake path; the handler printed and set 4. Block
     * once more: this time vCPU0 pends SGI 7 by writing our GICR frame. */
    while (sec_flag != 10)
        ;
    sec_flag = 11;
    (void)svm_hvc4(PSCI_CPU_SUSPEND_32, 0UL, 0UL, 0UL);
    /* And a third time: vCPU0 pends SPI 43 to us disabled, then enables it.
     * Pending it wakes us already, and while it waits disabled every further
     * call returns at once (spurious returns, as PSCI allows): suspend again
     * until it is taken. The enable finds us awake or between two calls. */
    while (sec_flag != 13)
        ;
    sec_flag = 14;
    do {
        __asm__ volatile("msr daifset, #2\n\tisb");
        if (sec_flag == 14)
            (void)svm_hvc4(PSCI_CPU_SUSPEND_32, 0UL, 0UL, 0UL);
        __asm__ volatile("msr daifclr, #2\n\tisb");
    } while (sec_flag == 14);
    /* Running, IRQs masked, nothing trapping: SPI 44 sits in this pCPU's
     * live list registers when vCPU0 unpends it, SPI 46 Active there when
     * vCPU0 deactivates it. Each must take effect here all the same. */
    volatile unsigned int *gd = (volatile unsigned int *)GICD;
    unsigned int abit = 1U << (ACT_SPI - 32U);
    unsigned long frq, t0, now;
    __asm__ volatile("mrs %0, CNTFRQ_EL0" : "=r"(frq));
    __asm__ volatile("msr daifset, #2\n\tisb");
    while (sec_flag != 16)
        ;
    /* Listed: ICC_HPPIR1_EL1 reads the list registers only (no trap). The
     * GICD polls below trap: they are bounded by time, not count. 250 ms
     * wherever vCPU1 waits: it must give up before vCPU0's wait_flag does. */
    unsigned long hppir = 1023UL;
    __asm__ volatile("isb\n\tmrs %0, CNTVCT_EL0" : "=r"(t0));
    do {
        __asm__ volatile("mrs %0, ICC_HPPIR1_EL1" : "=r"(hppir));
        __asm__ volatile("isb\n\tmrs %0, CNTVCT_EL0" : "=r"(now));
    } while ((hppir & 0xFFFFFFUL) != CLR_SPI && now - t0 < frq / 4UL);
    g_clr_listed = (hppir & 0xFFFFFFUL) == CLR_SPI;
    sec_flag = 17;
    while (sec_flag != 18)
        ;                             /* no exit here: still our live list */
    __asm__ volatile("isb\n\tmrs %0, CNTVCT_EL0" : "=r"(t0));
    do                                /* 1 ms masked: room for vCPU0's kick */
        __asm__ volatile("isb\n\tmrs %0, CNTVCT_EL0" : "=r"(now));
    while (now - t0 < frq / 1000UL);
    __asm__ volatile("msr daifclr, #2\n\tisb");
    for (volatile unsigned long i = 0; i < 2000000UL; i++)
        ;                             /* room for a wrong delivery */
    __asm__ volatile("msr daifset, #2\n\tisb");
    sec_flag = 19;
    while (sec_flag != 20)
        ;
    unsigned long aiar = 1023UL;
    for (unsigned long s = 200000000UL; (aiar & 0xFFFFFFUL) != ACT_SPI && --s; )
        __asm__ volatile("mrs %0, ICC_IAR1_EL1" : "=r"(aiar));
    g_act_res = (gd[0x304U / 4U] & abit) != 0U ? 1 : 0;
    sec_flag = 21;
    while (sec_flag != 22)
        ;
    unsigned int act = abit;
    __asm__ volatile("isb\n\tmrs %0, CNTVCT_EL0" : "=r"(t0));
    do {
        act = gd[0x304U / 4U] & abit;  /* ISACTIVER1, our own live LRs */
        __asm__ volatile("isb\n\tmrs %0, CNTVCT_EL0" : "=r"(now));
    } while (act != 0U && now - t0 < frq / 4UL);
    __asm__ volatile("msr ICC_EOIR1_EL1, %0\n\tisb" :: "r"(aiar));
    __asm__ volatile("msr daifclr, #2\n\tisb");
    if (g_act_res == 1 && act == 0U)
        g_act_res = 2;
    sec_flag = 23;
    /* SYNC_SPI and SYNC_SGI acked by hand, their slots saved Active by a
     * flush (our own GICR_ICENABLER0 write), then deactivated by EOIR with
     * no exit, one at a time: vCPU0 polls our GICR_ISACTIVER0 after the
     * SGI, GICD_ISACTIVER after the SPI, while we spin, IRQs masked. */
    __asm__ volatile("msr daifset, #2\n\tisb");
    while (sec_flag != 27)
        ;
    {
        volatile unsigned int *rd1 = (volatile unsigned int *)(0x080A0000UL + 0x20000UL + 0x10000UL);
        unsigned long siar = 1023UL, giar = 1023UL;

        /* the SPI (priority 0xC0) first, then the SGI (0xA0) preempting it */
        for (unsigned long s = 200000000UL; (siar & 0xFFFFFFUL) != SYNC_SPI && --s; )
            __asm__ volatile("mrs %0, ICC_IAR1_EL1" : "=r"(siar));
        __asm__ volatile("msr ICC_SGI1R_EL1, %0\n\tisb" :: "r"(((unsigned long)SYNC_SGI << 24) | 0x2UL));
        for (unsigned long s = 200000000UL; (giar & 0xFFFFFFUL) != SYNC_SGI && --s; )
            __asm__ volatile("mrs %0, ICC_IAR1_EL1" : "=r"(giar));
        g_sync_ok = (siar & 0xFFFFFFUL) == SYNC_SPI && (giar & 0xFFFFFFUL) == SYNC_SGI;
        rd1[0x180U / 4U] = 1U << 9;             /* ICENABLER0: flushes, saving Active */
        rd1[0x100U / 4U] = 1U << 9;             /* back on: nothing pending, no flush */
        __asm__ volatile("msr ICC_EOIR1_EL1, %0\n\tisb" :: "r"(giar));
        sec_flag = 28;
        while (sec_flag != 29)
            ;                                   /* no exit of ours */
        __asm__ volatile("msr ICC_EOIR1_EL1, %0\n\tisb" :: "r"(siar));
        sec_flag = 30;
        while (sec_flag == 30)      /* not != 31: vCPU0 goes on to 5 at once */
            ;
    }
    __asm__ volatile("msr daifclr, #2\n\tisb");
    while (sec_flag != 5)
        ;
    __asm__ volatile("msr daifset, #2; isb");
    /* Take the vtimer by hand (IAR with IRQs masked), so LR0 is an Active
     * HW one, and pend it again through GICR_ISPENDR0: the pending goes to
     * the physical PPI. Then go OFF without deactivating it: the re-ON must
     * not inherit that pending as a stray timer interrupt. */
    volatile unsigned int *rd1 = (volatile unsigned int *)(0x080A0000UL + 0x20000UL + 0x10000UL);
    unsigned long freq, tctl, iar;
    rd1[0x100U / 4U] = 1U << VTIMER_INTID;                /* ISENABLER0 */
    __asm__ volatile("mrs %0, CNTFRQ_EL0" : "=r"(freq));
    __asm__ volatile("msr CNTV_TVAL_EL0, %0" :: "r"(freq / 1000UL));
    __asm__ volatile("msr CNTV_CTL_EL0, %0\n\tisb" :: "r"(1UL));
    do
        __asm__ volatile("isb\n\tmrs %0, CNTV_CTL_EL0" : "=r"(tctl));
    while ((tctl & 4UL) == 0UL);
    for (unsigned long spins = 200000000UL;
         (rd1[0x200U / 4U] & (1U << VTIMER_INTID)) == 0U && --spins; )
        ;                                                 /* listed in LR0 */
    __asm__ volatile("mrs %0, ICC_IAR1_EL1" : "=r"(iar));
    __asm__ volatile("msr CNTV_CTL_EL0, %0\n\tisb" :: "r"(0UL));
    rd1[0x200U / 4U] = 1U << VTIMER_INTID;                /* ISPENDR0 */
    g_t1_ack = iar & 0xFFFFFFUL;
    /* With IRQs masked, make OFF_SPI pending here (it sits in this vCPU's
     * list register), then route it to vCPU0 as Linux does before taking
     * a CPU down. CPU_OFF must hand it on; else the next CPU_ON wipes it. */
    unsigned int bit = 1U << (OFF_SPI - 32U);
    *(volatile unsigned long *)(GICD + 0x6000UL + 8UL * OFF_SPI) = 1UL;
    *(volatile unsigned int *)(GICD + 0x084UL) = bit;     /* IGROUPR1 */
    *(volatile unsigned int *)(GICD + 0x104UL) = bit;     /* ISENABLER1 */
    *(volatile unsigned int *)(GICD + 0x204UL) = bit;     /* ISPENDR1 */
    *(volatile unsigned long *)(GICD + 0x6000UL + 8UL * OFF_SPI) = 0UL;
    /* SELF_SPI stays routed here: CPU_OFF keeps it for the re-ON. */
    bit = 1U << (SELF_SPI - 32U);
    *(volatile unsigned long *)(GICD + 0x6000UL + 8UL * SELF_SPI) = 1UL;
    *(volatile unsigned int *)(GICD + 0x084UL) |= bit;    /* IGROUPR1 */
    *(volatile unsigned int *)(GICD + 0x104UL) = bit;     /* ISENABLER1 */
    *(volatile unsigned int *)(GICD + 0x204UL) = bit;     /* ISPENDR1 */
    svm_puts("SVM: vCPU1 CPU_OFF\n");
    sec_flag = 6;
    (void)svm_hvc(PSCI_CPU_OFF, 0);   /* stops this vCPU; no return to us */
    for (;;)
        ;                             /* not reached while vCPU is stopped */
}

/* Naked secondary entry per the arm64 boot protocol: the hypervisor authors
 * elr/x0/spsr only — SP is ours to set (vspi_entry.S precedent). */
extern char psci_secondary_entry[];   /* asm label below */
__asm__(
    ".global psci_secondary_entry\n"
    "psci_secondary_entry:\n"
    "   msr daifset, #0xf\n"
    "   ldr x0, =psci_sec_stack + 0x4000\n"
    "   mov sp, x0\n"
    "   b psci_secondary_main\n"
);

static volatile int reon_done;
static volatile unsigned long reon_ctx __attribute__((used));   /* x0 at re-ON entry */
static volatile int reon_round;           /* 1: the CPU_ON after an armed OFF */
static volatile int g_t1_stale;           /* vtimer taken at that re-ON, unarmed */

static unsigned long cntvct(void)
{
    unsigned long t;

    __asm__ volatile("isb\n\tmrs %0, CNTVCT_EL0" : "=r"(t));
    return t;
}

static unsigned long cntfrq(void)
{
    unsigned long f;

    __asm__ volatile("mrs %0, CNTFRQ_EL0" : "=r"(f));
    return f;
}

/* Second re-ON: the vtimer vCPU1 left armed at its CPU_OFF expired while
 * it was OFF. Nothing of it may arrive now, and a new deadline must still
 * fire: the physical PPI must not be left Active by the expiry. */
static void reon_armed_main(void) __attribute__((noreturn));
static void reon_armed_main(void)
{
    volatile unsigned int *rd1 = (volatile unsigned int *)(0x080A0000UL + 0x20000UL + 0x10000UL);
    unsigned long t0;

    svm_gic_el1_init();
    rd1[0x100U / 4U] = 1U << VTIMER_INTID;                /* ISENABLER0 */
    __asm__ volatile("msr daifclr, #2\n\tisb");
    for (t0 = cntvct(); cntvct() - t0 < cntfrq() / 500UL; )
        ;                                                 /* 2 ms: a stray? */
    g_t1_stale = g_t1_timer;
    __asm__ volatile("msr CNTV_TVAL_EL0, %0" :: "r"(cntfrq() / 1000UL));
    __asm__ volatile("msr CNTV_CTL_EL0, %0\n\tisb" :: "r"(1UL));
    for (t0 = cntvct(); g_t1_timer == g_t1_stale && cntvct() - t0 < cntfrq() / 4UL; )
        ;                                                 /* 1 ms, 250 ms bound */
    sec_flag = 26;
    while (sec_flag != 32)
        ;
    /* PPI 27 is disabled now, from vCPU0's side: the expiry must not arrive */
    unsigned long tctl = 0UL;

    __asm__ volatile("msr CNTV_TVAL_EL0, %0" :: "r"(cntfrq() / 1000UL));
    __asm__ volatile("msr CNTV_CTL_EL0, %0\n\tisb" :: "r"(1UL));
    for (unsigned long s = 200000000UL; (tctl & 5UL) != 5UL && --s; )
        __asm__ volatile("isb\n\tmrs %0, CNTV_CTL_EL0" : "=r"(tctl));
    for (volatile unsigned long i = 0; i < 2000000UL; i++)
        ;                                                 /* room for a wrong one */
    sec_flag = (tctl & 5UL) == 5UL ? 33 : 34;             /* enabled, ISTATUS */
    for (;;)
        __asm__ volatile("wfi");
}

static void reon_main(void) __attribute__((used));
static void reon_main(void)
{
    if (0) { reon_done = 1; }   /* silence unused if optimized away */
    if (reon_round == 1)
        reon_armed_main();
    /* OFF_SPI, routed here and made pending while this vCPU was OFF, has
     * waited for it: taken as soon as the interface is on. */
    svm_gic_el1_init();
    __asm__ volatile("msr daifclr, #2");
    for (unsigned long spins = 200000000UL; (g_off_spi != 2 || g_self_spi != 1) && --spins; )
        ;
    sec_flag = 9;                     /* SILENT: vCPU0 prints on observing
                                         the flag (interleave precedent) */
    while (sec_flag != 24)
        __asm__ volatile("yield");
    /* go OFF with the vtimer armed and unmasked, 5 ms out: it expires
     * while this vCPU is OFF and its pCPU idles. */
    __asm__ volatile("msr daifset, #2\n\tisb");
    __asm__ volatile("msr CNTV_TVAL_EL0, %0" :: "r"(cntfrq() / 200UL));
    __asm__ volatile("msr CNTV_CTL_EL0, %0\n\tisb" :: "r"(1UL));
    sec_flag = 25;
    (void)svm_hvc(PSCI_CPU_OFF, 0);
    for (;;)
        ;
}

extern char reon_entry[];      /* asm label below */
__asm__(
    ".global reon_entry\n"
    "reon_entry:\n"
    "   msr daifset, #0xf\n"
    "   ldr x1, =reon_ctx\n"
    "   str x0, [x1]\n"
    "   ldr x0, =psci_sec_stack + 0x2000\n"   /* reuse lower half of the stack */
    "   mov sp, x0\n"
    "   b reon_main\n"
);

static int wait_flag(unsigned long v, unsigned long spins)
{
    while (spins--) {
        if (sec_flag == v)
            return 1;
    }
    return 0;
}

void SVM_ENTRY _start(void)
{
    unsigned long r, freq;

    /* smc reaches the same PSCI / SMCCC handler as hvc. SiP and
     * OEM are denied ("[hv] ... denied" in the expect file). VM0 is the
     * Service VM, so its Trusted OS calls pass smc_route to the OP-TEE
     * filter (the tee case): GET_OS_UUID is forwarded to QEMU's PSCI
     * model, CALL_WITH_ARG refused at EL2 -- NOT_SUPPORTED both ways, and
     * neither is "denied" by the route (the forbid file). */
    r = svm_smc(PSCI_VERSION, 0);
    check(r != NOT_SUPPORTED && r == svm_hvc(PSCI_VERSION, 0),
          "SVM: smc PSCI_VERSION == hvc\n");
    check(svm_smc(SMCCC_VERSION_FN, 0) == 0x10001UL,
          "SVM: smc SMCCC version 1.1\n");
    check(svm_smc(PSCI_FEATURES, PSCI_CPU_SUSPEND_32) == 0,
          "SVM: smc FEATURES(CPU_SUSPEND) == 0\n");
    check(svm_smc(SIP_FN, 0) == NOT_SUPPORTED &&
          svm_smc(OEM_FN, 0) == NOT_SUPPORTED &&
          svm_smc(TOS_FAST_FN, 0) == NOT_SUPPORTED &&
          svm_smc(TOS_YIELD_FN, 0) == NOT_SUPPORTED,
          "SVM: smc SiP/OEM/Trusted OS == NOT_SUPPORTED\n");

    check(svm_hvc(SMCCC_VERSION_FN, 0) == 0x10001UL,
          "SVM: SMCCC version 1.1\n");
    check(svm_hvc(SMCCC_ARCH_FEATURES_FN, SMCCC_ARCH_FEATURES_FN) == 0,
          "SVM: SMCCC ARCH_FEATURES(self) == 0\n");
    check(svm_hvc(PSCI_FEATURES, PSCI_CPU_SUSPEND_32) == 0,
          "SVM: FEATURES(CPU_SUSPEND) == 0\n");
    check(svm_hvc(PSCI_FEATURES, PSCI_CPU_ON_32) == 0 &&
          svm_hvc(PSCI_FEATURES, PSCI_CPU_ON_64) == 0,
          "SVM: FEATURES(CPU_ON) == 0\n");
    /* reserved and vendor reset types are refused, the VM keeps running */
    check(svm_hvc(PSCI_SYSTEM_RESET2_64, 1UL) == RET_INVALID_PARAMETERS &&
          svm_hvc(PSCI_SYSTEM_RESET2_32, 0x80000000UL) == RET_INVALID_PARAMETERS,
          "SVM: SYSTEM_RESET2(reserved, vendor) == -2\n");
    check(svm_hvc4(PSCI_AFFINITY_INFO_32, 0UL, 0UL, 0UL) == 0,
          "SVM: AFFINITY_INFO(aff0=0, lvl0) == ON\n");
    check(svm_hvc4(PSCI_AFFINITY_INFO_32, 0x100UL, 0UL, 0UL)
              == RET_INVALID_PARAMETERS,
          "SVM: AFFINITY_INFO(aff1!=0) == -2\n");
    /* SMC32: only W1, W2 are the arguments, whatever the upper halves hold */
    check(svm_hvc4(PSCI_AFFINITY_INFO_32, 0xFFFFFFFF00000000UL, 0xFFFFFFFF00000000UL, 0UL) == 0,
          "SVM: AFFINITY_INFO_32 ignores the upper halves\n");
    /* SMC64 keeps them: Aff1+ set is no vCPU */
    check(svm_hvc4(PSCI_AFFINITY_INFO_64, 0xFFFFFFFF00000000UL, 0UL, 0UL) == RET_INVALID_PARAMETERS,
          "SVM: AFFINITY_INFO_64 keeps the upper halves\n");
    check(svm_hvc(PSCI_MIGRATE_INFO_TYPE, 0) == 2,
          "SVM: MIGRATE_INFO_TYPE == 2 (no TOS, MP)\n");

    /* CPU_SUSPEND(standby) with the timer armed: the call must sleep and be
     * woken by the timer PPI through the HW-forward path. */
    svm_gic_el1_init();
    __asm__ volatile("mrs %0, CNTFRQ_EL0" : "=r"(freq));
    __asm__ volatile("msr CNTV_TVAL_EL0, %0" :: "r"(freq / 100UL));
    __asm__ volatile("msr CNTV_CTL_EL0, %0"  :: "r"(1UL));
    __asm__ volatile("isb");
    __asm__ volatile("msr daifclr, #2");

    r = svm_hvc4(PSCI_CPU_SUSPEND_32, 0UL, 0UL, 0UL);   /* standby */
    check(r == 0 && g_fired, "SVM: CPU_SUSPEND(standby) slept and woke\n");

    /* CPU_SUSPEND(power_down): retention contract -- caller context survives
     * (entry/context ignored, KVM precedent; spec'd for the M11 rework).
     * Re-arm the timer: the call sleeps until a wake event like standby. */
    volatile unsigned long canary = 0xC0FFEEUL;
    __asm__ volatile("msr CNTV_TVAL_EL0, %0" :: "r"(freq / 100UL));
    __asm__ volatile("msr CNTV_CTL_EL0, %0"  :: "r"(1UL));
    __asm__ volatile("isb");
    r = svm_hvc4(PSCI_CPU_SUSPEND_32, PSCI_STATE_TYPE_POWERDOWN, 0UL, 0UL);
    check(r == 0 && canary == 0xC0FFEEUL,
          "SVM: CPU_SUSPEND(powerdown) returned, context intact\n");

    /* CPU_SUSPEND with an SGI already listed and IRQs masked: a pending
     * interrupt ends the suspend, taken or not. The timer, 2 s out, would
     * end it too, so the time tells which did (limit 1 s: a stalled host
     * must not fail it); ICC_HPPIR1_EL1 shows that the SGI is listed, not
     * taken, before the call. */
    {
        unsigned long hppir, t0, took;

        __asm__ volatile("msr daifset, #2\n\tisb");
        __asm__ volatile("msr CNTV_TVAL_EL0, %0" :: "r"(freq * 2UL));
        __asm__ volatile("msr CNTV_CTL_EL0, %0\n\tisb" :: "r"(1UL));
        __asm__ volatile("msr ICC_SGI1R_EL1, %0\n\tisb" :: "r"(((unsigned long)SLEEP_SGI << 24) | 0x1UL));
        __asm__ volatile("mrs %0, ICC_HPPIR1_EL1" : "=r"(hppir));
        t0 = cntvct();
        r = svm_hvc4(PSCI_CPU_SUSPEND_32, 0UL, 0UL, 0UL);
        took = cntvct() - t0;
        __asm__ volatile("msr CNTV_CTL_EL0, %0\n\tisb" :: "r"(0UL));
        check((hppir & 0xFFFFFFUL) == SLEEP_SGI && g_sleep_sgi == 0,
              "SVM: an SGI is listed, masked, before the CPU_SUSPEND\n");
        svm_puts(r == 0 && took < freq
                     ? "SVM: CPU_SUSPEND with an SGI listed returned at once\n"
                     : "SVM: CHECK FAILED: CPU_SUSPEND slept on a listed SGI until its timer\n");
        __asm__ volatile("msr daifclr, #2\n\tisb");
        for (t0 = cntvct(); g_sleep_sgi == 0 && cntvct() - t0 < freq / 20UL; )
            ;
        check(g_sleep_sgi == 1, "SVM: the listed SGI was taken once unmasked\n");
    }

    /* CPU_ON brings up vCPU1 (affinity Aff0=1) via the slice-A kick path. */
    r = svm_hvc4(PSCI_CPU_ON_64, 1UL,
                 (unsigned long)psci_secondary_entry, 0xCAFEUL);
    /* Join FIRST, then print our lines: vCPU1's "alive" print races this
     * pCPU's printk on the shared physical UART and can interleave both
     * lines character-wise (observed flake, Day 4); after the flag join
     * vCPU1 sits quietly in its spin until released. */
    check(wait_flag(1, 200000000UL), "SVM: vCPU1 alive\n");
    check(r == 0, "SVM: CPU_ON(vCPU1) == SUCCESS\n");

    /* vCPU1 is authorized/running: a second CPU_ON must report ALREADY_ON
     * (percpu[].online is always true now — the check is vCPU state). */
    r = svm_hvc4(PSCI_CPU_ON_64, 1UL,
                 (unsigned long)psci_secondary_entry, 0UL);
    check(r == PSCI_RET_ALREADY_ON,
          "SVM: CPU_ON(vCPU1) again == ALREADY_ON\n");

    /* SGI-wakes-BLOCKED segment (M11 B2 T5, story 19): release vCPU1 to
     * BLOCK alone on pCPU1 (queue empty, nothing pending), then publish a
     * vSGI via ICC_SGI1R (target Aff0=1, INTID 5) — the hypervisor routes
     * it into the blocked vCPU's LR and kicks; vCPU1 wakes, resumes and
     * takes the SGI in ITS context. End-to-end: block-site save (R1) +
     * resume path + publisher routing. */
    sec_flag = 2;
    check(wait_flag(3, 200000000UL), "SVM: vCPU1 blocking\n");
    {
        /* let pCPU1 actually reach its blocked idle */
        for (volatile unsigned long i2 = 0; i2 < 50000000UL; i2++)
            ;
        /* the same list at Aff1=1 and at range 1 names no vCPU of ours:
         * SGI 6, which nothing else sends, so even a late delivery shows */
        __asm__ volatile("msr ICC_SGI1R_EL1, %0" :: "r"((6UL << 24) | (1UL << 16) | 0x0002UL));
        __asm__ volatile("msr ICC_SGI1R_EL1, %0" :: "r"((6UL << 24) | (1UL << 44) | 0x0002UL));
        __asm__ volatile("isb");
        for (volatile unsigned long i4 = 0; i4 < 50000000UL; i4++)
            ;
        check(sec_flag == 3UL && g_stray_sgi == 0,
              "SVM: SGI at another affinity left vCPU1 blocked\n");
        __asm__ volatile(
            "msr ICC_SGI1R_EL1, %0"
            :: "r"((5UL << 24) | 0x0002UL));   /* INTID 5, target Aff0 bit 1 */
        __asm__ volatile("isb");
    }
    check(wait_flag(4, 200000000UL), "SVM: SGI woke blocked vCPU1\n");

    /* The same wake from vCPU0 writing vCPU1's GICR_ISPENDR0: the SGI is
     * queued on vCPU1, vCPU1 woken, and listed at its resume. */
    sec_flag = 10;
    check(wait_flag(11, 200000000UL), "SVM: vCPU1 blocking again\n");
    for (volatile unsigned long i5 = 0; i5 < 50000000UL; i5++)
        ;                             /* let pCPU1 reach its blocked idle */
    *(volatile unsigned int *)(0x080A0000UL + 0x20000UL + 0x10000UL + 0x200UL) = 1U << 7;
    check(wait_flag(12, 200000000UL),
          "SVM: GICR_ISPENDR0 on vCPU1's frame woke it blocked\n");

    /* An SPI routed to blocked vCPU1, pending but disabled, must not be
     * taken; the GICD_ISENABLER write must deliver it to vCPU1, which it
     * keeps awake: the refill reaches every vCPU. */
    {
        unsigned int bit = 1U << (EN_SPI - 32U);

        *(volatile unsigned long *)(GICD + 0x6000UL + 8UL * EN_SPI) = 1UL;
        *(volatile unsigned int *)(GICD + 0x084UL) |= bit;    /* IGROUPR1 */
        *(volatile unsigned int *)(GICD + 0x184UL) = bit;     /* ICENABLER1 */
        sec_flag = 13;
        check(wait_flag(14, 200000000UL), "SVM: vCPU1 blocking a third time\n");
        for (volatile unsigned long i6 = 0; i6 < 50000000UL; i6++)
            ;                         /* let pCPU1 reach its blocked idle */
        *(volatile unsigned int *)(GICD + 0x204UL) = bit;     /* ISPENDR1 */
        for (volatile unsigned long i7 = 0; i7 < 20000000UL; i7++)
            ;                         /* vCPU1 wakes and suspends again */
        check(sec_flag == 14UL,
              "SVM: a disabled SPI pending for vCPU1 was not taken\n");
        *(volatile unsigned int *)(GICD + 0x104UL) = bit;     /* ISENABLER1 */
        check(wait_flag(15, 200000000UL),
              "SVM: GICD_ISENABLER woke blocked vCPU1 with its SPI\n");
    }

    /* Clears of state listed at a vCPU running on another pCPU. */
    {
        unsigned int cbit = 1U << (CLR_SPI - 32U), abit = 1U << (ACT_SPI - 32U);

        *(volatile unsigned long *)(GICD + 0x6000UL + 8UL * CLR_SPI) = 1UL;
        *(volatile unsigned long *)(GICD + 0x6000UL + 8UL * ACT_SPI) = 1UL;
        *(volatile unsigned int *)(GICD + 0x084UL) |= cbit | abit; /* IGROUPR1 */
        *(volatile unsigned int *)(GICD + 0x104UL) = cbit | abit;  /* ISENABLER1 */
        *(volatile unsigned int *)(GICD + 0x204UL) = cbit;         /* ISPENDR1 */
        sec_flag = 16;
        (void)wait_flag(17, 200000000UL);
        *(volatile unsigned int *)(GICD + 0x284UL) = cbit;         /* ICPENDR1 */
        sec_flag = 18;
        check(wait_flag(19, 200000000UL) && g_clr_listed && g_clr_taken == 0,
              "SVM: GICD_ICPENDR clears an SPI listed at a running vCPU1\n");
        *(volatile unsigned int *)(GICD + 0x204UL) = abit;         /* ISPENDR1 */
        sec_flag = 20;
        (void)wait_flag(21, 200000000UL);
        *(volatile unsigned int *)(GICD + 0x384UL) = abit;         /* ICACTIVER1 */
        sec_flag = 22;
        check(wait_flag(23, 200000000UL) && g_act_res == 2,
              "SVM: GICD_ICACTIVER deactivates an SPI acked at a running vCPU1\n");

        /* vCPU1 deactivates SYNC_SPI and SYNC_SGI and does not exit again:
         * a poll of GICD_ISACTIVER (as Linux's synchronize_irq) and of its
         * GICR_ISACTIVER0 must see them end. */
        volatile unsigned int *rd1 = (volatile unsigned int *)(0x080A0000UL + 0x20000UL + 0x10000UL);
        unsigned int sbit = 1U << (SYNC_SPI - 32U), sact = sbit, gact = 1U << SYNC_SGI;
        unsigned long frq, t0, now;

        *(volatile unsigned long *)(GICD + 0x6000UL + 8UL * SYNC_SPI) = 1UL;
        *(volatile unsigned char *)(GICD + 0x400UL + SYNC_SPI) = 0xC0U;  /* IPRIORITYR: below the SGIs (0xA0) */
        *(volatile unsigned int *)(GICD + 0x084UL) |= sbit;        /* IGROUPR1 */
        *(volatile unsigned int *)(GICD + 0x104UL) = sbit;         /* ISENABLER1 */
        *(volatile unsigned int *)(GICD + 0x204UL) = sbit;         /* ISPENDR1 */
        sec_flag = 27;
        int sync_seen;

        __asm__ volatile("mrs %0, CNTFRQ_EL0" : "=r"(frq));
        sync_seen = wait_flag(28, 200000000UL);
        __asm__ volatile("isb\n\tmrs %0, CNTVCT_EL0" : "=r"(t0));
        do {
            gact = rd1[0x300U / 4U] & (1U << SYNC_SGI);                 /* ISACTIVER0 */
            __asm__ volatile("isb\n\tmrs %0, CNTVCT_EL0" : "=r"(now));
        } while (gact != 0U && now - t0 < frq);
        sec_flag = 29;
        sync_seen = wait_flag(30, 200000000UL) && sync_seen;
        __asm__ volatile("isb\n\tmrs %0, CNTVCT_EL0" : "=r"(t0));
        do {
            sact = *(volatile unsigned int *)(GICD + 0x304UL) & sbit;   /* ISACTIVER1 */
            __asm__ volatile("isb\n\tmrs %0, CNTVCT_EL0" : "=r"(now));
        } while (sact != 0U && now - t0 < frq);
        sec_flag = 31;
        check(sync_seen && g_sync_ok && sact == 0U && gact == 0U,
              "SVM: ISACTIVER sees an SPI and an SGI a running vCPU1 deactivated without an exit\n");
    }

    /* Release vCPU1: it CPU_OFFs ITSELF; vCPU0 must survive that. */
    sec_flag = 5;
    check(wait_flag(6, 200000000UL), "SVM: vCPU1 CPU_OFF\n");
    /* Bounded poll: vCPU1's OFF store racing our check is not otherwise
     * guaranteed (print_lock line-hold makes it reliable in practice; the
     * poll makes the gate airtight — gate-2 Minor 4). */
    unsigned long spins = 200000000UL;
    do {
        r = svm_hvc4(PSCI_AFFINITY_INFO_32, 1UL, 0UL, 0UL);
    } while (r != PSCI_AFF_LEVEL_OFF && --spins);
    check(r == PSCI_AFF_LEVEL_OFF,
          "SVM: AFFINITY_INFO(vCPU1) == OFF after CPU_OFF\n");
    svm_puts("SVM: vCPU0 alive after sibling CPU_OFF\n");
    __asm__ volatile("msr daifclr, #2");
    spins = 200000000UL;
    while (g_off_spi == 0 && --spins)
        ;
    for (volatile unsigned long i3 = 0; i3 < 20000000UL; i3++)
        ;                             /* room for a wrong second delivery */
    check(g_off_spi == 1 && g_off_cpu == 0, "SVM: SPI left in vCPU1's LR reached vCPU0\n");
    check(g_stray_sgi == 0, "SVM: no SGI at another affinity was ever taken\n");

    /* An SPI routed to the OFF vCPU1 and made pending waits for it. */
    *(volatile unsigned long *)(GICD + 0x6000UL + 8UL * OFF_SPI) = 1UL;
    *(volatile unsigned int *)(GICD + 0x204UL) = 1U << (OFF_SPI - 32U);

    /* Re-ON (M11 B2 T8): the OFF'd vCPU comes back — fresh boot (launched
     * false → vcpu_arch_load warm reset), exercising the self-repick
     * fork's !launched arm automatically (previously manual-gate-only). */
    /* by the SMC32 ID, with junk in the upper halves of target, entry and
     * context id: only W1..W3 count */
    r = svm_hvc4(PSCI_CPU_ON_32, 0xA5A5A5A500000001UL,
                 0x5A5A5A5A00000000UL | (unsigned long)reon_entry, 0x1234567800005EEDUL);
    /* Join first, print after (print interleave precedent earlier in this
     * case): vCPU1 sets 9 then parks silently in wfi. */
    check(wait_flag(9, 200000000UL), "SVM: vCPU1 re-on\n");
    check(r == 0, "SVM: CPU_ON(vCPU1) re-ON == SUCCESS\n");
    check(reon_ctx == 0x5EEDUL, "SVM: CPU_ON_32 ignored the upper halves\n");
    check(g_off_spi == 2 && g_off_cpu == 1,
          "SVM: SPI routed to OFF vCPU1 taken at its re-ON\n");
    check(g_self_spi == 1 && g_self_cpu == 1,
          "SVM: SPI kept in vCPU1's LR across CPU_OFF taken at its re-ON\n");
    for (volatile unsigned long i4 = 0; i4 < 20000000UL; i4++)
        ;                             /* room for a stray timer at vCPU1 */
    check(g_t1_ack == VTIMER_INTID && g_t1_timer == 0,
          "SVM: a vtimer pended while Active at CPU_OFF is not taken at the re-ON\n");

    /* vCPU1 goes OFF again with its vtimer armed; it expires while OFF. */
    sec_flag = 24;
    check(wait_flag(25, 200000000UL), "SVM: vCPU1 CPU_OFF with its vtimer armed\n");
    spins = 200000000UL;
    do {
        r = svm_hvc4(PSCI_AFFINITY_INFO_32, 1UL, 0UL, 0UL);
    } while (r != PSCI_AFF_LEVEL_OFF && --spins);
    /* the expiry lands in the OFF vCPU's LR0 (HW=1): its GICR_ISPENDR0
     * shows it. Wait for it (1 s bound), or the re-ON below proves
     * nothing about an expiry left Active. */
    volatile unsigned int *rd1x = (volatile unsigned int *)(0x080A0000UL + 0x20000UL + 0x10000UL);
    unsigned int expired = 0U;
    for (unsigned long t0 = cntvct(); expired == 0U && cntvct() - t0 < cntfrq(); )
        expired = (rd1x[0x200U / 4U] >> VTIMER_INTID) & 1U;
    check(r == PSCI_AFF_LEVEL_OFF && expired == 1U,
          "SVM: the armed vtimer expired while vCPU1 was OFF\n");
    reon_round = 1;
    r = svm_hvc4(PSCI_CPU_ON_64, 1UL, (unsigned long)reon_entry, 0UL);
    check(r == 0 && wait_flag(26, 200000000UL) && g_t1_stale == 0,
          "SVM: a vtimer that expired while vCPU1 was OFF is not taken at the re-ON\n");
    check(g_t1_timer == 1,
          "SVM: vCPU1's vtimer fires after a CPU_OFF that left it armed\n");
    /* PPI 27 disabled and enabled for the running vCPU1 through its frame:
     * its timer, expired in between, waits for the enable and comes once. */
    int taken = g_t1_timer, held;

    rd1x[0x180U / 4U] = 1U << VTIMER_INTID;               /* ICENABLER0 */
    sec_flag = 32;
    held = wait_flag(33, 1000000000UL) && g_t1_timer == taken;
    rd1x[0x100U / 4U] = 1U << VTIMER_INTID;               /* ISENABLER0 */
    for (spins = 200000000UL; g_t1_timer == taken && --spins; )
        ;
    for (volatile unsigned long i8 = 0; i8 < 2000000UL; i8++)
        ;                             /* room for a second one */
    check(held && g_t1_timer == taken + 1,
          "SVM: vCPU1's vtimer waits while vCPU0 has its PPI 27 disabled, and comes once enabled\n");
    /* (vCPU1 parks silently — its re-execution is proven by the flag.) */

    svm_done(0);
}
