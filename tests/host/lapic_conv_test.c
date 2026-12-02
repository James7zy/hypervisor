/* SPDX-License-Identifier: BSD-3-Clause */
/* HV-042/AMD slice A: TSC delta -> LAPIC initial count (x86.h), with
 * TCG-like rates (TSC 3 GHz, LAPIC 62.7 MHz at divide 16). */
#include "../../hypervisor/arch/x86/common/x86.h"
#include "host_test.h"

int tests_run, tests_failed;

int main(void)
{
    const u64 tsc = 3000000;            /* per ms */
    const u32 lap = 62700;

    /* 10 ms: 627000 LAPIC counts. */
    TEST_ASSERT(lapic_tsc_to_count(10 * tsc, tsc, lap) == 627000);
    /* Due now or past: 1, never 0 (0 stops the timer). */
    TEST_ASSERT(lapic_tsc_to_count(0, tsc, lap) == 1);
    TEST_ASSERT(lapic_tsc_to_count(1, tsc, lap) == 1);
    /* Beyond 32 bits of LAPIC counts: clamped, no overflow. */
    TEST_ASSERT(lapic_tsc_to_count(~0ULL - 1, tsc, lap) == 0xFFFFFFFFU);
    TEST_ASSERT(lapic_tsc_to_count(1ULL << 62, tsc, lap) == 0xFFFFFFFFU);
    /* Just inside the range is exact to a count. */
    u64 d = 0xFFFFFFFEULL * tsc / lap;
    u32 n = lapic_tsc_to_count(d, tsc, lap);
    TEST_ASSERT(n >= 0xFFFFFFFDU && n <= 0xFFFFFFFEU);
    /* A LAPIC faster than the TSC still converts. */
    TEST_ASSERT(lapic_tsc_to_count(1000, 1000, 4000) == 4000);

    printf("lapic_conv %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
