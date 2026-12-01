/* SPDX-License-Identifier: BSD-3-Clause */
/* HV-046/common: the per-VM registry of mapped guest-physical ranges. */
#include <string.h>
#include <vm_memmap.h>
#include "host_test.h"

int tests_run, tests_failed;

#define PG 0x1000ULL
#define RW 1U
#define RO 2U

static bool at(const struct vm_memmap *m, u64 gpa, u64 pa, u32 attr)
{
    u64 p = 0;
    u32 a = 0;
    return vm_memmap_lookup(m, gpa, &p, &a) == 0 && p == pa && a == attr;
}

int main(void)
{
    struct vm_memmap m;

    memset(&m, 0, sizeof(m));
    /* Invalid: empty, unaligned, wrapping. */
    TEST_ASSERT(vm_memmap_add(&m, 0x1000, 0x8000, 0, RW) == -1);
    TEST_ASSERT(vm_memmap_add(&m, 0x1800, 0x8000, PG, RW) == -1);
    TEST_ASSERT(vm_memmap_add(&m, ~0ULL - PG + 1, 0x8000, 2 * PG, RW) == -1);

    /* Page by page, contiguous in GPA and PA with one attr: one range. */
    for (u64 i = 0; i < 4; i++)
        TEST_ASSERT(vm_memmap_add(&m, 0x10000 + i * PG, 0x80000 + i * PG, PG, RW) == 0);
    TEST_ASSERT(m.n == 1 && vm_memmap_bytes(&m) == 4 * PG);
    TEST_ASSERT(at(&m, 0x12345, 0x82345, RW));
    /* Contiguous GPA but not PA, or a different attr: separate ranges. */
    TEST_ASSERT(vm_memmap_add(&m, 0x14000, 0x90000, PG, RW) == 0);
    TEST_ASSERT(vm_memmap_add(&m, 0x15000, 0x91000, PG, RO) == 0);
    TEST_ASSERT(m.n == 3);
    /* A page just before the first range merges into it (forward). */
    TEST_ASSERT(vm_memmap_add(&m, 0x0F000, 0x7F000, PG, RW) == 0);
    TEST_ASSERT(m.n == 3 && at(&m, 0x0F000, 0x7F000, RW));
    /* Overlap is refused. */
    TEST_ASSERT(vm_memmap_add(&m, 0x11000, 0xA0000, 2 * PG, RW) == -1);
    TEST_ASSERT(vm_memmap_lookup(&m, 0x20000, NULL, NULL) != 0);

    /* Remove from the middle of a range: it splits in two. */
    TEST_ASSERT(vm_memmap_remove(&m, 0x11000, PG) == 0);
    TEST_ASSERT(m.n == 4 && vm_memmap_lookup(&m, 0x11000, NULL, NULL) != 0);
    TEST_ASSERT(at(&m, 0x12000, 0x82000, RW) && at(&m, 0x10000, 0x80000, RW));
    /* Across ranges, wholly mapped: fine. Touching a hole: refused, untouched. */
    TEST_ASSERT(vm_memmap_remove(&m, 0x10000, 2 * PG) == -1);  /* 0x11000 is a hole */
    TEST_ASSERT(at(&m, 0x10000, 0x80000, RW));
    TEST_ASSERT(vm_memmap_remove(&m, 0x13000, 3 * PG) == 0);   /* 0x13..0x15 */
    TEST_ASSERT(vm_memmap_bytes(&m) == 3 * PG && m.n == 2);

    /* Protect splits and re-merges. */
    TEST_ASSERT(vm_memmap_protect(&m, 0x0F000, PG, RO) == 0);
    TEST_ASSERT(at(&m, 0x0F000, 0x7F000, RO) && at(&m, 0x10000, 0x80000, RW));
    TEST_ASSERT(vm_memmap_protect(&m, 0x0F000, PG, RW) == 0);
    TEST_ASSERT(m.n == 2);                                      /* merged back */
    TEST_ASSERT(vm_memmap_protect(&m, 0x30000, PG, RO) == -1);  /* not mapped */

    /* Full: a new range is refused, and so is a split that needs a slot;
     * neither changes anything. */
    memset(&m, 0, sizeof(m));
    for (u64 i = 0; i < VM_MEMMAP_MAX; i++)
        TEST_ASSERT(vm_memmap_add(&m, i * 0x10000, i * 0x20000, 4 * PG, RW) == 0);
    TEST_ASSERT(m.n == VM_MEMMAP_MAX);
    TEST_ASSERT(vm_memmap_add(&m, 0x7000000, 0x1000, PG, RW) == -2);
    TEST_ASSERT(vm_memmap_remove(&m, 0x1000, PG) == -2);
    TEST_ASSERT(vm_memmap_protect(&m, 0x1000, PG, RO) == -2);
    TEST_ASSERT(vm_memmap_bytes(&m) == VM_MEMMAP_MAX * 4 * PG);
    /* Removing a whole range frees a slot. */
    TEST_ASSERT(vm_memmap_remove(&m, 0, 4 * PG) == 0);
    TEST_ASSERT(vm_memmap_add(&m, 0x7000000, 0x1000, PG, RW) == 0);

    /* An add that bridges two ranges merges all three into one. */
    memset(&m, 0, sizeof(m));
    TEST_ASSERT(vm_memmap_add(&m, 0x1000, 0x10000, PG, RW) == 0);
    TEST_ASSERT(vm_memmap_add(&m, 0x3000, 0x12000, PG, RW) == 0);
    TEST_ASSERT(vm_memmap_add(&m, 0x2000, 0x11000, PG, RW) == 0);
    TEST_ASSERT(m.n == 1 && m.r[0].gpa == 0x1000 && m.r[0].len == 3 * PG);

    /* A full table still takes a page that extends a range at either end. */
    memset(&m, 0, sizeof(m));
    for (u64 i = 0; i < VM_MEMMAP_MAX; i++)
        TEST_ASSERT(vm_memmap_add(&m, i * 0x10000, i * 0x20000, 4 * PG, RW) == 0);
    TEST_ASSERT(vm_memmap_add(&m, 0x4000, 0x4000, PG, RW) == 0);      /* after range 0 */
    TEST_ASSERT(m.n == VM_MEMMAP_MAX && at(&m, 0x4000, 0x4000, RW));
    TEST_ASSERT(vm_memmap_add(&m, 0xF000, 0x1F000, PG, RW) == 0);     /* before range 1 */
    TEST_ASSERT(m.n == VM_MEMMAP_MAX && at(&m, 0xF000, 0x1F000, RW) &&
                at(&m, 0x10000, 0x20000, RW) && m.r[1].gpa == 0xF000);

    /* Protect's cut accounting: one slot free takes one cut, not two; a
     * full table takes none. */
    TEST_ASSERT(vm_memmap_remove(&m, 0x20000, 4 * PG) == 0);          /* n = MAX-1 */
    TEST_ASSERT(m.n == VM_MEMMAP_MAX - 1);
    TEST_ASSERT(vm_memmap_protect(&m, 0x31000, PG, RO) == -2);        /* 2 cuts */
    TEST_ASSERT(m.n == VM_MEMMAP_MAX - 1);
    TEST_ASSERT(vm_memmap_protect(&m, 0x30000, PG, RO) == 0);         /* 1 cut */
    TEST_ASSERT(m.n == VM_MEMMAP_MAX && at(&m, 0x30000, 0x60000, RO) &&
                at(&m, 0x31000, 0x61000, RW));
    TEST_ASSERT(vm_memmap_protect(&m, 0x40000, PG, RO) == -2);        /* full */

    printf("vm_memmap %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
