/* SPDX-License-Identifier: BSD-3-Clause */
/* HV-042/AMD slice B1: the vLAPIC register model (arch/x86/common/vlapic.c). */
#include "../../hypervisor/arch/x86/common/vlapic.h"
#include "host_test.h"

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
    TEST_ASSERT(vlapic_write(&l, 0x080, 2, 0x50, 0) == -1 && rd(&l, 0x080) == 0);
    TEST_ASSERT(vlapic_write(&l, 0x084, 4, 0x50, 0) == -1 && rd(&l, 0x080) == 0);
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
    TEST_ASSERT(wr(&l, 0x300, 0xFFFFFFFFU) == -1 && rd(&l, 0x300) == 0x000CCFFFU);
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

static void icr_case(void)
{
    struct x86_vlapic l;

    vlapic_reset(&l, 2, 0);
    wr(&l, 0x0F0, 0x1FF);
    TEST_ASSERT(wr(&l, 0x300, (1U << 18) | 0x44) == 0x44);         /* self */
    TEST_ASSERT((rd(&l, 0x300) & (1U << 12)) == 0);                /* idle */
    wr(&l, 0x310, 2U << 24);
    TEST_ASSERT(wr(&l, 0x300, 0x45) == 0x45);                      /* phys = own ID */
    wr(&l, 0x310, 1U << 24);
    TEST_ASSERT(wr(&l, 0x300, 0x46) == -1);                        /* another vCPU */
    wr(&l, 0x310, 2U << 24);
    TEST_ASSERT(wr(&l, 0x300, (1U << 11) | 0x47) == -1);           /* logical */
    TEST_ASSERT(wr(&l, 0x300, (2U << 18) | 0x48) == -1);           /* all incl. self */
    TEST_ASSERT(wr(&l, 0x300, (3U << 18) | 0x49) == -1);           /* all excl. self */
    TEST_ASSERT(wr(&l, 0x300, (1U << 18) | (4U << 8) | 2) == -1);  /* NMI */
    TEST_ASSERT(wr(&l, 0x300, (1U << 18) | (5U << 8)) == -1);      /* INIT */
}

int main(void)
{
    reset_case();
    access_case();
    priority_case();
    icr_case();
    flush_case();
    overlap_case();
    printf("vlapic %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
