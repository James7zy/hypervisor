/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Stage-2 table pool and descriptor encoder. Pure C, but the
 * descriptor format is the ARMv8-A stage-2 one; nothing here reads a register
 * or includes an arch header, so the pool, the walk and the encoding are all
 * host-testable. TLB maintenance belongs to the caller.
 */
#include <vm_mem.h>
#include "s2_table.h"

/* Stage-2 block/page descriptor fields (ARM DDI0487 D8.2.6). */
#define D_VALID     (1ULL << 0)
#define D_BLOCK     (1ULL << 0)             /* [1:0]=0b01: L1/L2 block  */
#define D_TABLE     (3ULL << 0)             /* [1:0]=0b11: table or L3 page */
#define D_OA_MASK   0x0000FFFFFFFFF000ULL
#define D_MEMATTR(v) ((u64)(v) << 2)
#define D_S2AP(v)    ((u64)(v) << 6)
#define D_SH(v)      ((u64)(v) << 8)
#define D_AF         (1ULL << 10)
#define D_XN         (1ULL << 54)
/* Everything s2_protect() may rewrite; the output address and the type bits
 * are not part of it. */
#define D_ATTR_MASK  (D_MEMATTR(0xF) | D_S2AP(3) | D_SH(3) | D_AF | D_XN)

#define PAGE_SHIFT   12
#define TABLE_ENTRIES 512U
#define IPA_LIMIT    S2_IPA_LIMIT

/* Per-selector (MemAttr[3:0], SH[1:0]) from DDI0487's stage-2 attribute
 * table: 0xF = Normal WB RW-allocate, 0x1 = Device-nGnRE, 0x5 = Normal
 * Outer and Inner Non-cacheable. */
static const struct {
    u8 memattr;
    u8 sh;
} s2_attr_bits[3] = {
    [S2_ATTR_NORMAL_WB]    = { 0xFU, 0x3U },   /* Inner Shareable */
    [S2_ATTR_DEVICE_nGnRE] = { 0x1U, 0x2U },   /* Outer Shareable */
    [S2_ATTR_NORMAL_NC]    = { 0x5U, 0x3U },   /* Inner Shareable */
};

/* Block/page descriptor for `pa` with the attribute word `attr`. */

/* Attribute word validation shared by the mapping calls: the selector indexes
 * s2_attr_bits[] (three entries), so an out-of-range value must fail instead of
 * reading past the array (a silently Device-nGnRnE descriptor otherwise). */
#define S2_ATTR_VALID_BITS (S2_ATTR_MASK | S2_PROT_MASK | S2_XN | S2_FWB)
#define S2_MEMATTR_FWB_WB  0x6U     /* FEAT_S2FWB: force Normal write-back */

static bool s2_attr_ok(u32 attr)
{
    if ((attr & ~(u32)S2_ATTR_VALID_BITS) != 0U)
        return false;                       /* unknown bit: caller typo */
    return (attr & S2_ATTR_MASK) <= S2_ATTR_NORMAL_NC;
}

u32 s2_attr_from_prot(u32 prot)
{
    static const u32 sel[3] = { S2_ATTR_NORMAL_WB, S2_ATTR_DEVICE_nGnRE,
                                S2_ATTR_NORMAL_NC };
    u32 type = (prot & VM_MEM_TYPE_MASK) >> VM_MEM_TYPE_SHIFT;

    if ((prot & ~VM_MEM_PROT_MASK) != 0U || (prot & VM_MEM_R) == 0U ||
        type > 2U)
        return S2_ATTR_INVALID;
    return sel[type] |
           ((prot & VM_MEM_W) != 0U ? S2_PROT_RW : S2_PROT_RO) |
           ((prot & VM_MEM_X) == 0U || type == 1U ? S2_XN : 0U);
}

/* Stage-2 output addresses are 48-bit (D_OA_MASK); a larger pa would be
 * truncated into a mapping to some other page. */
#define S2_PA_LIMIT (1ULL << 48)

/* Write one entry of a table a walker may be reading: a device runs while
 * its domain changes. Release, so the page an entry links is seen written
 * first. A Store-Release orders for the observers in its address's
 * shareability domain: the CPUs here, and the SMMU too for its tables,
 * Non-cacheable and Outer Shareable at EL2 (el2_mmu.c). */
static void s2_set(u64 *e, u64 d)
{
    __atomic_store_n(e, d, __ATOMIC_RELEASE);
}

static u64 s2_encode(u64 pa, u32 attr)
{
    u32 sel = attr & S2_ATTR_MASK;
    u32 memattr = ((attr & S2_FWB) != 0U && sel == S2_ATTR_NORMAL_WB) ?
                  S2_MEMATTR_FWB_WB : s2_attr_bits[sel].memattr;
    u64 d = (pa & D_OA_MASK) |
            D_MEMATTR(memattr) |
            D_S2AP((attr & S2_PROT_MASK) >> 2) |
            D_SH(s2_attr_bits[sel].sh) |
            D_AF;

    if ((attr & S2_XN) != 0U)
        d |= D_XN;
    return d;
}

static void s2_reclaim_path(u64 *root, struct pg_pool *p, u64 ipa);

/* The sub-table recorded at *entry, allocated and installed when the entry is
 * invalid. NULL with *rc set when the entry holds a block (map never splits)
 * or the pool is exhausted. */
static u64 *s2_child(u64 *entry, struct pg_pool *p, int *rc)
{
    if ((*entry & D_VALID) != 0U) {
        if ((*entry & 3ULL) != D_TABLE) {
            *rc = S2_EINVAL;
            return NULL;
        }
        return (u64 *)(uintptr_t)(*entry & D_OA_MASK);
    }

    u64 *t = pg_pool_alloc(p);
    if (t == NULL) {
        *rc = S2_ENOMEM;
        return NULL;
    }
    s2_set(entry, (u64)(uintptr_t)t | D_TABLE);
    *rc = 0;
    return t;
}

/* Map one block/page: `len` is exactly the granule, ipa and pa are aligned to
 * it. */
static int s2_map_leaf(u64 *root, struct pg_pool *p, u64 ipa, u64 pa, u64 len,
                       u32 attr, bool *flush)
{
    int rc = 0;
    u64 *l2;
    u64 *l3;
    u64 *slot;

    if (len == S2_L1_BLOCK) {
        slot = &root[(ipa >> 30) & (TABLE_ENTRIES - 1U)];
    } else {
        l2 = s2_child(&root[(ipa >> 30) & (TABLE_ENTRIES - 1U)], p, &rc);
        if (l2 == NULL)
            return rc;
        slot = &l2[(ipa >> 21) & (TABLE_ENTRIES - 1U)];
        if (len != S2_L2_BLOCK) {
            l3 = s2_child(slot, p, &rc);
            if (l3 == NULL)
                return rc;
            slot = &l3[(ipa >> PAGE_SHIFT) & (TABLE_ENTRIES - 1U)];
        }
    }

    if ((*slot & D_VALID) != 0U)
        return S2_EINVAL;                    /* already mapped */

    bool block = (len == S2_L1_BLOCK) || (len == S2_L2_BLOCK);
    s2_set(slot, s2_encode(pa, attr) | (block ? D_BLOCK : D_TABLE));
    *flush = true;
    return 0;
}

/* Largest granule that fits this ipa/pa/len triple (both addresses aligned). */
static u64 s2_leaf_size(u64 ipa, u64 pa, u64 len)
{
    if ((ipa & (S2_L1_BLOCK - 1ULL)) == 0U && (pa & (S2_L1_BLOCK - 1ULL)) == 0U &&
        len >= S2_L1_BLOCK)
        return S2_L1_BLOCK;
    if ((ipa & (S2_L2_BLOCK - 1ULL)) == 0U && (pa & (S2_L2_BLOCK - 1ULL)) == 0U &&
        len >= S2_L2_BLOCK)
        return S2_L2_BLOCK;
    return S2_PAGE_SIZE;
}

int s2_map(u64 *root, struct pg_pool *p, u64 ipa, u64 pa, u64 len, u32 attr,
           bool *flush)
{
    if ((ipa & (S2_PAGE_SIZE - 1ULL)) != 0U || (pa & (S2_PAGE_SIZE - 1ULL)) != 0U ||
        (len & (S2_PAGE_SIZE - 1ULL)) != 0U || len == 0U ||
        ipa >= IPA_LIMIT || len > IPA_LIMIT - ipa ||
        pa >= S2_PA_LIMIT || len > S2_PA_LIMIT - pa ||
        !s2_attr_ok(attr))
        return S2_EINVAL;

    u64 start = ipa;

    while (len != 0U) {
        u64 granule = s2_leaf_size(ipa, pa, len);
        int rc = s2_map_leaf(root, p, ipa, pa, granule, attr, flush);

        if (rc != 0) {
            /* all or nothing. Undo this call's leaves (they are
             * exact granules, so no split) and any table page allocated
             * for the failing one that is still empty. */
            if (ipa != start)
                (void)s2_unmap(root, p, start, ipa - start, flush);
            s2_reclaim_path(root, p, ipa);
            /* A walk may have cached the link to a page just freed. */
            *flush = true;
            return rc;
        }
        ipa += granule;
        pa  += granule;
        len -= granule;
    }
    return 0;
}

/* Entry for ipa, with the granule it is mapped at in *granule. NULL when the
 * ipa is unmapped. */
static u64 *s2_leaf_at(u64 *root, u64 ipa, u64 *granule)
{
    u64 *slot = &root[(ipa >> 30) & (TABLE_ENTRIES - 1U)];

    if ((*slot & D_VALID) == 0U)
        return NULL;
    if ((*slot & 3ULL) == D_BLOCK) {
        *granule = S2_L1_BLOCK;
        return slot;
    }

    u64 *l2 = (u64 *)(uintptr_t)(*slot & D_OA_MASK);
    slot = &l2[(ipa >> 21) & (TABLE_ENTRIES - 1U)];
    if ((*slot & D_VALID) == 0U)
        return NULL;
    if ((*slot & 3ULL) == D_BLOCK) {
        *granule = S2_L2_BLOCK;
        return slot;
    }

    u64 *l3 = (u64 *)(uintptr_t)(*slot & D_OA_MASK);
    slot = &l3[(ipa >> PAGE_SHIFT) & (TABLE_ENTRIES - 1U)];
    if ((*slot & D_VALID) == 0U)
        return NULL;
    *granule = S2_PAGE_SIZE;
    return slot;
}

/* The entry unmapping/protecting `ipa` may touch: it must exist, and the block
 * or page it covers must lie wholly inside [ipa, ipa+len) -- s2_split_at()
 * has already cut any block the range starts or ends inside. */
static u64 *s2_leaf_cover(u64 *root, u64 ipa, u64 len, u64 *granule)
{
    u64 *slot = s2_leaf_at(root, ipa, granule);

    if (slot == NULL || (ipa & (*granule - 1ULL)) != 0U || len < *granule)
        return NULL;
    return slot;
}

static bool s2_table_empty(const u64 *t)
{
    for (u32 i = 0; i < TABLE_ENTRIES; i++)
        if (t[i] != 0U)
            return false;
    return true;
}

/* Drop a table page that unmapping just emptied, and the parent entry with
 * it, so a re-map of the same range reuses the page instead of leaking it. */
static void s2_reclaim(u64 *parent, u32 idx, struct pg_pool *p)
{
    if ((parent[idx] & 3ULL) != D_TABLE)
        return;

    u64 *t = (u64 *)(uintptr_t)(parent[idx] & D_OA_MASK);

    if (!s2_table_empty(t))
        return;
    pg_pool_free(p, t);
    s2_set(&parent[idx], 0);
}

/* Reclaim empty table pages on the walk to `ipa`: the L3 under its L2 slot,
 * then the L2 under its L1 slot. */
static void s2_reclaim_path(u64 *root, struct pg_pool *p, u64 ipa)
{
    u32 l1 = (u32)((ipa >> 30) & (TABLE_ENTRIES - 1U));

    if ((root[l1] & 3ULL) == D_TABLE)
        s2_reclaim((u64 *)(uintptr_t)(root[l1] & D_OA_MASK),
                   (u32)((ipa >> 21) & (TABLE_ENTRIES - 1U)), p);
    s2_reclaim(root, l1, p);
}

/* Is every page of [ipa, ipa+len) mapped? */
static bool s2_range_mapped(u64 *root, u64 ipa, u64 len)
{
    u64 pos = ipa, end = ipa + len;

    while (pos < end) {
        u64 granule;

        if (s2_leaf_at(root, pos, &granule) == NULL)
            return false;
        pos = (pos & ~(granule - 1ULL)) + granule;
    }
    return true;
}

/* Replace the block at *entry (granule `size`) by a table of 512 entries of
 * the next level that translate exactly the same: output addresses step by
 * size/512, every attribute bit is copied. 1 GB -> 2 MB blocks, 2 MB -> 4 KB
 * pages. */
static int s2_split_entry(u64 *entry, u64 size, struct pg_pool *p, bool *flush)
{
    u64 *t = pg_pool_alloc(p);
    u64 step = size / TABLE_ENTRIES;
    u64 attrs = *entry & ~(D_OA_MASK | 3ULL);
    u64 type = size == S2_L1_BLOCK ? D_BLOCK : D_TABLE;   /* L3 page: 0b11 */

    if (t == NULL)
        return S2_ENOMEM;
    for (u32 i = 0; i < TABLE_ENTRIES; i++)
        t[i] = attrs | ((*entry & D_OA_MASK) + i * step) | type;
    /* Same translation, different shape: the caller's VMID-wide TLBI before
     * the VM runs again keeps the old block out of the TLB. No
     * break-before-make: a device of the VM may be running, and would fault
     * on the invalid entry. The output addresses stay the same, so isolation
     * holds; the device's own accesses to the block may abort or misbehave. */
    s2_set(entry, (u64)(uintptr_t)t | D_TABLE);
    *flush = true;
    return 0;
}

/* make `addr` a leaf boundary by splitting the 1 GB and/or
 * 2 MB block it falls inside. Translation never changes, so a failure part
 * way (S2_ENOMEM) leaves a correct, if finer, map. */
static int s2_split_at(u64 *root, struct pg_pool *p, u64 addr, bool *flush)
{
    u64 *e;
    int rc;

    if (addr >= IPA_LIMIT)
        return 0;
    e = &root[(addr >> 30) & (TABLE_ENTRIES - 1U)];
    if ((*e & D_VALID) == 0U)
        return 0;
    if ((*e & 3ULL) == D_BLOCK) {
        if ((addr & (S2_L1_BLOCK - 1ULL)) == 0U)
            return 0;
        rc = s2_split_entry(e, S2_L1_BLOCK, p, flush);
        if (rc != 0)
            return rc;
    }
    e = &((u64 *)(uintptr_t)(*e & D_OA_MASK))[(addr >> 21) & (TABLE_ENTRIES - 1U)];
    if ((*e & D_VALID) == 0U || (*e & 3ULL) != D_BLOCK ||
        (addr & (S2_L2_BLOCK - 1ULL)) == 0U)
        return 0;
    return s2_split_entry(e, S2_L2_BLOCK, p, flush);
}

/* Shared front half of unmap/protect: the whole range mapped, then cut at
 * both ends. Nothing changes unless this returns 0 or S2_ENOMEM (splits). */
static int s2_prepare_range(u64 *root, struct pg_pool *p, u64 ipa, u64 len,
                            bool *flush)
{
    int rc;

    if (!s2_range_mapped(root, ipa, len))
        return S2_EINVAL;
    rc = s2_split_at(root, p, ipa, flush);
    if (rc == 0)
        rc = s2_split_at(root, p, ipa + len, flush);
    return rc;
}

int s2_unmap(u64 *root, struct pg_pool *p, u64 ipa, u64 len, bool *flush)
{
    int rc;

    if ((ipa & (S2_PAGE_SIZE - 1ULL)) != 0U || (len & (S2_PAGE_SIZE - 1ULL)) != 0U ||
        len == 0U || ipa >= IPA_LIMIT || len > IPA_LIMIT - ipa)
        return S2_EINVAL;
    rc = s2_prepare_range(root, p, ipa, len, flush);
    if (rc != 0)
        return rc;

    while (len != 0U) {
        u64 granule;
        u64 *slot = s2_leaf_cover(root, ipa, len, &granule);

        if (slot == NULL)
            return S2_EINVAL;                /* not mapped as asked */

        s2_set(slot, 0);
        *flush = true;

        /* Walk back up: an empty L3 frees its L2 slot, an empty L2 its L1. */
        if (granule == S2_PAGE_SIZE) {
            u32 l1 = (u32)((ipa >> 30) & (TABLE_ENTRIES - 1U));
            u64 *l2 = (u64 *)(uintptr_t)(root[l1] & D_OA_MASK);

            s2_reclaim(l2, (u32)((ipa >> 21) & (TABLE_ENTRIES - 1U)), p);
        }
        if (granule != S2_L1_BLOCK)
            s2_reclaim(root, (u32)((ipa >> 30) & (TABLE_ENTRIES - 1U)), p);

        ipa += granule;
        len -= granule;
    }
    return 0;
}

int s2_protect(u64 *root, struct pg_pool *p, u64 ipa, u64 len, u32 attr,
               bool *flush)
{
    u64 want;
    int rc;

    if ((ipa & (S2_PAGE_SIZE - 1ULL)) != 0U || (len & (S2_PAGE_SIZE - 1ULL)) != 0U ||
        len == 0U || ipa >= IPA_LIMIT || len > IPA_LIMIT - ipa ||
        !s2_attr_ok(attr))
        return S2_EINVAL;
    rc = s2_prepare_range(root, p, ipa, len, flush);
    if (rc != 0)
        return rc;

    while (len != 0U) {
        u64 granule;
        u64 *slot = s2_leaf_cover(root, ipa, len, &granule);

        if (slot == NULL)
            return S2_EINVAL;

        /* Output address and type bits survive: only the attribute half of
         * the descriptor is rewritten. */
        want = (*slot & ~D_ATTR_MASK) | s2_encode(0, attr);
        if (want != *slot) {
            s2_set(slot, want);
            *flush = true;
        }
        ipa += granule;
        len -= granule;
    }
    return 0;
}

/* The leaf descriptor translating `ipa` into *e, and *pa with the offset
 * folded in. */
static int s2_leaf(const u64 *root, u64 ipa, u64 *e, u64 *pa)
{
    u64 d;

    if (root == NULL || pa == NULL || ipa >= IPA_LIMIT)
        return S2_EINVAL;

    d = root[(ipa >> 30) & (TABLE_ENTRIES - 1U)];
    if ((d & D_VALID) == 0U)
        return S2_EINVAL;
    if ((d & 3ULL) != D_TABLE) {            /* 1 GB block */
        *pa = (d & D_OA_MASK) | (ipa & (S2_L1_BLOCK - 1ULL));
        *e = d;
        return 0;
    }

    d = ((const u64 *)(uintptr_t)(d & D_OA_MASK))[(ipa >> 21) & (TABLE_ENTRIES - 1U)];
    if ((d & D_VALID) == 0U)
        return S2_EINVAL;
    if ((d & 3ULL) != D_TABLE) {            /* 2 MB block */
        *pa = (d & D_OA_MASK) | (ipa & (S2_L2_BLOCK - 1ULL));
        *e = d;
        return 0;
    }

    d = ((const u64 *)(uintptr_t)(d & D_OA_MASK))[(ipa >> PAGE_SHIFT) & (TABLE_ENTRIES - 1U)];
    if ((d & D_VALID) == 0U)
        return S2_EINVAL;
    *pa = (d & D_OA_MASK) | (ipa & (S2_PAGE_SIZE - 1ULL));
    *e = d;
    return 0;
}

int s2_lookup(const u64 *root, u64 ipa, u64 *pa)
{
    u64 e;

    return s2_leaf(root, ipa, &e, pa);
}

int s2_lookup_ram(const u64 *root, u64 ipa, u64 *pa)
{
    u64 e, memattr;

    if (s2_leaf(root, ipa, &e, pa) != 0)
        return S2_EINVAL;
    memattr = (e >> 2) & 0xFULL;
    if ((memattr != s2_attr_bits[S2_ATTR_NORMAL_WB].memattr &&
         memattr != S2_MEMATTR_FWB_WB) || (e & D_S2AP(3)) != D_S2AP(3))
        return S2_EINVAL;
    return 0;
}

/* One pending run of physically contiguous Normal-WB leaves. */
struct s2_run {
    u64 pa, len;
    s2_walk_fn fn;
    void *arg;
};

static void s2_run_add(struct s2_run *r, u64 e, u64 size, u64 off, u64 len)
{
    u64 pa = (e & D_OA_MASK & ~(size - 1ULL)) + off;

    if (((e >> 2) & 0xFULL) != s2_attr_bits[S2_ATTR_NORMAL_WB].memattr)
        return;                             /* Device, NC, FWB WB: never cleaned */
    if (r->len != 0U && r->pa + r->len == pa) {
        r->len += len;
        return;
    }
    if (r->len != 0U)
        r->fn(r->pa, r->len, r->arg);
    r->pa = pa;
    r->len = len;
}

u64 s2_walk_wb(const u64 *root, u64 ipa, u64 len, s2_walk_fn fn, void *arg)
{
    struct s2_run r = { 0, 0, fn, arg };
    u64 end = ipa + len;

    if (root == NULL || len == 0U || ((ipa | len) & (S2_L2_BLOCK - 1ULL)) != 0U ||
        end > IPA_LIMIT || end < ipa)
        return IPA_LIMIT;
    for (u64 a = ipa; a < end; ) {
        u64 e1 = root[(a >> 30) & (TABLE_ENTRIES - 1U)];
        u64 slot_end = (a | (S2_L1_BLOCK - 1ULL)) + 1ULL;
        u64 stop = slot_end < end ? slot_end : end;

        if ((e1 & D_VALID) == 0U) {
            a = stop;
            continue;
        }
        if ((e1 & 3ULL) != D_TABLE) {       /* 1 GB block: the part in range */
            s2_run_add(&r, e1, S2_L1_BLOCK, a & (S2_L1_BLOCK - 1ULL), stop - a);
            a = stop;
            continue;
        }
        const u64 *l2 = (const u64 *)(uintptr_t)(e1 & D_OA_MASK);
        for (; a < stop; a += S2_L2_BLOCK) {
            u64 e2 = l2[(a >> 21) & (TABLE_ENTRIES - 1U)];

            if ((e2 & D_VALID) == 0U)
                continue;
            if ((e2 & 3ULL) != D_TABLE) {
                s2_run_add(&r, e2, S2_L2_BLOCK, 0, S2_L2_BLOCK);
                continue;
            }
            const u64 *l3 = (const u64 *)(uintptr_t)(e2 & D_OA_MASK);
            for (u32 k = 0; k < TABLE_ENTRIES; k++)
                if ((l3[k] & D_VALID) != 0U)
                    s2_run_add(&r, l3[k], S2_PAGE_SIZE, 0, S2_PAGE_SIZE);
        }
    }
    if (r.len != 0U)
        fn(r.pa, r.len, arg);
    /* An unmapped 1 GB slot at the end: nothing more until the next slot. */
    if ((root[((end - 1U) >> 30) & (TABLE_ENTRIES - 1U)] & D_VALID) == 0U)
        return ((end - 1U) | (S2_L1_BLOCK - 1ULL)) + 1U;
    return end;
}

void s2_teardown(u64 *root, struct pg_pool *p)
{
    /* At L1 and L2 a descriptor with [1:0] = 0b11 is a table; L3 entries are
     * leaves (the same encoding means "page" there) and own no page. */
    for (u32 i = 0; i < TABLE_ENTRIES; i++) {
        if ((root[i] & 3ULL) == D_TABLE) {
            u64 *l2 = (u64 *)(uintptr_t)(root[i] & D_OA_MASK);

            for (u32 j = 0; j < TABLE_ENTRIES; j++)
                if ((l2[j] & 3ULL) == D_TABLE)
                    pg_pool_free(p, (u64 *)(uintptr_t)(l2[j] & D_OA_MASK));
            pg_pool_free(p, l2);
        }
        s2_set(&root[i], 0);
    }
}
