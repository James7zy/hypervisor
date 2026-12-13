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
 *  3. LORegions (FEAT_LOR, which cortex-a76 has): EL2 does not switch
 *     LORSA/LOREA/LORN/LORC_EL1, so ID_AA64MMFR1_EL1.LO reads 0 and
 *     HCR_EL2.TLOR traps them: a read and a write each UNDEF at EL1.
 *
 * Trace (CPTR_EL2.TTA) and AMU (CPTR_EL2.TAM) registers exist in no QEMU
 * 9.2.4 cpu model: an access UNDEFs at EL1 before any EL2 trap check, so
 * this case cannot exercise them and does not touch them.
 */
#include "../svm_lib.h"

volatile unsigned long ud_hits;
__asm__(
    "   .section .text.rtvec, \"ax\"\n"
    "   .align 11\n"
    "rt_vectors:\n"
    "   .rept 4\n   .align 7\n   b .\n   .endr\n"
    "   .align 7\n   b rt_sync\n"                     /* 0x200 SPx Sync */
    "   .rept 11\n   .align 7\n   b .\n   .endr\n"
    "   .text\n"
    "rt_sync:\n"                                       /* count, step over */
    "   adrp x10, ud_hits\n   ldr x11, [x10, :lo12:ud_hits]\n"
    "   add x11, x11, #1\n   str x11, [x10, :lo12:ud_hits]\n"
    "   mrs x11, elr_el1\n   add x11, x11, #4\n   msr elr_el1, x11\n"
    "   eret\n");
extern char rt_vectors[];

void SVM_ENTRY _start(void)
{
    unsigned long pfr0, erridr = 1UL, mmfr1, lor = 0x55UL;

    __asm__ volatile("mrs %0, id_aa64pfr0_el1" : "=r"(pfr0));
    svm_puts(((pfr0 >> 28) & 0xFUL) != 0UL ? "SVM: cpu reports RAS\n"
                                           : "SVM: no RAS, case invalid\n");
    __asm__ volatile("mrs %0, S3_0_C5_C3_0" : "=r"(erridr));   /* ERRIDR_EL1 */
    svm_puts(erridr == 0UL ? "SVM: ERRIDR_EL1 reads 0\n"
                           : "SVM: ERRIDR_EL1 BAD\n");

    __asm__ volatile("msr vbar_el1, %0\n\tisb" :: "r"(rt_vectors));
    __asm__ volatile("mrs %0, id_aa64mmfr1_el1" : "=r"(mmfr1));
    svm_puts(((mmfr1 >> 16) & 0xFUL) == 0UL ? "SVM: ID_AA64MMFR1_EL1.LO reads 0\n"
                                            : "SVM: ID_AA64MMFR1_EL1.LO BAD\n");
    __asm__ volatile("mrs %0, S3_0_C10_C4_3" : "+r"(lor) :: "x10", "x11", "memory");
    svm_puts(ud_hits == 1UL && lor == 0x55UL ? "SVM: LORC_EL1 read UNDEFs\n" : "SVM: LORC_EL1 read BAD\n");
    __asm__ volatile("msr S3_0_C10_C4_0, %0" :: "r"(0x1000UL) : "x10", "x11", "memory");
    svm_puts(ud_hits == 2UL ? "SVM: LORSA_EL1 write UNDEFs\n" : "SVM: LORSA_EL1 write BAD\n");
    svm_done(0);
}
