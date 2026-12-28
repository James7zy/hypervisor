/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * SVM nested page tables: build, edit, split,
 * rollback, lookup, teardown -- the shape of s2_test.c. Entry bits are
 * spelled out (AMD APM vol. 2, 5.3 long-mode paging: P 0, RW 1, U 2, PWT 3,
 * PCD 4, PS 7, NX 63) rather than taken from the implementation.
 */
#include <pgpool.h>
#include <vm_mem.h>
#include "host_test.h"
#include "npt.h"

int tests_run, tests_failed;

#define PG   0x1000ULL
#define MB2  0x200000ULL
#define GB1  0x40000000ULL
#define TBL  0x7ULL                     /* P RW U */
#define LEAF 0x7ULL                     /* P RW U, WB */
#define PS   0x80ULL
#define NX   (1ULL << 63)
#define HPA  0x80000000ULL

static u64 mem[16 * 512] __attribute__((aligned(4096)));
static struct pg_pool p;
static u64 *root;

static u64 *tbl(u64 e) { return (u64 *)(uintptr_t)(e & 0x000FFFFFFFFFF000ULL); }
static u64 *pd(u64 gpa) { return tbl(tbl(root[(gpa >> 39) & 511])[(gpa >> 30) & 511]); }

static void reset(u32 pages)
{
    TEST_ASSERT(pg_pool_init(&p, mem, pages) == 0);
    root = pg_pool_alloc(&p);
}

static u64 look(u64 gpa)
{
    u64 hpa = 0;

    return npt_lookup(root, gpa, &hpa) == 0 ? hpa : ~0ULL;
}

int main(void)
{
    bool f = false;

    /* VM_MEM_* -> leaf bits: RW, PWT/PCD (host PAT 0 WB, 1 WC, 3 UC), NX. */
    TEST_ASSERT(npt_attr_from_prot(&npt_fmt_svm, VM_MEM_R | VM_MEM_W | VM_MEM_X) == 0x2);
    TEST_ASSERT(npt_attr_from_prot(&npt_fmt_svm, VM_MEM_R) == NX);
    TEST_ASSERT(npt_attr_from_prot(&npt_fmt_svm, VM_MEM_R | VM_MEM_W | VM_MEM_X | VM_MEM_DEVICE) ==
                (0x1AULL | NX));
    TEST_ASSERT(npt_attr_from_prot(&npt_fmt_svm, VM_MEM_R | VM_MEM_W | VM_MEM_WC) == (0xAULL | NX));
    TEST_ASSERT(npt_attr_from_prot(&npt_fmt_svm, VM_MEM_W) == NPT_ATTR_INVALID);
    TEST_ASSERT(npt_attr_from_prot(&npt_fmt_svm, VM_MEM_R | (3U << VM_MEM_TYPE_SHIFT)) == NPT_ATTR_INVALID);
    TEST_ASSERT(npt_attr_from_prot(&npt_fmt_svm, VM_MEM_R | 0x40U) == NPT_ATTR_INVALID);

    /* 4 KB, 2 MB, 2 MB, 4 KB across the 1 GB line: PDPT, two PDs, two PTs. */
    reset(16);
    u64 g = GB1 - MB2 - PG, h = HPA - MB2 - PG;
    TEST_ASSERT(npt_map(&npt_fmt_svm, &p, root, g, h, 2 * MB2 + 2 * PG, 0x2, &f) == 0 && f);
    TEST_ASSERT(pg_pool_used(&p) == 6);
    TEST_ASSERT((root[0] & 0xFFF) == TBL);
    TEST_ASSERT((pd(g)[510] & 0xFFF) == TBL);
    TEST_ASSERT(tbl(pd(g)[510])[511] == (h | LEAF));
    TEST_ASSERT(pd(g)[511] == ((HPA - MB2) | LEAF | PS));
    TEST_ASSERT(pd(GB1)[0] == (HPA | LEAF | PS));
    TEST_ASSERT(tbl(pd(GB1)[1])[0] == ((HPA + MB2) | LEAF));
    TEST_ASSERT(look(GB1 + 0x1234) == HPA + 0x1234);
    TEST_ASSERT(look(g + 0x10) == h + 0x10);
    TEST_ASSERT(look(GB1 + MB2 + PG) == ~0ULL);

    /* Refusals take nothing: in the way, misaligned, empty, out of range,
     * hpa wrap, bad attributes (unknown bit, PAT index 2). */
    f = false;
    TEST_ASSERT(npt_map(&npt_fmt_svm, &p, root, GB1 - PG, 0, 2 * PG, 0x2, &f) == NPT_EINVAL);
    TEST_ASSERT(npt_map(&npt_fmt_svm, &p, root, 0x10, 0, PG, 0x2, &f) == NPT_EINVAL);
    TEST_ASSERT(npt_map(&npt_fmt_svm, &p, root, 0, 0x10, PG, 0x2, &f) == NPT_EINVAL);
    TEST_ASSERT(npt_map(&npt_fmt_svm, &p, root, 0, 0, 0, 0x2, &f) == NPT_EINVAL);
    TEST_ASSERT(npt_map(&npt_fmt_svm, &p, root, (1ULL << 48) - PG, 0, 2 * PG, 0x2, &f) == NPT_EINVAL);
    TEST_ASSERT(npt_map(&npt_fmt_svm, &p, root, 0, (1ULL << 52) - PG, 2 * PG, 0x2, &f) == NPT_EINVAL);
    TEST_ASSERT(npt_unmap(&npt_fmt_svm, &p, root, (1ULL << 48) - PG, 2 * PG, &f) == NPT_EINVAL);
    TEST_ASSERT(npt_protect(&npt_fmt_svm, &p, root, ~(PG - 1), 2 * PG, 0x2, &f) == NPT_EINVAL);
    TEST_ASSERT(npt_map(&npt_fmt_svm, &p, root, 0, ~(PG - 1), 2 * PG, 0x2, &f) == NPT_EINVAL);
    TEST_ASSERT(npt_map(&npt_fmt_svm, &p, root, 0, 0, PG, 0x40, &f) == NPT_EINVAL);
    TEST_ASSERT(npt_map(&npt_fmt_svm, &p, root, 0, 0, PG, 0x10, &f) == NPT_EINVAL);
    TEST_ASSERT(pg_pool_used(&p) == 6 && !f);
    TEST_ASSERT(look(GB1 - PG) == HPA - PG);

    /* PROTECT one page inside a 2 MB leaf: split, same translation, only
     * that page read-only + NX; the rest keeps its bits. */
    TEST_ASSERT(npt_protect(&npt_fmt_svm, &p, root, GB1 + 5 * PG, PG, NX, &f) == 0 && f);
    TEST_ASSERT(pg_pool_used(&p) == 7);
    TEST_ASSERT((pd(GB1)[0] & 0xFFF) == TBL);
    TEST_ASSERT(tbl(pd(GB1)[0])[5] == ((HPA + 5 * PG) | 0x5 | NX));
    TEST_ASSERT(tbl(pd(GB1)[0])[4] == ((HPA + 4 * PG) | LEAF));
    TEST_ASSERT(tbl(pd(GB1)[0])[511] == ((HPA + 511 * PG) | LEAF));
    TEST_ASSERT(look(GB1 + 5 * PG + 8) == HPA + 5 * PG + 8);
    /* a write goes through a writable leaf only */
    u64 wh = 0;
    TEST_ASSERT(npt_lookup_access(&npt_fmt_svm, root, GB1 + 5 * PG + 8, false, &wh) == 0 &&
                wh == HPA + 5 * PG + 8);
    TEST_ASSERT(npt_lookup_access(&npt_fmt_svm, root, GB1 + 5 * PG, true, &wh) == NPT_EINVAL);
    TEST_ASSERT(npt_lookup_access(&npt_fmt_svm, root, GB1 + 4 * PG, true, &wh) == 0 &&
                wh == HPA + 4 * PG);
    TEST_ASSERT(npt_lookup_access(&npt_fmt_svm, root, GB1 + MB2 + 8, true, &wh) == 0);  /* 2 MB */
    /* The same attributes again change nothing. */
    f = false;
    TEST_ASSERT(npt_protect(&npt_fmt_svm, &p, root, GB1 + 5 * PG, PG, NX, &f) == 0 && !f);
    /* Memory type and write back on: an existing 4 KB leaf changes, so flush. */
    f = false;
    TEST_ASSERT(npt_protect(&npt_fmt_svm, &p, root, GB1 + 5 * PG, PG, 0x2 | 0x18, &f) == 0 && f);
    TEST_ASSERT(tbl(pd(GB1)[0])[5] == ((HPA + 5 * PG) | LEAF | 0x18));

    /* A range not wholly mapped: EINVAL, nothing changes. */
    f = false;
    TEST_ASSERT(npt_protect(&npt_fmt_svm, &p, root, GB1 + MB2, 2 * PG, NX, &f) == NPT_EINVAL);
    TEST_ASSERT(npt_unmap(&npt_fmt_svm, &p, root, GB1 + MB2, 2 * PG, &f) == NPT_EINVAL);
    TEST_ASSERT(!f && look(GB1 + MB2) == HPA + MB2);

    /* A split the pool cannot afford: ENOMEM, the 2 MB leaf unchanged. */
    for (u32 i = pg_pool_used(&p); i < 16; i++)
        TEST_ASSERT(pg_pool_alloc(&p) != NULL);
    u64 before = pd(g)[511];
    f = false;
    TEST_ASSERT(npt_protect(&npt_fmt_svm, &p, root, GB1 - MB2 + PG, PG, NX, &f) == NPT_ENOMEM);
    TEST_ASSERT(!f);                /* nothing split, nothing to flush */
    TEST_ASSERT(npt_unmap(&npt_fmt_svm, &p, root, GB1 - MB2 + PG, PG, &f) == NPT_ENOMEM);
    TEST_ASSERT(pd(g)[511] == before);

    /* A split that succeeds before the second end's split runs dry: ENOMEM,
     * same translation, but *flush is set -- the 2 MB TLB entry is stale. */
    reset(4);                       /* root, PDPT, PD + one split */
    TEST_ASSERT(npt_map(&npt_fmt_svm, &p, root, 0, 0, 2 * MB2, 0x2, &f) == 0);
    f = false;
    TEST_ASSERT(npt_protect(&npt_fmt_svm, &p, root, PG, MB2, NX, &f) == NPT_ENOMEM);
    TEST_ASSERT(f && look(PG) == PG && look(MB2 + PG) == MB2 + PG);

    /* ENOMEM part-way through a map: all or nothing. */
    reset(3);                       /* root, PDPT, PD: no room for the PT */
    TEST_ASSERT(npt_map(&npt_fmt_svm, &p, root, 0, 0, MB2 + PG, 0x2, &f) == NPT_ENOMEM);
    TEST_ASSERT(pg_pool_used(&p) == 1 && root[0] == 0 && look(0) == ~0ULL);
    /* ENOMEM on the first leaf: the tables it just made go back too. */
    f = false;
    TEST_ASSERT(npt_map(&npt_fmt_svm, &p, root, 0, 0, PG, 0x2, &f) == NPT_ENOMEM);
    TEST_ASSERT(pg_pool_used(&p) == 1 && root[0] == 0);
    /* ... and *flush is set: a walk may have cached the links to them. */
    TEST_ASSERT(f);
    /* With no page for the first table nothing was linked: not set. */
    reset(1);
    f = false;
    TEST_ASSERT(npt_map(&npt_fmt_svm, &p, root, 0, 0, PG, 0x2, &f) == NPT_ENOMEM && !f);
    /* ... and an existing mapping in the middle of a map: same. */
    reset(16);
    TEST_ASSERT(npt_map(&npt_fmt_svm, &p, root, 3 * PG, 0, PG, 0x2, &f) == 0);
    TEST_ASSERT(npt_map(&npt_fmt_svm, &p, root, 0, 0, 4 * PG, 0x2, &f) == NPT_EINVAL);
    TEST_ASSERT(look(0) == ~0ULL && look(3 * PG) == 0 && pg_pool_used(&p) == 4);

    /* A split keeps NX and the memory type of the 2 MB leaf. */
    reset(16);
    TEST_ASSERT(npt_map(&npt_fmt_svm, &p, root, 0, MB2, MB2, NX | 0x18, &f) == 0);
    TEST_ASSERT(npt_protect(&npt_fmt_svm, &p, root, 3 * PG, PG, NX, &f) == 0);
    TEST_ASSERT(tbl(pd(0)[0])[4] == ((MB2 + 4 * PG) | 0x5 | 0x18 | NX));
    /* A 2 MB-aligned gpa with an hpa that is not: 4 KB leaves only. */
    reset(16);
    TEST_ASSERT(npt_map(&npt_fmt_svm, &p, root, 0, PG, MB2, 0x2, &f) == 0);
    TEST_ASSERT((pd(0)[0] & PS) == 0 && tbl(pd(0)[0])[511] == ((PG + 511 * PG) | LEAF));

    /* UNMAP: a page out of a 2 MB leaf, then the rest; empty tables go. */
    reset(16);
    TEST_ASSERT(npt_map(&npt_fmt_svm, &p, root, MB2, 0, MB2, 0x2, &f) == 0);
    TEST_ASSERT(pg_pool_used(&p) == 3);
    TEST_ASSERT(npt_unmap(&npt_fmt_svm, &p, root, MB2 + 7 * PG, PG, &f) == 0);
    TEST_ASSERT(pg_pool_used(&p) == 4);
    TEST_ASSERT(look(MB2 + 7 * PG) == ~0ULL && look(MB2 + 8 * PG) == 8 * PG);
    TEST_ASSERT(npt_unmap(&npt_fmt_svm, &p, root, MB2, 7 * PG, &f) == 0);
    TEST_ASSERT(npt_unmap(&npt_fmt_svm, &p, root, MB2 + 8 * PG, MB2 - 8 * PG, &f) == 0);
    TEST_ASSERT(pg_pool_used(&p) == 1 && root[0] == 0);

    /* A 1 GB leaf (never made here) is neither walked into nor freed. */
    TEST_ASSERT(npt_map(&npt_fmt_svm, &p, root, 0, 0, PG, 0x2, &f) == 0);
    tbl(root[0])[3] = (3 * GB1) | LEAF | PS;
    TEST_ASSERT(npt_map(&npt_fmt_svm, &p, root, 3 * GB1, 0, PG, 0x2, &f) == NPT_EINVAL);
    TEST_ASSERT(look(3 * GB1) == ~0ULL);
    TEST_ASSERT(npt_unmap(&npt_fmt_svm, &p, root, 3 * GB1, PG, &f) == NPT_EINVAL);
    npt_teardown(&p, root);
    TEST_ASSERT(pg_pool_used(&p) == 1);
    unsigned left = 0;
    for (unsigned i = 0; i < 512; i++)
        left += root[i] != 0;
    TEST_ASSERT(left == 0);

    /* Teardown returns PDPT, PD and PT pages of a mixed tree. */
    TEST_ASSERT(npt_map(&npt_fmt_svm, &p, root, 1ULL << 39, 0, MB2 + PG, 0x2, &f) == 0);
    TEST_ASSERT(pg_pool_used(&p) == 4);
    npt_teardown(&p, root);
    TEST_ASSERT(pg_pool_used(&p) == 1);

    printf("npt %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
