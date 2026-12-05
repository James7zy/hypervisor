/* SPDX-License-Identifier: BSD-3-Clause */
#include "guest_fetch.h"

#define PG        0x1000U
#define PTE_P     (1ULL << 0)
#define PTE_RW    (1ULL << 1)
#define PTE_US    (1ULL << 2)
#define PTE_PS    (1ULL << 7)
#define PTE_ADDR  0x000FFFFFFFFFF000ULL
#define CR0_WP    (1ULL << 16)
#define CR0_PG    (1ULL << 31)
#define CR4_LA57  (1ULL << 12)
#define EFER_LMA  (1ULL << 10)

bool x86_gla2gpa(const struct x86_paging *pg, x86_gpa_read_t rd, void *ctx,
                 u64 gla, bool write, bool user, u64 *gpa)
{
    u64 table = pg->cr3 & PTE_ADDR, e;
    /* Every level must allow it: U for a user access, RW for a write by
     * the user or with CR0.WP. ponytail: SMAP / SMEP and protection keys
     * are not checked -- a supervisor that breaks them only hurts itself. */
    u64 need = PTE_P | (user ? PTE_US : 0U) |
               (write && (user || (pg->cr0 & CR0_WP) != 0U) ? PTE_RW : 0U);

    if ((pg->cr0 & CR0_PG) == 0U) {
        *gpa = gla;
        return true;
    }
    /* ponytail: 32-bit and PAE paging and LA57 are refused; walk them when
     * a guest that uses them needs MMIO (none does: Linux x86-64 is 4-level). */
    if ((pg->efer & EFER_LMA) == 0U || (pg->cr4 & CR4_LA57) != 0U ||
        (u64)((s64)(gla << 16) >> 16) != gla)           /* not canonical */
        return false;
    for (u32 lvl = 3; ; lvl--) {
        if (!rd(ctx, table + ((gla >> (12U + 9U * lvl)) & 511U) * 8U, &e, 8) ||
            (e & need) != need)
            return false;
        if (lvl == 0U || ((lvl == 1U || lvl == 2U) && (e & PTE_PS) != 0U)) {
            u64 sz = 1ULL << (12U + 9U * lvl);

            *gpa = (e & PTE_ADDR & ~(sz - 1U)) | (gla & (sz - 1U));
            return true;
        }
        table = e & PTE_ADDR;
    }
}

u32 x86_insn_fetch(const struct x86_paging *pg, x86_gpa_read_t rd, void *ctx,
                   u64 gla, u8 *buf, u32 max)
{
    u32 got = 0;

    while (got < max) {
        u32 chunk = PG - (u32)(gla & (PG - 1U));
        u64 gpa;

        if (chunk > max - got)
            chunk = max - got;
        if (!x86_gla2gpa(pg, rd, ctx, gla, false, false, &gpa) || !rd(ctx, gpa, buf + got, chunk))
            break;                      /* the decoder may not need the rest */
        got += chunk;
        gla += chunk;
    }
    return got;
}
