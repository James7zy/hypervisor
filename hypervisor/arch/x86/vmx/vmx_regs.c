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
