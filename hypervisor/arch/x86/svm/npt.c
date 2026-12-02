/* SPDX-License-Identifier: BSD-3-Clause */
#include "npt.h"

#define NPT_P    0x1ULL
#define NPT_TBL  0x7ULL                 /* P RW U: nested walks are user accesses */
#define NPT_PS   0x80ULL
#define NPT_ADDR 0x000FFFFFFFFFF000ULL
#define MB2      0x200000ULL

static u64 *tbl(u64 e) { return (u64 *)(uintptr_t)(e & NPT_ADDR); }

/* The table entry `e` points to, allocated if absent; NULL if the pool is
 * empty or `e` is a large-page leaf. */
static u64 *next(struct pg_pool *pool, u64 *e)
{
    if ((*e & NPT_P) == 0U) {
        u64 *t = pg_pool_alloc(pool);

        if (t == NULL)
            return NULL;
        *e = (u64)(uintptr_t)t | NPT_TBL;
    } else if ((*e & NPT_PS) != 0U) {
        return NULL;
    }
    return tbl(*e);
}

int npt_map_2m(struct pg_pool *pool, u64 *root, u64 gpa, u64 hpa, u64 size)
{
    if (((gpa | hpa | size) & (MB2 - 1U)) != 0U || size == 0U || size > (1ULL << 48) ||
        gpa > (1ULL << 48) - size || hpa > (1ULL << 52) - size)
        return -1;
    for (u64 off = 0; off < size; off += MB2) {
        u64 g = gpa + off;
        u64 *pdpt = next(pool, &root[(g >> 39) & 511U]);
        u64 *pd = pdpt != NULL ? next(pool, &pdpt[(g >> 30) & 511U]) : NULL;

        if (pd == NULL || (pd[(g >> 21) & 511U] & NPT_P) != 0U)
            return -1;
        pd[(g >> 21) & 511U] = (hpa + off) | NPT_TBL | NPT_PS;
    }
    return 0;
}

void npt_teardown(struct pg_pool *pool, u64 *root)
{
    for (u32 i = 0; i < 512U; i++) {
        if ((root[i] & NPT_P) == 0U)
            continue;
        u64 *pdpt = tbl(root[i]);

        for (u32 j = 0; j < 512U; j++) {
            if ((pdpt[j] & (NPT_P | NPT_PS)) != NPT_P)
                continue;
            u64 *pd = tbl(pdpt[j]);

            for (u32 k = 0; k < 512U; k++)          /* 4 KB tables (HV-046/AMD) */
                if ((pd[k] & (NPT_P | NPT_PS)) == NPT_P)
                    pg_pool_free(pool, tbl(pd[k]));
            pg_pool_free(pool, pd);
        }
        pg_pool_free(pool, pdpt);
        root[i] = 0;
    }
}
