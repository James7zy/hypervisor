/* SPDX-License-Identifier: BSD-3-Clause */
/* The VMX register cache and exit decoding (HV-058): see vmx_regs.h. */
#include "vmcs.h"
#include "vmx_regs.h"

const u32 vmx_reg_field[VMX_NREGS] = {
    [VMX_RIP] = VMCS_GUEST_RIP,           [VMX_RSP] = VMCS_GUEST_RSP,
    [VMX_RFLAGS] = VMCS_GUEST_RFLAGS,     [VMX_CR0] = VMCS_GUEST_CR0,
    [VMX_CR3] = VMCS_GUEST_CR3,           [VMX_CR4] = VMCS_GUEST_CR4,
    [VMX_EFER] = VMCS_GUEST_EFER,         [VMX_PAT] = VMCS_GUEST_PAT,
    [VMX_CS_BASE] = VMCS_GUEST_CS_BASE,   [VMX_CS_AR] = VMCS_GUEST_CS_AR,
    [VMX_SS_AR] = VMCS_GUEST_SS_AR,       [VMX_INTR_STATE] = VMCS_GUEST_INTR_STATE,
    [VMX_ENTRY_INTR] = VMCS_ENTRY_INTR_INFO, [VMX_ENTRY_ERR] = VMCS_ENTRY_EXC_ERR,
};

void vmx_regs_load(struct vmx_regs *r, u64 (*rd)(u32 field))
{
    for (u32 i = 0; i < VMX_NREGS; i++)
        if ((r->dirty & (1U << i)) == 0U)
            r->val[i] = rd(vmx_reg_field[i]);
}

void vmx_regs_flush(struct vmx_regs *r, void (*wr)(u32 field, u64 val))
{
    for (u32 i = 0; i < VMX_NREGS; i++)
        if ((r->dirty & (1U << i)) != 0U)
            wr(vmx_reg_field[i], r->val[i]);
    r->dirty = 0;
}

/* Bits 2:0 size - 1 (0, 1, 3), 3 IN, 4 string, 5 REP, 31:16 port. */
bool vmx_io_decode(u64 qual, struct mmio_access *acc)
{
    u32 sz = (u32)(qual & 7U);

    if ((qual & 0x30U) != 0U || sz == 2U || sz > 3U)
        return false;
    acc->addr = (qual >> 16) & 0xFFFFU;
    acc->size = (u8)(sz + 1U);
    acc->is_write = (qual & 8U) == 0U;
    return true;
}

/* Bits 0 read, 1 write, 2 fetch, 5:3 the entry's R/W/X (all clear: no
 * entry), 7 guest linear address valid, 8 the final translation. */
bool vmx_ept_mmio(u64 qual, u32 idt_info)
{
    return (qual & 3U) != 0U && (qual & 0x3CU) == 0U && (qual & 0x180U) == 0x180U &&
           (idt_info & VMX_INTR_VALID) == 0U;
}

/* Bits 32 INVVPID, 41 single context, 42 all contexts. */
u32 vmx_invvpid_type(u64 cap)
{
    if (((cap >> 32) & 1U) == 0U)
        return 0;
    return ((cap >> 41) & 1U) != 0U ? 1U : ((cap >> 42) & 1U) != 0U ? 2U : 0U;
}

bool vmx_reinject(u32 idt_info)
{
    u32 t = VMX_INTR_TYPE(idt_info);

    return (idt_info & VMX_INTR_VALID) != 0U &&
           (t == VMX_INTR_EXT || t == VMX_INTR_NMI || t == VMX_INTR_HW_EXC);
}

#define CR0_PE   (1ULL << 0)
#define CR0_NW   (1ULL << 29)
#define CR0_CD   (1ULL << 30)
#define CR0_PG   (1ULL << 31)
#define CR4_PAE  (1ULL << 5)
#define CR4_VMXE (1ULL << 13)
#define EFER_LME (1ULL << 8)
#define EFER_LMA (1ULL << 10)
#define CS_AR_L  (1U << 13)

/* Qualification: 3:0 the CR, 5:4 the access (0: MOV to), 11:8 the GPR. */
int vmx_mov_cr(u64 qual, const u64 *gpr, struct vmx_regs *r, const struct vmx_cr_caps *k,
               u64 *cr0_shadow, u64 *cr4_shadow)
{
    u32 n = (u32)(qual >> 8) & 0xFU, cr = (u32)qual & 0xFU;
    u64 val = n == 4U ? r->val[VMX_RSP] : gpr[n];
    u64 efer = r->val[VMX_EFER];

    if ((qual & 0x30U) != 0U || (cr != 0U && cr != 4U))
        return VMX_CR_NOT;
    if (cr == 4U) {
        /* No nested VMX (CPUID hides it); outside fixed1: reserved. */
        if ((val & CR4_VMXE) != 0U || (val & ~k->cr4_fixed1) != 0U ||
            ((efer & EFER_LMA) != 0U && (val & CR4_PAE) == 0U))
            return VMX_CR_GP;
        *cr4_shadow = val;
        vmx_reg_set(r, VMX_CR4, vmx_cr_fixed(val, k->cr4_fixed0, k->cr4_fixed1, 0));
        return VMX_CR_DONE;
    }
    u64 old = r->val[VMX_CR0];             /* PE / PG: the guest's own */

    if ((val >> 32) != 0U || ((val & CR0_NW) != 0U && (val & CR0_CD) == 0U) ||
        ((val & CR0_PG) != 0U && (val & CR0_PE) == 0U))
        return VMX_CR_GP;
    if ((old & CR0_PG) == 0U && (val & CR0_PG) != 0U && (efer & EFER_LME) != 0U) {
        if ((r->val[VMX_CR4] & CR4_PAE) == 0U)
            return VMX_CR_GP;
        efer |= EFER_LMA;
    } else if ((old & CR0_PG) != 0U && (val & CR0_PG) == 0U && (efer & EFER_LMA) != 0U) {
        if ((r->val[VMX_CS_AR] & CS_AR_L) != 0U)    /* paging off in 64-bit mode */
            return VMX_CR_GP;
        efer &= ~EFER_LMA;
    }
    if (efer != r->val[VMX_EFER])
        vmx_reg_set(r, VMX_EFER, efer);
    *cr0_shadow = val;
    vmx_reg_set(r, VMX_CR0, vmx_cr_fixed(val, k->cr0_fixed0, k->cr0_fixed1, CR0_PE | CR0_PG));
    return ((old ^ val) & CR0_PG) != 0U ? VMX_CR_PG : VMX_CR_DONE;
}
