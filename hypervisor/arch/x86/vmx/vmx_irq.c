/* SPDX-License-Identifier: BSD-3-Clause */
/* Interrupt injection on VMX: see vmx_irq.h. */
#include <mmio.h>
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

void vapic_mirror(u32 *page, const struct x86_vlapic *l)
{
    /* ID, VER, TPR, PPR, LDR, DFR, SVR, ICR low and high, TMICT, TMDCR */
    static const u16 reg[] = { 0x020, 0x030, 0x080, 0x0A0, 0x0D0, 0x0E0, 0x0F0, 0x300, 0x310,
                               0x380, 0x3E0 };

    for (u32 i = 0; i < sizeof(reg) / sizeof(reg[0]); i++)
        page[reg[i] / 4U] = vlapic_read(l, reg[i], 4, 0);
    for (u32 off = 0x100U; off < 0x280U; off += 0x10U)        /* ISR, TMR, IRR */
        page[off / 4U] = vlapic_read(l, off, 4, 0);
    for (u32 off = 0x320U; off < 0x320U + VLAPIC_NLVT * 0x10U; off += 0x10U)
        page[off / 4U] = vlapic_read(l, off, 4, 0);
    page[0x090U / 4U] = 0;                                    /* APR */
    page[0x0B0U / 4U] = 0;                                    /* EOI */
    page[0x280U / 4U] = 0;                                    /* ESR */
}

void vapic_sync(const u32 *page, struct x86_vlapic *l)
{
    (void)vlapic_write(l, 0x080U, 4, page[0x080U / 4U], 0);
    (void)vlapic_write(l, 0x310U, 4, page[0x310U / 4U], 0);
}

bool vmx_apic_access(u64 qual, u64 *gpa, bool *write)
{
    u32 type = (u32)(qual >> 12) & 0xFU;

    if (type > 1U)
        return false;
    *gpa = VLAPIC_GPA + (qual & 0xFFFU);
    *write = type == 1U;
    return true;
}

void vmx_apic_write(u64 qual, const u32 *page, struct mmio_access *a)
{
    u32 off = (u32)qual & 0xFFCU;

    a->addr = VLAPIC_GPA + off;
    a->offset = off;
    a->size = 4;
    a->is_write = true;
    a->data = page[off / 4U];
}

void vapic_snap(struct x86_vlapic *l, u32 *snap)
{
    for (u32 i = 0; i < 8U; i++) {
        (void)__atomic_exchange_n(&l->arrived[i], 0U, __ATOMIC_ACQ_REL);
        snap[i] = __atomic_load_n(&l->irr[i], __ATOMIC_ACQUIRE);
    }
}

/* IRR first, then arrived (accept sets them the other way round): an
 * accept the xchg misses sets IRR after the clear. */
void vapic_sync_vid(const u32 *page, struct x86_vlapic *l, const u32 *snap)
{
    for (u32 i = 0; i < 8U; i++) {
        u32 virr = page[(0x200U + 0x10U * i) / 4U];
        u32 done = snap[i] & ~virr;
        u32 again, set;

        if (done != 0U)
            (void)__atomic_fetch_and(&l->irr[i], ~done, __ATOMIC_ACQ_REL);
        again = __atomic_exchange_n(&l->arrived[i], 0U, __ATOMIC_ACQ_REL);
        set = (done & again) | (virr & ~snap[i]);
        if (set != 0U)
            (void)__atomic_fetch_or(&l->irr[i], set, __ATOMIC_RELEASE);
        l->isr[i] = page[(0x100U + 0x10U * i) / 4U];          /* owner pCPU only */
    }
}

static u32 top(const u32 *w)
{
    for (int i = 7; i >= 0; i--) {
        u32 x = __atomic_load_n(&w[i], __ATOMIC_ACQUIRE);

        if (x != 0U)
            return (u32)i * 32U + 31U - (u32)__builtin_clz(x);
    }
    return 0;
}

u32 vapic_virr(u32 *page, const u32 *snap)
{
    for (u32 i = 0; i < 8U; i++)
        page[(0x200U + 0x10U * i) / 4U] = snap[i];
    return top(snap);
}

u32 vapic_intr_status(const struct x86_vlapic *l)
{
    return top(l->isr) << 8 | top(l->irr);
}

void vapic_eoi_exit_bitmap(const struct x86_vlapic *l, u64 *bm)
{
    for (u32 i = 0; i < 4U; i++)
        bm[i] = (u64)__atomic_load_n(&l->tmr[2U * i], __ATOMIC_RELAXED) |
                (u64)__atomic_load_n(&l->tmr[2U * i + 1U], __ATOMIC_RELAXED) << 32;
}

int vmx_eoi_exit(u64 qual)
{
    return VLAPIC_EOI_LEVEL | (int)(qual & 0xFFU);
}
