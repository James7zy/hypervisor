/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * SVM case "mops": the guest sees FEAT_MOPS in ID_AA64ISAR2_EL1 (through
 * the ID filter) and runs it -- one CPYF prologue/main/epilogue copy and
 * one SET memset at EL1, as a libc memcpy would at EL0. Both are UNDEFINED
 * unless EL2 sets HCRX_EL2.MSCEn; the guest then takes an exception to an
 * uninstalled vector and never prints its lines.
 */
#include "../svm_lib.h"

static char src[16] __attribute__((aligned(16))) = "copied by CPYF\n";
static char dst[16] __attribute__((aligned(16)));
static char set[8] __attribute__((aligned(8))) = "....\n";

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
    svm_done(svm_hvc(PSCI_VERSION, 0));
}
