/* SPDX-License-Identifier: BSD-3-Clause */
/* Virtual local APIC register model: see vlapic.h. */
#include "vlapic.h"

#define SVR_ENABLE  (1U << 8)
#define LVT_MASKED  (1U << 16)
#define ICR_LOGICAL (1U << 11)

/* Writable bits per LVT (SDM figure 10-8); delivery status and remote IRR
 * are read-only and never set here. */
static const u32 lvt_bits[VLAPIC_NLVT] = {
    0x000700FFU,                     /* timer: vector, mask, mode */
    0x000107FFU, 0x000107FFU,        /* thermal, perf: + delivery mode */
    0x0001A7FFU, 0x0001A7FFU,        /* LINT0/1: + polarity, trigger */
    0x000100FFU,                     /* error */
};

static int highest(const u32 *bits, bool atomic)
{
    for (int i = 7; i >= 0; i--) {
        u32 w = atomic ? __atomic_load_n(&bits[i], __ATOMIC_ACQUIRE) : bits[i];

        if (w != 0U)
            return i * 32 + 31 - __builtin_clz(w);
    }
    return -1;
}

void vlapic_reset(struct x86_vlapic *l, u32 apic_id)
{
    __builtin_memset(l, 0, sizeof(*l));
    l->id = apic_id << 24;
    l->dfr = 0xFFFFFFFFU;
    l->svr = 0xFFU;
    for (u32 i = 0; i < VLAPIC_NLVT; i++)
        l->lvt[i] = LVT_MASKED;
}

u32 vlapic_ppr(const struct x86_vlapic *l)
{
    int isrv = highest(l->isr, false);
    u32 isr_class = isrv < 0 ? 0U : (u32)isrv & 0xF0U;

    return (l->tpr & 0xF0U) >= isr_class ? l->tpr : isr_class;
}

u32 vlapic_read(const struct x86_vlapic *l, u32 off, u32 size)
{
    if (size != 4U || (off & 0xFU) != 0U)
        return 0;
    if (off >= 0x100U && off < 0x180U)
        return l->isr[(off - 0x100U) >> 4];
    if (off >= 0x200U && off < 0x280U)
        return __atomic_load_n(&l->irr[(off - 0x200U) >> 4], __ATOMIC_ACQUIRE);
    if (off >= 0x320U && off < 0x320U + VLAPIC_NLVT * 0x10U)
        return l->lvt[(off - 0x320U) >> 4];
    switch (off) {
    case 0x020: return l->id;
    case 0x030: return 0x00050014U;  /* version 0x14, max LVT 5 */
    case 0x080: return l->tpr;
    case 0x0A0: return vlapic_ppr(l);
    case 0x0D0: return l->ldr;
    case 0x0E0: return l->dfr;
    case 0x0F0: return l->svr;
    case 0x300: return l->icr_lo;    /* delivery status always idle */
    case 0x310: return l->icr_hi;
    case 0x380: return l->timer_init;
    case 0x3E0: return l->timer_div;
    default:    return 0;            /* APR, TMR, ESR, current count, ... */
    }
}

int vlapic_write(struct x86_vlapic *l, u32 off, u32 size, u32 val)
{
    bool on = (l->svr & SVR_ENABLE) != 0U;

    if (size != 4U || (off & 0xFU) != 0U)
        return -1;
    if (off >= 0x320U && off < 0x320U + VLAPIC_NLVT * 0x10U) {
        u32 i = (off - 0x320U) >> 4;

        /* Software-disabled: every mask bit stays set (SDM 10.4.7.2). */
        l->lvt[i] = (val & lvt_bits[i]) | (on ? 0U : LVT_MASKED);
        return -1;
    }
    switch (off) {
    case 0x080: l->tpr = val & 0xFFU; break;
    case 0x0B0: {                    /* EOI: the highest in service ends */
        int v = highest(l->isr, false);

        if (v >= 0)
            l->isr[v >> 5] &= ~(1U << (v & 31));
        break;
    }
    case 0x0D0: l->ldr = val & 0xFF000000U; break;
    case 0x0E0: l->dfr = (val & 0xF0000000U) | 0x0FFFFFFFU; break;
    case 0x0F0:
        l->svr = val & 0x3FFU;
        if ((val & SVR_ENABLE) == 0U)
            for (u32 i = 0; i < VLAPIC_NLVT; i++)
                l->lvt[i] |= LVT_MASKED;
        break;
    case 0x310: l->icr_hi = val & 0xFF000000U; break;
    case 0x300: {
        u32 mode = (val >> 8) & 7U, sh = (val >> 18) & 3U;

        l->icr_lo = val & 0x000CCFFFU;
        /* ponytail: only a fixed IPI to this vCPU (self shorthand, or a
         * physical destination equal to its ID) is sent; slice B2 adds
         * other vCPUs, broadcasts, logical mode and INIT / SIPI / NMI. */
        if (mode == 0U && (sh == 1U || (sh == 0U && (val & ICR_LOGICAL) == 0U &&
                                        l->icr_hi >> 24 == l->id >> 24)))
            return (int)(val & 0xFFU);
        break;
    }
    case 0x380: l->timer_init = val; break;
    case 0x3E0: l->timer_div = val & 0xBU; break;
    default: break;                  /* read-only or undefined: dropped */
    }
    return -1;
}

bool vlapic_accept(struct x86_vlapic *l, u32 vec)
{
    if (vec < 16U ||
        (__atomic_load_n(&l->svr, __ATOMIC_RELAXED) & SVR_ENABLE) == 0U)
        return false;
    __atomic_fetch_or(&l->irr[vec >> 5], 1U << (vec & 31), __ATOMIC_RELEASE);
    return true;
}

int vlapic_pending(const struct x86_vlapic *l)
{
    int v = highest(l->irr, true);

    if (v < 0 || ((u32)v & 0xF0U) <= (vlapic_ppr(l) & 0xF0U))
        return -1;
    return v;
}

void vlapic_ack(struct x86_vlapic *l, u32 vec)
{
    __atomic_fetch_and(&l->irr[vec >> 5], ~(1U << (vec & 31)), __ATOMIC_ACQ_REL);
    l->isr[vec >> 5] |= 1U << (vec & 31);
}

/* Injection ignores IF and the shadow, so check them here; what cannot go
 * in now opens the window, also when another event holds the injection
 * slot. After an injection PPR is the injected class, so nothing else is
 * deliverable until its EOI (an exit) and no window is needed. */
int vlapic_flush(struct x86_vlapic *l, bool rflags_if, bool shadow, bool inj_busy,
                 bool *window)
{
    int vec = vlapic_pending(l);

    *window = false;
    if (vec < 0)
        return -1;
    if (!rflags_if || shadow || inj_busy) {
        *window = true;
        return -1;
    }
    vlapic_ack(l, (u32)vec);
    return vec;
}
