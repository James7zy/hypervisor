/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef X86_VMX_IRQ_H
#define X86_VMX_IRQ_H

/*
 * Interrupt injection on VMX (ACRN guest/virq.c
 * acrn_inject_pending_intr and the TPR-shadow part of guest/vlapic.c):
 * pure C over vmx_regs and the vLAPIC model, host-tested. vmx.c writes the
 * VMCS controls these return; the policy is vlapic_flush's, shared with
 * svm.c's irq_flush.
 */
#include <types.h>
#include "vmx_regs.h"

struct x86_vlapic;
struct x86_pi_desc;
struct mmio_access;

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

/* APIC-register virtualization (an Adapter: the vLAPIC model stays the
 * one copy). Before entry: the registers SDM 29.4.2 lets the guest read
 * from the virtual-APIC page `page` (1024 dwords), from the model; APR,
 * EOI and ESR 0. The current count is not virtualized: its slot is left.
 * ponytail: ~45 dwords copied at every entry. With virtual-interrupt
 * delivery's sync the page differs from the model only where the
 * hypervisor changed the model; keep the full copy until a profile shows
 * its share, then copy on a dirty flag. */
void vapic_mirror(u32 *page, const struct x86_vlapic *l);
/* After an exit: what the CPU wrote into the page without an exit, into
 * the model before anything mirrors over it -- TPR (TPR virtualization)
 * and ICR high: under nested KVM a write to ICR high left no APIC-write
 * exit, so a SIPI went to APIC ID 0. Idempotent if an exit does come. */
void vapic_sync(const u32 *page, struct x86_vlapic *l);
/* An APIC-access exit: a linear read (type 0) or write (1) is the MMIO
 * access at *gpa (the APIC page + offset); false for any other type. */
bool vmx_apic_access(u64 qual, u64 *gpa, bool *write);

/* Virtual-interrupt delivery: the CPU delivers from VIRR to VISR and ends
 * edge vectors itself. Entry: drain, then vapic_mirror -- VIRR is the IRR,
 * a vector posted later stays in PIR. Exit: IRR = VIRR, ISR = VISR (what
 * the CPU delivered, ended or set itself), then the drain adds what was
 * posted meanwhile: each vector once. */
void vapic_sync_vid(const u32 *page, struct x86_vlapic *l);
/* Guest interrupt status: SVI (highest ISR) << 8 | RVI (highest IRR). */
u32  vapic_intr_status(const struct x86_vlapic *l);
/* EOI-exit bitmaps 0..3: the TMR (the level vectors), 64 vectors each. */
void vapic_eoi_exit_bitmap(const struct x86_vlapic *l, u64 *bm);
/* An EOI-induced exit: a level EOI of the vector in 7:0 (x86_apic_result). */
int  vmx_eoi_exit(u64 qual);
/* An APIC-write exit: the guest's 4-byte write, its value in `page`, as
 * the MMIO path's access (x86_apic_access). */
void vmx_apic_write(u64 qual, const u32 *page, struct mmio_access *a);

/* Posted interrupts: on with virtual-interrupt delivery when the pin and
 * exit control MSRs (`pin_cap`, `exit_cap`: the TRUE_ ones if any) allow
 * posted-interrupt processing and ack interrupt on exit. Returns the pin
 * control bit, *exit_bits the exit one; both 0 when off. */
u32  vmx_pi_ctls(bool vid, u64 pin_cap, u64 exit_cap, u32 *exit_bits);
/* A fresh VMCS's posted-interrupt fields: the notification vector, the
 * descriptor `d` at `pa`; NV and NDST (`apic`, this pCPU's) into `d`. */
void vmx_pi_vmcs(void (*wr)(u32 field, u64 val), struct x86_pi_desc *d, u64 pa, u32 apic);
/* An external-interrupt exit with ack on exit: the vector from its
 * interruption information, -1 if not valid. */
int  vmx_ext_intr_vector(u32 info);

#endif /* X86_VMX_IRQ_H */
