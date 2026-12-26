/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * List-register placement shared by virtual SGIs and SPIs
 * (ADR-0033; generalizes the M11 C T2 SGI placement). Pure -- no sysregs --
 * so tests/host covers it. For each wanted vINTID, highest priority (lowest
 * value) first, ties in delivery order:
 *   - already in a slot: one vINTID must never sit in two LRs, so it is
 *     matched by vINTID alone, and edges coalesce. A HW slot is never
 *     Pending+Active (the physical INTID holds that pending): one still
 *     pending takes the want, an Active one leaves it to the caller. A SW
 *     slot ORs in Pending for a SW want; for a HW one (the PMU's PPI the
 *     guest pended or activated by hand) a pending-only slot becomes the
 *     HW entry, so the physical INTID stays linked, and an Active one
 *     leaves it to the caller (its EOI brings the refill). A passthrough
 *     SPI cannot re-arrive while its HW slot lives (it stays Active until
 *     the guest's deactivate), and unbind deactivates it;
 *   - else a free slot (State == 0): inject (Group 1, its priority; software, or
 *     HW=1 + pINTID for a passthrough SPI or the PMU's PPI);
 *   - else a slot whose entry is only pending (the guest has not taken
 *     it) at a lower priority -- the lowest such: that entry goes to ev[]
 *     for the caller to pend again (as a want: a HW one with its pINTID),
 *     and the want takes its slot. A higher
 *     priority never waits behind lower ones the guest has not taken yet;
 *     an active slot is the guest's and stays;
 *   - else: leave it to the caller.
 * While anything is left (or the caller holds more), the occupied slots
 * carry EOI: the guest's deactivate raises the maintenance PPI, whose flush
 * refills the slot. Not NPIE: NPIE stays asserted while every slot is
 * active-only with nothing injectable -- a level storm that starves the
 * guest. Free slots are rewritten as 0, which also drops a stale EOI.
 * HW slots never carry EOI: the bit is part of their pINTID, and the guest's
 * deactivate already reaches the physical SPI. The caller's UIE covers a
 * table full of HW slots.
 */
#include "vgic_lr.h"

static u64 lr_encode(u32 want, u8 prio)
{
    u64 p = want >> 16;

    return ICH_LR_STATE_PENDING | ICH_LR_GROUP1 |
           ((u64)prio << ICH_LR_PRIO_SHIFT) |
           (p != 0ULL ? ICH_LR_HW | (p << ICH_LR_PINTID_SHIFT) : 0ULL) |
           ((u64)want & 0xFFFFULL);
}

static bool lr_free(u64 lr)
{
    return (lr >> 62) == 0ULL;
}

static u8 prio_of(const u8 *prio, u32 j)
{
    return prio != NULL ? prio[j] : (u8)0xA0;
}

static u8 lr_prio(u64 lr)
{
    return (u8)(lr >> ICH_LR_PRIO_SHIFT);
}

/* the pending-only slot with the lowest priority below `p`, or nlr. */
static u32 lr_victim(const u64 *lr, u32 nlr, u8 p)
{
    u32 v = nlr;

    for (u32 i = 0; i < nlr; i++) {
        if ((lr[i] & (3ULL << 62)) == ICH_LR_STATE_PENDING && lr_prio(lr[i]) > p &&
            (v == nlr || lr_prio(lr[i]) > lr_prio(lr[v])))
            v = i;
    }
    return v;
}

u32 vgic_lr_place(u64 *lr, u32 nlr, const u32 *want, const u8 *prio, u32 nwant, bool more,
                  u32 *ev, u32 *nev)
{
    u32 placed = 0;
    u32 seen = 0;

    *nev = 0;
    for (u32 k = 0; k < nwant; k++) {
        u32 w = nwant;

        for (u32 j = 0; j < nwant; j++) {
            if ((seen & (1U << j)) == 0U &&
                (w == nwant || prio_of(prio, j) < prio_of(prio, w)))
                w = j;
        }
        seen |= 1U << w;
        bool held = false;
        for (u32 i = 0; i < nlr && !held; i++) {
            if (lr_free(lr[i]) || (lr[i] & ICH_LR_VINTID_MASK) != (want[w] & 0xFFFFU))
                continue;
            held = true;
            if ((lr[i] & ICH_LR_HW) != 0ULL) {
                if ((lr[i] & ICH_LR_STATE_ACTIVE) == 0ULL)
                    placed |= 1U << w;
            } else if ((want[w] >> 16) == 0U) {
                lr[i] |= ICH_LR_STATE_PENDING;
                placed |= 1U << w;
            } else if ((lr[i] & ICH_LR_STATE_ACTIVE) == 0ULL) {
                lr[i] = lr_encode(want[w], lr_prio(lr[i]));   /* the link takes the slot */
                placed |= 1U << w;
            } else {
                /* a SW Active slot: the want waits for its EOI */
            }
        }
        if (held)
            continue;
        u32 slot = nlr;
        for (u32 i = 0; i < nlr; i++) {
            if (lr_free(lr[i])) {
                slot = i;
                break;
            }
        }
        /* wants go highest first, so a slot taken here is never a victim
         * again: at most nlr evictions. */
        if (slot == nlr) {
            slot = lr_victim(lr, nlr, prio_of(prio, w));
            if (slot == nlr)
                continue;
            ev[(*nev)++] = VGIC_LR_WANT(lr[slot] & ICH_LR_VINTID_MASK,
                                        (lr[slot] & ICH_LR_HW) != 0ULL ?
                                        (lr[slot] >> ICH_LR_PINTID_SHIFT) & 0x1FFFULL : 0ULL);
        }
        lr[slot] = lr_encode(want[w], prio_of(prio, w));
        placed |= 1U << w;
        /* its own copy, evicted this round (the guest changed its priority
         * while listed), is listed again: not pended a second time -- unless
         * it was the HW one and this is not, which must not lose the link. A
         * vINTID is evicted at most once a round. */
        for (u32 j = 0; j < *nev; j++) {
            if (ev[j] == want[w]) {
                *nev -= 1U;
                ev[j] = ev[*nev];
                break;
            }
        }
    }

    u32 all = nwant >= 32U ? ~0U : (1U << nwant) - 1U;
    /* what an Active HW slot turned away goes to its physical INTID, not
     * to a refill: no EOI for it */
    u32 held = vgic_lr_hw_held(lr, nlr, want, nwant, placed, NULL);
    bool left = more || (placed | held) != all || *nev != 0U;

    for (u32 i = 0; i < nlr; i++) {
        if (lr_free(lr[i]))
            lr[i] = 0;
        else if ((lr[i] & ICH_LR_HW) != 0ULL)
            continue;
        else if (left)
            lr[i] |= ICH_LR_EOI;
        else
            lr[i] &= ~ICH_LR_EOI;
    }
    return placed;
}

u32 vgic_lr_hw_held(const u64 *lr, u32 nlr, const u32 *want, u32 nwant, u32 placed,
                    u32 *pintid)
{
    u32 held = 0;

    for (u32 w = 0; w < nwant; w++) {
        for (u32 i = 0; (placed & (1U << w)) == 0U && i < nlr; i++) {
            if ((lr[i] & (ICH_LR_HW | ICH_LR_STATE_ACTIVE)) == (ICH_LR_HW | ICH_LR_STATE_ACTIVE) &&
                (lr[i] & ICH_LR_VINTID_MASK) == (want[w] & 0xFFFFU)) {
                held |= 1U << w;
                if (pintid != NULL)
                    pintid[w] = (u32)(lr[i] >> ICH_LR_PINTID_SHIFT) & 0x1FFFU;
            }
        }
    }
    return held;
}

u32 vgic_want_keep(u32 *want, u8 *prio, u32 *n, u32 cap, u32 w, u8 p)
{
    u32 out = VGIC_WANT_NONE;
    u32 i = *n;

    if (*n == cap) {
        if (cap == 0U || p >= prio[cap - 1U])
            return w;
        out = want[cap - 1U];
        i = cap - 1U;
    } else {
        *n += 1U;
    }
    for (; i > 0U && prio[i - 1U] > p; i--) {
        want[i] = want[i - 1U];
        prio[i] = prio[i - 1U];
    }
    want[i] = w;
    prio[i] = p;
    return out;
}

int vgic_lr_deactivate(u64 *lr, u32 nlr, u32 vintid)
{
    for (u32 i = 0; i < nlr; i++) {
        if ((lr[i] & ICH_LR_VINTID_MASK) == vintid &&
            (lr[i] & ICH_LR_STATE_ACTIVE) != 0ULL) {
            lr[i] &= ~ICH_LR_STATE_ACTIVE;
            return (int)i;
        }
    }
    return -1;
}

u32 vgic_lr_clear(u64 *lr, u32 nlr, u32 base, u32 mask, u64 st, u32 *hw, u32 *nh)
{
    u32 changed = 0U;

    *nh = 0U;
    for (u32 i = 0; i < nlr; i++) {
        u32 id = (u32)(lr[i] & ICH_LR_VINTID_MASK);

        if ((lr[i] & st) == 0ULL || id < base || id - base >= 32U ||
            (mask & (1U << (id - base))) == 0U)
            continue;
        lr[i] &= ~st;
        changed |= 1U << i;
        if (lr_free(lr[i]) && (lr[i] & ICH_LR_HW) != 0ULL) {
            hw[(*nh)++] = VGIC_LR_WANT(id, (lr[i] >> ICH_LR_PINTID_SHIFT) & 0x1FFFU);
            lr[i] = 0ULL;
        }
    }
    return changed;
}

u32 vgic_lr_activate(u64 *lr, u32 nlr, u32 base, u32 mask, const u8 *prio)
{
    u32 act = 0U;

    for (u32 b = 0; b < 32U; b++) {
        u32 id = base + b;
        u32 slot = nlr;

        if ((mask & (1U << b)) == 0U)
            continue;
        for (u32 i = 0; i < nlr; i++) {
            if (!lr_free(lr[i]) && (lr[i] & ICH_LR_VINTID_MASK) == id) {
                slot = i;
                break;
            }
        }
        for (u32 i = 0; slot == nlr && i < nlr; i++) {
            if (lr_free(lr[i]) && (lr[i] & ICH_LR_EOI) == 0ULL) {
                lr[i] = ICH_LR_GROUP1 | ((u64)prio_of(prio, b) << ICH_LR_PRIO_SHIFT) | id;
                slot = i;
            }
        }
        if (slot == nlr || (lr[slot] & ICH_LR_HW) != 0ULL)
            continue;
        lr[slot] |= ICH_LR_STATE_ACTIVE;
        act |= 1U << b;
    }
    return act;
}

u64 vgic_lr_unlink(u64 lr)
{
    if ((lr & ICH_LR_STATE_ACTIVE) == 0ULL)
        return 0ULL;
    return lr & ~(ICH_LR_HW | ICH_LR_STATE_PENDING | (0x1FFFULL << ICH_LR_PINTID_SHIFT));
}

u32 vgic_ap_running_prio(const u32 *ap, u32 nreg, u32 prebits)
{
    for (u32 i = 0; i < nreg; i++) {
        if (ap[i] != 0U)
            return (i * 32U + (u32)__builtin_ctz(ap[i])) << (8U - prebits);
    }
    return 0xFFU;
}

void vgic_lr_cpu_off(u64 *lr, u32 nlr, u32 *pend, u32 *np, u32 *hwact, u32 *nh)
{
    *np = 0;
    *nh = 0;
    for (u32 i = 0; i < nlr; i++) {
        u32 id = (u32)(lr[i] & ICH_LR_VINTID_MASK);
        bool act = (lr[i] & ICH_LR_STATE_ACTIVE) != 0ULL;

        if (id >= VGIC_LR_LPI_BASE) {            /* no active state, never HW */
            if ((lr[i] & ICH_LR_STATE_PENDING) != 0ULL)
                pend[(*np)++] = id;
            lr[i] = 0;
            continue;
        }
        if (lr_free(lr[i]))
            continue;       /* EOIed, its maintenance not taken: still owed a resample */
        if (id < 32U || id >= 1020U) {
            lr[i] = 0;
            continue;
        }
        if ((lr[i] & ICH_LR_STATE_PENDING) != 0ULL)
            pend[(*np)++] = id;
        if ((lr[i] & ICH_LR_HW) != 0ULL) {
            if (act)
                hwact[(*nh)++] = VGIC_LR_WANT(id, (lr[i] >> ICH_LR_PINTID_SHIFT) & 0x1FFFULL);
            lr[i] = 0;
        } else {
            lr[i] = act ? (lr[i] & ~(ICH_LR_STATE_PENDING | ICH_LR_STATE_ACTIVE))
                        : 0ULL;
        }
    }
}

static bool lr_sw_line(u64 lr, u32 *id)
{
    *id = (u32)(lr & ICH_LR_VINTID_MASK);
    return (lr & ICH_LR_HW) == 0ULL && *id >= 32U && *id < 1024U;
}

u32 vgic_lr_completed(const u64 *lr, u32 nlr, u64 *resample, u32 *done)
{
    u32 n = 0, id;

    for (u32 i = 0; i < nlr; i++) {
        if (!lr_free(lr[i]) || (lr[i] & ICH_LR_EOI) == 0ULL ||
            !lr_sw_line(lr[i], &id))
            continue;
        u64 bit = 1ULL << (id % 64U);
        if ((__atomic_fetch_and(&resample[id / 64U], ~bit,
                                __ATOMIC_RELAXED) & bit) != 0ULL)
            done[n++] = id;
    }
    return n;
}

void vgic_lr_mark_resample(u64 *lr, u32 nlr, const u64 *resample)
{
    u32 id;

    for (u32 i = 0; i < nlr; i++)
        if (!lr_free(lr[i]) && lr_sw_line(lr[i], &id) &&
            ((__atomic_load_n(&resample[id / 64U], __ATOMIC_RELAXED) >>
              (id % 64U)) & 1ULL) != 0ULL)
            lr[i] |= ICH_LR_EOI;
}
