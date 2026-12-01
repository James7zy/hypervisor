/* SPDX-License-Identifier: BSD-3-Clause */
/* HV-046/common: page-table page pool (see pgpool.h). Moved from the arm64
 * Stage-2 code, where it was already arch-neutral. */
#include <pgpool.h>

#define PG_SIZE  0x1000ULL
#define PG_WORDS 512U

int pg_pool_init(struct pg_pool *p, void *mem, u32 npages)
{
    if (npages == 0U || npages > (u32)PG_POOL_PAGES ||
        ((uintptr_t)mem & (PG_SIZE - 1ULL)) != 0U)
        return -1;
    p->pages  = mem;
    p->npages = npages;
    p->used   = 0;
    for (u32 i = 0; i < (u32)((PG_POOL_PAGES + 63) / 64); i++)
        p->bitmap[i] = 0;
    return 0;
}

u64 *pg_pool_alloc(struct pg_pool *p)
{
    for (u32 i = 0; i < p->npages; i++) {
        u64 bit = 1ULL << (i % 64U);

        if ((p->bitmap[i / 64U] & bit) == 0U) {
            u64 *t = &p->pages[(u64)i * PG_WORDS];

            p->bitmap[i / 64U] |= bit;
            p->used++;
            /* A recycled page must not resurrect the old owner's entries. */
            for (u32 j = 0; j < PG_WORDS; j++)
                t[j] = 0;
            return t;
        }
    }
    return NULL;
}

void pg_pool_free(struct pg_pool *p, u64 *page)
{
    uintptr_t off = (uintptr_t)page - (uintptr_t)p->pages;

    if ((uintptr_t)page < (uintptr_t)p->pages || (off & (PG_SIZE - 1ULL)) != 0U)
        return;
    u32 i = (u32)(off / PG_SIZE);
    if (i >= p->npages)
        return;
    u64 bit = 1ULL << (i % 64U);
    if ((p->bitmap[i / 64U] & bit) == 0U)
        return;                     /* not allocated: a double free */
    p->bitmap[i / 64U] &= ~bit;
    p->used--;
}

u32 pg_pool_used(const struct pg_pool *p)
{
    return p->used;
}
