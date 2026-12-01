/* SPDX-License-Identifier: BSD-3-Clause */
/* XL-004: the physical-INTID ownership table. */
#include <intid_owner.h>
#include "host_test.h"

int tests_run;
int tests_failed;

int main(void)
{
    intid_owner_reset();

    /* Everything starts unassigned, and out-of-range queries fail. */
    TEST_ASSERT(intid_owner_query(0) == INTID_OWNER_UNASSIGNED);
    TEST_ASSERT(intid_owner_query(33) == INTID_OWNER_UNASSIGNED);
    TEST_ASSERT(intid_owner_query(INTID_OWNER_MAX) == ~0ULL);
    TEST_ASSERT(intid_owner_query(0xFFFFU) == ~0ULL);

    /* EL2 claims; a second claim of the same INTID is refused, as is a bad
     * owner code or an out-of-range INTID. */
    TEST_ASSERT(intid_owner_claim(27, INTID_OWNER_HYP, 0) == 0);
    TEST_ASSERT(intid_owner_claim(33, INTID_OWNER_HYP, 0) == 0);
    TEST_ASSERT(intid_owner_claim(27, INTID_OWNER_SERVICE, 0) == -1);
    TEST_ASSERT(intid_owner_claim(40, INTID_OWNER_USER_VM, 1) == 0);
    TEST_ASSERT(intid_owner_claim(41, 4, 1) == -1);
    TEST_ASSERT(intid_owner_claim(INTID_OWNER_MAX, INTID_OWNER_HYP, 0) == -1);

    /* The word carries owner in bits[1:0] and vmid in bits[15:8]. */
    TEST_ASSERT(intid_owner_query(27) == INTID_OWNER_HYP);
    TEST_ASSERT(intid_owner_query(40) == (INTID_OWNER_USER_VM | (1ULL << 8)));
    TEST_ASSERT(intid_owner_query(39) == INTID_OWNER_UNASSIGNED);

    /* HV-019/common: release frees only the exact claim it names. */
    TEST_ASSERT(intid_owner_release(40, INTID_OWNER_USER_VM, 2) == -1);
    TEST_ASSERT(intid_owner_release(40, INTID_OWNER_SERVICE, 1) == -1);
    TEST_ASSERT(intid_owner_release(39, INTID_OWNER_UNASSIGNED, 0) == -1);
    TEST_ASSERT(intid_owner_release(INTID_OWNER_MAX, INTID_OWNER_USER_VM, 1) == -1);
    TEST_ASSERT(intid_owner_release(40, INTID_OWNER_USER_VM, 1) == 0);
    TEST_ASSERT(intid_owner_query(40) == INTID_OWNER_UNASSIGNED);
    TEST_ASSERT(intid_owner_release(40, INTID_OWNER_USER_VM, 1) == -1);
    TEST_ASSERT(intid_owner_claim(40, INTID_OWNER_SERVICE, 0) == 0);

    /* Reset clears everything. */
    intid_owner_reset();
    TEST_ASSERT(intid_owner_query(27) == INTID_OWNER_UNASSIGNED);

    printf("intid_owner %s (%d assertions)\n",
           tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
