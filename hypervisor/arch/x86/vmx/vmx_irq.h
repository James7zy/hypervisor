/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef X86_VMX_IRQ_H
#define X86_VMX_IRQ_H

/*
 * Interrupt injection on VMX (HV-042/Intel; ACRN guest/virq.c
 * acrn_inject_pending_intr and the TPR-shadow part of guest/vlapic.c):
 * pure C over vmx_regs and the vLAPIC model, host-tested. vmx.c writes the
 * VMCS controls these return; the policy is vlapic_flush's, shared with
 * svm.c's irq_flush.
 */
#include <types.h>
#include "vmx_regs.h"

struct x86_vlapic;

/* Before entry: the vLAPIC's interrupt into VM-entry interruption info when
 * the guest can take it now. Returns whether to exit once it can (the
 * interrupt window); *thr is the TPR threshold for TPR shadow. */
bool vmx_irq_flush(struct vmx_regs *r, struct x86_vlapic *l, u32 *thr);

/* A MOV CR exit without TPR shadow: MOV to / from CR8 on the vLAPIC's TPR.
 * `gpr`: the GPR frame (struct arch_regs; RSP is r's). */
#define VMX_CR8_DONE 0          /* emulated: skip the instruction */
#define VMX_CR8_GP   1          /* reserved bits 63:4 set: #GP(0) */
#define VMX_CR8_NOT  (-1)       /* another control register */
int vmx_cr8(u64 qual, u64 *gpr, struct vmx_regs *r, struct x86_vlapic *l);

#endif /* X86_VMX_IRQ_H */
