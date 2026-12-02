/* SPDX-License-Identifier: BSD-3-Clause */
/* HV-045/AMD: the SVM nested page table builder and teardown. */
#include <pgpool.h>
#include "host_test.h"
#include "npt.h"

int tests_run, tests_failed;

static u64 mem[8 * 512] __attribute__((aligned(4096)));

#define MB2 0x200000ULL
#define GB1 0x40000000ULL

static u64 *tbl(u64 e) { return (u64 *)(uintptr_t)(e & 0x000FFFFFFFFFF000ULL); }

int main(void)
{
    struct pg_pool p;
    u64 *root;

    TEST_ASSERT(pg_pool_init(&p, mem, 8) == 0);
    root = pg_pool_alloc(&p);

    /* Four 2 MB pages straddling the 1 GB line: one PDPT, two PDs. */
    TEST_ASSERT(npt_map_2m(&p, root, GB1 - 2 * MB2, 0x80000000ULL, 4 * MB2) == 0);
    TEST_ASSERT(pg_pool_used(&p) == 4);
    TEST_ASSERT((root[0] & 0xFFF) == 0x7);
    u64 *pdpt = tbl(root[0]);
    TEST_ASSERT((pdpt[0] & 0xFFF) == 0x7 && (pdpt[1] & 0xFFF) == 0x7);
    TEST_ASSERT(tbl(pdpt[0])[510] == (0x80000000ULL | 0x87));
    TEST_ASSERT(tbl(pdpt[0])[511] == ((0x80000000ULL + MB2) | 0x87));
    TEST_ASSERT(tbl(pdpt[1])[0] == ((0x80000000ULL + 2 * MB2) | 0x87));
    TEST_ASSERT(tbl(pdpt[1])[1] == ((0x80000000ULL + 3 * MB2) | 0x87));
    TEST_ASSERT(tbl(pdpt[1])[2] == 0);

    /* A mapped slot is not mapped again; misaligned, empty and
     * out-of-range requests are refused, taking nothing. */
    TEST_ASSERT(npt_map_2m(&p, root, GB1, 0, MB2) != 0);
    TEST_ASSERT(npt_map_2m(&p, root, 0x1000, 0, MB2) != 0);
    TEST_ASSERT(npt_map_2m(&p, root, 0, 0x1000, MB2) != 0);
    TEST_ASSERT(npt_map_2m(&p, root, 0, 0, MB2 + 0x1000) != 0);
    TEST_ASSERT(npt_map_2m(&p, root, 0, 0, 0) != 0);
    TEST_ASSERT(npt_map_2m(&p, root, (1ULL << 48) - MB2, 0, 2 * MB2) != 0);
    TEST_ASSERT(npt_map_2m(&p, root, ~(MB2 - 1), 0, 2 * MB2) != 0);
    TEST_ASSERT(npt_map_2m(&p, root, 0, ~(MB2 - 1), 2 * MB2) != 0);   /* hpa + size wraps */
    TEST_ASSERT(npt_map_2m(&p, root, 0, (1ULL << 52) - MB2, 2 * MB2) != 0);
    TEST_ASSERT(pg_pool_used(&p) == 4);

    /* A 4 KB table under a PD (HV-046/AMD will make them) goes back too. */
    u64 *pt = pg_pool_alloc(&p);
    tbl(pdpt[1])[5] = (u64)(uintptr_t)pt | 0x7;
    TEST_ASSERT(pg_pool_used(&p) == 5);

    /* Teardown leaves only the root, cleared. */
    npt_teardown(&p, root);
    TEST_ASSERT(pg_pool_used(&p) == 1);
    unsigned left = 0;
    for (unsigned i = 0; i < 512; i++)
        left += root[i] != 0;
    TEST_ASSERT(left == 0);

    /* An exhausted pool fails the map part-way; teardown returns what it took. */
    for (unsigned i = 0; i < 5; i++)
        TEST_ASSERT(pg_pool_alloc(&p) != NULL);     /* 2 pages left */
    TEST_ASSERT(npt_map_2m(&p, root, GB1 - MB2, 0, 2 * MB2) != 0);
    TEST_ASSERT(pg_pool_used(&p) == 8);
    npt_teardown(&p, root);
    TEST_ASSERT(pg_pool_used(&p) == 6);

    /* A 1 GB leaf is neither walked into nor freed as a table. */
    TEST_ASSERT(npt_map_2m(&p, root, 0, 0, MB2) == 0);         /* PDPT + PD */
    TEST_ASSERT(pg_pool_used(&p) == 8);
    tbl(root[0])[3] = (3 * GB1) | 0x87;                         /* 1 GB leaf */
    TEST_ASSERT(npt_map_2m(&p, root, 3 * GB1, 0, MB2) != 0);
    npt_teardown(&p, root);
    TEST_ASSERT(pg_pool_used(&p) == 6);

    /* A second 512 GB slot gets its own PDPT. */
    TEST_ASSERT(npt_map_2m(&p, root, 1ULL << 39, 0, MB2) == 0);
    TEST_ASSERT((root[1] & 1) && !(root[0] & 1));
    npt_teardown(&p, root);
    TEST_ASSERT(pg_pool_used(&p) == 6);

    printf("npt %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
