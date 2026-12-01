/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_ARCH_VM_H
#define HV_ARCH_VM_H

/*
 * x86 part of the vCPU -- link-check stub (ADR-0015). The fields are
 * placeholders that only give the generic struct vcpu (<vm.h>) something to
 * embed. AMD SVM is the first real x86 backend (ADR-0032), so the placeholder
 * follows the VMCB; the Intel VMX port comes later. No asm offset macros: the
 * stub has no assembly.
 */

#ifndef __ASSEMBLER__
#include <types.h>

struct arch_regs {
    u64 gpr[16];    /* rax..r15 */
    u64 rip;
    u64 rflags;
};

struct vcpu_arch {
    u64 vmcb_pa;    /* placeholder */
};
/* HV-045: per-VM arch state; the stub keeps none. */
struct vm_arch {
    u8 reserved;
};
#endif /* !__ASSEMBLER__ */

#endif /* HV_ARCH_VM_H */
