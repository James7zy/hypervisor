/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * SVM case "impdef": the IMPLEMENTATION DEFINED system registers belong to
 * the physical core or its cluster and EL2 does not switch them, so a
 * guest's EL1 access traps (HCR_EL2.TIDCP) and takes an Undefined
 * Instruction exception there, the vCPU running on. ACTLR_EL1 is
 * architected and trapped too (HCR_EL2.TACR), but works: it reads a value
 * and takes a write without an exception. Both vCPUs, one after the other:
 * vCPU0, then vCPU1 by CPU_ON while vCPU0 waits silently.
 *
 * Each vCPU:
 *  1. ACTLR_EL1: a read, a write of what it read, a read again: no
 *     exception, the same value.
 *  2. accesses, each an UNDEF (SPx sync vector, ESR EC 0 with IL set, ELR
 *     at the instruction, a read's destination untouched), in the reserved
 *     space at Op0=3 CRn=11 and CRn=15 and at Op0=1 CRn=15:
 *     - reads: Cortex-A72's L2CTLR_EL1 and CPUACTLR_EL1 (QEMU's cortex-a72
 *       has them), Cortex-A55/A76's CPUACTLR, CPUECTLR and CPUPWRCTLR_EL1,
 *       the DSU's CLUSTERCFR, CLUSTERIDR and CLUSTERPMCR_EL1. A read that
 *       does not UNDEF prints the value, and on QEMU writes back only what
 *       it read (only CPUACTLR_EL1);
 *     - WR(): writes of zero to registers QEMU keeps constant (A72
 *       CPUACTLR_EL1, L2ECTLR_EL1), and an IMPDEF SYS instruction.
 *
 * On a real core a write would change what firmware set, so the WR() steps
 * and the write-backs are built for QEMU's board only; on another board the
 * case only reads, and says so. No cluster power-down register is touched.
 * Run: make test-qemu-impdef (cortex-a72).
 */
#include "../svm_lib.h"

#define PSCI_CPU_ON_64 0xC4000003UL
#define SENTINEL 0x5A5A5A5AUL
#define ESR_UNDEF (1UL << 25)            /* EC 0, IL set */

volatile unsigned long ud_hits[2], ud_esr[2], ud_elr[2];
static volatile int v1_done;
static volatile unsigned char vcpu1_stack[0x2000] __attribute__((aligned(16), used));

__asm__(
    "   .section .text.impvec, \"ax\"\n"
    "   .align 11\n"
    "imp_vectors:\n"
    "   .rept 4\n   .align 7\n   b .\n   .endr\n"       /* SP0 */
    "   .align 7\n   b imp_sync\n"                     /* SPx Sync */
    "   .rept 11\n   .align 7\n   b .\n   .endr\n"
    "   .text\n"
    "imp_sync:\n"                                      /* per vCPU (Aff0), step over */
    "   stp x0, x1, [sp, #-32]!\n"
    "   stp x2, x3, [sp, #16]\n"
    "   mrs x1, mpidr_el1\n   and x1, x1, #1\n"
    "   mrs x0, esr_el1\n"
    "   adrp x2, ud_esr\n   add x2, x2, :lo12:ud_esr\n   str x0, [x2, x1, lsl #3]\n"
    "   mrs x0, elr_el1\n"
    "   adrp x2, ud_elr\n   add x2, x2, :lo12:ud_elr\n   str x0, [x2, x1, lsl #3]\n"
    "   add x0, x0, #4\n   msr elr_el1, x0\n"
    "   adrp x2, ud_hits\n  add x2, x2, :lo12:ud_hits\n"
    "   ldr x3, [x2, x1, lsl #3]\n   add x3, x3, #1\n   str x3, [x2, x1, lsl #3]\n"
    "   ldp x2, x3, [sp, #16]\n"
    "   ldp x0, x1, [sp], #32\n"
    "   eret\n"
    "   .global imp_secondary\n"
    "imp_secondary:\n"
    "   msr daifset, #0xf\n"
    "   ldr x0, =vcpu1_stack + 0x2000\n"
    "   mov sp, x0\n"
    "   b vcpu1_main\n");
extern char imp_vectors[], imp_secondary[];

static void puthex(unsigned long v)
{
    char s[19] = "0x";

    for (int i = 0; i < 16; i++)
        s[2 + i] = "0123456789abcdef"[(v >> (60 - 4 * i)) & 0xFUL];
    s[18] = '\0';
    svm_puts(s);
}

static void line(unsigned int cpu, const char *what, const char *how)
{
    svm_puts("IMPDEF: v");
    svm_puts(cpu ? "1 " : "0 ");
    svm_puts(what);
    svm_puts(how);
}

/* the access at `at` took one UNDEF and left its destination as it was */
static int undef_at(unsigned int cpu, unsigned long before, unsigned long at,
                    unsigned long v)
{
    return ud_hits[cpu] == before + 1UL && ud_esr[cpu] == ESR_UNDEF &&
           ud_elr[cpu] == at && v == SENTINEL;
}

/* a read that must UNDEF: else say what it read */
#define RD(cpu, name, enc, wb) do {                                          \
    unsigned long v_ = SENTINEL, at_, n_ = ud_hits[cpu];                     \
    __asm__ volatile("adr %1, 1f\n1:\tmrs %0, " enc                           \
                     : "+r"(v_), "=&r"(at_) :: "memory");                      \
    if (undef_at(cpu, n_, at_, v_)) {                                        \
        line(cpu, name, " rd UNDEF\n");                                      \
    } else {                                                                 \
        line(cpu, name, " rd no UNDEF, read ");                              \
        puthex(v_);                                                          \
        svm_puts("\nIMPDEF: CHECK FAILED\n");                                \
        if ((wb) && ud_hits[cpu] == n_)     /* only what it just read */     \
            WB(enc, v_);                                                     \
    }                                                                        \
} while (0)

#ifdef CONFIG_BOARD_QEMU_VIRT
#define WB(enc, v) __asm__ volatile("msr " enc ", %0" :: "r"(v) : "memory")

/* a write that must UNDEF (QEMU only: see the header) */
#define WR(cpu, name, ins) do {                                              \
    unsigned long at_, n_ = ud_hits[cpu];                                    \
    __asm__ volatile("adr %0, 1f\n1:\t" ins : "=&r"(at_) :: "memory");        \
    line(cpu, name, undef_at(cpu, n_, at_, SENTINEL) ? " wr UNDEF\n"          \
                                                    : " wr no UNDEF\nIMPDEF: CHECK FAILED\n"); \
} while (0)
#else
#define WB(enc, v) ((void)(v))
#define WR(cpu, name, ins) line(cpu, name, " wr skipped, not QEMU\n")
#endif

static void impdef_run(unsigned int cpu)
{
    unsigned long a, b, n;

    __asm__ volatile("msr vbar_el1, %0\n\tisb" :: "r"(imp_vectors));

    /* 1. ACTLR_EL1 */
    n = ud_hits[cpu];
    __asm__ volatile("mrs %0, actlr_el1" : "=r"(a) :: "memory");
    __asm__ volatile("msr actlr_el1, %0\n\tisb" :: "r"(a) : "memory");
    __asm__ volatile("mrs %0, actlr_el1" : "=r"(b) :: "memory");
    if (ud_hits[cpu] == n && a == b) {
        line(cpu, "ACTLR_EL1", " rd/wr/rd ok, reads ");
        puthex(a);
        svm_puts("\n");
    } else {
        line(cpu, "ACTLR_EL1", " BAD\nIMPDEF: CHECK FAILED\n");
    }

    /* 2. EL2 prints the first 8 UNDEF lines a VM makes: these first */
    WR(cpu, "SYS(Op0=1 CRn=15)",   "sys #0, c15, c0, #0, xzr");
    WR(cpu, "CPUACTLR_EL1(A72)",   "msr S3_1_C15_C2_0, xzr");
    RD(cpu, "L2CTLR_EL1(A72)",     "S3_1_C11_C0_2", 0);
    RD(cpu, "CPUACTLR_EL1(A72)",   "S3_1_C15_C2_0", 1);
    RD(cpu, "CPUACTLR_EL1(A76)",   "S3_0_C15_C1_0", 1);
    RD(cpu, "CPUPWRCTLR_EL1(A76)", "S3_0_C15_C2_7", 0);
    RD(cpu, "CLUSTERCFR_EL1",      "S3_0_C15_C3_0", 0);
    RD(cpu, "CLUSTERPMCR_EL1",     "S3_0_C15_C5_0", 0);
    WR(cpu, "L2ECTLR_EL1(A72)",    "msr S3_1_C11_C0_3, xzr");
    RD(cpu, "CPUECTLR_EL1(A76)",   "S3_0_C15_C1_4", 0);
    RD(cpu, "CLUSTERIDR_EL1",      "S3_0_C15_C3_1", 0);
}

static void vcpu1_main(void) __attribute__((used));
static void vcpu1_main(void)
{
    impdef_run(1U);
    svm_puts("IMPDEF: v1 ran on\n");
    v1_done = 1;
    for (;;)
        __asm__ volatile("wfi");
}

void SVM_ENTRY _start(void)
{
    unsigned long t0, now, frq;

    impdef_run(0U);
    svm_puts("IMPDEF: v0 ran on\n");

    if (svm_hvc4(PSCI_CPU_ON_64, 1UL, (unsigned long)imp_secondary, 0UL) != 0UL)
        svm_puts("IMPDEF: CPU_ON(vCPU1) failed\nIMPDEF: CHECK FAILED\n");
    __asm__ volatile("mrs %0, cntfrq_el0\n\tisb\n\tmrs %1, cntvct_el0"
                     : "=r"(frq), "=r"(t0));
    do {
        __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(now));
    } while (!v1_done && now - t0 < frq);       /* 1 s */
    svm_puts(v1_done ? "IMPDEF: vCPU1 done\n" : "IMPDEF: vCPU1 not done\nIMPDEF: CHECK FAILED\n");
    svm_done(0);
}
