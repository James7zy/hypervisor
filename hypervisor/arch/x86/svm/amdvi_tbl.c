/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * AMD-Vi formats (see amdvi_tbl.h). The I/O page table is the v1 format:
 * an entry's NextLevel field (bits 9-11) names the level of the table it
 * points to, and 0 marks a leaf -- at level 1 a 4 KB page, at level 2 a
 * 2 MB page. Levels here count from 1 (4 KB) to AMDVI_LEVELS (the root).
 * A static VM's domain is filled and emptied whole (ADR-0043); a
 * post-launched VM's follows HC_VM_MEM_REGION page runs, so there is an
 * unmap, but no split or protect: those live in npt.c's editor, whose
 * format differs (NextLevel, IR / IW at 61 / 62).
 */
#include "amdvi_tbl.h"

#define E_PR      (1ULL << 0)
#define E_FC      (1ULL << 60)              /* leaf: force coherent (Linux IOMMU_PTE_FC) */
#define E_IR      (1ULL << 61)
#define E_IW      (1ULL << 62)
#define E_ADDR    0x000FFFFFFFFFF000ULL
#define IOVA_LIMIT (1ULL << 48)
#define PA_LIMIT   (1ULL << 52)

static u32  idx(u64 a, u32 lvl) { return (u32)(a >> (12U + 9U * (lvl - 1U))) & 511U; }
static u64 *tbl(u64 e)          { return (u64 *)(uintptr_t)(e & E_ADDR); }
static u32  next_level(u64 e)   { return (u32)(e >> 9) & 7U; }
static bool is_table(u64 e)     { return (e & E_PR) != 0U && next_level(e) != 0U; }

static int map_leaf(struct pg_pool *pool, u64 *root, u64 iova, u64 pa, u32 leaf)
{
    u64 *e = &root[idx(iova, AMDVI_LEVELS)];

    for (u32 lvl = AMDVI_LEVELS; lvl > leaf; lvl--) {
        if ((*e & E_PR) == 0U) {
            u64 *t = pg_pool_alloc(pool);

            if (t == NULL)
                return AMDVI_ENOMEM;
            *e = (u64)(uintptr_t)t | ((u64)(lvl - 1U) << 9) | E_PR | E_IR | E_IW;
        } else if (!is_table(*e)) {
            return AMDVI_EINVAL;                /* a leaf in the way */
        }
        e = &tbl(*e)[idx(iova, lvl - 1U)];
    }
    if ((*e & E_PR) != 0U)
        return AMDVI_EINVAL;                    /* already mapped */
    *e = pa | E_PR | E_FC | E_IR | E_IW;
    return 0;
}

int amdvi_pt_map(struct pg_pool *pool, u64 *root, u64 iova, u64 pa, u64 len)
{
    if (((iova | pa | len) & (AMDVI_PAGE - 1U)) != 0U || len == 0U ||
        iova >= IOVA_LIMIT || len > IOVA_LIMIT - iova || pa >= PA_LIMIT ||
        len > PA_LIMIT - pa)
        return AMDVI_EINVAL;

    for (u64 done = 0; done < len; ) {
        u64 sz = ((iova + done) | (pa + done)) % AMDVI_2M == 0U && len - done >= AMDVI_2M ?
                 AMDVI_2M : AMDVI_PAGE;
        int rc = map_leaf(pool, root, iova + done, pa + done, sz == AMDVI_2M ? 2U : 1U);

        if (rc != 0)
            return rc;
        done += sz;
    }
    return 0;
}

static bool table_empty(const u64 *t)
{
    for (u32 i = 0; i < 512U; i++)
        if (t[i] != 0U)
            return false;
    return true;
}

int amdvi_pt_unmap(struct pg_pool *pool, u64 *root, u64 iova, u64 len)
{
    if (((iova | len) & (AMDVI_PAGE - 1U)) != 0U || len == 0U || iova >= IOVA_LIMIT ||
        len > IOVA_LIMIT - iova)
        return AMDVI_EINVAL;

    u64 done = 0;

    while (done < len) {
        u64 a = iova + done, *e = &root[idx(a, AMDVI_LEVELS)], span;
        u64 *link[AMDVI_LEVELS] = { NULL };         /* [n]: the entry naming the level-n table */
        u32 lvl = AMDVI_LEVELS;

        while (lvl > 1U && is_table(*e)) {
            lvl--;
            link[lvl] = e;
            e = &tbl(*e)[idx(a, lvl)];
        }
        span = 1ULL << (12U + 9U * (lvl - 1U));     /* what this entry covers */
        if ((*e & E_PR) != 0U) {                    /* a leaf */
            if (a % span != 0U || len - done < span)
                return AMDVI_EINVAL;                /* part of a 2 MB leaf: no split */
            *e = 0;
            /* Tables this left empty, bottom up; a device may be walking
             * them: a freed page stays all zero until it is allocated. */
            for (; lvl < AMDVI_LEVELS && table_empty(tbl(*link[lvl])); lvl++) {
                u64 *t = tbl(*link[lvl]);

                *link[lvl] = 0;
                pg_pool_free(pool, t);
            }
        }
        done += span - a % span;                    /* an absent entry: its span is unmapped */
    }
    return 0;
}

static void free_below(struct pg_pool *pool, u64 *t, u32 lvl)
{
    for (u32 i = 0; i < 512U; i++) {
        if (lvl > 1U && is_table(t[i])) {
            free_below(pool, tbl(t[i]), lvl - 1U);
            pg_pool_free(pool, tbl(t[i]));
        }
        t[i] = 0;
    }
}

void amdvi_pt_teardown(struct pg_pool *pool, u64 *root)
{
    free_below(pool, root, AMDVI_LEVELS);
}

int amdvi_pt_lookup(const u64 *root, u64 iova, u64 *pa)
{
    if (iova >= IOVA_LIMIT)
        return AMDVI_EINVAL;

    u64 e = root[idx(iova, AMDVI_LEVELS)];

    for (u32 lvl = AMDVI_LEVELS; (e & E_PR) != 0U; lvl--) {
        if (next_level(e) == 0U) {
            u64 mask = (1ULL << (12U + 9U * (lvl - 1U))) - 1U;    /* this level's page */

            *pa = (e & E_ADDR & ~mask) | (iova & mask);
            return 0;
        }
        if (lvl == 1U)
            break;
        e = tbl(e)[idx(iova, lvl - 1U)];
    }
    return AMDVI_EINVAL;
}

#define DTE_V    (1ULL << 0)
#define DTE_TV   (1ULL << 1)
#define DTE_IV   (1ULL << 0)               /* in quadword 2 */
#define DTE_INTTABLEN (11ULL << 1)         /* 2^11 = AMDVI_IRT_N entries */
#define DTE_IRT_ADDR  0x000FFFFFFFFFFFC0ULL /* IntTableRootPtr, bits 51:6 */
#define DTE_INTCTL    (3ULL << 60)
#define DTE_INTCTL_REMAP (2ULL << 60)

void amdvi_dte_blocked(u64 dte[4])
{
    dte[0] = DTE_V | DTE_TV;                    /* Mode 0, IR = IW = 0 */
    dte[1] = dte[2] = dte[3] = 0;
}

void amdvi_dte_released(u64 dte[4])
{
    amdvi_dte_blocked(dte);
    dte[2] = DTE_IV;                            /* IntTabLen 0, IntCtl 00b: abort */
}

void amdvi_dte_attach(u64 dte[4], const u64 *root, u16 domid, const u32 *irt)
{
    dte[0] = DTE_V | DTE_TV | ((u64)AMDVI_LEVELS << 9) |
             ((u64)(uintptr_t)root & E_ADDR) | E_IR | E_IW;
    dte[1] = domid;
    dte[2] = DTE_IV | DTE_INTTABLEN | ((u64)(uintptr_t)irt & DTE_IRT_ADDR) | DTE_INTCTL_REMAP;
    dte[3] = 0;
}

u32 *amdvi_dte_irt(const u64 dte[4])
{
    return (dte[2] & (DTE_INTCTL | DTE_IV)) == (DTE_INTCTL_REMAP | DTE_IV) ?
           (u32 *)(uintptr_t)(dte[2] & DTE_IRT_ADDR) : NULL;
}

#define IRTE_REMAP_EN 1U                    /* IntType 000b fixed, DM 0 physical */

u32 amdvi_irte(u32 apic_id, u32 vector)
{
    return IRTE_REMAP_EN | (apic_id & 0xFFU) << 8 | (vector & 0xFFU) << 16;
}

static u16 rd16(const u8 *p) { return (u16)(p[0] | p[1] << 8); }
static u32 rd32(const u8 *p) { return (u32)rd16(p) | (u32)rd16(p + 2) << 16; }
static u64 rd64(const u8 *p) { return (u64)rd32(p) | (u64)rd32(p + 4) << 32; }

#define IVRS_HDR 48U            /* SDT header 36, IVinfo 4, reserved 8 */
#define IVHD_HDR 24U

int amdvi_ivrs_parse(const u8 *ivrs, struct amdvi_ivhd *out)
{
    u32 len = rd32(ivrs + 4);
    bool found = false;

    for (u32 off = IVRS_HDR; off < len; ) {
        const u8 *b = ivrs + off;
        u32 blen = len - off < 4U ? 0U : rd16(b + 2);
        u8 type = b[0];

        if (blen < 4U || blen > len - off)
            return -1;
        if (type == 0x10U || type == 0x11U || type == 0x40U) {
            if (blen < IVHD_HDR || rd16(b + 16) != 0U)
                return -1;
            if (found && (rd64(b + 8) != out->base || rd16(b + 4) != out->devid))
                return -1;
            out->base = rd64(b + 8);
            out->devid = rd16(b + 4);
            found = true;
        }
        off += blen;
    }
    return found && out->base != 0U ? 0 : -1;
}

void amdvi_event_decode(const u64 ev[2], struct amdvi_event *out)
{
    out->devid = (u16)ev[0];
    out->type  = (u8)(ev[0] >> 60);
    out->write = ((ev[0] >> 48) & 0x20U) != 0U;     /* flags RW */
    out->addr  = ev[1];
}
