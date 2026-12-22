/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_ARCH_VM_H
#define HV_ARCH_VM_H

/*
 * x86 part of the vCPU (ADR-0015). AMD SVM is the first real x86 backend
 * (ADR-0032), Intel VMX the second. No asm offset
 * macros: svm/svm_run.S and vmx/vmx_run.S index struct arch_regs by its
 * fixed layout.
 */

#ifndef __ASSEMBLER__
#include <types.h>

/* Hardware register-number order: rax rcx rdx rbx rsp rbp rsi rdi r8..r15.
 * SVM: RAX and RSP live in the VMCB, their slots here are unused. VMX:
 * RAX is here, RSP is the VMCS's. */
enum { X86_RAX, X86_RCX, X86_RDX, X86_RBX, X86_RSP, X86_RBP, X86_RSI, X86_RDI,
       X86_R8, X86_R9, X86_R10, X86_R11, X86_R12, X86_R13, X86_R14, X86_R15 };

struct arch_regs {
    u64 gpr[16];
};

struct vcpu_arch {
    u8 *vmcb;                                   /* svm/svm.c's page for it (vmx/: unused) */
    u8  fx[512] __attribute__((aligned(16)));   /* FXSAVE image */
    u64 dr[5];                                  /* DR0-DR3, DR6 (x86_dr_save) */
};

/* The NPT root, from the page pool; the ASID is the config's
 * vmid. X86=vmx: the EPT root. */
struct vm_arch {
    u64 npt_root;
};
#endif /* !__ASSEMBLER__ */

#endif /* HV_ARCH_VM_H */
