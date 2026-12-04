/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef X86_VMX_REGS_H
#define X86_VMX_REGS_H

/*
 * The VMX register cache and exit decoding (HV-058): pure C, host-tested.
 *
 * common/vendor.h's accessors run for vCPUs that are not on this pCPU's
 * current VMCS -- vcpu_arch_io_complete on the Service VM's pCPU for a
 * BLOCKED_IO vCPU (which is never put), a SIPI on the sender's, a wake
 * reading RFLAGS -- so they cannot VMREAD. As ACRN's run_context, the
 * guest fields they touch live here: every exit reads them all (ACRN reads
 * lazily, reg_cached; here no reader would know whether this pCPU holds
 * the VMCS), a setter marks its field dirty (reg_updated) and the next
 * entry writes the dirty ones back. RFLAGS is therefore in memory at put
 * and block too.
 */
#include <types.h>
#include <mmio.h>

enum vmx_reg {
    VMX_RIP, VMX_RSP, VMX_RFLAGS,
    VMX_CR0, VMX_CR3, VMX_CR4,          /* the VMCS's: fixed bits set, not the guest's view */
    VMX_EFER, VMX_PAT,
    VMX_CS_BASE, VMX_CS_AR, VMX_SS_AR,  /* AR: VMX access-rights format */
    VMX_INTR_STATE,                     /* bit 0 STI, bit 1 MOV SS blocking */
    VMX_ENTRY_INTR, VMX_ENTRY_ERR,      /* the event the next entry delivers */
    VMX_NREGS
};
#define VMX_REGS_ALL ((1U << VMX_NREGS) - 1U)

struct vmx_regs {
    u64 val[VMX_NREGS];
    u32 dirty;                          /* 1 << enum vmx_reg: write before entry */
};

/* Each register's VMCS field encoding. */
extern const u32 vmx_reg_field[VMX_NREGS];

static inline void vmx_reg_set(struct vmx_regs *r, enum vmx_reg i, u64 val)
{
    r->val[i] = val;
    r->dirty |= 1U << i;
}

/* After an exit: every register not dirty, from the VMCS. */
void vmx_regs_load(struct vmx_regs *r, u64 (*rd)(u32 field));
/* Before an entry: the dirty ones to the VMCS, then none is dirty. */
void vmx_regs_flush(struct vmx_regs *r, void (*wr)(u32 field, u64 val));

/* A CR0 / CR4 value the guest wants, with the bits VMX operation fixes:
 * set those in fixed0, clear those not in fixed1; `relax` (CR0.PE / PG
 * under unrestricted guest) stays as the guest has it. */
static inline u64 vmx_cr_fixed(u64 view, u64 fixed0, u64 fixed1, u64 relax)
{
    return ((view | (fixed0 & ~relax)) & (fixed1 | relax));
}

/* An I/O instruction exit's qualification -> the port access; false for a
 * string or REP form (refused, as on SVM) or a size it cannot have. */
bool vmx_io_decode(u64 qual, struct mmio_access *acc);
/* Is an EPT violation a candidate for MMIO emulation: a data read or
 * write of a GPA with no EPT entry, at the final translation (not the
 * guest's page walk), not while delivering an event? */
bool vmx_ept_mmio(u64 qual, u32 idt_info);
/* Should the event IDT-vectoring information reports be delivered again
 * at the next entry: external interrupts, NMIs and hardware exceptions?
 * (INTn and software exceptions re-execute with their instruction.) */
bool vmx_reinject(u32 idt_info);
/* The INVVPID type a VPID is flushed with, from IA32_VMX_EPT_VPID_CAP:
 * 1 single context, else 2 all contexts, 0 when there is no INVVPID of
 * either type (the backend then runs without VPIDs). */
u32 vmx_invvpid_type(u64 cap);

#endif /* X86_VMX_REGS_H */
