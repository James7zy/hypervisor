/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * list-register placement shared by SGIs and SPIs. Pure, so the
 * host covers every rule the live LRs depend on.
 */
#include <vgic_lr.h>
#include "host_test.h"

#define ST_MASK  (3ULL << 62)
#define ACTIVE   (2ULL << 62)
#define VID(lr)  ((unsigned)((lr) & ICH_LR_VINTID_MASK))

void test_vgic_lr_place(void)
{
    u64 lr[3];
    u32 ev[3], nev;

    /* Three free slots, four wanted (SGI 1 and SPIs 40/41/42 in delivery
     * order): the first three go in, the occupied slots carry EOI so a
     * deactivate signals the refill. */
    {
        const u32 want[] = { 1, 40, 41, 42 };
        lr[0] = lr[1] = lr[2] = 0;
        TEST_ASSERT(vgic_lr_place(lr, 3, want, NULL, 4, false, ev, &nev) == 0x7);
        TEST_ASSERT(VID(lr[0]) == 1 && VID(lr[1]) == 40 && VID(lr[2]) == 41);
        TEST_ASSERT((lr[0] & ST_MASK) == ICH_LR_STATE_PENDING);
        TEST_ASSERT((lr[0] & ICH_LR_EOI) && (lr[1] & ICH_LR_EOI) &&
                    (lr[2] & ICH_LR_EOI));
        TEST_ASSERT((lr[1] & ICH_LR_GROUP1) && !(lr[1] & ICH_LR_HW));
    }

    /* The guest deactivated slot 1 (invalid, EOI still set): the leftover
     * goes there; nothing is left, so EOI is cleared everywhere. */
    {
        const u32 want[] = { 42 };
        lr[1] &= ~ST_MASK;
        TEST_ASSERT(vgic_lr_place(lr, 3, want, NULL, 1, false, ev, &nev) == 0x1);
        TEST_ASSERT(VID(lr[0]) == 1 && VID(lr[1]) == 42 && VID(lr[2]) == 41);
        TEST_ASSERT(!(lr[0] & ICH_LR_EOI) && !(lr[1] & ICH_LR_EOI) &&
                    !(lr[2] & ICH_LR_EOI));
    }

    /* Coalesce: an INTID already in a slot takes no second LR. */
    {
        const u32 want[] = { 41 };
        TEST_ASSERT(vgic_lr_place(lr, 3, want, NULL, 1, false, ev, &nev) == 0x1);
        TEST_ASSERT(VID(lr[2]) == 41);
    }

    /* Active-only slot with the same INTID becomes active+pending. */
    {
        const u32 want[] = { 1 };
        lr[0] = (lr[0] & ~ST_MASK) | ACTIVE;
        TEST_ASSERT(vgic_lr_place(lr, 3, want, NULL, 1, false, ev, &nev) == 0x1);
        TEST_ASSERT((lr[0] & ST_MASK) == (ACTIVE | ICH_LR_STATE_PENDING));
    }

    /* Every slot busy with other INTIDs: nothing placed, EOI armed. */
    {
        const u32 want[] = { 3 };
        for (int i = 0; i < 3; i++)
            lr[i] = (lr[i] & ~ST_MASK) | ACTIVE;
        TEST_ASSERT(vgic_lr_place(lr, 3, want, NULL, 1, false, ev, &nev) == 0);
        TEST_ASSERT((lr[0] & ICH_LR_EOI) && (lr[1] & ICH_LR_EOI) &&
                    (lr[2] & ICH_LR_EOI));
    }

    /* Everything placed but the caller holds more beyond its list: the
     * occupied slots still carry EOI. */
    {
        const u32 want[] = { 50 };
        lr[0] = lr[1] = lr[2] = 0;
        TEST_ASSERT(vgic_lr_place(lr, 3, want, NULL, 1, true, ev, &nev) == 0x1);
        TEST_ASSERT(lr[0] & ICH_LR_EOI);
        TEST_ASSERT(lr[1] == 0 && lr[2] == 0);
    }

    /* Nothing wanted: an invalid slot with a stale EOI is zeroed (drops the
     * level maintenance condition). */
    {
        lr[0] = ICH_LR_EOI | 5U;
        lr[1] = lr[2] = 0;
        TEST_ASSERT(vgic_lr_place(lr, 3, NULL, NULL, 0, false, ev, &nev) == 0);
        TEST_ASSERT(lr[0] == 0 && lr[1] == 0 && lr[2] == 0);
    }

    /* a passthrough SPI (want = vINTID | pINTID << 16) goes in
     * hardware-linked: HW=1 and pINTID, so the guest's deactivate releases
     * the physical SPI. Its EOI bit is pINTID bit 9 -- never set, even with
     * leftovers; the software slots still carry EOI. */
    {
        const u32 want[] = { 1, 45U | (100U << 16), 41, 42 };
        lr[0] = lr[1] = lr[2] = 0;
        TEST_ASSERT(vgic_lr_place(lr, 3, want, NULL, 4, false, ev, &nev) == 0x7);
        TEST_ASSERT(VID(lr[1]) == 45 && (lr[1] & ICH_LR_HW));
        TEST_ASSERT(((lr[1] >> ICH_LR_PINTID_SHIFT) & 0x1FFFU) == 100U);
        TEST_ASSERT((lr[1] & ST_MASK) == ICH_LR_STATE_PENDING);
        TEST_ASSERT((lr[1] & ICH_LR_GROUP1) != 0ULL);
        TEST_ASSERT((lr[0] & ICH_LR_EOI) && (lr[2] & ICH_LR_EOI));
        TEST_ASSERT(!(lr[0] & ICH_LR_HW) && !(lr[2] & ICH_LR_HW));

        /* Nothing left: SW slots drop EOI, the HW slot keeps its pINTID. */
        lr[2] &= ~ST_MASK;
        const u32 rest[] = { 42 };
        TEST_ASSERT(vgic_lr_place(lr, 3, rest, NULL, 1, false, ev, &nev) == 0x1);
        TEST_ASSERT(((lr[1] >> ICH_LR_PINTID_SHIFT) & 0x1FFFU) == 100U);
        TEST_ASSERT(!(lr[0] & ICH_LR_EOI) && !(lr[2] & ICH_LR_EOI));
    }

    /* A hardware slot matched by its vINTID alone (coalesce, no second LR). */
    {
        const u32 want[] = { 45U | (100U << 16) };
        lr[0] = ICH_LR_HW | ICH_LR_GROUP1 | (100ULL << ICH_LR_PINTID_SHIFT) |
                ACTIVE | 45U;
        lr[1] = lr[2] = 0;
        TEST_ASSERT(vgic_lr_place(lr, 3, want, NULL, 1, false, ev, &nev) == 0x1);
        TEST_ASSERT(lr[1] == 0 && lr[2] == 0);
        TEST_ASSERT(((lr[0] >> ICH_LR_PINTID_SHIFT) & 0x1FFFU) == 100U);
    }

    /* a software level line (46) in the resample set. After
     * placement its slot carries EOI even with nothing left over; an edge
     * line's (40) and a HW slot's do not. */
    {
        u64 rs[16] = { 0 };
        u32 done[3];
        const u32 want[] = { 40, 46 };

        rs[0] = (1ULL << 46) | (1ULL << 45);
        lr[0] = lr[1] = 0;
        lr[2] = ICH_LR_HW | ICH_LR_GROUP1 | (100ULL << ICH_LR_PINTID_SHIFT) |
                ACTIVE | 45U;            /* HW slot: never touched */
        TEST_ASSERT(vgic_lr_place(lr, 3, want, NULL, 2, false, ev, &nev) == 0x3);
        vgic_lr_mark_resample(lr, 3, rs);
        TEST_ASSERT(VID(lr[0]) == 40 && !(lr[0] & ICH_LR_EOI));
        TEST_ASSERT(VID(lr[1]) == 46 && (lr[1] & ICH_LR_EOI));
        TEST_ASSERT(((lr[2] >> ICH_LR_PINTID_SHIFT) & 0x1FFFU) == 100U);

        /* Still pending/active: not a completion. */
        TEST_ASSERT(vgic_lr_completed(lr, 3, rs, done) == 0);

        /* The guest deactivated both: only the resample line is reported,
         * once -- its bit is taken, a second scan finds nothing. */
        lr[0] &= ~ST_MASK;
        lr[1] &= ~ST_MASK;
        lr[0] |= ICH_LR_EOI;             /* an edge slot left with EOI */
        TEST_ASSERT(vgic_lr_completed(lr, 3, rs, done) == 1 && done[0] == 46);
        TEST_ASSERT(rs[0] == 1ULL << 45);
        TEST_ASSERT(vgic_lr_completed(lr, 3, rs, done) == 0);

        /* A free SW slot without EOI is not a completion either. */
        rs[0] |= 1ULL << 46;
        lr[1] &= ~ICH_LR_EOI;
        TEST_ASSERT(vgic_lr_completed(lr, 3, rs, done) == 0 && rs[0] != 0);
    }

    /* ICC_DIR_EL1 under EOImode=1: Active goes, Pending stays, and only
     * the slot holding that vINTID changes. */
    {
        u64 d[4] = { ACTIVE | ICH_LR_HW | (27ULL << ICH_LR_PINTID_SHIFT) | 27U,
                     ACTIVE | ICH_LR_STATE_PENDING | 3U,
                     ICH_LR_STATE_PENDING | 40U,
                     0 };
        TEST_ASSERT(vgic_lr_deactivate(d, 4, 27) == 0);
        TEST_ASSERT((d[0] & ST_MASK) == 0 && (d[0] & ICH_LR_HW) && VID(d[0]) == 27);
        TEST_ASSERT(vgic_lr_deactivate(d, 4, 3) == 1);
        TEST_ASSERT((d[1] & ST_MASK) == ICH_LR_STATE_PENDING);
        /* Not active (pending only, already deactivated, or absent): no-op. */
        TEST_ASSERT(vgic_lr_deactivate(d, 4, 40) == -1 &&
                    (d[2] & ST_MASK) == ICH_LR_STATE_PENDING);
        TEST_ASSERT(vgic_lr_deactivate(d, 4, 27) == -1);
        TEST_ASSERT(vgic_lr_deactivate(d, 4, 0) == -1 && d[3] == 0);
    }

    /* ICPENDR / ICACTIVER on the list: only the INTIDs in the mask lose
     * that state; a HW slot left Invalid is emptied and its pINTID reported,
     * a SW one keeps vINTID and EOI for the completion. */
    {
        u64 c[4] = { ICH_LR_STATE_PENDING | ICH_LR_HW | (100ULL << ICH_LR_PINTID_SHIFT) | 45U,
                     ACTIVE | ICH_LR_STATE_PENDING | ICH_LR_EOI | 40U,
                     ICH_LR_STATE_PENDING | 41U,
                     ICH_LR_STATE_PENDING | 3U };
        u32 hw[4], nh;

        TEST_ASSERT(vgic_lr_clear(c, 4, 32, (1U << 13) | (1U << 8), ICH_LR_STATE_PENDING,
                                  hw, &nh) == 0x3U);
        TEST_ASSERT(c[0] == 0 && nh == 1 && hw[0] == 100);
        TEST_ASSERT((c[1] & ST_MASK) == ACTIVE && (c[1] & ICH_LR_EOI));
        TEST_ASSERT((c[2] & ST_MASK) == ICH_LR_STATE_PENDING);      /* not in mask */
        TEST_ASSERT((c[3] & ST_MASK) == ICH_LR_STATE_PENDING);      /* SGI, other word */
        TEST_ASSERT(vgic_lr_clear(c, 4, 32, 1U << 8, ACTIVE, hw, &nh) == 0x2U && nh == 0);
        TEST_ASSERT((c[1] & ST_MASK) == 0 && VID(c[1]) == 40 && (c[1] & ICH_LR_EOI));
        TEST_ASSERT(vgic_lr_clear(c, 4, 0, 1U << 3, ICH_LR_STATE_PENDING, hw, &nh) == 0x8U &&
                    (c[3] & ST_MASK) == 0);
        TEST_ASSERT(vgic_lr_clear(c, 4, 32, ~0U, ACTIVE, hw, &nh) == 0);   /* nothing left */
    }

    /* Priorities: the highest (lowest value) wants take the slots, each
     * slot carries its want's priority, ties keep delivery order. */
    {
        u64 lr[3] = { 0, 0, 0 };
        u32 want[4] = { 40, 41, 3, 42 };
        u8 pr[4] = { 0xC0, 0x80, 0xA0, 0x80 };
        TEST_ASSERT(vgic_lr_place(lr, 3, want, pr, 4, false, ev, &nev) == 0xE);
        TEST_ASSERT(VID(lr[0]) == 41 && VID(lr[1]) == 42 && VID(lr[2]) == 3);
        TEST_ASSERT(((lr[0] >> ICH_LR_PRIO_SHIFT) & 0xFF) == 0x80 &&
                    ((lr[2] >> ICH_LR_PRIO_SHIFT) & 0xFF) == 0xA0);
        TEST_ASSERT((lr[0] & ICH_LR_EOI) && (lr[2] & ICH_LR_EOI));   /* 40 left */
        TEST_ASSERT(nev == 0);
        u8 ap[32] = { [5] = 0x60 };
        u64 a[1] = { 0 };
        TEST_ASSERT(vgic_lr_activate(a, 1, 0, 1U << 5, ap) == (1U << 5) &&
                    ((a[0] >> ICH_LR_PRIO_SHIFT) & 0xFF) == 0x60);
    }

    /* Eviction: three slots pending at 0xA0, 0xC0, 0xB0 and a want at 0x80.
     * The lowest (0xC0) goes back to the caller and the want takes its
     * slot; EOI stays armed for it. A want at 0xC0 evicts nothing (a tie
     * is not lower); an active slot is never a victim, however low its
     * priority. */
    {
        u64 e[3];
        const u32 hi[] = { 50 };
        const u8 p80[] = { 0x80 }, pc0[] = { 0xC0 };
        for (u32 i = 0; i < 3U; i++)
            e[i] = ICH_LR_STATE_PENDING | ICH_LR_GROUP1 | (40ULL + i) |
                   ((u64)(i == 0U ? 0xA0 : i == 1U ? 0xC0 : 0xB0) << ICH_LR_PRIO_SHIFT);
        TEST_ASSERT(vgic_lr_place(e, 3, hi, pc0, 1, false, ev, &nev) == 0 && nev == 0);
        TEST_ASSERT(vgic_lr_place(e, 3, hi, p80, 1, false, ev, &nev) == 1);
        TEST_ASSERT(nev == 1 && ev[0] == 41 && VID(e[1]) == 50);
        TEST_ASSERT(((e[1] >> ICH_LR_PRIO_SHIFT) & 0xFF) == 0x80 &&
                    (e[1] & ST_MASK) == ICH_LR_STATE_PENDING);
        TEST_ASSERT((e[0] & ICH_LR_EOI) && (e[1] & ICH_LR_EOI) && (e[2] & ICH_LR_EOI));

        /* two high wants, one listed slot active at 0xF0: they evict the
         * two pending ones (0xB0 first, then 0xA0), never the active. */
        const u32 two[] = { 60, 61 };
        const u8 p2[] = { 0x90, 0x70 };
        e[1] = ACTIVE | ICH_LR_GROUP1 | 50ULL | (0xF0ULL << ICH_LR_PRIO_SHIFT);
        TEST_ASSERT(vgic_lr_place(e, 3, two, p2, 2, false, ev, &nev) == 0x3);
        TEST_ASSERT(nev == 2 && ev[0] == 42 && ev[1] == 40);
        TEST_ASSERT(VID(e[2]) == 61 && VID(e[0]) == 60 && VID(e[1]) == 50 &&
                    (e[1] & ST_MASK) == ACTIVE);

        /* A HW slot and a level slot owing its resample EOI are pending
         * too: evicted by vINTID alone (no pINTID bits), the new entry
         * fresh -- no HW, EOI only because 45 now waits. */
        e[0] = ICH_LR_STATE_PENDING | ICH_LR_GROUP1 | ICH_LR_HW |
               (100ULL << ICH_LR_PINTID_SHIFT) | 45ULL | (0xA0ULL << ICH_LR_PRIO_SHIFT);
        e[2] = ICH_LR_STATE_PENDING | ICH_LR_GROUP1 | ICH_LR_EOI | 46ULL |
               (0xB0ULL << ICH_LR_PRIO_SHIFT);
        const u32 w2[] = { 70, 71 };
        const u8 q2[] = { 0x80, 0x90 };
        TEST_ASSERT(vgic_lr_place(e, 3, w2, q2, 2, false, ev, &nev) == 0x3);
        TEST_ASSERT(nev == 2 && ev[0] == 46 && ev[1] == 45);
        TEST_ASSERT(VID(e[2]) == 70 && VID(e[0]) == 71 && !(e[0] & ICH_LR_HW) &&
                    (e[0] & ICH_LR_EOI) && (e[2] & ICH_LR_EOI));

        /* The guest raised X (80) from 0xC0 to 0x90 while it was listed and
         * X arrives again: the want at 0x80 goes first and evicts the
         * listed X, X at 0x90 then takes Y's slot -- and X must not also
         * go back pended. */
        const u32 w3[] = { 81, 80 };
        const u8 q3[] = { 0x80, 0x90 };
        e[0] = ICH_LR_STATE_PENDING | ICH_LR_GROUP1 | 80ULL | (0xC0ULL << ICH_LR_PRIO_SHIFT);
        e[1] = ICH_LR_STATE_PENDING | ICH_LR_GROUP1 | 82ULL | (0xB0ULL << ICH_LR_PRIO_SHIFT);
        e[2] = ACTIVE | ICH_LR_GROUP1 | 83ULL | (0xF0ULL << ICH_LR_PRIO_SHIFT);
        TEST_ASSERT(vgic_lr_place(e, 3, w3, q3, 2, false, ev, &nev) == 0x3);
        TEST_ASSERT(VID(e[0]) == 80 || VID(e[1]) == 80);
        TEST_ASSERT(VID(e[0]) == 81 || VID(e[1]) == 81);
        TEST_ASSERT(nev == 1 && ev[0] == 82);
    }

    /* Best-N selection: kept in priority order, ties in offer order; full,
     * a better one pushes the last out, an equal or worse one is turned
     * away. */
    {
        u32 w[3], n = 0;
        u8 p[3];
        TEST_ASSERT(vgic_want_keep(w, p, &n, 3, 40, 0xA0) == VGIC_WANT_NONE);
        TEST_ASSERT(vgic_want_keep(w, p, &n, 3, 41, 0xA0) == VGIC_WANT_NONE);
        TEST_ASSERT(vgic_want_keep(w, p, &n, 3, 42, 0xC0) == VGIC_WANT_NONE);
        TEST_ASSERT(n == 3 && w[0] == 40 && w[1] == 41 && w[2] == 42);
        TEST_ASSERT(vgic_want_keep(w, p, &n, 3, 43, 0xC0) == 43);     /* tie: no */
        TEST_ASSERT(vgic_want_keep(w, p, &n, 3, 44, 0x80) == 42);
        TEST_ASSERT(n == 3 && w[0] == 44 && w[1] == 40 && w[2] == 41 && p[0] == 0x80);
        TEST_ASSERT(vgic_want_keep(w, p, &n, 3, 45, 0xA0) == 45);     /* tie last */
        TEST_ASSERT(vgic_want_keep(w, p, &n, 3, 46, 0x90) == 41);
        TEST_ASSERT(w[0] == 44 && w[1] == 46 && w[2] == 40);
    }

    /* ISACTIVER: a listed copy gains Active, else an empty slot takes an
     * Active-only one; a HW slot, a slot owing a completion and a full
     * list are left alone. */
    {
        u64 a[3] = { ICH_LR_STATE_PENDING | 40U,
                     ICH_LR_EOI | 46U,                  /* completion owed */
                     ICH_LR_STATE_PENDING | ICH_LR_HW | (100ULL << ICH_LR_PINTID_SHIFT) | 45U };

        TEST_ASSERT(vgic_lr_activate(a, 3, 32, (1U << 8) | (1U << 13) | (1U << 9), NULL) == (1U << 8));
        TEST_ASSERT((a[0] & ST_MASK) == (ACTIVE | ICH_LR_STATE_PENDING));
        TEST_ASSERT(a[1] == (ICH_LR_EOI | 46U));        /* 41 found no slot */
        TEST_ASSERT((a[2] & ST_MASK) == ICH_LR_STATE_PENDING);
        a[1] = 0;
        TEST_ASSERT(vgic_lr_activate(a, 3, 0, 1U << 23, NULL) == (1U << 23));
        TEST_ASSERT((a[1] & ST_MASK) == ACTIVE && VID(a[1]) == 23 &&
                    (a[1] & (ICH_LR_HW | ICH_LR_EOI)) == 0 && (a[1] & ICH_LR_GROUP1));
        TEST_ASSERT(vgic_lr_activate(a, 3, 32, 1U << 10, NULL) == 0);   /* full list */
    }

    /* Running priority from the active-priority bits: idle reads 0xFF; the
     * lowest set bit wins, across registers, scaled by the preemption bits. */
    {
        u32 ap[4] = { 0, 0, 0, 0 };
        TEST_ASSERT(vgic_ap_running_prio(ap, 1, 5) == 0xFF);
        ap[0] = 1U << 20;                         /* 0xA0 with 5 bits */
        TEST_ASSERT(vgic_ap_running_prio(ap, 1, 5) == 0xA0);
        ap[0] |= 1U << 2;                         /* 0x10 preempted it */
        TEST_ASSERT(vgic_ap_running_prio(ap, 1, 5) == 0x10);
        ap[0] = 0;
        ap[2] = 1U << 1;                          /* bit 65 of 7 bits: 0x82 */
        TEST_ASSERT(vgic_ap_running_prio(ap, 4, 7) == 0x82);
    }

    /* CPU_OFF: pending SPIs are handed on, an Active HW one's pINTID is
     * released, an Active SW slot keeps its EOI with State 0 (a resample
     * completion), a pending LPI is kept for the vCPU, SGIs are dropped. */
    {
        u64 c[3] = { ICH_LR_STATE_PENDING | ICH_LR_HW |
                         (100ULL << ICH_LR_PINTID_SHIFT) | 45U,
                     ACTIVE | ICH_LR_STATE_PENDING | ICH_LR_EOI | 46U,
                     ICH_LR_STATE_PENDING | 3U };
        u32 pend[3], hw[3], np, nh, done[3];
        u64 rs[16] = { 0 };

        vgic_lr_cpu_off(c, 3, pend, &np, hw, &nh);
        TEST_ASSERT(np == 2 && pend[0] == 45 && pend[1] == 46 && nh == 0);
        TEST_ASSERT(c[0] == 0 && c[2] == 0);
        TEST_ASSERT((c[1] & ST_MASK) == 0 && (c[1] & ICH_LR_EOI) && VID(c[1]) == 46);
        rs[0] = 1ULL << 46;
        TEST_ASSERT(vgic_lr_completed(c, 3, rs, done) == 1 && done[0] == 46);

        c[0] = ACTIVE | ICH_LR_HW | (100ULL << ICH_LR_PINTID_SHIFT) | 45U;
        c[1] = ICH_LR_STATE_PENDING | 46U;         /* pending SW: no EOI kept */
        c[2] = ICH_LR_STATE_PENDING | 9000U;       /* a pending LPI: kept */
        vgic_lr_cpu_off(c, 3, pend, &np, hw, &nh);
        TEST_ASSERT(nh == 1 && hw[0] == 100 && np == 2 && pend[0] == 46 && pend[1] == 9000);
        TEST_ASSERT(c[0] == 0 && c[1] == 0 && c[2] == 0);
        c[0] = ICH_LR_EOI | 8192U;                 /* an LPI slot with no state */
        c[1] = 0;
        c[2] = ICH_LR_STATE_PENDING | 3U;          /* an SGI: dropped */
        vgic_lr_cpu_off(c, 3, pend, &np, hw, &nh);
        TEST_ASSERT(np == 0 && nh == 0 && c[0] == 0 && c[2] == 0);
    }
}
