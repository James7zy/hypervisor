/* SPDX-License-Identifier: BSD-3-Clause */
/* DM-005/common: the DM's interrupt-line table. */
#include <errno.h>
#include <stdio.h>
#include "host_test.h"
#include "irq.h"
#include "guest_layout.h"

int tests_run;
int tests_failed;

int main(void)
{
    struct dm_irq_table t;
    uint32_t g = 0;

    /* The arm64 layout's range: SPI 65 + n is INTID 97 + n. */
    TEST_ASSERT(GUEST_VIRTIO_GSI == GUEST_VIRTIO_SPI + 32U);
    TEST_ASSERT(GUEST_VIRTIO_SLOTS >= 1 && GUEST_VIRTIO_SLOTS <= 64);

    TEST_ASSERT(irq_table_init(&t, 97, 0) == -EINVAL);
    TEST_ASSERT(irq_table_init(&t, 97, 65) == -EINVAL);     /* wider than the bitmap */
    TEST_ASSERT(irq_table_init(&t, 97, 64) == 0);
    TEST_ASSERT(irq_reserve(&t, 97 + 63) == 0);             /* the last bit works */

    TEST_ASSERT(irq_table_init(&t, 97, 4) == 0);
    TEST_ASSERT(irq_reserve(&t, 96) == -EINVAL);            /* base - 1 */
    TEST_ASSERT(irq_reserve(&t, 101) == -EINVAL);           /* base + count */
    TEST_ASSERT(irq_reserve(&t, 98) == 0);                  /* a static VM's line */
    TEST_ASSERT(irq_reserve(&t, 98) == -EBUSY);
    TEST_ASSERT(irq_alloc(&t, &g) == 0 && g == 97);         /* lowest free */
    TEST_ASSERT(irq_alloc(&t, &g) == 0 && g == 99);         /* skips the reserved one */
    TEST_ASSERT(irq_reserve(&t, 99) == -EBUSY);             /* allocated is taken too */
    TEST_ASSERT(irq_alloc(&t, &g) == 0 && g == 100);
    g = 0;
    TEST_ASSERT(irq_alloc(&t, &g) == -ENOSPC && g == 0);
    TEST_ASSERT(irq_reserve(&t, 97) == -EBUSY);

    printf("irq_table %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
