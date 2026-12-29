/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * SVM case "debug": each vCPU's own self-hosted debug -- breakpoints,
 * watchpoints, software step and the OS lock -- with both vCPUs of VM0 on
 * pCPU0 (profile svm_ctxsw), so every switch between them must hand the
 * debug registers over.
 *
 *   vCPU0: OS lock locked at reset; unlocks it; a breakpoint on target()
 *          fires; CPU_ONs vCPU1 and yields until it is done.
 *   vCPU1: fresh on pCPU0, debug exceptions unmasked before it touches a
 *          debug register: vCPU0's breakpoint must not be live (load writes
 *          its reset state); reads none of vCPU0's state; with its own
 *          debug enabled and no breakpoint, target() runs untrapped; its
 *          watchpoint on wvar fires.
 *   vCPU0: its breakpoint fires again after the switches; vCPU1's
 *          watchpoint does not; locking the OS lock holds the breakpoint
 *          back, unlocking lets it fire; linked to a context ID, it fires
 *          for that one only; one software step, and one over an instruction
 *          EL2 emulates (its step lands right after it).
 *
 * Exceptions come to this case's own vector table: the handler counts them
 * per vCPU (MPIDR Aff0), keeps the EC and ELR, and clears MDSCR_EL1.KDE and
 * SS so the instruction then runs. Run: make test-qemu-debug.
 */
#include "../svm_lib.h"

#define PSCI_CPU_ON_64 0xC4000003UL
#define MDSCR_ON   0xA000UL             /* MDE | KDE */
#define BCR_EL1    0x1E3UL              /* E, PMC = EL1, BAS = 0b1111 */
#define BCR_LINKED (1UL << 20)          /* BT[0]: the pair in LBN must match too */
#define BCR_CTXIDR (2UL << 20)          /* BT = 0b001x: compare CONTEXTIDR_EL1 */
#define CTX_ID     0x1237UL             /* bits [1:0] set: they count in a context ID */
#define WCR_STORE  0x1FF3UL             /* E, PAC = EL1, LSC = store, BAS = 8 bytes */
#define EC_BKPT    0x31UL               /* from the current EL */
#define EC_STEP    0x33UL
#define EC_WATCH   0x35UL

volatile unsigned long dbg_hits[2], dbg_ec[2], dbg_elr[2];
static volatile unsigned long wvar __attribute__((aligned(8)));
static volatile int v1_done;
static volatile unsigned char vcpu1_stack[0x2000] __attribute__((aligned(16), used));

__asm__(
    "   .section .text.dbgvec, \"ax\"\n"
    "   .align 11\n"
    "dbg_vectors:\n"
    "   .rept 4\n   .align 7\n   b .\n   .endr\n"       /* SP0 */
    "   .align 7\n   b dbg_sync\n"                     /* SPx Sync */
    "   .rept 11\n   .align 7\n   b .\n   .endr\n"
    "   .text\n"
    "dbg_sync:\n"
    "   stp x0, x1, [sp, #-32]!\n"
    "   stp x2, x3, [sp, #16]\n"
    "   mrs x1, mpidr_el1\n"
    "   and x1, x1, #0xff\n"
    "   mrs x0, esr_el1\n"
    "   lsr x0, x0, #26\n"
    "   adrp x2, dbg_ec\n   add x2, x2, :lo12:dbg_ec\n   str x0, [x2, x1, lsl #3]\n"
    "   mrs x0, elr_el1\n"
    "   adrp x2, dbg_elr\n  add x2, x2, :lo12:dbg_elr\n  str x0, [x2, x1, lsl #3]\n"
    "   adrp x2, dbg_hits\n add x2, x2, :lo12:dbg_hits\n"
    "   ldr x3, [x2, x1, lsl #3]\n   add x3, x3, #1\n   str x3, [x2, x1, lsl #3]\n"
    "   mrs x0, mdscr_el1\n"
    "   bic x0, x0, #0x2000\n"                         /* KDE */
    "   bic x0, x0, #1\n"                              /* SS */
    "   msr mdscr_el1, x0\n"
    "   ldp x2, x3, [sp, #16]\n"
    "   ldp x0, x1, [sp], #32\n"
    "   eret\n"
    "   .global dbg_secondary\n"
    "dbg_secondary:\n"
    "   msr daifset, #0xf\n"
    "   ldr x0, =vcpu1_stack + 0x2000\n"
    "   mov sp, x0\n"
    "   b vcpu1_main\n");
extern char dbg_vectors[], dbg_secondary[];

static void __attribute__((noinline, used)) target(void)
{
    __asm__ volatile("" ::: "memory");
}

static void check(int cond, const char *what)
{
    svm_puts(cond ? what : "DEBUG: CHECK FAILED\n");
}

static void debug_on(void)
{
    __asm__ volatile("msr vbar_el1, %0\n\tisb\n\tmsr daifclr, #8" :: "r"(dbg_vectors));
}

static unsigned long oslsr(void)
{
    unsigned long v;

    __asm__ volatile("mrs %0, oslsr_el1" : "=r"(v));
    return v;
}

static void oslar(unsigned long v)  { __asm__ volatile("msr oslar_el1, %0\n\tisb" :: "r"(v)); }
static void mdscr(unsigned long v)  { __asm__ volatile("msr mdscr_el1, %0\n\tisb" :: "r"(v)); }

/* One instruction stepped: ERET to 1f with SPSR.SS set (EL1h, D clear,
 * A/I/F masked); the step exception comes back with ELR at 1f + 4. Called
 * with D masked, so MDSCR_EL1.SS waits for the ERET. */
static unsigned long step_once(void)
{
    unsigned long at;

    __asm__ volatile("adr %0, 1f\n\t"
                     "msr elr_el1, %0\n\t"
                     "movz x9, #0x1c5\n\tmovk x9, #0x20, lsl #16\n\t"
                     "msr spsr_el1, x9\n\t"
                     "eret\n"
                     "1:\tnop\n\tnop"
                     : "=&r"(at) :: "x9", "memory");
    return at;
}

/* The same over an instruction EL2 emulates (ID_AA64PFR0_EL1: TID3 traps
 * it; MIDR_EL1 would not trap, VPIDR_EL2 answers it):
 * the step exception must still come right after it, at 1f + 4. */
static unsigned long step_trapped(void)
{
    unsigned long at;

    __asm__ volatile("adr %0, 1f\n\t"
                     "msr elr_el1, %0\n\t"
                     "movz x9, #0x1c5\n\tmovk x9, #0x20, lsl #16\n\t"
                     "msr spsr_el1, x9\n\t"
                     "eret\n"
                     "1:\tmrs x10, id_aa64pfr0_el1\n\tnop"
                     : "=&r"(at) :: "x9", "x10", "memory");
    return at;
}

static void contextidr(unsigned long v)
{
    __asm__ volatile("msr contextidr_el1, %0\n\tisb" :: "r"(v));
}

/* Breakpoint 0, on target(), linked to 5: of cortex-a72's six the last two
 * compare contexts. Leaves 5 off and 0 linked. */
static void linked(void)
{
    unsigned long dfr0, hits = dbg_hits[0];

    __asm__ volatile("mrs %0, id_aa64dfr0_el1" : "=r"(dfr0));
    __asm__ volatile("msr dbgbvr5_el1, %0\n\tmsr dbgbcr5_el1, %1\n\tmsr dbgbcr0_el1, %2\n\tisb"
                     :: "r"(CTX_ID), "r"(BCR_EL1 | BCR_CTXIDR | BCR_LINKED),
                        "r"(BCR_EL1 | BCR_LINKED | (5UL << 16)));
    mdscr(MDSCR_ON);
    contextidr(CTX_ID & ~3UL);
    target();
    contextidr(CTX_ID ^ 1UL);
    target();
    check(((dfr0 >> 12) & 0xFUL) == 5UL && ((dfr0 >> 28) & 0xFUL) == 1UL &&
          dbg_hits[0] == hits, "DEBUG: v0 linked breakpoint: not for another context ID\n");
    contextidr(CTX_ID);
    target();
    check(dbg_hits[0] == hits + 1UL && dbg_ec[0] == EC_BKPT &&
          dbg_elr[0] == (unsigned long)target, "DEBUG: v0 linked breakpoint: for its context ID\n");
    __asm__ volatile("msr dbgbcr5_el1, xzr\n\tmsr dbgbvr5_el1, xzr");
    contextidr(0);
}

static void vcpu1_main(void) __attribute__((used));
static void vcpu1_main(void)
{
    unsigned long a, b, c;

    debug_on();
    target();           /* before any debug write of its own */
    check(dbg_hits[1] == 0UL, "DEBUG: v1 fresh: vCPU0's breakpoint is not live\n");
    __asm__ volatile("mrs %0, mdscr_el1\n\tmrs %1, dbgbvr0_el1\n\tmrs %2, dbgbcr0_el1"
                     : "=r"(a), "=r"(b), "=r"(c));
    check(oslsr() == 0xAUL && a == 0UL && b == 0UL && c == 0UL,
          "DEBUG: v1 starts locked, with none of vCPU0's state\n");
    oslar(0);
    mdscr(MDSCR_ON);
    target();
    check(dbg_hits[1] == 0UL, "DEBUG: vCPU0's breakpoint does not reach vCPU1\n");
    __asm__ volatile("msr dbgwvr0_el1, %0\n\tmsr dbgwcr0_el1, %1\n\tisb"
                     :: "r"(&wvar), "r"(WCR_STORE));
    wvar = 2;
    check(dbg_hits[1] == 1UL && dbg_ec[1] == EC_WATCH && wvar == 2UL,
          "DEBUG: v1 watchpoint taken, then the store done\n");
    mdscr(MDSCR_ON);            /* the watchpoint stays live as vCPU0 runs */
    v1_done = 1;
    for (;;)
        __asm__ volatile("wfi");
}

void SVM_ENTRY _start(void)
{
    debug_on();
    check(oslsr() == 0xAUL, "DEBUG: v0 OS lock locked at reset\n");
    oslar(0);
    check(oslsr() == 0x8UL, "DEBUG: OSLAR unlocks it\n");
    __asm__ volatile("msr dbgbvr0_el1, %0\n\tmsr dbgbcr0_el1, %1\n\tisb"
                     :: "r"(target), "r"(BCR_EL1));
    mdscr(MDSCR_ON);
    target();
    check(dbg_hits[0] == 1UL && dbg_ec[0] == EC_BKPT && dbg_elr[0] == (unsigned long)target,
          "DEBUG: v0 breakpoint taken at target\n");
    mdscr(MDSCR_ON);

    unsigned long on = svm_hvc4(PSCI_CPU_ON_64, 1UL, (unsigned long)dbg_secondary, 0UL);

    for (int i = 0; i < 4000 && !v1_done; i++)
        __asm__ volatile("wfi");
    /* Printed only now: vCPU1's lines would land inside this one. */
    check(on == 0UL, "DEBUG: CPU_ON(vCPU1) == SUCCESS\n");
    check(v1_done, "DEBUG: vCPU1 done\n");

    target();
    check(dbg_hits[0] == 2UL && dbg_ec[0] == EC_BKPT,
          "DEBUG: v0 breakpoint survives the switches\n");
    mdscr(MDSCR_ON);
    wvar = 1;
    check(dbg_hits[0] == 2UL, "DEBUG: vCPU1's watchpoint does not reach vCPU0\n");
    oslar(1);
    target();
    check(dbg_hits[0] == 2UL && oslsr() == 0xAUL, "DEBUG: OS lock holds the breakpoint back\n");
    oslar(0);
    target();
    check(dbg_hits[0] == 3UL, "DEBUG: unlocked, the breakpoint fires again\n");
    linked();

    /* SS set with debug masked: with PSTATE.D and SS clear it would be
     * active-pending and step at once (as Linux, which sets it masked). */
    __asm__ volatile("msr dbgbcr0_el1, xzr\n\tmsr daifset, #8\n\tisb");
    mdscr(MDSCR_ON | 1UL);                       /* SS */
    {
        unsigned long at = step_once();

        check(dbg_hits[0] == 5UL && dbg_ec[0] == EC_STEP && dbg_elr[0] == at + 4UL,
              "DEBUG: v0 single step: one instruction\n");
    }
    __asm__ volatile("msr daifset, #8\n\tisb");
    mdscr(MDSCR_ON | 1UL);
    {
        unsigned long at = step_trapped();

        check(dbg_hits[0] == 6UL && dbg_ec[0] == EC_STEP && dbg_elr[0] == at + 4UL,
              "DEBUG: v0 single step over an emulated instruction: one instruction\n");
    }
    svm_done(0);
}
