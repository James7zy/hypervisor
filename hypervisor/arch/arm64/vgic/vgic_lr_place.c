/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * List-register placement shared by virtual SGIs and SPIs (HV-042/ARM,
 * ADR-0033; generalizes the M11 C T2 SGI placement). Pure -- no sysregs --
 * so tests/host covers it. For each wanted vINTID, in delivery order:
 *   - already in a slot (pending and/or active): OR in Pending -- edges
 *     coalesce, and one vINTID must never sit in two LRs;
 *   - else a free slot (State == 0): inject (software, Group 1, 0xA0);
 *   - else: leave it to the caller.
 * While anything is left (or the caller holds more), the occupied slots
 * carry EOI: the guest's deactivate raises the maintenance PPI, whose flush
 * refills the slot. Not NPIE: NPIE stays asserted while every slot is
 * active-only with nothing injectable -- a level storm that starves the
 * guest. Free slots are rewritten as 0, which also drops a stale EOI.
 * Software (HW=0) entries only: the EOI bit shares bits with pINTID.
 */
#include "vgic_lr.h"

static u64 lr_encode(u32 intid)
{
    return ICH_LR_STATE_PENDING | ICH_LR_GROUP1 |
           ((u64)0xA0 << ICH_LR_PRIO_SHIFT) |
           ((u64)intid & ICH_LR_VINTID_MASK);
}

static bool lr_free(u64 lr)
{
    return (lr >> 62) == 0ULL;
}

u32 vgic_lr_place(u64 *lr, u32 nlr, const u32 *want, u32 nwant, bool more)
{
    u32 placed = 0;

    for (u32 w = 0; w < nwant; w++) {
        for (u32 i = 0; i < nlr; i++) {
            if (!lr_free(lr[i]) && (lr[i] & ICH_LR_VINTID_MASK) == want[w]) {
                lr[i] |= ICH_LR_STATE_PENDING;
                placed |= 1U << w;
                break;
            }
        }
        if (placed & (1U << w))
            continue;
        for (u32 i = 0; i < nlr; i++) {
            if (lr_free(lr[i])) {
                lr[i] = lr_encode(want[w]);
                placed |= 1U << w;
                break;
            }
        }
    }

    u32 all = nwant >= 32U ? ~0U : (1U << nwant) - 1U;
    bool left = more || placed != all;

    for (u32 i = 0; i < nlr; i++) {
        if (lr_free(lr[i]))
            lr[i] = 0;
        else if (left)
            lr[i] |= ICH_LR_EOI;
        else
            lr[i] &= ~ICH_LR_EOI;
    }
    return placed;
}
