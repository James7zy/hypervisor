/* SPDX-License-Identifier: BSD-3-Clause */
#include "guest_fetch.h"

#define PG        0x1000U
#define PTE_P     (1ULL << 0)
#define PTE_PS    (1ULL << 7)
#define PTE_ADDR  0x000FFFFFFFFFF000ULL
#define CR0_PG    (1ULL << 31)
#define CR4_LA57  (1ULL << 12)
#define EFER_LMA  (1ULL << 10)

/* Linear -> guest physical. Only P and PS are looked at: the guest has just
 * run this instruction, so its own permission checks have passed. */
static bool gla2gpa(const struct x86_paging *pg, x86_gpa_read_t rd, void *ctx,
                    u64 gla, u64 *gpa)
{
    u64 table = pg->cr3 & PTE_ADDR, e;

    if ((pg->cr0 & CR0_PG) == 0U) {
        *gpa = gla;
        return true;
    }
    /* ponytail: 32-bit and PAE paging and LA57 are refused; walk them when
     * a guest that uses them needs MMIO (none does: Linux x86-64 is 4-level). */
    if ((pg->efer & EFER_LMA) == 0U || (pg->cr4 & CR4_LA57) != 0U)
        return false;
    for (u32 lvl = 3; ; lvl--) {
        if (!rd(ctx, table + ((gla >> (12U + 9U * lvl)) & 511U) * 8U, &e, 8) ||
            (e & PTE_P) == 0U)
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
        if (!gla2gpa(pg, rd, ctx, gla, &gpa) || !rd(ctx, gpa, buf + got, chunk))
            break;                      /* the decoder may not need the rest */
        got += chunk;
        gla += chunk;
    }
    return got;
}
