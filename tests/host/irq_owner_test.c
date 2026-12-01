/* SPDX-License-Identifier: BSD-3-Clause */
/* XL-004: the physical interrupt ownership table. */
#include <irq_owner.h>
#include "host_test.h"

int tests_run;
int tests_failed;

int main(void)
{
    irq_owner_reset();

    /* Everything starts unassigned, and out-of-range queries fail. */
    TEST_ASSERT(irq_owner_query(0) == IRQ_OWNER_UNASSIGNED);
    TEST_ASSERT(irq_owner_query(33) == IRQ_OWNER_UNASSIGNED);
    TEST_ASSERT(irq_owner_query(IRQ_OWNER_MAX) == ~0ULL);
    TEST_ASSERT(irq_owner_query(0xFFFFU) == ~0ULL);

    /* EL2 claims; a second claim of the same interrupt is refused, as is a bad
     * owner code or an out-of-range number. */
    TEST_ASSERT(irq_owner_claim(27, IRQ_OWNER_HYP, 0) == 0);
    TEST_ASSERT(irq_owner_claim(33, IRQ_OWNER_HYP, 0) == 0);
    TEST_ASSERT(irq_owner_claim(27, IRQ_OWNER_SERVICE, 0) == -1);
    TEST_ASSERT(irq_owner_claim(40, IRQ_OWNER_USER_VM, 1) == 0);
    TEST_ASSERT(irq_owner_claim(41, 4, 1) == -1);
    TEST_ASSERT(irq_owner_claim(IRQ_OWNER_MAX, IRQ_OWNER_HYP, 0) == -1);

    /* The word carries owner in bits[1:0] and vmid in bits[15:8]. */
    TEST_ASSERT(irq_owner_query(27) == IRQ_OWNER_HYP);
    TEST_ASSERT(irq_owner_query(40) == (IRQ_OWNER_USER_VM | (1ULL << 8)));
    TEST_ASSERT(irq_owner_query(39) == IRQ_OWNER_UNASSIGNED);

    /* HV-019/common: release frees only the exact claim it names. */
    TEST_ASSERT(irq_owner_release(40, IRQ_OWNER_USER_VM, 2) == -1);
    TEST_ASSERT(irq_owner_release(40, IRQ_OWNER_SERVICE, 1) == -1);
    TEST_ASSERT(irq_owner_release(39, IRQ_OWNER_UNASSIGNED, 0) == -1);
    TEST_ASSERT(irq_owner_release(IRQ_OWNER_MAX, IRQ_OWNER_USER_VM, 1) == -1);
    TEST_ASSERT(irq_owner_release(40, IRQ_OWNER_USER_VM, 1) == 0);
    TEST_ASSERT(irq_owner_query(40) == IRQ_OWNER_UNASSIGNED);
    TEST_ASSERT(irq_owner_release(40, IRQ_OWNER_USER_VM, 1) == -1);
    TEST_ASSERT(irq_owner_claim(40, IRQ_OWNER_SERVICE, 0) == 0);

    /* Reset clears everything. */
    irq_owner_reset();
    TEST_ASSERT(irq_owner_query(27) == IRQ_OWNER_UNASSIGNED);

    printf("irq_owner %s (%d assertions)\n",
           tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
