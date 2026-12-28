/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Host test: id_reg_filter() (arch/arm64, asm-free) against the list of ID
 * register fields in id_fields.h: every field of every register of the
 * group, each value alone and beside all ones, for a VM with the PMU and one
 * without. A field with no row there reads 0.
 */
#include "id_filter.h"
#include "id_fields.h"
#include "host_test.h"

int tests_run;
int tests_failed;

static bool said[ID_NFIELDS], said_reg[0x80];

/* one read; the first wrong one of a field, or of a register's bits
 * without a field, is printed */
static void check(u32 crm, u32 op2, u64 raw, bool pmu)
{
    const u32 enc = ID_ENC(crm, op2);
    const u64 got = id_reg_filter(enc, raw, pmu), want = id_want(crm, op2, raw, pmu);
    u64 rest = got ^ want;

    tests_run++;
    if (rest == 0U)
        return;
    tests_failed++;
    for (u32 i = 0; i < ID_NFIELDS; i++) {
        const struct id_field *const f = &id_fields[i];
        const u64 m = id_field_max(f) << f->lsb;

        if (f->crm != crm || f->op2 != op2 || (rest & m) == 0U)
            continue;
        rest &= ~m;
        if (!said[i])
            printf("FAIL id_filter: %s[%u:%u] %llu reads %llu, want %llu (VM with%s PMU)\n",
                   f->name, f->lsb + f->width - 1U, f->lsb,
                   (unsigned long long)((raw & m) >> f->lsb),
                   (unsigned long long)((got & m) >> f->lsb),
                   (unsigned long long)((want & m) >> f->lsb), pmu ? "" : "out");
        said[i] = true;
    }
    if (rest != 0U && !said_reg[enc]) {
        printf("FAIL id_filter: S3_0_C0_C%u_%u bits 0x%llx have no field and are not 0\n", crm, op2,
               (unsigned long long)rest);
        said_reg[enc] = true;
    }
}

int main(void)
{
    u64 seen[0x80] = { 0 };

    /* the list itself: no two fields of a register overlap */
    for (u32 i = 0; i < ID_NFIELDS; i++) {
        const struct id_field *const f = &id_fields[i];
        const u64 m = id_field_max(f) << f->lsb;

        TEST_ASSERT(f->crm >= 1U && f->crm < 8U && f->op2 < 8U && f->lsb + f->width <= 64U &&
                    f->most < id_field_max(f));
        TEST_ASSERT((seen[ID_ENC(f->crm, f->op2)] & m) == 0U);
        seen[ID_ENC(f->crm, f->op2)] |= m;
    }

    for (u32 pmu = 0; pmu < 2U; pmu++) {
        for (u32 enc = 0; enc < 0x80U; enc++) {
            if ((enc & 8U) != 0U)
                continue;
            check(enc >> 4, enc & 7U, ~0ULL, pmu != 0U);
            check(enc >> 4, enc & 7U, 0, pmu != 0U);
            for (u32 bit = 0; bit < 64U; bit++)
                check(enc >> 4, enc & 7U, 1ULL << bit, pmu != 0U);
        }
        for (u32 i = 0; i < ID_NFIELDS; i++) {
            const struct id_field *const f = &id_fields[i];

            for (u64 v = 0; v <= id_field_max(f); v++) {
                check(f->crm, f->op2, v << f->lsb, pmu != 0U);
                check(f->crm, f->op2, ~(id_field_max(f) << f->lsb) | v << f->lsb, pmu != 0U);
            }
        }
    }

    /* by the numbers, whatever the list says: cortex-a72's ID_AA64DFR0_EL1
     * loses its PMU, cortex-a76's ID_AA64MMFR1_EL1 its LORegions; no FP
     * and no 4 KB granule (0xF) do not turn into both (0) */
    TEST_ASSERT(id_reg_filter(ID_ENC(5U, 0U), 0x10305106ULL, false) == 0x10305006ULL);
    TEST_ASSERT(id_reg_filter(ID_ENC(5U, 0U), 0x10305106ULL, true) == 0x10305106ULL);
    TEST_ASSERT(id_reg_filter(ID_ENC(7U, 1U), 0x10212122ULL, false) == 0x10202122ULL);
    TEST_ASSERT(id_reg_filter(ID_ENC(4U, 0U), 0xFF0000ULL, false) == 0xFF0000ULL);
    TEST_ASSERT(id_reg_filter(ID_ENC(7U, 0U), 0xF0000000ULL, false) == 0xF0000000ULL);

    printf("id_filter %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
