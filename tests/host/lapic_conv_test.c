/* SPDX-License-Identifier: BSD-3-Clause */
/* x86.h's timer helpers: TSC delta -> LAPIC initial count, with
 * TCG-like rates (TSC 3 GHz, LAPIC 62.7 MHz at divide 16); the TSC rate
 * from CPUID 15h / 16h, its cross-check against the PIT, and the delay's
 * choice of clock. */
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

    /* CPUID 15h with the crystal (ECX): crystal * EBX / EAX, in kHz.
     * 38.4 MHz * 156 / 2 (Alder Lake): 2995.2 MHz. */
    TEST_ASSERT(tsc_khz_cpuid(0x20, 2, 156, 38400000, 0x9c4) == 2995200);
    TEST_ASSERT(tsc_khz_cpuid(0x15, 2, 176, 24000000, 0) == 2112000);   /* max 0x15: no 16h needed */
    /* Exact to a kHz: the crystal's Hz are not cut to kHz first. */
    TEST_ASSERT(tsc_khz_cpuid(0x16, 1, 1000, 1999, 0) == 1999);
    /* The largest inputs: no u64 overflow; 2^32 kHz and up is no rate. */
    TEST_ASSERT(tsc_khz_cpuid(0x16, 0xFFFFFFFFU, 0xFFFFFFFFU, 0xFFFFFFFFU, 0) == 4294967);
    TEST_ASSERT(tsc_khz_cpuid(0x16, 1, 0xFFFFFFFFU, 0xFFFFFFFFU, 0) == 0);
    TEST_ASSERT(tsc_khz_cpuid(0x16, 1, 1, 4294967295U, 0) == 4294967);
    TEST_ASSERT(tsc_khz_cpuid(0x16, 1, 1000, 4294967295U, 0) == 4294967295U);   /* 2^32 - 1 kHz: the largest */
    TEST_ASSERT(tsc_khz_cpuid(0x16, 1, 1001, 4294967295U, 0) == 0);
    /* No crystal (Skylake client): 16h's base MHz, its low 16 bits only. */
    TEST_ASSERT(tsc_khz_cpuid(0x16, 2, 284, 0, 3400) == 3400000);
    TEST_ASSERT(tsc_khz_cpuid(0x16, 2, 284, 0, 0xABCD0000U | 3400) == 3400000);
    /* ECX set wins over 16h. */
    TEST_ASSERT(tsc_khz_cpuid(0x16, 2, 284, 24000000, 3400) == 3408000);
    /* No crystal, and 16h absent or 0: no rate. */
    TEST_ASSERT(tsc_khz_cpuid(0x15, 2, 284, 0, 3400) == 0);
    TEST_ASSERT(tsc_khz_cpuid(0x16, 2, 284, 0, 0) == 0);
    TEST_ASSERT(tsc_khz_cpuid(0x16, 2, 284, 0, 0xFFFF0000U) == 0);
    /* Denominator or numerator 0: no rate, whatever else is set. */
    TEST_ASSERT(tsc_khz_cpuid(0x20, 0, 156, 38400000, 3000) == 0);
    TEST_ASSERT(tsc_khz_cpuid(0x20, 2, 0, 38400000, 3000) == 0);
    TEST_ASSERT(tsc_khz_cpuid(0x16, 2, 0, 0, 3400) == 0 && tsc_khz_cpuid(0x16, 0, 284, 0, 3400) == 0);   /* 16h too */
    /* Leaves beyond the maximum are not read: QEMU's TCG qemu64 (max 0xd)
     * answers 15h with leaf 0xd's words, KVM's -cpu host all zero. */
    TEST_ASSERT(tsc_khz_cpuid(0xd, 3, 0x240, 0x240, 3) == 0);
    TEST_ASSERT(tsc_khz_cpuid(0x14, 2, 156, 38400000, 3000) == 0);
    TEST_ASSERT(tsc_khz_cpuid(0x1f, 0, 0, 0, 0) == 0);
    /* A rate below 1 kHz is none. */
    TEST_ASSERT(tsc_khz_cpuid(0x16, 2, 1, 1000, 0) == 0);

    /* CPUID's rate and the PIT's measure agree within 1 % of CPUID's. */
    TEST_ASSERT(tsc_khz_agree(3000000, 3000000));
    TEST_ASSERT(tsc_khz_agree(3000000, 3030000) && tsc_khz_agree(3000000, 2970000));
    TEST_ASSERT(!tsc_khz_agree(3000000, 3030001) && !tsc_khz_agree(3000000, 2969999));
    TEST_ASSERT(!tsc_khz_agree(3000000, 0) && !tsc_khz_agree(3000000, 6000000));
    TEST_ASSERT(tsc_khz_agree(0xFFFFFFFFU, 0xFFFFFFFFU) && !tsc_khz_agree(0xFFFFFFFFU, 0));   /* no overflow */

    /* The delay's TSC ticks; 0 only without a TSC rate (it then waits on
     * the PIT), never 0 with one, rounded up. */
    TEST_ASSERT(tsc_delay_ticks(100, 0) == 0 && tsc_delay_ticks(10000, 0) == 0);
    TEST_ASSERT(tsc_delay_ticks(0, 3000000) != 0 && tsc_delay_ticks(1, 1) != 0);
    TEST_ASSERT(tsc_delay_ticks(1000, 3000000) >= 3000000 && tsc_delay_ticks(1000, 3000000) <= 3000001);
    TEST_ASSERT(tsc_delay_ticks(10000, 2995200) >= 29952000 && tsc_delay_ticks(10000, 2995200) <= 29952001);
    TEST_ASSERT(tsc_delay_ticks(0xFFFFFFFFU, 0xFFFFFFFFU) >= 0xFFFFFFFFULL * 0xFFFFFFFFU / 1000U);   /* u64 */

    printf("lapic_conv %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
