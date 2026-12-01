/* SPDX-License-Identifier: BSD-3-Clause */
/* HV-046/common: the page-table page pool shared by every arch's tables. */
#include <string.h>
#include <pgpool.h>
#include "host_test.h"

int tests_run, tests_failed;

static u64 mem[5 * 512] __attribute__((aligned(4096)));

static bool zeroed(const u64 *t)
{
    for (unsigned i = 0; i < 512; i++)
        if (t[i] != 0)
            return false;
    return true;
}

int main(void)
{
    struct pg_pool p;
    u64 *t[5];

    /* Configuration: never smaller than the old fixed pool. */
    TEST_ASSERT(PG_POOL_PAGES >= 256);

    /* Init rejects nothing, too much, or misaligned memory. */
    TEST_ASSERT(pg_pool_init(&p, mem, 0) != 0);
    TEST_ASSERT(pg_pool_init(&p, mem, PG_POOL_PAGES + 1) != 0);
    TEST_ASSERT(pg_pool_init(&p, (u8 *)mem + 8, 4) != 0);

    memset(mem, 0xA5, sizeof(mem));
    TEST_ASSERT(pg_pool_init(&p, mem, 4) == 0);
    TEST_ASSERT(pg_pool_used(&p) == 0);

    /* Four distinct zeroed pages, then exhaustion is NULL, not a crash. */
    for (unsigned i = 0; i < 4; i++) {
        t[i] = pg_pool_alloc(&p);
        TEST_ASSERT(t[i] != NULL && zeroed(t[i]));
        for (unsigned j = 0; j < i; j++)
            TEST_ASSERT(t[i] != t[j]);
    }
    TEST_ASSERT(pg_pool_used(&p) == 4);
    TEST_ASSERT(pg_pool_alloc(&p) == NULL);
    TEST_ASSERT(pg_pool_used(&p) == 4);

    /* A freed page comes back zeroed, whatever it held. */
    t[2][7] = 0xDEAD;
    pg_pool_free(&p, t[2]);
    TEST_ASSERT(pg_pool_used(&p) == 3);
    t[4] = pg_pool_alloc(&p);
    TEST_ASSERT(t[4] == t[2] && zeroed(t[4]));
    TEST_ASSERT(pg_pool_used(&p) == 4);

    /* Freeing twice, a foreign pointer, a misaligned one or one past the
     * pool's pages changes nothing. */
    pg_pool_free(&p, t[1]);
    pg_pool_free(&p, t[1]);
    TEST_ASSERT(pg_pool_used(&p) == 3);
    static u64 other[512] __attribute__((aligned(4096)));
    pg_pool_free(&p, other);
    pg_pool_free(&p, (u64 *)((u8 *)t[0] + 8));
    pg_pool_free(&p, mem + 4 * 512);              /* page 4: not in a 4-page pool */
    TEST_ASSERT(pg_pool_used(&p) == 3);
    TEST_ASSERT(pg_pool_alloc(&p) == t[1]);       /* only t[1] was free */
    TEST_ASSERT(pg_pool_alloc(&p) == NULL);

    printf("pgpool %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
