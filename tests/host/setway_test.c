/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Host test: guest set/way decisions (arch/arm64/vmexit/setway.c). The first
 * set/way op cleans and starts tracking; caches toggling cleans again; caches
 * on stops tracking. Plus the DC and TVM encodings.
 */
#include <arch/setway.h>
#include "host_test.h"

int tests_run;
int tests_failed;

#define M 0x1ULL
#define C 0x4ULL

int main(void)
{
    TEST_ASSERT(setway_on_dc(false) == (SW_FLUSH | SW_TVM_ON));
    TEST_ASSERT(setway_on_dc(true) == 0U);

    /* Caches off -> off (M alone, C alone): nothing. */
    TEST_ASSERT(setway_on_sctlr(0, 0) == 0U);
    TEST_ASSERT(setway_on_sctlr(0, M) == 0U);
    TEST_ASSERT(setway_on_sctlr(M, C) == 0U);
    /* Off -> on: clean and stop tracking. On -> on: stop tracking only. */
    TEST_ASSERT(setway_on_sctlr(M, M | C) == (SW_FLUSH | SW_TVM_OFF));
    TEST_ASSERT(setway_on_sctlr(M | C, M | C | 0x1000ULL) == SW_TVM_OFF);
    /* On -> off: clean, keep tracking. */
    TEST_ASSERT(setway_on_sctlr(M | C, M) == SW_FLUSH);
    TEST_ASSERT(setway_on_sctlr(M | C, 0) == SW_FLUSH);

    /* DC ISW / CSW / CISW; not DC IVAC (CRm 6 Op2 1), CVAC (Op1 3), ZVA. */
    TEST_ASSERT(setway_is_dc(1, 0, 7, 6, 2));
    TEST_ASSERT(setway_is_dc(1, 0, 7, 10, 2));
    TEST_ASSERT(setway_is_dc(1, 0, 7, 14, 2));
    TEST_ASSERT(!setway_is_dc(1, 0, 7, 6, 1));
    TEST_ASSERT(!setway_is_dc(1, 3, 7, 10, 1));
    TEST_ASSERT(!setway_is_dc(1, 3, 7, 4, 1));
    TEST_ASSERT(!setway_is_dc(3, 0, 7, 14, 2));

    /* The eleven TVM registers; not ID regs, ICC regs, or Op1 != 0. */
    u32 n = 0;
    for (u32 enc = 0; enc < 0x1000U; enc++)
        n += setway_is_tvm_reg(3, 0, enc) ? 1U : 0U;
    TEST_ASSERT(n == 11U);
    TEST_ASSERT(setway_is_tvm_reg(3, 0, TVM_SCTLR));
    TEST_ASSERT(setway_is_tvm_reg(3, 0, TVM_CONTEXTIDR));
    TEST_ASSERT(!setway_is_tvm_reg(3, 4, TVM_SCTLR));         /* SCTLR_EL2 */
    TEST_ASSERT(!setway_is_tvm_reg(1, 0, TVM_SCTLR));
    TEST_ASSERT(!setway_is_tvm_reg(3, 0, (12U << 8) | (12U << 4) | 4U)); /* ICC_CTLR */

    printf("setway %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
