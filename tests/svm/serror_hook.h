/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef SVM_SERROR_HOOK_H
#define SVM_SERROR_HOOK_H

/*
 * HV-041 test hook, svm_serror profile only. QEMU TCG raises no physical
 * SError, so this re-enters EL2 exactly as one would arrive: ESR_EL2 holds an
 * SError syndrome (EC 0x2F, IL) and control goes to the lower-EL AArch64
 * SError slot of the live vector table, hv_vectors + 0x580. Jumping to the
 * slot, not to its handler, is what tests the vector wiring.
 */
#define SVM_SERROR_HVC 0x8600FFFEU

static inline void svm_serror_hook(void) __attribute__((noreturn));
static inline void svm_serror_hook(void)
{
    __asm__ volatile(
        "msr esr_el2, %0\n\t"
        "adrp x9, hv_vectors\n\t"
        "add x9, x9, :lo12:hv_vectors\n\t"
        "add x9, x9, #0x580\n\t"
        "br x9"
        :: "r"(0xBE000000UL) : "x9", "memory");
    __builtin_unreachable();
}

#endif
