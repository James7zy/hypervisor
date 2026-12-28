/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Host test: a vCPU's self-hosted debug shadow (vmexit/vdebug.c): which
 * Op0=2 registers it owns, their writable bits, the pairs past the CPU's
 * count, and the OS lock holding MDSCR_EL1 back.
 */
#include <arch/vdebug.h>
#include "host_test.h"

int tests_run;
int tests_failed;

#define A72_DFR0 0x10305106ULL          /* 6 breakpoints, 4 watchpoints */

static u64 rd(struct vdebug *d, u32 crn, u32 crm, u32 op2, u64 dfr0)
{
    u64 v = 0x5A5AULL;

    TEST_ASSERT(vdebug_access(d, crn, crm, op2, false, &v, dfr0));
    return v;
}

static void wr(struct vdebug *d, u32 crn, u32 crm, u32 op2, u64 v, u64 dfr0)
{
    TEST_ASSERT(vdebug_access(d, crn, crm, op2, true, &v, dfr0));
}

int main(void)
{
    struct vdebug d;
    u64 v;

    /* counts: pairs - 1 in the ID field, capped at 6 / 4 */
    TEST_ASSERT(vdebug_brps(A72_DFR0) == 6U && vdebug_wrps(A72_DFR0) == 4U);
    TEST_ASSERT(vdebug_brps(0) == 1U && vdebug_wrps(0) == 1U);
    TEST_ASSERT(vdebug_brps(0xFULL << 12) == 6U && vdebug_wrps(0xFULL << 20) == 4U);
    TEST_ASSERT(vdebug_brps(4ULL << 12) == 5U && vdebug_wrps(2ULL << 20) == 3U);

    /* reset: all off, the OS lock locked (OSLSR: OSLM 0b10, OSLK) */
    __builtin_memset(&d, 0xFF, sizeof(d));
    vdebug_reset(&d);
    TEST_ASSERT(d.oslk && d.mdscr == 0U && vdebug_mdscr_hw(&d) == 0U);
    for (u32 i = 0; i < VDEBUG_BRPS; i++)
        TEST_ASSERT(d.bvr[i] == 0U && d.bcr[i] == 0U);
    for (u32 i = 0; i < VDEBUG_WRPS; i++)
        TEST_ASSERT(d.wvr[i] == 0U && d.wcr[i] == 0U);
    TEST_ASSERT(rd(&d, 1, 1, 4, A72_DFR0) == 0xAULL);

    /* MDSCR_EL1: only MDE, KDE, TDCC, SS kept; none live while locked */
    wr(&d, 0, 2, 2, ~0ULL, A72_DFR0);
    TEST_ASSERT(rd(&d, 0, 2, 2, A72_DFR0) == 0xB001ULL && vdebug_mdscr_hw(&d) == 0U);
    wr(&d, 1, 0, 4, 0, A72_DFR0);                        /* OSLAR: unlock */
    TEST_ASSERT(!d.oslk && rd(&d, 1, 1, 4, A72_DFR0) == 0x8ULL);
    TEST_ASSERT(vdebug_mdscr_hw(&d) == 0xB001ULL);
    wr(&d, 1, 0, 4, 1, A72_DFR0);                        /* lock again */
    TEST_ASSERT(d.oslk && vdebug_mdscr_hw(&d) == 0U && rd(&d, 1, 1, 4, A72_DFR0) == 0xAULL);
    wr(&d, 1, 0, 4, 0xFEULL, A72_DFR0);                  /* only bit 0 counts */
    TEST_ASSERT(!d.oslk);
    wr(&d, 0, 2, 2, 0x8000ULL, A72_DFR0);
    TEST_ASSERT(vdebug_mdscr_hw(&d) == 0x8000ULL);

    /* each pair in its own slot, RES0 bits dropped; a breakpoint value
     * has none, a context ID uses [1:0] */
    vdebug_reset(&d);
    for (u32 n = 0; n < 6U; n++) {
        wr(&d, 0, n, 4, 0x1000ULL * (n + 1U) + 3U, A72_DFR0);     /* DBGBVRn */
        wr(&d, 0, n, 5, ~0ULL, A72_DFR0);                         /* DBGBCRn */
    }
    for (u32 n = 0; n < 4U; n++) {
        wr(&d, 0, n, 6, 0x100000ULL * (n + 1U) + 3U, A72_DFR0);   /* DBGWVRn */
        wr(&d, 0, n, 7, ~0ULL, A72_DFR0);                         /* DBGWCRn */
    }
    for (u32 n = 0; n < 6U; n++) {
        TEST_ASSERT(d.bvr[n] == 0x1000ULL * (n + 1U) + 3U && d.bcr[n] == 0x00FFE1E7ULL);
        TEST_ASSERT(rd(&d, 0, n, 4, A72_DFR0) == d.bvr[n] && rd(&d, 0, n, 5, A72_DFR0) == d.bcr[n]);
    }
    for (u32 n = 0; n < 4U; n++) {
        TEST_ASSERT(d.wvr[n] == 0x100000ULL * (n + 1U) && d.wcr[n] == 0x1F1FFFFFULL);
        TEST_ASSERT(rd(&d, 0, n, 6, A72_DFR0) == d.wvr[n] && rd(&d, 0, n, 7, A72_DFR0) == d.wcr[n]);
    }

    /* past the CPU's pairs (2 breakpoints, 1 watchpoint here): read 0,
     * writes dropped, the shadow untouched */
    vdebug_reset(&d);
    { const u64 small = (1ULL << 12);
      struct vdebug before;

      wr(&d, 0, 1, 4, 0x4000ULL, small);
      TEST_ASSERT(d.bvr[1] == 0x4000ULL);
      before = d;
      for (u32 n = 2; n < 16U; n++) {
          wr(&d, 0, n, 4, ~0ULL, small);
          wr(&d, 0, n, 5, ~0ULL, small);
          TEST_ASSERT(rd(&d, 0, n, 4, small) == 0U && rd(&d, 0, n, 5, small) == 0U);
      }
      for (u32 n = 1; n < 16U; n++) {
          wr(&d, 0, n, 6, ~0ULL, small);
          wr(&d, 0, n, 7, ~0ULL, small);
          TEST_ASSERT(rd(&d, 0, n, 6, small) == 0U && rd(&d, 0, n, 7, small) == 0U);
      }
      TEST_ASSERT(__builtin_memcmp(&before, &d, sizeof(d)) == 0);
    }

    /* OSDLR_EL1, DBGPRCR_EL1: read 0, writes taken and dropped */
    vdebug_reset(&d);
    TEST_ASSERT(rd(&d, 1, 3, 4, A72_DFR0) == 0U && rd(&d, 1, 4, 4, A72_DFR0) == 0U);
    wr(&d, 1, 3, 4, 1, A72_DFR0);
    wr(&d, 1, 4, 4, 1, A72_DFR0);
    TEST_ASSERT(d.oslk && d.mdscr == 0U);

    /* not ours: DCC/OSDTR*, MDCCINT, OSECCR, claim tags, MDRAR, OSLAR read,
     * OSLSR write -- left to the caller's default */
    { static const u32 other[][4] = {
          { 0, 0, 2, 0 }, { 0, 3, 2, 0 }, { 0, 6, 2, 0 }, { 0, 2, 0, 0 },
          { 7, 8, 6, 0 }, { 7, 9, 6, 1 }, { 1, 0, 0, 0 }, { 1, 0, 4, 0 },
          { 1, 1, 4, 1 }, { 1, 2, 4, 0 }, { 0, 2, 3, 0 } };

      for (u32 i = 0; i < sizeof(other) / sizeof(other[0]); i++) {
          v = 0x77ULL;
          TEST_ASSERT(!vdebug_access(&d, other[i][0], other[i][1], other[i][2],
                                     other[i][3] != 0U, &v, A72_DFR0) && v == 0x77ULL);
      }
    }
    TEST_ASSERT(d.oslk && d.mdscr == 0U);

    printf("vdebug %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
