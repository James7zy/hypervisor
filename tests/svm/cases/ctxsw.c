/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * SVM case "ctxsw" (M11 slice B1): cooperative round-robin on a SHARED pCPU.
 * The svm_ctxsw profile affines both vCPUs to pCPU0; the B1 scheduler plus
 * the WFI yield point rotate them. GPR-level correctness: vCPU0 stamps the
 * callee-saved bank, both vCPUs take turns printing a fixed marker per round
 * and yielding; after ROUNDS rounds vCPU0 verifies its stamps survived every
 * switch. Full EL1-sysreg clobber detection (SCTLR/TTBR/MAIR/VBAR stamps)
 * joins in slice B2 when vcpu_arch_put grows the bulk save/restore set.
 *
 * Case boundary (gate-1 R5): no vGIC use, no CNTV programming, DAIF stays
 * masked — this profile is publisher-free by construction.
 *
 * Runs on -cpu cortex-a76 (FEAT_RAS): with HCR_EL2.AMO set, the guest's
 * DISR_EL1 is VDISR_EL2, which EL2 must switch too.
 *
 * Run: make test-qemu-ctxsw   (in the `test` aggregate since B1)
 */
#include "../svm_lib.h"
#include "../svm_fp.h"

/* Keep in sync with arch/psci.h (test guest has no access to hv headers). */
#define PSCI_CPU_ON_64  0xC4000003UL

#define ROUNDS 8

static volatile unsigned long turn;      /* round counter shared by both */
/* ---- vtimer segment (M11 B2 T3, D4) ---------------------------------- */
/* R5 CNTV/vGIC bans LIFT for this segment (per the B2 plan): the
 * publisher-wins merge is pending (T5); interim safety = all publishers
 * local (single pCPU, no console input) and put's IMASK keeps PPI 27
 * firing only on the loaded owner. Two vCPUs arm DISTINCT deadlines on
 * one pCPU; each interrupt must land in its owner's context and each
 * owner's timer state must survive every switch. */
static volatile unsigned long fired_count;
static volatile unsigned long irq_roundtrips;

void svm_irq_handler(void)
{
    unsigned long iar, intid;

    __asm__ volatile("mrs %0, ICC_IAR1_EL1" : "=r"(iar));
    intid = iar & 0xFFFFFFUL;

    if (intid == 27U) {
        __asm__ volatile("msr CNTV_CTL_EL0, %0" :: "r"(0UL));  /* disarm MINE */
        __asm__ volatile("isb");
        fired_count++;
        /* Unlike xvm2's terminal stop IPI, this active IRQ must survive a
         * round-trip and then EOI. Clearing AP on every switch is wrong. */
        __asm__ volatile("wfi");
        unsigned long aff, blocked;
        __asm__ volatile("mrs %0, mpidr_el1" : "=r"(aff));
        __asm__ volatile("msr ICC_SGI1R_EL1, %0\n\tisb"
                         :: "r"((5UL << 24) | (1UL << (aff & 0xFFUL))));
        /* The same-priority SGI cannot be acknowledged until this timer
         * EOIs. Test delivery itself, not the running priority. */
        __asm__ volatile("mrs %0, ICC_IAR1_EL1" : "=r"(blocked));
        if ((blocked & 0xFFFFFFUL) == 1023UL)
            irq_roundtrips++;
        else
            __asm__ volatile("msr ICC_EOIR1_EL1, %0" :: "r"(blocked));
    }

    __asm__ volatile("msr ICC_EOIR1_EL1, %0" :: "r"(iar));
    __asm__ volatile("msr ICC_DIR_EL1, %0"   :: "r"(iar));
    __asm__ volatile("isb");
}

static void arm_my_timer(unsigned long divisor)
{
    unsigned long freq;
    __asm__ volatile("mrs %0, CNTFRQ_EL0" : "=r"(freq));
    __asm__ volatile("msr CNTV_TVAL_EL0, %0" :: "r"(freq / divisor));
    __asm__ volatile("msr CNTV_CTL_EL0, %0"  :: "r"(1UL));
    __asm__ volatile("isb");
    __asm__ volatile("msr daifclr, #2");
}

/* Rotate (print + wfi-yield) until `cond`; returns 0 on timeout. */
static int rotate_until(volatile int *cond, int vcpu1)
{
    for (int i = 0; i < 4000; i++) {
        if (*cond)
            return 1;
        svm_puts(vcpu1 ? "CTXSW: v1\n" : "CTXSW: r0\n");
        __asm__ volatile("wfi");
    }
    return *cond;
}


static void check(int cond, const char *what)
{
    svm_puts(cond ? what : "CTXSW: CHECK FAILED\n");
}

#define FP_SEED0 0xE2A0000000000000UL
#define FP_SEED1 0xF2A0000000000000UL
#define FPCR0    0x00400000UL          /* RMode = RP */
#define FPCR1    0x00C00000UL          /* RMode = RZ */
#define FPSR0    0x1UL                 /* IOC */
#define FPSR1    0x2UL                 /* DZC */

/* DISR_EL1 (VDISR_EL2 under AMO): A[31] and DFSC[5:0] = 0x11 (SError),
 * set only in vCPU1's, so a value that crosses the switch is seen. */
#define DISR0    0x11UL
#define DISR1    0x80000011UL

static volatile unsigned char vcpu1_stack[0x4000] __attribute__((aligned(16), used));

/* Callee-saved bank stamps: these live across the whole switch cycle only
 * if put/resume preserves the GPR frame — which the per-exception asm owns
 * (saved into vcpu->regs at every exit). Any rot here is a lost frame. */
#define STAMP(i) ((unsigned long)0xD00D0000UL + (i))

static volatile int t1_done;
static volatile int v1_final;

static void vcpu1_main(void) __attribute__((used));
static void vcpu1_main(void)
{
    for (;;) {
        if (turn >= ROUNDS) {
            /* GPR rounds over: stamp MY (different) EL1 values first — the
             * switch must return each vCPU its own. */
            __asm__ volatile(
                "msr tpidr_el1, %0\n\tmsr tpidrro_el0, %1\n\tmsr contextidr_el1, %2\n\t"
                "msr ttbr0_el1, %3\n\tmsr mair_el1, %4\n\tmsr cpacr_el1, %5"
                ::"r"(0xF1A00000UL + 0), "r"(0xF1A00000UL + 1), "r"(0xF1A00000UL + 2),
                  "r"(0xF1B00000UL), "r"(0xF1C00000UL), "r"(0xF1D00000UL));
            /* SP_EL0/TPIDR_EL0 (slice C T1b): inert under EL1h — full-value. */
            __asm__ volatile("msr sp_el0, %0\n\tmsr tpidr_el0, %1"
                             ::"r"(0xF1E00000UL), "r"(0xF1F00000UL));
            /* CSSELR_EL1: the L2 (Level 1, InD 0); vCPU0 selects L1 I. */
            __asm__ volatile("msr csselr_el1, %0" ::"r"(2UL));
            __asm__ volatile("msr S3_0_C12_C1_1, %0" ::"r"(DISR1));   /* DISR_EL1 */
            fp_stamp(FP_SEED1, FPCR1, FPSR1);   /* after CPACR: FPEN=01 */
            /* Timer phase: my deadline is the LONG one. */
            svm_gic_el1_init();
            arm_my_timer(20UL);            /* vCPU0 armed 1/50 */
            if (rotate_until(&t1_done, 1)) {
                unsigned long ctl;
                __asm__ volatile("mrs %0, CNTV_CTL_EL0" : "=r"(ctl));
                check(ctl == 0UL, "CTXSW: t1 timer is MY disarmed one\n");
                svm_puts("CTXSW: t1 timer fired\n");
            }
            {
                unsigned long a, b, c, d, e, f;
                __asm__ volatile(
                    "mrs %0, tpidr_el1\n\tmrs %1, tpidrro_el0\n\tmrs %2, contextidr_el1\n\t"
                    "mrs %3, ttbr0_el1\n\tmrs %4, mair_el1\n\tmrs %5, cpacr_el1"
                    : "=r"(a), "=r"(b), "=r"(c), "=r"(d), "=r"(e), "=r"(f));
                check(a == 0xF1A00000UL && b == 0xF1A00001UL && c == 0xF1A00002UL,
                      "CTXSW: v1 tpidr/ro/contextidr stamps intact\n");
                check(d == 0xF1B00000UL && e == 0xF1C00000UL && f == 0xF1D00000UL,
                      "CTXSW: v1 ttbr0/mair/cpacr stamps intact\n");
                __asm__ volatile("mrs %0, sp_el0\n\tmrs %1, tpidr_el0"
                                 : "=r"(a), "=r"(b));
                check(a == 0xF1E00000UL && b == 0xF1F00000UL,
                      "CTXSW: v1 sp_el0/tpidr_el0 stamps intact\n");
                __asm__ volatile("mrs %0, csselr_el1" : "=r"(a));
                check(a == 2UL, "CTXSW: v1 csselr stamp intact\n");
                __asm__ volatile("mrs %0, S3_0_C12_C1_1" : "=r"(a));
                check(a == DISR1, "CTXSW: v1 disr stamp intact\n");
                check(fp_check(FP_SEED1, FPCR1, FPSR1) == 0UL,
                      "CTXSW: v1 fp/simd stamps intact\n");
            }
            {
                unsigned long mid;
                __asm__ volatile("mrs %0, mpidr_el1" : "=r"(mid));
                check((mid & 0xFFUL) == 1UL, "CTXSW: v1 MPIDR Aff0 == 1\n");
            }
            v1_final = 1;
            for (;;)
                __asm__ volatile("wfi");   /* silent park: vCPU0 concludes */
        }
        svm_puts("CTXSW: v1\n");
        __asm__ volatile("wfi");           /* yield to vCPU0 */
    }
}

extern char ctxsw_secondary_entry[];      /* asm label below */
__asm__(
    ".global ctxsw_secondary_entry\n"
    "ctxsw_secondary_entry:\n"
    "   msr daifset, #0xf\n"
    "   ldr x0, =vcpu1_stack + 0x4000\n"
    "   mov sp, x0\n"
    "   b vcpu1_main\n"
);

void SVM_ENTRY _start(void)
{
    /* Stamp x19-x28 as register-asm locals: the compiler tracks them, so
     * it will NOT allocate its own values over them (plain clobber-only asm
     * writes are invisible to gcc, which happily reused x19-x23 for loop
     * variables in the outermost frame — the first cut of this case). Calls
     * preserve them per the ABI; the switch must return them untouched. */
    register unsigned long r19 asm("x19") = STAMP(0);
    register unsigned long r20 asm("x20") = STAMP(1);
    register unsigned long r21 asm("x21") = STAMP(2);
    register unsigned long r22 asm("x22") = STAMP(3);
    register unsigned long r23 asm("x23") = STAMP(4);
    register unsigned long r24 asm("x24") = STAMP(5);
    register unsigned long r25 asm("x25") = STAMP(6);
    register unsigned long r26 asm("x26") = STAMP(7);
    register unsigned long r27 asm("x27") = STAMP(8);
    register unsigned long r28 asm("x28") = STAMP(9);

    /* EL1 stamps (B2 T4): inert data registers get FULL-VALUE canaries;
     * MMU-off makes TTBR0/MAIR stampable; CPACR is inert without FP use.
     * VBAR is NOT stamped — MMIO prints are stage-2 faults (EL2 vectors),
     * but an EL1 exception under a stamped VBAR would vector into garbage
     * (gate-1 A2). */
    __asm__ volatile(
        "msr tpidr_el1, %0\n\tmsr tpidrro_el0, %1\n\tmsr contextidr_el1, %2\n\t"
        "msr ttbr0_el1, %3\n\tmsr mair_el1, %4\n\tmsr cpacr_el1, %5"
        ::"r"(0xE1A00000UL + 0), "r"(0xE1A00000UL + 1), "r"(0xE1A00000UL + 2),
          "r"(0xE1B00000UL), "r"(0xE1C00000UL), "r"(0xE1D00000UL));
    __asm__ volatile("msr sp_el0, %0\n\tmsr tpidr_el0, %1"
                     ::"r"(0xE1E00000UL), "r"(0xE1F00000UL));
    __asm__ volatile("msr csselr_el1, %0" ::"r"(1UL));   /* L1 I (InD 1) */
    __asm__ volatile("msr S3_0_C12_C1_1, %0" ::"r"(DISR0));       /* DISR_EL1 */
    fp_stamp(FP_SEED0, FPCR0, FPSR0);           /* after CPACR: FPEN=01 */
    svm_puts("CTXSW: stamps written (x19-x28)\n");

    unsigned long r = svm_hvc4(PSCI_CPU_ON_64, 1UL,
                               (unsigned long)ctxsw_secondary_entry, 0UL);
    check(r == 0, "CTXSW: CPU_ON(vCPU1) == SUCCESS\n");

    while (turn < ROUNDS) {
        /* Round-indexed markers: the expect file pins r0..r7, so a
         * scheduler that under-rotates fails the gate (tester N4). */
        static const char *const marks[ROUNDS] = {
            "CTXSW: r0\n", "CTXSW: r1\n", "CTXSW: r2\n", "CTXSW: r3\n",
            "CTXSW: r4\n", "CTXSW: r5\n", "CTXSW: r6\n", "CTXSW: r7\n",
        };
        svm_puts(marks[turn]);
        turn++;
        __asm__ volatile("wfi");          /* yield to vCPU1 */
    }

    /* Verify the stamps survived ROUNDS full switch cycles. */
    check(r19 == STAMP(0) && r20 == STAMP(1) && r21 == STAMP(2) &&
          r22 == STAMP(3) && r23 == STAMP(4),
          "CTXSW: x19-x23 stamps intact\n");
    check(r24 == STAMP(5) && r25 == STAMP(6) && r26 == STAMP(7) &&
          r27 == STAMP(8) && r28 == STAMP(9),
          "CTXSW: x24-x28 stamps intact\n");

    /* Timer phase (D4): I arm the SHORT deadline; vCPU1 arms the LONG one
     * when it sees the GPR rounds are done. Exactly two PPIs total; each
     * must land in its OWNER's context (its handler disarms its own view);
     * each owner's CTL must read its own disarm afterwards. My wait loop
     * keeps yielding (wfi three-way), so vCPU1 rotates meanwhile. */
    svm_gic_el1_init();
    arm_my_timer(50UL);
    while (fired_count < 1UL)
        __asm__ volatile("wfi");
    {
        unsigned long ctl;
        __asm__ volatile("mrs %0, CNTV_CTL_EL0" : "=r"(ctl));
        check(ctl == 0UL, "CTXSW: t0 timer is MY disarmed one\n");
        svm_puts("CTXSW: t0 timer fired\n");
    }
    while (fired_count < 2UL)
        __asm__ volatile("wfi");            /* vCPU1's long deadline */
    t1_done = 1;                            /* release vCPU1's waiter */
    while (!v1_final)
        __asm__ volatile("wfi");            /* rotate while vCPU1 checks */
    {
        unsigned long a, b, c, d, e, f;
        __asm__ volatile(
            "mrs %0, tpidr_el1\n\tmrs %1, tpidrro_el0\n\tmrs %2, contextidr_el1\n\t"
            "mrs %3, ttbr0_el1\n\tmrs %4, mair_el1\n\tmrs %5, cpacr_el1"
            : "=r"(a), "=r"(b), "=r"(c), "=r"(d), "=r"(e), "=r"(f));
        check(a == 0xE1A00000UL && b == 0xE1A00001UL && c == 0xE1A00002UL,
              "CTXSW: v0 tpidr/ro/contextidr stamps intact\n");
        check(d == 0xE1B00000UL && e == 0xE1C00000UL && f == 0xE1D00000UL,
              "CTXSW: v0 ttbr0/mair/cpacr stamps intact\n");
        __asm__ volatile("mrs %0, sp_el0\n\tmrs %1, tpidr_el0"
                         : "=r"(a), "=r"(b));
        check(a == 0xE1E00000UL && b == 0xE1F00000UL,
              "CTXSW: v0 sp_el0/tpidr_el0 stamps intact\n");
        __asm__ volatile("mrs %0, csselr_el1" : "=r"(a));
        check(a == 1UL, "CTXSW: v0 csselr stamp intact\n");
        __asm__ volatile("mrs %0, S3_0_C12_C1_1" : "=r"(a));
        check(a == DISR0, "CTXSW: v0 disr stamp intact\n");
        check(fp_check(FP_SEED0, FPCR0, FPSR0) == 0UL,
              "CTXSW: v0 fp/simd stamps intact\n");
    }
    {
        /* Identity (gate-2 Important-4): resume reprograms VMPIDR_EL2 —
         * each vCPU must read its OWN Aff0 through the trap forward. */
        unsigned long mid;
        __asm__ volatile("mrs %0, mpidr_el1" : "=r"(mid));
        check((mid & 0xFFUL) == 0UL, "CTXSW: v0 MPIDR Aff0 == 0\n");
    }
    svm_puts("CTXSW: both timers fired in their owners\n");
    check(irq_roundtrips == 2UL, "CTXSW: active IRQ priorities survived switch\n");

    svm_done(0);
}
