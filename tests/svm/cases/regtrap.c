/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * SVM case "regtrap": a guest that ignores the ID registers and touches the
 * global RAS error records directly. Run on -cpu cortex-a76 (FEAT_RAS);
 * cortex-a72 has no RAS, so ERRIDR_EL1 would UNDEF there.
 *
 *  1. ID_AA64PFR0_EL1.RAS is still reported (not hidden): the model has
 *     RAS, so ERRIDR_EL1 exists and HCR_EL2.TERR is live.
 *  2. ERRIDR_EL1 read: TERR traps it, the hypervisor reads it as zero and
 *     logs the access (the expect file matches that [hv] line). Without
 *     TERR QEMU answers its own constant 0 and no [hv] line appears.
 *
 * Trace (CPTR_EL2.TTA) and AMU (CPTR_EL2.TAM) registers exist in no QEMU
 * 9.2.4 cpu model: an access UNDEFs at EL1 before any EL2 trap check, so
 * this case cannot exercise them and does not touch them.
 */
#include "../svm_lib.h"

void SVM_ENTRY _start(void)
{
    unsigned long pfr0, erridr = 1UL;

    __asm__ volatile("mrs %0, id_aa64pfr0_el1" : "=r"(pfr0));
    svm_puts(((pfr0 >> 28) & 0xFUL) != 0UL ? "SVM: cpu reports RAS\n"
                                           : "SVM: no RAS, case invalid\n");
    __asm__ volatile("mrs %0, S3_0_C5_C3_0" : "=r"(erridr));   /* ERRIDR_EL1 */
    svm_puts(erridr == 0UL ? "SVM: ERRIDR_EL1 reads 0\n"
                           : "SVM: ERRIDR_EL1 BAD\n");
    svm_done(0);
}
