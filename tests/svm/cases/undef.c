/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * SVM case "undef": a trapped system register the guest is told it does
 * not have takes an Undefined Instruction exception at its own EL1, as on
 * a CPU without it. PMCR_EL0 (MDCR_EL2.TPM traps it; the ID filter hides
 * the PMU) is the register, cortex-a72 the CPU.
 *
 *  1. read from EL1h: the Current EL SPx sync vector (VBAR+0x200), ESR EC 0
 *     with IL set, ELR at the mrs, SPSR the PSTATE before it (here Z set,
 *     IRQs masked), and DAIF all masked in the handler.
 *  2. write from EL1t (SP_EL0): the Current EL SP0 vector (VBAR+0x000).
 *  3. a debug register vdebug does not shadow (DBGCLAIMCLR_EL1) still reads
 *     zero, no exception: the debug space exists on every CPU.
 *
 * An access nothing backs (IPA 0x80000000: past the RAM window, no device)
 * takes a synchronous external abort at the guest's EL1, as on a bus with
 * nothing there, and the vCPU runs on:
 *  4. a load: the SPx sync vector, ESR EC 0x25 with IL set, DFSC 0x10 and
 *     WnR clear, FAR_EL1 the address, ELR_EL1 at the ldr;
 *  5. a store: the same with WnR set;
 *  6. a branch there: EC 0x21, IFSC 0x10, FAR_EL1 and ELR_EL1 the address
 *     (the handler returns to the link register);
 *  7. a load past the 39-bit IPA space (0x8000000000, inside cortex-a72's
 *     44-bit PARange): Stage-2 reports a level 0 translation fault, and the
 *     guest takes the same abort.
 */
#include "../svm_lib.h"

volatile unsigned long ud_hits[2], ud_esr, ud_elr, ud_spsr, ud_daif, ud_far;
static volatile unsigned char sp0_stack[0x1000] __attribute__((aligned(16)));

__asm__(
    "   .section .text.udvec, \"ax\"\n"
    "   .align 11\n"
    "ud_vectors:\n"
    "   .align 7\n   mov x9, #0\n   b ud_sync\n"      /* 0x000 SP0 Sync */
    "   .rept 3\n   .align 7\n   b .\n   .endr\n"
    "   .align 7\n   mov x9, #1\n   b ud_sync\n"      /* 0x200 SPx Sync */
    "   .rept 11\n   .align 7\n   b .\n   .endr\n"
    "   .text\n"
    "ud_sync:\n"                                      /* x9, x10, x11 scratch */
    "   adrp x10, ud_hits\n   add x10, x10, :lo12:ud_hits\n"
    "   ldr x11, [x10, x9, lsl #3]\n   add x11, x11, #1\n   str x11, [x10, x9, lsl #3]\n"
    "   mrs x11, esr_el1\n   adrp x10, ud_esr\n   str x11, [x10, :lo12:ud_esr]\n"
    "   mrs x11, elr_el1\n   adrp x10, ud_elr\n   str x11, [x10, :lo12:ud_elr]\n"
    "   mrs x11, spsr_el1\n  adrp x10, ud_spsr\n  str x11, [x10, :lo12:ud_spsr]\n"
    "   mrs x11, daif\n      adrp x10, ud_daif\n  str x11, [x10, :lo12:ud_daif]\n"
    "   mrs x11, far_el1\n   adrp x10, ud_far\n   str x11, [x10, :lo12:ud_far]\n"
    "   mrs x11, esr_el1\n   lsr x11, x11, #26\n  cmp x11, #0x21\n   b.ne 1f\n"
    "   msr elr_el1, x30\n   eret\n"                /* an instruction abort: back to the caller */
    "1: mrs x11, elr_el1\n   add x11, x11, #4\n   msr elr_el1, x11\n"
    "   eret\n");
extern char ud_vectors[];

static void check(int cond, const char *what)
{
    svm_puts(cond ? what : "UNDEF: CHECK FAILED\n");
}

void SVM_ENTRY _start(void)
{
    unsigned long at, at2, val = 0x55UL;

    __asm__ volatile("msr vbar_el1, %0\n\tisb" :: "r"(ud_vectors));

    /* 1. EL1h read, Z set and IRQs masked going in */
    __asm__ volatile("msr daifclr, #8\n\tmsr daifset, #2\n\t"
                     "cmp xzr, xzr\n\t"                 /* Z = 1 */
                     "adr %0, 1f\n"
                     "1:\tmrs %1, pmcr_el0"
                     : "=&r"(at), "+r"(val) :: "x9", "x10", "x11", "cc", "memory");
    check(ud_hits[1] == 1UL && ud_hits[0] == 0UL,
          "UNDEF: EL1h read took the SPx sync vector\n");
    check(ud_esr == (1UL << 25), "UNDEF: ESR_EL1 EC 0 (unknown), IL set, ISS 0\n");
    check(ud_elr == at, "UNDEF: ELR_EL1 at the mrs\n");
    check((ud_spsr & 0x1FUL) == 0x5UL && (ud_spsr & (1UL << 30)) != 0UL &&
          (ud_spsr & 0x80UL) != 0UL && (ud_spsr & 0x200UL) == 0UL,
          "UNDEF: SPSR_EL1 the PSTATE before (EL1h, Z, I masked, D clear)\n");
    check(ud_daif == 0x3C0UL, "UNDEF: handler runs with DAIF masked\n");
    check(val == 0x55UL, "UNDEF: the destination register is untouched\n");

    /* 2. EL1t write */
    __asm__ volatile("msr sp_el0, %1\n\t"
                     "msr spsel, #0\n\t"
                     "adr %0, 2f\n"
                     "2:\tmsr pmcr_el0, xzr\n\t"
                     "msr spsel, #1"
                     : "=&r"(at2) : "r"(sp0_stack + sizeof(sp0_stack))
                     : "x9", "x10", "x11", "memory");
    check(ud_hits[0] == 1UL && ud_hits[1] == 1UL,
          "UNDEF: EL1t write took the SP0 sync vector\n");
    check((ud_spsr & 0x1FUL) == 0x4UL && ud_elr == at2 && ud_esr == (1UL << 25),
          "UNDEF: SPSR_EL1 says EL1t, ELR_EL1 at the msr, ESR_EL1 EC 0\n");

    /* 3. the debug space reads zero */
    val = 0x55UL;
    __asm__ volatile("mrs %0, S2_0_C7_C9_6" : "+r"(val) :: "x9", "x10", "x11", "memory");
    check(val == 0UL && ud_hits[0] == 1UL && ud_hits[1] == 1UL,
          "UNDEF: DBGCLAIMCLR_EL1 reads 0, no exception\n");

    /* 4. a load nothing backs */
    __asm__ volatile("adr %0, 4f\n"
                     "4:\tldr %1, [%2]"
                     : "=&r"(at), "=&r"(val) : "r"(0x80000000UL)
                     : "x9", "x10", "x11", "memory");
    check(ud_hits[1] == 2UL && ud_hits[0] == 1UL, "SEA: a load took the SPx sync vector\n");
    check(ud_esr == 0x96000010UL, "SEA: ESR_EL1 EC 0x25, IL set, DFSC 0x10, WnR clear\n");
    check(ud_far == 0x80000000UL && ud_elr == at, "SEA: FAR_EL1 the address, ELR_EL1 at the ldr\n");
    check((ud_spsr & 0x1FUL) == 0x5UL && ud_daif == 0x3C0UL,
          "SEA: SPSR_EL1 says EL1h, the handler runs with DAIF masked\n");

    /* 5. a store */
    __asm__ volatile("adr %0, 5f\n"
                     "5:\tstr xzr, [%1]"
                     : "=&r"(at) : "r"(0x80000008UL) : "x9", "x10", "x11", "memory");
    check(ud_hits[1] == 3UL && ud_esr == 0x96000050UL && ud_far == 0x80000008UL &&
          ud_elr == at, "SEA: a store: WnR set, FAR_EL1 the address, ELR_EL1 at the str\n");

    /* 6. an instruction fetch */
    __asm__ volatile("blr %0" :: "r"(0x80000000UL) : "x9", "x10", "x11", "x30", "memory");
    check(ud_hits[1] == 4UL && ud_esr == 0x86000010UL && ud_far == 0x80000000UL &&
          ud_elr == 0x80000000UL, "SEA: a fetch: EC 0x21, IFSC 0x10, FAR_EL1 = ELR_EL1 = the address\n");

    /* 7. past the IPA space */
    __asm__ volatile("adr %0, 7f\n"
                     "7:\tldr %1, [%2]"
                     : "=&r"(at), "=&r"(val) : "r"(0x8000000000UL)
                     : "x9", "x10", "x11", "memory");
    check(ud_hits[1] == 5UL && ud_esr == 0x96000010UL && ud_far == 0x8000000000UL && ud_elr == at,
          "SEA: a load past the IPA space: DFSC 0x10, FAR_EL1 the address, ELR_EL1 at the ldr\n");
    svm_done(0);
}
