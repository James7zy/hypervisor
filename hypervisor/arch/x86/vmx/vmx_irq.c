/* SPDX-License-Identifier: BSD-3-Clause */
/* Interrupt injection on VMX (HV-042/Intel): see vmx_irq.h. */
#include "../common/vlapic.h"
#include "vmcs.h"
#include "vmx_irq.h"

#define RFLAGS_IF (1ULL << 9)

/* svm.c's irq_flush on VMX: an interrupt the guest cannot take yet (IF = 0,
 * STI / MOV SS shadow, the slot taken by an exception or a re-injection)
 * opens the window; one TPR holds sets the threshold instead, so lowering
 * TPR through the shadow exits (KVM vmx_update_cr8_intercept). */
bool vmx_irq_flush(struct vmx_regs *r, struct x86_vlapic *l, u32 *thr)
{
    bool window;
    int vec = vlapic_flush(l, (r->val[VMX_RFLAGS] & RFLAGS_IF) != 0U,
                           (r->val[VMX_INTR_STATE] & 3U) != 0U,
                           (r->val[VMX_ENTRY_INTR] & VMX_INTR_VALID) != 0U, &window);

    if (vec >= 0)
        vmx_reg_set(r, VMX_ENTRY_INTR, (u32)vec | VMX_INTR_VALID);     /* type 0: external */
    *thr = vlapic_tpr_threshold(l);
    return window;
}

/* Qualification: 3:0 the CR, 5:4 the access (0 to, 1 from; CLTS and LMSW,
 * 2 and 3, name CR0), 11:8 the GPR in hardware order. */
int vmx_cr8(u64 qual, u64 *gpr, struct vmx_regs *r, struct x86_vlapic *l)
{
    u32 n = (u32)(qual >> 8) & 0xFU;
    u64 val = n == 4U ? r->val[VMX_RSP] : gpr[n];

    if ((qual & 0xFU) != 8U)
        return VMX_CR8_NOT;
    if ((qual & 0x10U) != 0U) {                       /* MOV from CR8 */
        val = (l->tpr >> 4) & 0xFU;
        if (n == 4U)
            vmx_reg_set(r, VMX_RSP, val);
        else
            gpr[n] = val;
        return VMX_CR8_DONE;
    }
    if (val > 0xFU)
        return VMX_CR8_GP;
    l->tpr = (u32)val << 4;
    return VMX_CR8_DONE;
}
