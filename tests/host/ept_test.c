/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Intel EPT (HV-046/Intel): svm/npt.c's walker with ept_fmt's leaves --
 * entry format, memory type, split, protect, rollback -- the shape of
 * npt_test.c, which covers the walker's range rules. Entry bits are
 * spelled out (SDM vol. 3C, EPT: R 0, W 1, X 2, memory type 5:3, ignore
 * PAT 6, PS 7) rather than taken from the implementation.
 */
#include <pgpool.h>
#include <vm_mem.h>
#include "host_test.h"
#include "ept.h"

int tests_run, tests_failed;

#define PG   0x1000ULL
#define MB2  0x200000ULL
#define TBL  0x7ULL                     /* R W X */
#define WX   0x36ULL                    /* W X, WB (6 << 3): R is the format's */
#define RWX  (WX | 1ULL)
#define HPA  0x80000000ULL

static u64 mem[16 * 512] __attribute__((aligned(4096)));
static struct pg_pool p;
static u64 *root;

static u64 *tbl(u64 e) { return (u64 *)(uintptr_t)(e & 0x000FFFFFFFFFF000ULL); }
static u64 *pd(u64 gpa) { return tbl(tbl(root[(gpa >> 39) & 511])[(gpa >> 30) & 511]); }
static u64 attr(u32 prot) { return npt_attr_from_prot(&ept_fmt, prot); }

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

static int map(u64 gpa, u64 hpa, u64 len, u64 a, bool *f)
{
    return npt_map(&ept_fmt, &p, root, gpa, hpa, len, a, f);
}

static int protect(u64 gpa, u64 len, u64 a, bool *f)
{
    return npt_protect(&ept_fmt, &p, root, gpa, len, a, f);
}

static int unmap(u64 gpa, u64 len, bool *f)
{
    return npt_unmap(&ept_fmt, &p, root, gpa, len, f);
}

int main(void)
{
    bool f = false;

    /* VM_MEM_* -> W, X, memory type: RAM WB with the guest's PAT, device
     * UC ignoring it (IPAT) and never executable, WC. */
    TEST_ASSERT(attr(VM_MEM_R | VM_MEM_W | VM_MEM_X) == WX);
    TEST_ASSERT(attr(VM_MEM_R) == 0x30);
    TEST_ASSERT(attr(VM_MEM_R | VM_MEM_W | VM_MEM_X | VM_MEM_DEVICE) == 0x42);
    TEST_ASSERT(attr(VM_MEM_R | VM_MEM_X | VM_MEM_WC) == 0x0C);
    TEST_ASSERT(attr(VM_MEM_W) == NPT_ATTR_INVALID);
    TEST_ASSERT(attr(VM_MEM_R | (3U << VM_MEM_TYPE_SHIFT)) == NPT_ATTR_INVALID);
    TEST_ASSERT(attr(VM_MEM_R | 0x40U) == NPT_ATTR_INVALID);

    /* A 4 KB and a 2 MB leaf: table entries R W X, R in every leaf, PS on
     * the 2 MB one. */
    reset(16);
    TEST_ASSERT(map(MB2 - PG, HPA - PG, MB2 + PG, WX, &f) == 0 && f);
    TEST_ASSERT(pg_pool_used(&p) == 4);
    TEST_ASSERT(root[0] == ((root[0] & ~0xFFFULL) | TBL));
    TEST_ASSERT(tbl(root[0])[0] == ((tbl(root[0])[0] & ~0xFFFULL) | TBL));
    TEST_ASSERT(pd(0)[0] == ((pd(0)[0] & ~0xFFFULL) | TBL));
    TEST_ASSERT(tbl(pd(0)[0])[511] == ((HPA - PG) | RWX));
    TEST_ASSERT(pd(MB2)[1] == (HPA | RWX | 0x80));
    TEST_ASSERT(look(MB2 + 0x123) == HPA + 0x123 && look(MB2 - PG + 8) == HPA - PG + 8);

    /* Refusals take nothing: memory types this code does not program (UC
     * that honours the guest's PAT, WB ignoring it, reserved 2 and 7),
     * bits the caller does not own (R, PS, NPT's NX = suppress #VE). */
    f = false;
    TEST_ASSERT(map(4 * MB2, 0, PG, 0x00, &f) == NPT_EINVAL);
    TEST_ASSERT(map(4 * MB2, 0, PG, 0x70, &f) == NPT_EINVAL);
    TEST_ASSERT(map(4 * MB2, 0, PG, 0x10, &f) == NPT_EINVAL);
    TEST_ASSERT(map(4 * MB2, 0, PG, 0x38, &f) == NPT_EINVAL);
    TEST_ASSERT(map(4 * MB2, 0, PG, 0x31, &f) == NPT_EINVAL);
    TEST_ASSERT(map(4 * MB2, 0, PG, 0xB0, &f) == NPT_EINVAL);
    TEST_ASSERT(map(4 * MB2, 0, PG, (1ULL << 63) | 0x30, &f) == NPT_EINVAL);
    TEST_ASSERT(protect(MB2, PG, 0x00, &f) == NPT_EINVAL);
    TEST_ASSERT(pg_pool_used(&p) == 4 && !f && look(4 * MB2) == ~0ULL);

    /* PROTECT one page of the 2 MB leaf read-only: split, PS gone, only
     * that page changes. */
    TEST_ASSERT(protect(MB2 + 5 * PG, PG, 0x30, &f) == 0 && f);
    TEST_ASSERT(pg_pool_used(&p) == 5);
    TEST_ASSERT(pd(MB2)[1] == ((pd(MB2)[1] & ~0xFFFULL) | TBL));
    TEST_ASSERT(tbl(pd(MB2)[1])[5] == ((HPA + 5 * PG) | 0x31));
    TEST_ASSERT(tbl(pd(MB2)[1])[4] == ((HPA + 4 * PG) | RWX));
    TEST_ASSERT(tbl(pd(MB2)[1])[511] == ((HPA + 511 * PG) | RWX));
    TEST_ASSERT(look(MB2 + 5 * PG + 8) == HPA + 5 * PG + 8);
    /* HV-024/x86: a write goes through a writable leaf only */
    u64 h = 0;
    TEST_ASSERT(npt_lookup_access(&ept_fmt, root, MB2 + 5 * PG + 8, false, &h) == 0 &&
                h == HPA + 5 * PG + 8);
    TEST_ASSERT(npt_lookup_access(&ept_fmt, root, MB2 + 5 * PG, true, &h) == NPT_EINVAL);
    TEST_ASSERT(npt_lookup_access(&ept_fmt, root, MB2 + 4 * PG, true, &h) == 0 &&
                h == HPA + 4 * PG);
    f = false;
    TEST_ASSERT(protect(MB2 + 5 * PG, PG, 0x30, &f) == 0 && !f);
    /* ... then device: UC, IPAT, no X. */
    TEST_ASSERT(protect(MB2 + 5 * PG, PG, attr(VM_MEM_R | VM_MEM_W | VM_MEM_X | VM_MEM_DEVICE),
                        &f) == 0 && f);
    TEST_ASSERT(tbl(pd(MB2)[1])[5] == ((HPA + 5 * PG) | 0x43));

    /* A split keeps the memory type and the missing X of a 2 MB leaf (X
     * kept: page 4 above). */
    reset(16);
    TEST_ASSERT(map(0, MB2, MB2, 0x0A, &f) == 0);
    TEST_ASSERT(pd(0)[0] == (MB2 | 0x8B));
    TEST_ASSERT(protect(3 * PG, PG, 0x40, &f) == 0);
    TEST_ASSERT(tbl(pd(0)[0])[4] == ((MB2 + 4 * PG) | 0x0B));
    TEST_ASSERT(tbl(pd(0)[0])[3] == ((MB2 + 3 * PG) | 0x41));

    /* A split the pool cannot afford: ENOMEM, the 2 MB leaf unchanged and
     * nothing to flush. */
    reset(3);                       /* root, PDPT, PD */
    TEST_ASSERT(map(0, 0, MB2, WX, &f) == 0 && pg_pool_used(&p) == 3);
    u64 before = pd(0)[0];
    f = false;
    TEST_ASSERT(protect(PG, PG, 0x30, &f) == NPT_ENOMEM);
    TEST_ASSERT(unmap(PG, PG, &f) == NPT_ENOMEM);
    TEST_ASSERT(!f && pd(0)[0] == before);
    /* ENOMEM part-way through a map: all or nothing. */
    reset(3);
    TEST_ASSERT(map(0, 0, MB2 + PG, WX, &f) == NPT_ENOMEM);
    TEST_ASSERT(pg_pool_used(&p) == 1 && root[0] == 0 && look(0) == ~0ULL);

    /* UNMAP a page out of a 2 MB leaf, then the rest; empty tables go,
     * as does a teardown's. */
    reset(16);
    TEST_ASSERT(map(MB2, 0, MB2, WX, &f) == 0);
    TEST_ASSERT(unmap(MB2 + 7 * PG, PG, &f) == 0);
    TEST_ASSERT(look(MB2 + 7 * PG) == ~0ULL && look(MB2 + 8 * PG) == 8 * PG);
    TEST_ASSERT(unmap(MB2, 7 * PG, &f) == 0 && unmap(MB2 + 8 * PG, MB2 - 8 * PG, &f) == 0);
    TEST_ASSERT(pg_pool_used(&p) == 1 && root[0] == 0);
    TEST_ASSERT(map(1ULL << 39, 0, MB2 + PG, WX, &f) == 0 && pg_pool_used(&p) == 4);
    npt_teardown(&p, root);
    TEST_ASSERT(pg_pool_used(&p) == 1);

    printf("ept %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
