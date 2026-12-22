/* SPDX-License-Identifier: BSD-3-Clause */
/* The vLAPIC register model (arch/x86/common/vlapic.c). */
#include "../../hypervisor/arch/x86/common/vlapic.h"
#include "host_test.h"
#include <stddef.h>
#include <stdlib.h>
#include <threads.h>
#include <time.h>

int tests_run, tests_failed;

static u32 rd(struct x86_vlapic *l, u32 off) { return vlapic_read(l, off, 4, 0); }
static int wr(struct x86_vlapic *l, u32 off, u32 v) { return vlapic_write(l, off, 4, v, 0); }
static bool bit(struct x86_vlapic *l, u32 base, u32 vec)
{
    return (rd(l, base + (vec >> 5) * 0x10U) >> (vec & 31)) & 1U;
}

static void reset_case(void)
{
    struct x86_vlapic l;

    vlapic_reset(&l, 3, 0);
    TEST_ASSERT(rd(&l, 0x020) == 3U << 24);
    TEST_ASSERT(rd(&l, 0x030) == 0x00050014U);
    TEST_ASSERT(rd(&l, 0x0F0) == 0xFFU);              /* software-disabled */
    TEST_ASSERT(rd(&l, 0x0E0) == 0xFFFFFFFFU);
    for (u32 i = 0; i < VLAPIC_NLVT; i++)
        TEST_ASSERT(rd(&l, 0x320 + i * 0x10) == 1U << 16);
    /* Disabled: nothing is accepted, LVT masks cannot be cleared. */
    TEST_ASSERT(!vlapic_accept(&l, 0x40));
    wr(&l, 0x320, 0x30);
    TEST_ASSERT(rd(&l, 0x320) == 0x10030U);
    wr(&l, 0x0F0, 0x1FF);
    wr(&l, 0x320, 0x30);
    TEST_ASSERT(rd(&l, 0x320) == 0x30U);
    /* Disabling again masks every LVT. */
    wr(&l, 0x0F0, 0xFF);
    TEST_ASSERT(rd(&l, 0x320) == 0x10030U);
}

static void access_case(void)
{
    struct x86_vlapic l;

    vlapic_reset(&l, 0, 0);
    wr(&l, 0x0F0, 0x1FF);
    /* Only aligned 4-byte accesses count. */
    TEST_ASSERT(vlapic_write(&l, 0x080, 2, 0x50, 0) == 0 && rd(&l, 0x080) == 0);
    TEST_ASSERT(vlapic_write(&l, 0x084, 4, 0x50, 0) == 0 && rd(&l, 0x080) == 0);
    wr(&l, 0x080, 0x150);
    TEST_ASSERT(rd(&l, 0x080) == 0x50U && vlapic_read(&l, 0x080, 1, 0) == 0);
    /* Read-only registers ignore writes. */
    wr(&l, 0x020, 0x7000000);
    wr(&l, 0x030, 0);
    wr(&l, 0x0A0, 0xFF);
    wr(&l, 0x200, 0xFFFFFFFFU);
    wr(&l, 0x100, 0xFFFFFFFFU);
    TEST_ASSERT(rd(&l, 0x020) == 0 && rd(&l, 0x030) == 0x00050014U);
    TEST_ASSERT(rd(&l, 0x200) == 0 && rd(&l, 0x100) == 0);
    TEST_ASSERT(rd(&l, 0x0A0) == 0x50U);
    /* Reserved / read-only bits are dropped. */
    wr(&l, 0x350, 0xFFFFFFFFU);
    TEST_ASSERT(rd(&l, 0x350) == 0x0001A7FFU);
    wr(&l, 0x0E0, 0);
    TEST_ASSERT(rd(&l, 0x0E0) == 0x0FFFFFFFU);
    wr(&l, 0x0D0, 0xFFFFFFFFU);
    TEST_ASSERT(rd(&l, 0x0D0) == 0xFF000000U);
    wr(&l, 0x310, 0);
    TEST_ASSERT(wr(&l, 0x300, 0xFFFFFFFFU) == 1 && rd(&l, 0x300) == 0x000CCFFFU);
    wr(&l, 0x0F0, 0xFFFFFFFFU);
    TEST_ASSERT(rd(&l, 0x0F0) == 0x3FFU);
}

static void priority_case(void)
{
    struct x86_vlapic l;

    vlapic_reset(&l, 0, 0);
    wr(&l, 0x0F0, 0x1FF);
    TEST_ASSERT(vlapic_pending(&l) == -1);
    TEST_ASSERT(!vlapic_accept(&l, 15));               /* < 16: dropped */
    TEST_ASSERT(vlapic_accept(&l, 0x41) && vlapic_accept(&l, 0x61));
    TEST_ASSERT(bit(&l, 0x200, 0x41) && bit(&l, 0x200, 0x61));
    TEST_ASSERT(vlapic_pending(&l) == 0x61);           /* highest first */
    vlapic_drain(&l);
    vlapic_ack(&l, 0x61);
    TEST_ASSERT(!bit(&l, 0x200, 0x61) && bit(&l, 0x100, 0x61));
    TEST_ASSERT(vlapic_ppr(&l) == 0x60U);
    wr(&l, 0x080, 0x65);                               /* same class as ISR: TPR */
    TEST_ASSERT(vlapic_ppr(&l) == 0x65U);
    wr(&l, 0x080, 0);
    TEST_ASSERT(vlapic_pending(&l) == -1);             /* 0x41 below PPR */
    TEST_ASSERT(vlapic_accept(&l, 0x6F));
    TEST_ASSERT(vlapic_pending(&l) == -1);             /* same class: blocked */
    TEST_ASSERT(vlapic_accept(&l, 0x70));
    TEST_ASSERT(vlapic_pending(&l) == 0x70);           /* nests */
    vlapic_drain(&l);
    vlapic_ack(&l, 0x70);
    wr(&l, 0x0B0, 0);                                  /* EOI ends 0x70 */
    TEST_ASSERT(!bit(&l, 0x100, 0x70) && bit(&l, 0x100, 0x61));
    TEST_ASSERT(vlapic_pending(&l) == -1);
    wr(&l, 0x0B0, 0);                                  /* then 0x61 */
    TEST_ASSERT(rd(&l, 0x100 + 3 * 0x10) == 0 && vlapic_ppr(&l) == 0);
    TEST_ASSERT(vlapic_pending(&l) == 0x6F);
    /* TPR: PPR is TPR when its class is at least ISR's. */
    wr(&l, 0x080, 0x75);
    TEST_ASSERT(vlapic_ppr(&l) == 0x75U && vlapic_pending(&l) == -1);
    vlapic_drain(&l);
    vlapic_ack(&l, 0x6F);
    TEST_ASSERT(vlapic_ppr(&l) == 0x75U);
    wr(&l, 0x080, 0x55);
    TEST_ASSERT(vlapic_ppr(&l) == 0x60U);
    wr(&l, 0x0B0, 0);
    TEST_ASSERT(vlapic_ppr(&l) == 0x55U && vlapic_pending(&l) == -1);  /* 0x41 */
    wr(&l, 0x080, 0x40);
    TEST_ASSERT(vlapic_pending(&l) == -1);             /* same class as TPR */
    wr(&l, 0x080, 0);
    TEST_ASSERT(vlapic_pending(&l) == 0x41);
    /* EOI with nothing in service changes nothing. */
    wr(&l, 0x0B0, 0);
    TEST_ASSERT(bit(&l, 0x200, 0x41));
    /* Software-disabled: what it holds is still delivered, nothing new
     * is accepted. */
    wr(&l, 0x0F0, 0xFF);
    TEST_ASSERT(vlapic_pending(&l) == 0x41 && !vlapic_accept(&l, 0x50));
}

static void flush_case(void)
{
    struct x86_vlapic l;
    bool win;

    vlapic_reset(&l, 0, 0);
    wr(&l, 0x0F0, 0x1FF);
    win = true;
    TEST_ASSERT(vlapic_flush(&l, true, false, false, &win) == -1 && !win);  /* nothing */
    vlapic_accept(&l, 0x50);
    /* IF = 0, the shadow, a queued event: window, nothing taken. */
    TEST_ASSERT(vlapic_flush(&l, false, false, false, &win) == -1 && win);
    TEST_ASSERT(vlapic_flush(&l, true, true, false, &win) == -1 && win);
    TEST_ASSERT(vlapic_flush(&l, true, false, true, &win) == -1 && win);
    TEST_ASSERT(bit(&l, 0x200, 0x50) && !bit(&l, 0x100, 0x50));
    /* Can take it: injected and acked, no window. */
    TEST_ASSERT(vlapic_flush(&l, true, false, false, &win) == 0x50 && !win);
    TEST_ASSERT(!bit(&l, 0x200, 0x50) && bit(&l, 0x100, 0x50));
    /* The highest goes first; the rest wait for its EOI, with no window. */
    vlapic_accept(&l, 0x30);
    vlapic_accept(&l, 0x70);
    vlapic_accept(&l, 0x80);
    TEST_ASSERT(vlapic_flush(&l, true, false, false, &win) == 0x80 && !win);
    TEST_ASSERT(vlapic_flush(&l, false, false, false, &win) == -1 && !win);
    wr(&l, 0x0B0, 0);                                  /* 0x80 ends: 0x70 above 0x50 */
    TEST_ASSERT(vlapic_flush(&l, false, false, false, &win) == -1 && win);
    TEST_ASSERT(vlapic_flush(&l, true, false, false, &win) == 0x70 && !win);
    /* Below TPR: held, no window. */
    wr(&l, 0x080, 0x40);
    wr(&l, 0x0B0, 0);
    wr(&l, 0x0B0, 0);
    TEST_ASSERT(vlapic_flush(&l, false, false, false, &win) == -1 && !win);
    TEST_ASSERT(bit(&l, 0x200, 0x30));
}

static void overlap_case(void)
{
    const u64 a = VLAPIC_GPA;

    TEST_ASSERT(vlapic_overlaps(a, 1) && vlapic_overlaps(a + 0xFFF, 1));
    TEST_ASSERT(vlapic_overlaps(a - 0x1000, 0x1001) && vlapic_overlaps(0, ~0ULL));
    TEST_ASSERT(!vlapic_overlaps(a - 0x1000, 0x1000) && !vlapic_overlaps(a + 0x1000, 0x1000));
    TEST_ASSERT(!vlapic_overlaps(a + 0x1000, ~0ULL - a - 0x1000));
}

/* Destination matching (SDM 10.6.2): a sends with ICR `lo` / `hi`. */
static bool hits(struct x86_vlapic *a, struct x86_vlapic *d, u32 lo, u32 hi)
{
    wr(a, 0x310, hi);
    TEST_ASSERT(wr(a, 0x300, lo) == 1);                /* the low word sends */
    struct vlapic_ipi ipi = vlapic_icr(a);

    return vlapic_ipi_hits(&ipi, a, d);
}

static void icr_case(void)
{
    struct x86_vlapic a, b;

    vlapic_reset(&a, 0, 0);
    vlapic_reset(&b, 1, 0);
    TEST_ASSERT((rd(&a, 0x300) & (1U << 12)) == 0);    /* delivery idle */
    wr(&a, 0x310, 0x01000000U);
    wr(&a, 0x300, (5U << 8) | (1U << 11) | (1U << 14) | (3U << 18) | 0x30);
    struct vlapic_ipi ipi = vlapic_icr(&a);
    TEST_ASSERT(ipi.vector == 0x30 && ipi.mode == 5 && ipi.shorthand == 3);
    TEST_ASSERT(ipi.dest == 1 && ipi.logical && !ipi.x2apic);
    /* Shorthands: self, all, all but self. */
    TEST_ASSERT(hits(&a, &a, (1U << 18) | 0x40, 0) && !hits(&a, &b, (1U << 18) | 0x40, 0));
    TEST_ASSERT(hits(&a, &a, (2U << 18) | 0x40, 0) && hits(&a, &b, (2U << 18) | 0x40, 0));
    TEST_ASSERT(!hits(&a, &a, (3U << 18) | 0x40, 0) && hits(&a, &b, (3U << 18) | 0x40, 0));
    /* Physical: the 8-bit ID, 0xFF to everyone. */
    TEST_ASSERT(hits(&a, &b, 0x40, 1U << 24) && !hits(&a, &a, 0x40, 1U << 24));
    TEST_ASSERT(hits(&a, &a, 0x40, 0xFFU << 24) && hits(&a, &b, 0x40, 0xFFU << 24));
    TEST_ASSERT(!hits(&a, &b, 0x40, 2U << 24));
    TEST_ASSERT(hits(&a, &b, (1U << 11) | 0x40, 0xFFU << 24));        /* logical broadcast */
    /* Logical flat: LDR bits against the 8-bit mask. */
    wr(&a, 0x0D0, 0x01000000U);
    wr(&b, 0x0D0, 0x02000000U);
    TEST_ASSERT(hits(&a, &b, (1U << 11) | 0x40, 0x02U << 24) && !hits(&a, &a, (1U << 11) | 0x40, 0x02U << 24));
    TEST_ASSERT(hits(&a, &a, (1U << 11) | 0x40, 0x03U << 24) && hits(&a, &b, (1U << 11) | 0x40, 0x03U << 24));
    /* Logical cluster: same cluster nibble, then member bits. */
    wr(&b, 0x0E0, 0x0FFFFFFFU);
    wr(&b, 0x0D0, 0x21000000U);
    TEST_ASSERT(hits(&a, &b, (1U << 11) | 0x40, 0x21U << 24) && hits(&a, &b, (1U << 11) | 0x40, 0x23U << 24));
    TEST_ASSERT(!hits(&a, &b, (1U << 11) | 0x40, 0x11U << 24) && !hits(&a, &b, (1U << 11) | 0x40, 0x22U << 24));
}

static void x2apic_case(void)
{
    struct x86_vlapic a, b;
    u64 v;

    vlapic_reset(&a, 0, 0);
    vlapic_reset(&b, 17, 0);
    TEST_ASSERT(vlapic_apic_base(&a) == 0xFEE00900ULL && vlapic_apic_base(&b) == 0xFEE00800ULL);
    TEST_ASSERT(vlapic_msr(&a, 0x802, false, &v, 0) == -1);        /* xAPIC mode */
    /* Base changes and disabling are refused; BSP is ignored on write. */
    TEST_ASSERT(vlapic_set_apic_base(&a, 0xFED00800ULL) == -1);
    TEST_ASSERT(vlapic_set_apic_base(&a, 0xFEE00000ULL) == -1);
    TEST_ASSERT(vlapic_set_apic_base(&a, 0xFEE00801ULL) == -1);
    TEST_ASSERT(vlapic_set_apic_base(&a, 0xFEE00800ULL) == 0 && !a.x2apic);
    TEST_ASSERT(vlapic_set_apic_base(&a, 0xFEE00D00ULL) == 0 && a.x2apic);
    TEST_ASSERT(vlapic_apic_base(&a) == 0xFEE00D00ULL);
    TEST_ASSERT(vlapic_set_apic_base(&a, 0xFEE00900ULL) == -1 && a.x2apic);  /* back: illegal */
    TEST_ASSERT(vlapic_set_apic_base(&b, 0xFEE00C00ULL) == 0);
    /* ID and the derived LDR: cluster ID >> 4, member bit 1 << (ID & 15). */
    TEST_ASSERT(vlapic_msr(&b, 0x802, false, &v, 0) == 0 && v == 17);
    TEST_ASSERT(vlapic_msr(&b, 0x80D, false, &v, 0) == 0 && v == 0x10002ULL);
    TEST_ASSERT(vlapic_msr(&a, 0x80D, false, &v, 0) == 0 && v == 0x1ULL);
    /* #GP: read-only written, write-only read, absent registers, non-zero
     * EOI / ESR, reserved upper bits. */
    v = 5;
    TEST_ASSERT(vlapic_msr(&a, 0x802, true, &v, 0) == -1 && vlapic_msr(&a, 0x803, true, &v, 0) == -1);
    TEST_ASSERT(vlapic_msr(&a, 0x80A, true, &v, 0) == -1 && vlapic_msr(&a, 0x80D, true, &v, 0) == -1);
    TEST_ASSERT(vlapic_msr(&a, 0x820, true, &v, 0) == -1 && vlapic_msr(&a, 0x839, true, &v, 0) == -1);
    TEST_ASSERT(vlapic_msr(&a, 0x80B, false, &v, 0) == -1 && vlapic_msr(&a, 0x83F, false, &v, 0) == -1);
    TEST_ASSERT(vlapic_msr(&a, 0x80E, false, &v, 0) == -1 && vlapic_msr(&a, 0x831, false, &v, 0) == -1);
    TEST_ASSERT(vlapic_msr(&a, 0x82F, false, &v, 0) == -1 && vlapic_msr(&a, 0x809, false, &v, 0) == -1);
    TEST_ASSERT(vlapic_msr(&a, 0x80B, true, &v, 0) == -1 && vlapic_msr(&a, 0x828, true, &v, 0) == -1);
    v = 1ULL << 32;
    TEST_ASSERT(vlapic_msr(&a, 0x808, true, &v, 0) == -1);
    v = 0;                                             /* ESR: write 0, read */
    TEST_ASSERT(vlapic_msr(&a, 0x828, true, &v, 0) == 0 && vlapic_msr(&a, 0x828, false, &v, 0) == 0);
    TEST_ASSERT(vlapic_msr(&a, 0x900, false, &v, 0) == -1);
    /* Through the MSRs: SVR, TPR, PPR, a self-IPI by SELF_IPI and its EOI. */
    v = 0x1FF;
    TEST_ASSERT(vlapic_msr(&a, 0x80F, true, &v, 0) == 0);
    v = 0x20;
    TEST_ASSERT(vlapic_msr(&a, 0x808, true, &v, 0) == 0);
    TEST_ASSERT(vlapic_msr(&a, 0x808, false, &v, 0) == 0 && v == 0x20);
    v = 0x145;                                         /* bits 31:8 reserved */
    TEST_ASSERT(vlapic_msr(&a, 0x83F, true, &v, 0) == -1 && vlapic_pending(&a) == -1);
    v = 0x45;
    TEST_ASSERT(vlapic_msr(&a, 0x83F, true, &v, 0) == 0 && vlapic_pending(&a) == 0x45);
    TEST_ASSERT(vlapic_msr(&a, 0x830, false, &v, 0) == 0 && v == 0);  /* ICR untouched */
    vlapic_drain(&a);
    vlapic_ack(&a, 0x45);
    TEST_ASSERT(vlapic_msr(&a, 0x80A, false, &v, 0) == 0 && v == 0x40);
    TEST_ASSERT(vlapic_msr(&a, 0x810 + 2, false, &v, 0) == 0 && v == 0x20);   /* ISR[95:64] */
    v = 0;
    TEST_ASSERT(vlapic_msr(&a, 0x80B, true, &v, 0) == 0 && vlapic_ppr(&a) == 0x20);
    /* The 64-bit ICR: destination in [63:32]; writing it sends. */
    v = (17ULL << 32) | 0x46;
    TEST_ASSERT(vlapic_msr(&a, 0x830, true, &v, 0) == 1);
    TEST_ASSERT(vlapic_msr(&a, 0x830, false, &v, 0) == 0 && v == ((17ULL << 32) | 0x46));
    struct vlapic_ipi ipi = vlapic_icr(&a);
    TEST_ASSERT(ipi.x2apic && ipi.dest == 17 && vlapic_ipi_hits(&ipi, &a, &b) && !vlapic_ipi_hits(&ipi, &a, &a));
    v = (0xFFFFFFFFULL << 32) | 0x46;                  /* broadcast */
    vlapic_msr(&a, 0x830, true, &v, 0);
    ipi = vlapic_icr(&a);
    TEST_ASSERT(vlapic_ipi_hits(&ipi, &a, &a) && vlapic_ipi_hits(&ipi, &a, &b));
    v = (0xFFULL << 32) | 0x46;                        /* x2APIC: 0xFF is an ID */
    vlapic_msr(&a, 0x830, true, &v, 0);
    ipi = vlapic_icr(&a);
    TEST_ASSERT(!vlapic_ipi_hits(&ipi, &a, &a) && !vlapic_ipi_hits(&ipi, &a, &b));
    v = (0xFFFFFFFFULL << 32) | (1U << 11) | 0x46;     /* logical broadcast */
    vlapic_msr(&a, 0x830, true, &v, 0);
    ipi = vlapic_icr(&a);
    TEST_ASSERT(vlapic_ipi_hits(&ipi, &a, &b));
    v = (0x10002ULL << 32) | (1U << 11) | 0x46;        /* logical cluster 1, member 1 */
    vlapic_msr(&a, 0x830, true, &v, 0);
    ipi = vlapic_icr(&a);
    TEST_ASSERT(vlapic_ipi_hits(&ipi, &a, &b) && !vlapic_ipi_hits(&ipi, &a, &a));
    v = (0x00002ULL << 32) | (1U << 11) | 0x46;        /* cluster 0: not b */
    vlapic_msr(&a, 0x830, true, &v, 0);
    ipi = vlapic_icr(&a);
    TEST_ASSERT(!vlapic_ipi_hits(&ipi, &a, &b));
    /* The timer through the MSRs: LVT and initial count. */
    v = 0x20050;
    TEST_ASSERT(vlapic_msr(&a, 0x832, true, &v, 0) == 0);
    v = 10;
    TEST_ASSERT(vlapic_msr(&a, 0x838, true, &v, 100) == 0 && a.timer_dl != 0);
    TEST_ASSERT(vlapic_msr(&a, 0x839, false, &v, 100) == 0 && v != 0);
}

static void timer_case(void)
{
    struct x86_vlapic l;
    const u32 dcr[8] = { 0x0, 0x1, 0x2, 0x3, 0x8, 0x9, 0xA, 0xB };
    const u32 shift[8] = { 1, 2, 3, 4, 5, 6, 7, 0 };

    vlapic_reset(&l, 0, 0);
    wr(&l, 0x0F0, 0x1FF);
    for (u32 i = 0; i < 8; i++) {                      /* DCR -> divide */
        wr(&l, 0x3E0, dcr[i]);
        vlapic_write(&l, 0x380, 4, 100, 1000);
        TEST_ASSERT(l.timer_dl == 1000 + (100ULL << shift[i]));
    }
    /* One-shot, divide 2: current count runs down at TSC / 2. */
    wr(&l, 0x3E0, 0x0);
    wr(&l, 0x320, 0x40);
    vlapic_write(&l, 0x380, 4, 500, 1000);
    TEST_ASSERT(l.timer_dl == 2000 && vlapic_read(&l, 0x380, 4, 1000) == 500);
    TEST_ASSERT(vlapic_read(&l, 0x390, 4, 1000) == 500);
    TEST_ASSERT(vlapic_read(&l, 0x390, 4, 1600) == 200);
    TEST_ASSERT(vlapic_read(&l, 0x390, 4, 2000) == 0);
    vlapic_timer_expire(&l, 1999);                     /* early: nothing */
    TEST_ASSERT(l.timer_dl == 2000 && vlapic_pending(&l) == -1);
    vlapic_timer_expire(&l, 2005);                     /* fires once, stops */
    TEST_ASSERT(l.timer_dl == 0 && vlapic_pending(&l) == 0x40);
    vlapic_drain(&l);
    vlapic_ack(&l, 0x40);
    wr(&l, 0x0B0, 0);
    vlapic_timer_expire(&l, 3000);                     /* stale: nothing */
    TEST_ASSERT(vlapic_pending(&l) == -1 && vlapic_read(&l, 0x390, 4, 3000) == 0);
    /* Initial count 0 stops it. */
    vlapic_write(&l, 0x380, 4, 500, 4000);
    vlapic_write(&l, 0x380, 4, 0, 4100);
    TEST_ASSERT(l.timer_dl == 0 && vlapic_read(&l, 0x390, 4, 4100) == 0);
    /* Masked: no vector, the timer still runs out. */
    wr(&l, 0x320, 0x10040);
    vlapic_write(&l, 0x380, 4, 10, 5000);
    vlapic_timer_expire(&l, 5020);
    TEST_ASSERT(l.timer_dl == 0 && vlapic_pending(&l) == -1);
    /* Periodic: re-arms by one period; far behind, from now. */
    wr(&l, 0x320, 0x20041);
    vlapic_write(&l, 0x380, 4, 50, 6000);              /* period 100 */
    vlapic_timer_expire(&l, 6110);
    TEST_ASSERT(l.timer_dl == 6200 && vlapic_pending(&l) == 0x41);
    vlapic_timer_expire(&l, 6950);
    TEST_ASSERT(l.timer_dl == 7050);
    /* Changing the mode stops it. */
    wr(&l, 0x320, 0x00041);
    TEST_ASSERT(l.timer_dl == 0);
    vlapic_write(&l, 0x380, 4, 50, 8000);
    wr(&l, 0x320, 0x10041);                            /* same mode, masked */
    TEST_ASSERT(l.timer_dl == 8100);
    /* TSC-deadline: the MSR arms; the initial count is ignored. */
    TEST_ASSERT(vlapic_tsc_deadline(&l, 0) == 0);
    vlapic_set_tsc_deadline(&l, 9000);                 /* wrong mode: ignored */
    TEST_ASSERT(l.timer_dl == 8100);
    wr(&l, 0x320, 0x40042);
    TEST_ASSERT(l.timer_dl == 0);
    vlapic_write(&l, 0x380, 4, 77, 8000);
    TEST_ASSERT(l.timer_dl == 0 && vlapic_read(&l, 0x380, 4, 8000) == 50);
    vlapic_set_tsc_deadline(&l, 9000);
    TEST_ASSERT(vlapic_tsc_deadline(&l, 8500) == 9000 && vlapic_read(&l, 0x390, 4, 8500) == 0);
    TEST_ASSERT(vlapic_tsc_deadline(&l, 9000) == 0);   /* due: reads 0 already */
    vlapic_timer_expire(&l, 9001);
    TEST_ASSERT(vlapic_tsc_deadline(&l, 8500) == 0 && bit(&l, 0x200, 0x42));
    vlapic_set_tsc_deadline(&l, 9500);
    vlapic_set_tsc_deadline(&l, 0);                    /* 0 disarms */
    TEST_ASSERT(l.timer_dl == 0);

    /* A periodic re-arm is never sooner than the floor; the current count
     * stays within the initial count meanwhile. */
    vlapic_reset(&l, 0, 1000);
    wr(&l, 0x0F0, 0x1FF);
    wr(&l, 0x3E0, 0xB);
    wr(&l, 0x320, 0x20043);
    vlapic_write(&l, 0x380, 4, 1, 100);                /* period 1 */
    TEST_ASSERT(l.timer_dl == 101);
    vlapic_timer_expire(&l, 101);
    TEST_ASSERT(l.timer_dl == 1101 && vlapic_read(&l, 0x390, 4, 200) == 1);
    vlapic_timer_expire(&l, 5000);
    TEST_ASSERT(l.timer_dl == 6000);
    /* A one-shot is not floored (one exit per arm). */
    wr(&l, 0x320, 0x00043);
    vlapic_write(&l, 0x380, 4, 1, 100);
    TEST_ASSERT(l.timer_dl == 101);
}

/* Posted, then drained: accept only posts (PIR), the owner pCPU moves it
 * into IRR. Every reader that may run elsewhere sees IRR | PIR. */
static void pir_case(void)
{
    struct x86_vlapic l;
    bool win;
    u64 v;

    vlapic_reset(&l, 0, 0);
    TEST_ASSERT(!vlapic_accept(&l, 0x41) && l.pi.pir[2] == 0);           /* disabled */
    wr(&l, 0x0F0, 0x1FF);
    TEST_ASSERT(!vlapic_accept(&l, 15) && l.pi.pir[0] == 0);
    /* Posted: PIR set, IRR untouched; the TMR as before. */
    TEST_ASSERT(vlapic_accept(&l, 0x41) && l.pi.pir[2] == 1U << 1 && l.irr[2] == 0);
    TEST_ASSERT(vlapic_accept_level(&l, 0xFF) && l.lpir[7] == 1U << 31 && l.pi.pir[7] == 0 &&
                l.irr[7] == 0 && l.tmr[7] == 1U << 31);
    /* Seen while only posted: pending, and the IRR register. */
    TEST_ASSERT(vlapic_pending(&l) == 0xFF && bit(&l, 0x200, 0x41) && rd(&l, 0x270) == 1U << 31);
    /* Drained: into IRR, PIR empty, the same to every reader. */
    vlapic_drain(&l);
    TEST_ASSERT(l.irr[2] == 1U << 1 && l.irr[7] == 1U << 31 && l.pi.pir[2] == 0 && l.lpir[7] == 0);
    TEST_ASSERT(vlapic_pending(&l) == 0xFF && bit(&l, 0x200, 0x41) && rd(&l, 0x270) == 1U << 31);
    vlapic_drain(&l);                                  /* nothing posted: no change */
    TEST_ASSERT(l.irr[2] == 1U << 1 && l.irr[7] == 1U << 31);
    /* Posted again while in IRR: one pending vector after the drain. */
    TEST_ASSERT(vlapic_accept(&l, 0x41));
    vlapic_drain(&l);
    TEST_ASSERT(l.irr[2] == 1U << 1 && l.pi.pir[2] == 0);
    vlapic_ack(&l, 0xFF);
    TEST_ASSERT(wr(&l, 0x0B0, 0) == (VLAPIC_EOI_LEVEL | 0xFF));
    /* The flush drains first: a vector only posted goes in. */
    vlapic_reset(&l, 0, 0);
    wr(&l, 0x0F0, 0x1FF);
    TEST_ASSERT(vlapic_accept(&l, 0x50) && l.irr[2] == 0);
    TEST_ASSERT(vlapic_flush(&l, true, false, false, &win) == 0x50 && !win);
    TEST_ASSERT(l.pi.pir[2] == 0 && l.irr[2] == 0 && bit(&l, 0x100, 0x50));
    /* x2APIC: the IRR MSRs see a posted vector too. */
    TEST_ASSERT(vlapic_set_apic_base(&l, 0xFEE00D00ULL) == 0 && vlapic_accept(&l, 0x61));
    TEST_ASSERT(vlapic_msr(&l, 0x823, false, &v, 0) == 0 && v == 1U << 1 && l.irr[3] == 0);
    vlapic_reset(&l, 0, 0);
    TEST_ASSERT(l.pi.pir[3] == 0);
}

/* Level vectors post to lpir, a word outside the descriptor: the CPU's
 * posted-interrupt processing (on any notification) must not deliver one
 * before the entry has its EOI-exit bit. Edge vectors post to pi.pir.
 * The drain and every reader take both. */
static void lpir_case(void)
{
    struct x86_vlapic l;
    bool win, cross = false;
    u64 v;

    vlapic_reset(&l, 0, 0);
    wr(&l, 0x0F0, 0x1FF);
    for (u32 vec = 16; vec < 256U; vec++) {
        bool level = (vec & 1U) != 0U;

        TEST_ASSERT(level ? vlapic_accept_level(&l, vec) : vlapic_accept(&l, vec));
    }
    for (u32 i = 0; i < 8U; i++)                       /* odd: level, even: edge */
        cross = cross || (l.pi.pir[i] & 0xAAAAAAAAU) != 0U || (l.lpir[i] & 0x55555555U) != 0U;
    TEST_ASSERT(!cross && l.lpir[7] == 0xAAAAAAAAU && l.pi.pir[7] == 0x55555555U && l.irr[7] == 0);
    vlapic_drain(&l);
    TEST_ASSERT(l.irr[7] == 0xFFFFFFFFU && l.irr[0] == 0xFFFF0000U && l.lpir[7] == 0 && l.pi.pir[7] == 0);
    /* Only in lpir: pending, the IRR register and MSR, the flush. */
    vlapic_reset(&l, 0, 0);
    wr(&l, 0x0F0, 0x1FF);
    TEST_ASSERT(vlapic_accept_level(&l, 0x61) && l.lpir[3] == 1U << 1 && l.pi.pir[3] == 0);
    TEST_ASSERT(l.tmr[3] == 1U << 1 && l.irr[3] == 0 && l.pi.ctl == 0);
    TEST_ASSERT(vlapic_pending(&l) == 0x61 && bit(&l, 0x200, 0x61) && rd(&l, 0x230) == 1U << 1);
    TEST_ASSERT(vlapic_set_apic_base(&l, 0xFEE00D00ULL) == 0);
    TEST_ASSERT(vlapic_msr(&l, 0x823, false, &v, 0) == 0 && v == 1U << 1 && l.irr[3] == 0);
    TEST_ASSERT(vlapic_flush(&l, true, false, false, &win) == 0x61 && !win);
    TEST_ASSERT(l.lpir[3] == 0 && l.irr[3] == 0 && bit(&l, 0x100, 0x61));
    TEST_ASSERT(wr(&l, 0x0B0, 0) == (VLAPIC_EOI_LEVEL | 0x61));
    /* The entry's drain too. */
    TEST_ASSERT(vlapic_accept_level(&l, 0x71));
    vlapic_pi_drain(&l);
    TEST_ASSERT(l.irr[3] == 1U << 17 && l.lpir[3] == 0 && l.pi.pir[3] == 0);
    TEST_ASSERT(vlapic_accept_level(&l, 0x72));
    vlapic_reset(&l, 0, 0);
    TEST_ASSERT(l.lpir[3] == 0);
}

/* A post landing between the flush's drain and its choice waits in PIR:
 * not injected now (ack clears only IRR), once at the next flush. */
static void post_seam_case(void)
{
    struct x86_vlapic l;
    bool win;

    vlapic_reset(&l, 0, 0);
    wr(&l, 0x0F0, 0x1FF);
    vlapic_drain(&l);                                  /* the flush's drain */
    TEST_ASSERT(vlapic_accept(&l, 0x50));              /* a remote post */
    TEST_ASSERT(vlapic_inject(&l, true, false, false, &win) == -1 && !win);
    TEST_ASSERT(l.pi.pir[2] == 1U << 16 && l.isr[2] == 0 && vlapic_pending(&l) == 0x50);
    TEST_ASSERT(vlapic_flush(&l, true, false, false, &win) == 0x50);
    TEST_ASSERT(l.pi.pir[2] == 0 && l.irr[2] == 0 && l.isr[2] == 1U << 16);
    (void)wr(&l, 0x0B0, 0);
    TEST_ASSERT(vlapic_flush(&l, true, false, false, &win) == -1 && !win);
}

/* Two pCPUs, as on the host: one posts, the owner flushes and EOIs. */
struct race {
    struct x86_vlapic l;
    int out[256];          /* posted, not yet delivered */
    int stop;
    long posts, deliveries, spurious;
    u32 posted, taken, consumed;
    long rounds, reads, unseen, lost;
};

static void spawn(thrd_t *t, thrd_start_t f, void *arg)
{
    if (thrd_create(t, f, arg) != thrd_success) {
        printf("vlapic: thrd_create failed\n");
        exit(2);
    }
}

static double now_s(void)
{
    struct timespec t;

    timespec_get(&t, TIME_UTC);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

/* Each vector posted once, again only after its delivery. */
static int spray_poster(void *p)
{
    struct race *r = p;
    double end = now_s() + 0.5;

    while (now_s() < end) {
        for (u32 v = 0x20; v < 0x100; v++) {
            if (__atomic_load_n(&r->out[v], __ATOMIC_ACQUIRE))
                continue;
            __atomic_store_n(&r->out[v], 1, __ATOMIC_RELAXED);
            r->posts++;
            (void)((v & 1U) != 0U ? vlapic_accept_level(&r->l, v) : vlapic_accept(&r->l, v));
        }
    }
    __atomic_store_n(&r->stop, 1, __ATOMIC_RELEASE);
    return 0;
}

static int spray_owner(void *p)
{
    struct race *r = p;
    bool win;

    for (int idle = 0; idle < 100000; ) {
        int v = vlapic_flush(&r->l, true, false, false, &win);

        if (v < 0) {
            idle += __atomic_load_n(&r->stop, __ATOMIC_ACQUIRE);
            continue;
        }
        idle = 0;
        r->deliveries++;
        (void)wr(&r->l, 0x0B0, 0);
        if (!__atomic_exchange_n(&r->out[v], 0, __ATOMIC_ACQ_REL))
            r->spurious++;              /* delivered with no post outstanding */
    }
    return 0;
}

/* Every post delivered, none twice, none lost. */
static void spray_case(void)
{
    static struct race r;
    thrd_t a, b;

    vlapic_reset(&r.l, 0, 0);
    wr(&r.l, 0x0F0, 0x1FF);
    spawn(&b, spray_owner, &r);
    spawn(&a, spray_poster, &r);
    thrd_join(a, NULL);
    thrd_join(b, NULL);
    TEST_ASSERT(r.posts > 1000 && r.deliveries == r.posts && r.spurious == 0);
    if (r.deliveries != r.posts || r.spurious != 0)
        printf("spray: %ld posts, %ld deliveries, %ld spurious\n",
               r.posts, r.deliveries, r.spurious);
}

/* One vector, round by round: posted (edge and level by turns), then
 * drained and taken by the owner. */
static int round_poster(void *p)
{
    struct race *r = p;
    double end = now_s() + 0.5;

    for (u32 n = 1; now_s() < end && r->lost == 0; n++) {
        (void)((n & 1U) != 0U ? vlapic_accept_level(&r->l, 0x50) : vlapic_accept(&r->l, 0x50));
        __atomic_store_n(&r->posted, n, __ATOMIC_RELEASE);
        while (__atomic_load_n(&r->consumed, __ATOMIC_ACQUIRE) != n) {
            if (now_s() > end + 1.0) {
                r->lost = n;                     /* never taken: lost */
                break;
            }
            thrd_yield();
        }
        r->rounds += r->lost == 0;
    }
    __atomic_store_n(&r->stop, 1, __ATOMIC_RELEASE);
    return 0;
}

static int round_owner(void *p)
{
    struct race *r = p;
    u32 n = 0;

    while (!__atomic_load_n(&r->stop, __ATOMIC_ACQUIRE)) {
        vlapic_drain(&r->l);
        if ((__atomic_load_n(&r->l.irr[2], __ATOMIC_ACQUIRE) & (1U << 16)) == 0U) {
            thrd_yield();
            continue;
        }
        __atomic_store_n(&r->taken, ++n, __ATOMIC_RELEASE);
        vlapic_ack(&r->l, 0x50);
        (void)wr(&r->l, 0x0B0, 0);
        __atomic_store_n(&r->consumed, n, __ATOMIC_RELEASE);
    }
    return 0;
}

/* A remote reader: a post the owner hasn't taken is pending throughout,
 * the drain included. A reader loading IRR before PIR is caught only with
 * real parallelism, and not every run (16 cores: about half; 2: never). */
static int round_reader(void *p)
{
    struct race *r = p;

    while (!__atomic_load_n(&r->stop, __ATOMIC_ACQUIRE)) {
        u32 a = __atomic_load_n(&r->posted, __ATOMIC_ACQUIRE);
        int v = vlapic_pending(&r->l);

        if (a > __atomic_load_n(&r->taken, __ATOMIC_ACQUIRE) && v < 0)
            r->unseen++;
        r->reads++;
    }
    return 0;
}

static void round_case(void)
{
    static struct race r;
    thrd_t a, b, c;

    vlapic_reset(&r.l, 0, 0);
    wr(&r.l, 0x0F0, 0x1FF);
    spawn(&b, round_owner, &r);
    spawn(&c, round_reader, &r);
    spawn(&a, round_poster, &r);
    thrd_join(a, NULL);
    thrd_join(b, NULL);
    thrd_join(c, NULL);
    /* Rounds, not 1000+: on one CPU the reader's slices leave about 180. */
    TEST_ASSERT(r.rounds > 0 && r.unseen == 0 && r.lost == 0);
    if (r.rounds == 0 || r.unseen != 0 || r.lost != 0)
        printf("round: %ld rounds, %ld reads, %ld unseen, lost at %ld\n",
               r.rounds, r.reads, r.unseen, r.lost);
}

/* VMX posted interrupts: the descriptor (SDM 29.6) heads the vLAPIC, its
 * PIR the one 3a posts to. After an accept into a vCPU running elsewhere
 * the sender kicks without posted interrupts; with them it sends the
 * notification vector only on ON's 0 -> 1, a level vector still kicks
 * (its EOI-exit bit is set at the next entry). The entry clears ON, then
 * drains. */
static void pi_case(void)
{
    struct x86_vlapic l;

    TEST_ASSERT(offsetof(struct x86_pi_desc, pir) == 0 && offsetof(struct x86_pi_desc, ctl) == 32 &&
                offsetof(struct x86_pi_desc, nv) == 34 && offsetof(struct x86_pi_desc, ndst) == 36);
    TEST_ASSERT(sizeof(struct x86_pi_desc) == 64 && _Alignof(struct x86_pi_desc) == 64);
    TEST_ASSERT(offsetof(struct x86_vlapic, pi) == 0 && _Alignof(struct x86_vlapic) % 64 == 0);
    vlapic_reset(&l, 0, 0);
    wr(&l, 0x0F0, 0x1FF);
    TEST_ASSERT(vlapic_accept(&l, 0x41));
    TEST_ASSERT(vlapic_note(&l, false, false) == VLAPIC_NOTE_KICK && l.pi.ctl == 0);   /* pi off */
    TEST_ASSERT(vlapic_note(&l, true, false) == VLAPIC_NOTE_PI && l.pi.ctl == VLAPIC_PI_ON);
    TEST_ASSERT(vlapic_accept(&l, 0x42) && vlapic_note(&l, true, false) == 0);          /* ON set */
    TEST_ASSERT(vlapic_accept_level(&l, 0x61) && vlapic_note(&l, true, true) == VLAPIC_NOTE_KICK);
    TEST_ASSERT(l.pi.pir[2] == ((1U << 1) | (1U << 2)) && l.pi.pir[3] == 0 && l.lpir[3] == 1U << 1 &&
                l.irr[2] == 0);
    /* The entry: ON cleared, everything posted in IRR. */
    vlapic_pi_drain(&l);
    TEST_ASSERT((l.pi.ctl & VLAPIC_PI_ON) == 0 && l.pi.pir[2] == 0 && l.lpir[3] == 0);
    TEST_ASSERT(l.irr[2] == ((1U << 1) | (1U << 2)) && l.irr[3] == 1U << 1);
    /* A post after it notifies again; ON shares its word with NV and NDST. */
    l.pi.nv = 0xF1;
    l.pi.ndst = 3U << 8;
    TEST_ASSERT(vlapic_accept(&l, 0x91) && vlapic_note(&l, true, false) == VLAPIC_NOTE_PI);
    TEST_ASSERT((l.pi.ctl & VLAPIC_PI_ON) != 0 && l.pi.nv == 0xF1 && l.pi.ndst == 3U << 8);
    vlapic_pi_drain(&l);
    TEST_ASSERT(l.pi.ctl == ((u64)(3U << 8) << 32 | (u64)0xF1 << 16) && l.irr[4] == 1U << 17);
    vlapic_reset(&l, 0, 0);
    TEST_ASSERT(l.pi.ctl == 0);
}

/* Posted interrupts, four pCPUs: two edge posters notify on ON's 0 -> 1,
 * a level one kicks; the owner -- a vCPU that exits only for a kick --
 * drains on a notification, as the CPU's posted-interrupt processing
 * does, or at the kick's exit and entry. A post neither notified nor
 * kicked nor drained is lost. */
#define PI_POSTERS 3U
struct pi_race {
    struct x86_vlapic l;
    int nv, kick, stop;
    u32 consumed[PI_POSTERS];
    long rounds[PI_POSTERS], lost;
};

struct pi_arg {
    struct pi_race *r;
    u32 k;                 /* 0, 1: edge 0x50, 0x60; 2: level 0x70 */
};

static int pi_poster(void *p)
{
    struct pi_arg *a = p;
    struct pi_race *r = a->r;
    u32 vec = 0x50U + 0x10U * a->k;
    bool level = a->k == 2U;
    double end = now_s() + 0.5;

    for (u32 n = 1; now_s() < end && __atomic_load_n(&r->lost, __ATOMIC_ACQUIRE) == 0; n++) {
        (void)(level ? vlapic_accept_level(&r->l, vec) : vlapic_accept(&r->l, vec));
        u32 note = vlapic_note(&r->l, true, level);

        if (note == VLAPIC_NOTE_PI)
            __atomic_store_n(&r->nv, 1, __ATOMIC_RELEASE);
        else if (note == VLAPIC_NOTE_KICK)
            __atomic_store_n(&r->kick, 1, __ATOMIC_RELEASE);
        while (__atomic_load_n(&r->consumed[a->k], __ATOMIC_ACQUIRE) != n) {
            if (now_s() > end + 1.0) {
                __atomic_store_n(&r->lost, (long)vec, __ATOMIC_RELEASE);
                break;
            }
            thrd_yield();
        }
        r->rounds[a->k]++;
    }
    __atomic_fetch_add(&r->stop, 1, __ATOMIC_ACQ_REL);
    return 0;
}

/* The CPU's posted-interrupt processing on a notification (SDM 29.6): ON
 * cleared, then the descriptor's PIR into VIRR (here IRR), only the bits
 * read cleared. lpir is not in the descriptor: the CPU never sees it. */
static void cpu_pi_process(struct x86_vlapic *l)
{
    (void)__atomic_fetch_and(&l->pi.ctl, ~VLAPIC_PI_ON, __ATOMIC_SEQ_CST);
    for (u32 i = 0; i < 8U; i++) {
        u32 w = __atomic_load_n(&l->pi.pir[i], __ATOMIC_ACQUIRE);

        if (w == 0U)
            continue;
        (void)__atomic_fetch_or(&l->irr[i], w, __ATOMIC_RELEASE);
        (void)__atomic_fetch_and(&l->pi.pir[i], ~w, __ATOMIC_ACQ_REL);
    }
}

static int pi_owner(void *p)
{
    struct pi_race *r = p;
    u32 n[PI_POSTERS] = { 0 };

    vlapic_pi_drain(&r->l);                            /* the entry */
    while (__atomic_load_n(&r->stop, __ATOMIC_ACQUIRE) < (int)PI_POSTERS) {
        if (__atomic_exchange_n(&r->nv, 0, __ATOMIC_ACQ_REL))
            cpu_pi_process(&r->l);
        if (__atomic_exchange_n(&r->kick, 0, __ATOMIC_ACQ_REL)) {
            vlapic_drain(&r->l);                       /* the exit's sync */
            vlapic_pi_drain(&r->l);                    /* the next entry */
        }
        for (u32 k = 0; k < PI_POSTERS; k++) {
            u32 vec = 0x50U + 0x10U * k;

            if ((__atomic_load_n(&r->l.irr[vec >> 5], __ATOMIC_ACQUIRE) & (1U << (vec & 31))) == 0U)
                continue;
            vlapic_ack(&r->l, vec);
            (void)wr(&r->l, 0x0B0, 0);
            __atomic_store_n(&r->consumed[k], ++n[k], __ATOMIC_RELEASE);
        }
    }
    return 0;
}

static void pi_race_case(void)
{
    static struct pi_race r;
    static struct pi_arg arg[PI_POSTERS];
    thrd_t t[PI_POSTERS], o;

    vlapic_reset(&r.l, 0, 0);
    wr(&r.l, 0x0F0, 0x1FF);
    spawn(&o, pi_owner, &r);
    for (u32 k = 0; k < PI_POSTERS; k++) {
        arg[k] = (struct pi_arg){ &r, k };
        spawn(&t[k], pi_poster, &arg[k]);
    }
    for (u32 k = 0; k < PI_POSTERS; k++)
        thrd_join(t[k], NULL);
    thrd_join(o, NULL);
    TEST_ASSERT(r.rounds[0] > 0 && r.rounds[1] > 0 && r.rounds[2] > 0 && r.lost == 0);
    if (r.rounds[0] == 0 || r.rounds[1] == 0 || r.rounds[2] == 0 || r.lost != 0)
        printf("pi race: %ld + %ld + %ld rounds, lost 0x%lx\n", r.rounds[0], r.rounds[1], r.rounds[2],
               r.lost);
}

/* The entry's order, ON cleared before the drain reads PIR: a poster that
 * posts again the moment the drain has taken its last post (PIR clear)
 * must find ON clear and notify. With the drain first, it lands before
 * the clear, finds ON still set, does not notify -- and with no other
 * poster to rescue it, its post stays in PIR. */
struct pi_order {
    struct x86_vlapic l;
    int nv, stop;
    long rounds, lost;
};

static int order_poster(void *p)
{
    struct pi_order *r = p;
    double end = now_s() + 0.5;

    while (now_s() < end && r->lost == 0) {
        (void)vlapic_accept(&r->l, 0x20);
        if (vlapic_note(&r->l, true, false) == VLAPIC_NOTE_PI)
            __atomic_store_n(&r->nv, 1, __ATOMIC_RELEASE);
        /* Spin, no yield: the post must follow the drain's PIR clear at once. */
        while ((__atomic_load_n(&r->l.pi.pir[1], __ATOMIC_ACQUIRE) & 1U) != 0U)
            if (now_s() > end + 1.0) {
                r->lost = r->rounds + 1;               /* never drained */
                break;
            }
        r->rounds += r->lost == 0;
    }
    __atomic_store_n(&r->stop, 1, __ATOMIC_RELEASE);
    return 0;
}

static int order_owner(void *p)
{
    struct pi_order *r = p;

    vlapic_pi_drain(&r->l);
    while (!__atomic_load_n(&r->stop, __ATOMIC_ACQUIRE))
        if (__atomic_exchange_n(&r->nv, 0, __ATOMIC_ACQ_REL)) {
            vlapic_pi_drain(&r->l);
            __atomic_store_n(&r->l.irr[1], 0U, __ATOMIC_RELEASE);    /* taken */
        }
    return 0;
}

static void pi_order_case(void)
{
    static struct pi_order r;
    thrd_t a, b;

    vlapic_reset(&r.l, 0, 0);
    wr(&r.l, 0x0F0, 0x1FF);
    spawn(&b, order_owner, &r);
    spawn(&a, order_poster, &r);
    thrd_join(a, NULL);
    thrd_join(b, NULL);
    TEST_ASSERT(r.rounds > 0 && r.lost == 0);
    if (r.rounds == 0 || r.lost != 0)
        printf("pi order: %ld rounds, lost at %ld\n", r.rounds, r.lost);
}

/* Slice D: TMR at acceptance and the level EOI the vIOAPIC broadcasts. */
static void tmr_case(void)
{
    struct x86_vlapic l;
    u64 v;

    vlapic_reset(&l, 0, 0);
    TEST_ASSERT(!vlapic_accept_level(&l, 0x63) && !bit(&l, 0x180, 0x63));   /* disabled */
    wr(&l, 0x0F0, 0x1FF);
    TEST_ASSERT(vlapic_accept_level(&l, 0x63) && bit(&l, 0x180, 0x63) && bit(&l, 0x200, 0x63));
    TEST_ASSERT(vlapic_accept(&l, 0x52) && !bit(&l, 0x180, 0x52));
    vlapic_drain(&l);
    vlapic_ack(&l, 0x63);
    TEST_ASSERT(wr(&l, 0x0B0, 0) == (VLAPIC_EOI_LEVEL | 0x63));
    TEST_ASSERT(bit(&l, 0x180, 0x63));                 /* TMR kept until the next accept */
    vlapic_drain(&l);
    vlapic_ack(&l, 0x52);
    TEST_ASSERT(wr(&l, 0x0B0, 0) == 0);                /* edge: no broadcast */
    TEST_ASSERT(wr(&l, 0x0B0, 0) == 0);                /* nothing in service */
    TEST_ASSERT(vlapic_accept(&l, 0x63) && !bit(&l, 0x180, 0x63));          /* edge clears */
    /* Through the x2APIC MSRs: TMR reads, EOI reports the level vector. */
    TEST_ASSERT(vlapic_set_apic_base(&l, 0xFEE00D00ULL) == 0);
    vlapic_drain(&l);
    vlapic_ack(&l, 0x63);
    TEST_ASSERT(vlapic_accept_level(&l, 0x70));
    vlapic_drain(&l);
    vlapic_ack(&l, 0x70);
    TEST_ASSERT(vlapic_msr(&l, 0x81B, false, &v, 0) == 0 && v == 0x10000U);   /* TMR[127:96] */
    v = 0;
    TEST_ASSERT(vlapic_msr(&l, 0x80B, true, &v, 0) == (VLAPIC_EOI_LEVEL | 0x70));
    TEST_ASSERT(vlapic_msr(&l, 0x80B, true, &v, 0) == 0);
}

/* INIT / SIPI targets by vCPU index. */
/* What an ICR's INIT or SIPI does to a vCPU it hits (vlapic_startup_act):
 * INIT asserted to a running AP makes it wait for SIPI (its pCPU parks it),
 * a SIPI then is latched once; an OFF AP takes the SIPI at once. De-assert,
 * the BSP, a second SIPI and a SIPI to a running AP without INIT: dropped.
 * Linux's ICR words: INIT assert 0xC500, de-assert 0x8500, SIPI 0x6xx. */
static void startup_act_case(void)
{
    static const struct {
        u32 icr, idx;
        bool off, pending, latched;
        u32 act;
    } t[] = {
        { 0xC500, 1, false, false, false, VLAPIC_SU_INIT },    /* running or blocked AP */
        { 0xC500, 1, false, true,  false, VLAPIC_SU_INIT },    /* already pending: again */
        { 0xC500, 1, false, true,  true,  VLAPIC_SU_INIT },
        { 0x4500, 1, false, false, false, VLAPIC_SU_INIT },    /* edge-triggered assert */
        { 0xCD00, 1, false, false, false, VLAPIC_SU_INIT },    /* mode is bits 10:8 only */
        { 0xC500, 1, true,  false, false, VLAPIC_SU_DROP },    /* OFF: waits for SIPI already */
        { 0x8500, 1, false, false, false, VLAPIC_SU_DROP },    /* de-assert */
        { 0x0500, 1, false, false, false, VLAPIC_SU_DROP },    /* level bit clear: de-assert */
        { 0x8500, 1, true,  false, false, VLAPIC_SU_DROP },
        { 0xC500, 0, false, false, false, VLAPIC_SU_DROP },    /* the BSP */
        { 0x069a, 1, true,  false, false, VLAPIC_SU_START },   /* OFF: start it */
        { 0x069a, 1, true,  false, true,  VLAPIC_SU_START },   /* a latched one races: start_ap claims */
        { 0x069a, 1, false, true,  false, VLAPIC_SU_LATCH },   /* INIT not yet taken: latch */
        { 0x069a, 1, true,  true,  false, VLAPIC_SU_LATCH },   /* pending wins over OFF */
        { 0x069a, 1, false, true,  true,  VLAPIC_SU_DROP },    /* the second SIPI */
        { 0x069a, 1, false, false, false, VLAPIC_SU_DROP },    /* running, no INIT */
        { 0x069a, 1, false, false, true,  VLAPIC_SU_DROP },
        { 0x069a, 0, true,  false, false, VLAPIC_SU_DROP },    /* the BSP */
        { 0xC69a, 1, true,  false, false, VLAPIC_SU_START },   /* SIPI ignores the level bits */
        { 0x0430, 1, true,  false, false, VLAPIC_SU_DROP },    /* fixed, SMI, NMI: not ours */
        { 0x0230, 1, false, true,  false, VLAPIC_SU_DROP },
        { 0x0430, 1, false, false, false, VLAPIC_SU_DROP },
        { 0x0730, 1, true,  false, false, VLAPIC_SU_DROP },    /* ExtINT */
    };

    for (u32 i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        u32 a = vlapic_startup_act(t[i].icr, t[i].idx, t[i].off, t[i].pending, t[i].latched);

        TEST_ASSERT(a == t[i].act);
        if (a != t[i].act)
            printf("  row %u: icr 0x%x -> %u, want %u\n", (unsigned)i, (unsigned)t[i].icr,
                   (unsigned)a, (unsigned)t[i].act);
    }
    /* Distinct values: a caller switches on them. */
    TEST_ASSERT(VLAPIC_SU_DROP != VLAPIC_SU_INIT && VLAPIC_SU_INIT != VLAPIC_SU_START &&
                VLAPIC_SU_START != VLAPIC_SU_LATCH && VLAPIC_SU_LATCH != VLAPIC_SU_DROP &&
                VLAPIC_SU_DROP != VLAPIC_SU_START && VLAPIC_SU_INIT != VLAPIC_SU_LATCH);
}

/* Whether an entry injects a pending NMI (vlapic_nmi_act): only with no
 * NMI in service (blocking by NMI, until the guest's IRET), no STI / MOV SS
 * shadow and no other event already in the entry's injection slot; else it
 * waits (the backend's NMI window, or the next entry). */
static void nmi_act_case(void)
{
    static const struct {
        bool pending, blocked, shadow, busy;
        u32 act;
    } t[] = {
        { false, false, false, false, VLAPIC_NMI_NONE },
        { false, true,  true,  true,  VLAPIC_NMI_NONE },
        { true,  false, false, false, VLAPIC_NMI_INJECT },
        { true,  true,  false, false, VLAPIC_NMI_WAIT },     /* the handler has not IRETed */
        { true,  false, true,  false, VLAPIC_NMI_WAIT },     /* STI / MOV SS shadow */
        { true,  false, false, true,  VLAPIC_NMI_WAIT },     /* a re-injection first */
        { true,  true,  true,  true,  VLAPIC_NMI_WAIT },
        { true,  true,  false, true,  VLAPIC_NMI_WAIT },
    };

    for (u32 i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        u32 a = vlapic_nmi_act(t[i].pending, t[i].blocked, t[i].shadow, t[i].busy);

        TEST_ASSERT(a == t[i].act);
        if (a != t[i].act)
            printf("  row %u: -> %u, want %u\n", (unsigned)i, (unsigned)a, (unsigned)t[i].act);
    }
    TEST_ASSERT(VLAPIC_NMI_NONE != VLAPIC_NMI_INJECT && VLAPIC_NMI_INJECT != VLAPIC_NMI_WAIT &&
                VLAPIC_NMI_WAIT != VLAPIC_NMI_NONE);
}

static void startup_case(void)
{
    struct vlapic_ipi p = { .vector = 0x9A, .mode = 6, .dest = 1 };

    TEST_ASSERT(vlapic_startup_hits(&p, 0, 1) && !vlapic_startup_hits(&p, 0, 0));
    p.dest = 2;
    TEST_ASSERT(!vlapic_startup_hits(&p, 0, 1));         /* no such vCPU */
    p.dest = 0xFF;
    TEST_ASSERT(vlapic_startup_hits(&p, 0, 0) && vlapic_startup_hits(&p, 0, 1));
    p.x2apic = true;
    TEST_ASSERT(!vlapic_startup_hits(&p, 0, 1));         /* 0xFF is an ID under x2APIC */
    p.dest = 0xFFFFFFFFU;
    TEST_ASSERT(vlapic_startup_hits(&p, 0, 1));
    p = (struct vlapic_ipi){ .mode = 6, .dest = 1, .logical = true };
    TEST_ASSERT(!vlapic_startup_hits(&p, 0, 1));         /* an AP has no logical ID yet */
    p.dest = 0xFF;
    TEST_ASSERT(vlapic_startup_hits(&p, 0, 1));          /* but a broadcast is one */
    p.dest = 1;
    p.shorthand = 3;                                     /* all but self */
    TEST_ASSERT(vlapic_startup_hits(&p, 0, 1) && !vlapic_startup_hits(&p, 0, 0));
    p.shorthand = 2;                                     /* all */
    TEST_ASSERT(vlapic_startup_hits(&p, 0, 1) && vlapic_startup_hits(&p, 0, 0));
    p.shorthand = 1;                                     /* self */
    TEST_ASSERT(!vlapic_startup_hits(&p, 0, 1) && vlapic_startup_hits(&p, 1, 1));
}

/* ADR-0044: an MSI decoded as an IPI, and the vCPU a remapped
 * one is aimed at. */
static void msi_case(void)
{
    struct x86_vlapic l[3];
    struct vlapic_ipi ipi;

    /* Physical, fixed: dest bits 19:12, vector 7:0; trigger and level bits
     * ignored (edge). */
    TEST_ASSERT(vlapic_msi(0xFEE01000ULL, 0xC051U, &ipi));
    TEST_ASSERT(ipi.vector == 0x51 && ipi.mode == 0 && ipi.dest == 1 && !ipi.logical &&
                ipi.shorthand == 0 && !ipi.x2apic && !ipi.level);
    /* Logical (bit 2), lowest priority, RH (bit 3) ignored. */
    TEST_ASSERT(vlapic_msi(0xFEE0300CULL, 0x0160U, &ipi));
    TEST_ASSERT(ipi.vector == 0x60 && ipi.mode == 1 && ipi.dest == 3 && ipi.logical);
    TEST_ASSERT(vlapic_msi(0xFEEFF000ULL, 0x40U, &ipi) && ipi.dest == 0xFF);
    /* Not the interrupt range, the upper half set, or a mode the vLAPIC
     * does not deliver (SMI 2, NMI 4, INIT 5, ExtINT 7): refused. */
    TEST_ASSERT(!vlapic_msi(0xFED00000ULL, 0x40U, &ipi));
    TEST_ASSERT(!vlapic_msi(0xFEF00000ULL, 0x40U, &ipi));
    TEST_ASSERT(!vlapic_msi(0x1FEE00000ULL, 0x40U, &ipi));
    TEST_ASSERT(!vlapic_msi(0xFEE00000ULL, 0x240U, &ipi));
    TEST_ASSERT(!vlapic_msi(0xFEE00000ULL, 0x440U, &ipi));
    TEST_ASSERT(!vlapic_msi(0xFEE00000ULL, 0x540U, &ipi));
    TEST_ASSERT(!vlapic_msi(0xFEE00000ULL, 0x740U, &ipi));

    /* Targets: IDs 0, 1, 2; flat logical IDs 1, 2, 4. */
    for (u32 i = 0; i < 3U; i++) {
        vlapic_reset(&l[i], i, 0);
        wr(&l[i], 0x0D0, (1U << i) << 24);
    }
    TEST_ASSERT(vlapic_msi(0xFEE02000ULL, 0x40U, &ipi));
    TEST_ASSERT(vlapic_msi_target(&ipi, l, 7U, 3U) == 2);       /* the one it names */
    TEST_ASSERT(vlapic_msi_target(&ipi, l, 3U, 3U) == -1);      /* that vCPU is off */
    TEST_ASSERT(vlapic_msi(0xFEE05000ULL, 0x40U, &ipi));
    TEST_ASSERT(vlapic_msi_target(&ipi, l, 7U, 3U) == -1);      /* no such ID */
    TEST_ASSERT(vlapic_msi(0xFEE06004ULL, 0x40U, &ipi));        /* logical 1 and 2 */
    TEST_ASSERT(vlapic_msi_target(&ipi, l, 7U, 3U) == 0);       /* several: vCPU0's pCPU */
    TEST_ASSERT(vlapic_msi_target(&ipi, l, 5U, 3U) == 2);       /* vCPU1 off: only 2 */
    TEST_ASSERT(vlapic_msi(0xFEEFF000ULL, 0x40U, &ipi));        /* broadcast */
    TEST_ASSERT(vlapic_msi_target(&ipi, l, 6U, 3U) == 0);
    TEST_ASSERT(vlapic_msi_target(&ipi, l, 0U, 3U) == -1);
}

int main(void)
{
    reset_case();
    access_case();
    priority_case();
    icr_case();
    x2apic_case();
    flush_case();
    overlap_case();
    timer_case();
    tmr_case();
    pir_case();
    lpir_case();
    post_seam_case();
    spray_case();
    round_case();
    pi_case();
    pi_race_case();
    pi_order_case();
    startup_case();
    nmi_act_case();
    startup_act_case();
    msi_case();
    printf("vlapic %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
