/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * SVM case "mops": the guest sees FEAT_MOPS in ID_AA64ISAR2_EL1 (through
 * the ID filter) and runs it -- one CPYF prologue/main/epilogue copy and
 * one SET memset at EL1, as a libc memcpy would at EL0. Both are UNDEFINED
 * unless EL2 sets HCRX_EL2.MSCEn; the guest then takes an exception to an
 * uninstalled vector and never prints its lines.
 *
 * Last, PACGA: the CPU has PAuth, the guest is told it has not. No EL1
 * register turns this instruction off, so EL0 reaches EL2 with it too
 * (HCR_EL2.API clear, EC 0x09). It is UNDEFINED for the guest: the
 * exception is taken at its own EL1, ESR_EL1 EC 0 with IL set, ELR_EL1 at
 * the instruction, its destination untouched, and the guest runs on.
 *
 * Beside MOPS the CPU reports what EL2 leaves UNDEFINED or does not
 * emulate (FPMR and the FP8 formats, NMI, the MTE extras, ASID2): the
 * guest reads 0.
 */
#include "../svm_lib.h"

volatile unsigned long pac_hits, pac_esr, pac_elr;

__asm__(
    "   .section .text.pacvec, \"ax\"\n"
    "   .align 11\n"
    "pac_vectors:\n"
    "   .rept 4\n   .align 7\n   b .\n   .endr\n"
    "   .align 7\n"                                   /* 0x200 SPx Sync */
    "   adrp x10, pac_hits\n   ldr x11, [x10, :lo12:pac_hits]\n   add x11, x11, #1\n"
    "   str x11, [x10, :lo12:pac_hits]\n"
    "   mrs x11, esr_el1\n   adrp x10, pac_esr\n   str x11, [x10, :lo12:pac_esr]\n"
    "   mrs x11, elr_el1\n   adrp x10, pac_elr\n   str x11, [x10, :lo12:pac_elr]\n"
    "   add x11, x11, #4\n   msr elr_el1, x11\n   eret\n"
    "   .rept 11\n   .align 7\n   b .\n   .endr\n"
    "   .text\n");
extern char pac_vectors[];

static char src[16] __attribute__((aligned(16))) = "copied by CPYF\n";
static char dst[16] __attribute__((aligned(16)));
static char set[8] __attribute__((aligned(8))) = "....\n";

/* one line for each ID register: S3_0_C0_<r> has none of these bits */
#define ABSENT(r, bits, name) do {                                          \
    unsigned long v_;                                                       \
    __asm__ volatile("mrs %0, s3_0_c0_" #r : "=r"(v_));                     \
    svm_puts((v_ & (bits)) == 0UL ? "SVM: mops: " name " reads 0\n" :       \
             "SVM: mops: " name " NOT 0: CHECK FAILED\n");                  \
} while (0)

void SVM_ENTRY _start(void)
{
    unsigned long isar2;
    char *d = dst, *s = src;
    unsigned long n = sizeof(src);
    char *p = set;
    unsigned long m = 4, x = 'x';

    __asm__ volatile("mrs %0, s3_0_c0_c6_2" : "=r"(isar2));
    if (((isar2 >> 16) & 0xFUL) == 0UL) {
        svm_puts("SVM: mops: not reported\n");
        svm_done(0);
    }
    ABSENT(c4_1, 0xFUL << 36, "ID_AA64PFR1_EL1.NMI");
    ABSENT(c4_2, ~0UL, "ID_AA64PFR2_EL1");
    ABSENT(c4_7, ~0UL, "ID_AA64FPFR0_EL1");
    ABSENT(c7_3, ~0UL, "ID_AA64MMFR3_EL1");
    ABSENT(c7_4, ~0UL, "ID_AA64MMFR4_EL1");
    __asm__ volatile(".arch_extension mops\n\t"
                     "cpyfp [%0]!, [%1]!, %2!\n\t"
                     "cpyfm [%0]!, [%1]!, %2!\n\t"
                     "cpyfe [%0]!, [%1]!, %2!"
                     : "+r"(d), "+r"(s), "+r"(n) :: "memory");
    __asm__ volatile(".arch_extension mops\n\t"
                     "setp [%0]!, %1!, %2\n\t"
                     "setm [%0]!, %1!, %2\n\t"
                     "sete [%0]!, %1!, %2"
                     : "+r"(p), "+r"(m) : "r"(x) : "memory");
    svm_puts("SVM: mops: ");
    svm_puts(dst);
    svm_puts("SVM: mops: set ");
    svm_puts(set);

    unsigned long at, val = 0x55UL;

    __asm__ volatile("msr vbar_el1, %2\n\tisb\n\t"
                     "adr %0, 1f\n"
                     "1:\t.arch_extension pauth\n\tpacga %1, %2, %2"
                     : "=&r"(at), "+r"(val) : "r"(pac_vectors) : "x10", "x11", "memory");
    svm_puts(pac_hits == 1UL && pac_esr == (1UL << 25) && pac_elr == at && val == 0x55UL ?
             "SVM: mops: PACGA is UNDEFINED at EL1, the guest runs on\n" :
             "SVM: mops: PACGA: CHECK FAILED\n");
    svm_done(svm_hvc(PSCI_VERSION, 0));
}
