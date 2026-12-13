/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_PGPOOL_H
#define HV_PGPOOL_H

/*
 * the 4 KB page pool every arch's second-stage tables draw
 * from (arm64 Stage-2 and AMD NPT today; Intel EPT later). A bitmap over
 * memory the arch provides: pages come back zeroed, exhaustion is NULL.
 */
#include <types.h>

/* Upper bound on the pages one pool may be handed.
 * ponytail: 256 pages (1 MB). qemu_virt keeps the arm64 pool in a 2 MB
 * board carve-out (BOARD_S2_POOL_PA), so up to 512 pages fit there; RK3588's
 * pool and qemu_pc's NPT/EPT pools still live in the image, whose end is capped
 * (below 0x40200000 on arm64, the SVM test guests' RAM at 16 MB on
 * qemu_pc, linker asserts). Give those boards a carve-out too, or take
 * RAM at boot, when dynamic VMs' mappings fill it. */
#ifndef CONFIG_PGTABLE_POOL_PAGES
#define CONFIG_PGTABLE_POOL_PAGES 256
#endif
#define PG_POOL_PAGES CONFIG_PGTABLE_POOL_PAGES

struct pg_pool {
    u64 *pages;                              /* npages x 512 words, 4 KB-aligned */
    u32  npages;
    u32  used;                               /* pages currently allocated */
    u64  bitmap[(PG_POOL_PAGES + 63) / 64];  /* 1 = allocated */
};

/* Prepare `mem` (npages x 4 KB, 4 KB-aligned): 0, or -1 if invalid. */
int  pg_pool_init(struct pg_pool *p, void *mem, u32 npages);
/* One zeroed page, or NULL when the pool is exhausted. */
u64 *pg_pool_alloc(struct pg_pool *p);
/* Give a page back. Anything that is not an allocated page of this pool
 * (a double free, a foreign or misaligned pointer) is ignored. */
void pg_pool_free(struct pg_pool *p, u64 *page);
u32  pg_pool_used(const struct pg_pool *p);

#endif /* HV_PGPOOL_H */
