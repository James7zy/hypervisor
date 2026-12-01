/* SPDX-License-Identifier: BSD-3-Clause */
/* HV-019: the SPI waiting set behind LR1. */
#include <spi_q.h>
#include "host_test.h"

int tests_run;
int tests_failed;

int main(void)
{
    struct spi_q q;
    struct spi_q_ent e;

    spi_q_reset(&q);
    TEST_ASSERT(!spi_q_take(&q, &e));            /* empty */

    /* FIFO order with the physical tag preserved. */
    TEST_ASSERT(spi_q_push(&q, 33, 0));           /* console */
    TEST_ASSERT(spi_q_push(&q, 40, 100));         /* passthrough */
    TEST_ASSERT(spi_q_take(&q, &e) && e.intid == 33 && e.phys == 0);
    TEST_ASSERT(spi_q_take(&q, &e) && e.intid == 40 && e.phys == 100);
    TEST_ASSERT(!spi_q_take(&q, &e));

    /* Duplicates coalesce; a full queue drops and counts. */
    TEST_ASSERT(spi_q_push(&q, 33, 0));
    TEST_ASSERT(spi_q_push(&q, 33, 0));
    TEST_ASSERT(q.n == 1);
    TEST_ASSERT(spi_q_push(&q, 40, 0));
    TEST_ASSERT(!spi_q_push(&q, 41, 0));
    TEST_ASSERT(q.drops == 1);
    TEST_ASSERT(q.n == SPI_Q_DEPTH);

    /* ICPENDR removes a specific INTID only. */
    TEST_ASSERT(spi_q_remove(&q, 40));
    TEST_ASSERT(!spi_q_remove(&q, 40));
    TEST_ASSERT(q.n == 1 && q.e[0].intid == 33);
    TEST_ASSERT(spi_q_push(&q, 41, 0));           /* space again */
    TEST_ASSERT(q.n == 2);

    spi_q_reset(&q);
    TEST_ASSERT(q.n == 0 && q.drops == 0);

    printf("spi_q %s (%d assertions)\n",
           tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
