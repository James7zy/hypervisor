/* SPDX-License-Identifier: BSD-3-Clause */
/* Virtual local APIC register model: see vlapic.h. */
#include "vlapic.h"

#define SVR_ENABLE  (1U << 8)
#define LVT_MASKED  (1U << 16)
#define ICR_LOGICAL (1U << 11)
#define ICR_LEVEL   (1U << 14)      /* INIT: 1 assert, 0 de-assert */
#define ICR_DM_INIT 5U
#define ICR_DM_SIPI 6U
#define ICR_BITS    0x000CCFFFU      /* writable ICR low bits */
#define BASE_BSP    (1U << 8)
#define BASE_EXTD   (1U << 10)
#define BASE_EN     (1U << 11)
#define LVT_TIMER   0U
#define TMR_PERIODIC 1U
#define TMR_DEADLINE 2U

static u32 timer_mode(const struct x86_vlapic *l) { return (l->lvt[LVT_TIMER] >> 17) & 3U; }

/* DCR bits 0, 1, 3: 000 divides by 2 ... 110 by 128, 111 by 1. */
static u32 timer_shift(const struct x86_vlapic *l)
{
    return (((l->timer_div & 3U) | ((l->timer_div >> 1) & 4U)) + 1U) & 7U;
}

/* Writable bits per LVT (SDM figure 10-8); delivery status and remote IRR
 * are read-only and never set here. */
static const u32 lvt_bits[VLAPIC_NLVT] = {
    0x000700FFU,                     /* timer: vector, mask, mode */
    0x000107FFU, 0x000107FFU,        /* thermal, perf: + delivery mode */
    0x0001A7FFU, 0x0001A7FFU,        /* LINT0/1: + polarity, trigger */
    0x000100FFU,                     /* error */
};

/* PIR and LPIR before IRR: vlapic_drain sets IRR before it clears them,
 * so a posted vector is always in one of the loads. */
static u32 requested(const struct x86_vlapic *l, u32 i)
{
    u32 p = __atomic_load_n(&l->pi.pir[i], __ATOMIC_ACQUIRE) |
            __atomic_load_n(&l->lpir[i], __ATOMIC_ACQUIRE);

    return p | __atomic_load_n(&l->irr[i], __ATOMIC_ACQUIRE);
}

static int highest_requested(const struct x86_vlapic *l)
{
    for (int i = 7; i >= 0; i--) {
        u32 w = requested(l, (u32)i);

        if (w != 0U)
            return i * 32 + 31 - __builtin_clz(w);
    }
    return -1;
}

static int highest(const u32 *bits, bool atomic)
{
    for (int i = 7; i >= 0; i--) {
        u32 w = atomic ? __atomic_load_n(&bits[i], __ATOMIC_ACQUIRE) : bits[i];

        if (w != 0U)
            return i * 32 + 31 - __builtin_clz(w);
    }
    return -1;
}

void vlapic_reset(struct x86_vlapic *l, u32 apic_id, u64 min_period)
{
    __builtin_memset(l, 0, sizeof(*l));
    l->timer_min = min_period;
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

u32 vlapic_read(const struct x86_vlapic *l, u32 off, u32 size, u64 now)
{
    if (size != 4U || (off & 0xFU) != 0U)
        return 0;
    if (off >= 0x100U && off < 0x180U)
        return l->isr[(off - 0x100U) >> 4];
    if (off >= 0x180U && off < 0x200U)
        return __atomic_load_n(&l->tmr[(off - 0x180U) >> 4], __ATOMIC_RELAXED);
    if (off >= 0x200U && off < 0x280U)
        return requested(l, (off - 0x200U) >> 4);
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
    case 0x390:                      /* current count */
        if (timer_mode(l) == TMR_DEADLINE || l->timer_dl <= now)
            return 0;
        /* Bounded by the initial count: a floored period runs longer. */
        u64 left = (l->timer_dl - now) >> timer_shift(l);

        return left < l->timer_init ? (u32)left : l->timer_init;
    case 0x3E0: return l->timer_div;
    default:    return 0;            /* APR, RRD, ESR, ... */
    }
}

int vlapic_write(struct x86_vlapic *l, u32 off, u32 size, u32 val, u64 now)
{
    bool on = (l->svr & SVR_ENABLE) != 0U;

    if (size != 4U || (off & 0xFU) != 0U)
        return 0;
    if (off >= 0x320U && off < 0x320U + VLAPIC_NLVT * 0x10U) {
        u32 i = (off - 0x320U) >> 4;
        u32 mode = timer_mode(l);

        /* Software-disabled: every mask bit stays set (SDM 10.4.7.2). */
        l->lvt[i] = (val & lvt_bits[i]) | (on ? 0U : LVT_MASKED);
        if (i == LVT_TIMER && timer_mode(l) != mode)
            l->timer_dl = 0;         /* a new mode starts stopped */
        return 0;
    }
    switch (off) {
    case 0x080: l->tpr = val & 0xFFU; break;
    case 0x0B0: {                    /* EOI: the highest in service ends */
        int v = highest(l->isr, false);

        if (v < 0)
            break;
        l->isr[v >> 5] &= ~(1U << (v & 31));
        if (__atomic_load_n(&l->tmr[v >> 5], __ATOMIC_RELAXED) & (1U << (v & 31)))
            return VLAPIC_EOI_LEVEL | v;     /* the vIOAPIC's EOI broadcast */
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
    case 0x300:
        l->icr_lo = val & ICR_BITS;  /* delivery status always idle */
        return VLAPIC_SENT;
    case 0x380:
        if (timer_mode(l) == TMR_DEADLINE)
            break;                   /* ignored in TSC-deadline mode */
        l->timer_init = val;
        l->timer_period = (u64)val << timer_shift(l);
        l->timer_dl = val == 0U ? 0U : now + l->timer_period;
        break;
    case 0x3E0: l->timer_div = val & 0xBU; break;
    default: break;                  /* read-only or undefined: dropped */
    }
    return 0;
}

static bool accept(struct x86_vlapic *l, u32 vec, bool level)
{
    u32 bit = 1U << (vec & 31);

    if (vec < 16U ||
        (__atomic_load_n(&l->svr, __ATOMIC_RELAXED) & SVR_ENABLE) == 0U)
        return false;
    /* TMR before PIR: the EOI that ends this vector must see it. */
    if (level)
        __atomic_fetch_or(&l->tmr[vec >> 5], bit, __ATOMIC_RELAXED);
    else
        __atomic_fetch_and(&l->tmr[vec >> 5], ~bit, __ATOMIC_RELAXED);
    __atomic_fetch_or(level ? &l->lpir[vec >> 5] : &l->pi.pir[vec >> 5], bit, __ATOMIC_RELEASE);
    return true;
}

/* IRR set before PIR cleared: requested() finds the vector in one of
 * them throughout. Only bits seen are cleared, so a later post stays. */
static void drain_word(u32 *pir, u32 *irr)
{
    u32 w = __atomic_load_n(pir, __ATOMIC_ACQUIRE);

    if (w == 0U)
        return;
    (void)__atomic_fetch_or(irr, w, __ATOMIC_RELEASE);
    (void)__atomic_fetch_and(pir, ~w, __ATOMIC_ACQ_REL);
}

void vlapic_drain(struct x86_vlapic *l)
{
    for (u32 i = 0; i < 8U; i++) {
        drain_word(&l->pi.pir[i], &l->irr[i]);
        drain_word(&l->lpir[i], &l->irr[i]);
    }
}

void vlapic_pi_drain(struct x86_vlapic *l)
{
    (void)__atomic_fetch_and(&l->pi.ctl, ~VLAPIC_PI_ON, __ATOMIC_SEQ_CST);
    vlapic_drain(l);
}

u32 vlapic_note(struct x86_vlapic *l, bool pi, bool level)
{
    if (!pi || level)
        return VLAPIC_NOTE_KICK;
    return (__atomic_fetch_or(&l->pi.ctl, VLAPIC_PI_ON, __ATOMIC_SEQ_CST) & VLAPIC_PI_ON) == 0U ?
           VLAPIC_NOTE_PI : VLAPIC_NOTE_NONE;
}

bool vlapic_accept(struct x86_vlapic *l, u32 vec) { return accept(l, vec, false); }
bool vlapic_accept_level(struct x86_vlapic *l, u32 vec) { return accept(l, vec, true); }

/* `v` if PPR lets it in, else -1. */
static int above_ppr(const struct x86_vlapic *l, int v)
{
    return v < 0 || ((u32)v & 0xF0U) <= (vlapic_ppr(l) & 0xF0U) ? -1 : v;
}

int vlapic_pending(const struct x86_vlapic *l)
{
    return above_ppr(l, highest_requested(l));
}

u32 vlapic_tpr_threshold(const struct x86_vlapic *l)
{
    int v = highest(l->irr, true);
    u32 irr = v < 0 ? 0U : (u32)v >> 4, tpr = (l->tpr >> 4) & 0xFU;

    return irr > tpr ? 0U : irr;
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
    vlapic_drain(l);
    return vlapic_inject(l, rflags_if, shadow, inj_busy, window);
}

/* IRR only: ack clears IRR, so a vector still in PIR, injected now, would
 * be injected again after the next drain. */
int vlapic_inject(struct x86_vlapic *l, bool rflags_if, bool shadow, bool inj_busy,
                  bool *window)
{
    int vec = above_ppr(l, highest(l->irr, true));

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

u64 vlapic_tsc_deadline(const struct x86_vlapic *l, u64 now)
{
    return timer_mode(l) == TMR_DEADLINE && l->timer_dl > now ? l->timer_dl : 0U;
}

void vlapic_set_tsc_deadline(struct x86_vlapic *l, u64 val)
{
    if (timer_mode(l) == TMR_DEADLINE)
        l->timer_dl = val;
}

void vlapic_timer_expire(struct x86_vlapic *l, u64 now)
{
    if (l->timer_dl == 0U || now < l->timer_dl)
        return;
    if ((l->lvt[LVT_TIMER] & LVT_MASKED) == 0U)
        (void)vlapic_accept(l, l->lvt[LVT_TIMER] & 0xFFU);
    if (timer_mode(l) != TMR_PERIODIC) {
        l->timer_dl = 0;
        return;
    }
    /* Missed periods coalesce into the one PIR bit, and the next deadline
     * is never sooner than timer_min (ACRN's 500 us floor). */
    u64 step = l->timer_period < l->timer_min ? l->timer_min : l->timer_period;

    l->timer_dl += step;
    if (l->timer_dl <= now)
        l->timer_dl = now + step;
}

u64 vlapic_apic_base(const struct x86_vlapic *l)
{
    return VLAPIC_GPA | BASE_EN | (l->x2apic ? BASE_EXTD : 0U) | (l->id == 0U ? BASE_BSP : 0U);
}

int vlapic_set_apic_base(struct x86_vlapic *l, u64 val)
{
    u64 v = val & ~(u64)BASE_BSP;   /* read-only, written back as read */
    u32 id = l->id >> 24;

    /* ponytail: no relocation and no global disable (64-bit Linux uses
     * neither); a guest that does needs the SDM's disable / power-on reset.
     * x2APIC -> xAPIC is illegal anyway (SDM 10.12.5). */
    if (v != (VLAPIC_GPA | BASE_EN) && v != (VLAPIC_GPA | BASE_EN | BASE_EXTD))
        return -1;
    if (l->x2apic && (v & BASE_EXTD) == 0U)
        return -1;
    if (!l->x2apic && (v & BASE_EXTD) != 0U) {
        l->x2apic = true;
        l->ldr = ((id >> 4) << 16) | (1U << (id & 0xFU));
    }
    return 0;
}

int vlapic_msr(struct x86_vlapic *l, u32 msr, bool wr, u64 *val, u64 now)
{
    u32 off = (msr & 0xFFU) << 4;
    bool table = (off >= 0x100U && off < 0x280U) ||                  /* ISR TMR IRR */
                 (off >= 0x320U && off < 0x320U + VLAPIC_NLVT * 0x10U);

    if (!l->x2apic || msr < 0x800U || msr > 0x8FFU)
        return -1;
    if (!wr) {
        switch (off) {
        case 0x020: *val = l->id >> 24; return 0;
        case 0x300: *val = (u64)l->icr_hi << 32 | l->icr_lo; return 0;
        case 0x030: case 0x080: case 0x0A0: case 0x0D0: case 0x0F0:
        case 0x280: case 0x380: case 0x390: case 0x3E0:
            break;
        default:                     /* EOI, SELF_IPI, DFR, ICR high, ... */
            if (!table)
                return -1;
            break;
        }
        *val = vlapic_read(l, off, 4, now);
        return 0;
    }
    if (off == 0x300U) {
        l->icr_lo = (u32)*val & ICR_BITS;
        l->icr_hi = (u32)(*val >> 32);
        return VLAPIC_SENT;
    }
    if (*val >> 32 != 0U)
        return -1;
    switch (off) {
    case 0x0B0: case 0x280:          /* EOI, ESR: only 0 */
        if (*val != 0U)
            return -1;
        break;
    case 0x3F0:                      /* SELF_IPI: the ICR is left alone */
        if (*val > 0xFFU)
            return -1;
        (void)vlapic_accept(l, (u32)*val & 0xFFU);
        return 0;
    case 0x080: case 0x0F0: case 0x380: case 0x3E0:
        break;
    default:
        if (!table || off < 0x320U)
            return -1;               /* read-only or undefined */
        break;
    }
    return vlapic_write(l, off, 4, (u32)*val, now);
}

struct vlapic_ipi vlapic_icr(const struct x86_vlapic *l)
{
    return (struct vlapic_ipi){
        .vector = l->icr_lo & 0xFFU, .mode = (l->icr_lo >> 8) & 7U,
        .shorthand = (l->icr_lo >> 18) & 3U,
        .dest = l->x2apic ? l->icr_hi : l->icr_hi >> 24,
        .logical = (l->icr_lo & ICR_LOGICAL) != 0U, .x2apic = l->x2apic,
    };
}

bool vlapic_msi(u64 addr, u32 data, struct vlapic_ipi *ipi)
{
    u32 mode = (data >> 8) & 7U;

    if ((addr >> 20) != 0xFEEU || mode > 1U)
        return false;
    *ipi = (struct vlapic_ipi){
        .vector = data & 0xFFU, .mode = mode, .shorthand = 0, .dest = ((u32)addr >> 12) & 0xFFU,
        .logical = (addr & 4U) != 0U, .x2apic = false, .level = false,
    };
    return true;
}

int vlapic_msi_target(const struct vlapic_ipi *ipi, const struct x86_vlapic *l, u32 on, u32 n)
{
    int t = -1;

    for (u32 i = 0; i < n; i++) {
        if (((on >> i) & 1U) == 0U || !vlapic_ipi_hits(ipi, NULL, &l[i]))
            continue;
        t = t < 0 ? (int)i : 0;
    }
    return t;
}

bool vlapic_startup_hits(const struct vlapic_ipi *ipi, u32 src_idx, u32 idx)
{
    switch (ipi->shorthand) {
    case 1: return idx == src_idx;
    case 2: return true;
    case 3: return idx != src_idx;
    default: break;
    }
    if (ipi->dest == (ipi->x2apic ? 0xFFFFFFFFU : 0xFFU))
        return true;                 /* broadcast */
    return !ipi->logical && ipi->dest == idx;   /* APIC ID = vCPU index */
}

u32 vlapic_nmi_act(bool pending, bool blocked, bool shadow, bool busy)
{
    u32 act = VLAPIC_NMI_NONE;

    if (pending) {
        act = (blocked || shadow || busy) ? VLAPIC_NMI_WAIT : VLAPIC_NMI_INJECT;
    }
    return act;
}

u32 vlapic_startup_act(u32 icr_lo, u32 idx, bool off, bool pending, bool latched)
{
    u32 mode = (icr_lo >> 8) & 7U, act = VLAPIC_SU_DROP;

    if (idx == 0U) {
        act = VLAPIC_SU_DROP;                       /* the BSP: start_ap's shortcut */
    } else if (mode == ICR_DM_INIT) {
        /* de-assert dropped, as ACRN; an OFF AP already waits for SIPI */
        if ((icr_lo & ICR_LEVEL) != 0U && !off)
            act = VLAPIC_SU_INIT;
    } else if (mode == ICR_DM_SIPI) {
        /* While an INIT is pending its take starts the AP: latch the first SIPI. */
        if (pending)
            act = latched ? VLAPIC_SU_DROP : VLAPIC_SU_LATCH;
        else if (off)
            act = VLAPIC_SU_START;
        else
            act = VLAPIC_SU_DROP;
    } else {
        act = VLAPIC_SU_DROP;
    }
    return act;
}

bool vlapic_ipi_hits(const struct vlapic_ipi *ipi, const struct x86_vlapic *src,
                     const struct x86_vlapic *dst)
{
    switch (ipi->shorthand) {
    case 1: return dst == src;
    case 2: return true;
    case 3: return dst != src;
    default: break;
    }
    if (ipi->dest == (ipi->x2apic ? 0xFFFFFFFFU : 0xFFU))
        return true;                 /* broadcast */
    if (!ipi->logical)
        return dst->id >> 24 == ipi->dest;
    if (ipi->x2apic)                 /* cluster [31:16], member bits [15:0] */
        return ipi->dest >> 16 == dst->ldr >> 16 && (ipi->dest & dst->ldr & 0xFFFFU) != 0U;
    u32 ldr = dst->ldr >> 24;

    if (dst->dfr >> 28 == 0xFU)      /* flat */
        return (ldr & ipi->dest) != 0U;
    return ldr >> 4 == ipi->dest >> 4 && (ldr & ipi->dest & 0xFU) != 0U;   /* cluster */
}
