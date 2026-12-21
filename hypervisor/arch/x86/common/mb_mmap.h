/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef X86_MB_MMAP_H
#define X86_MB_MMAP_H

/*
 * The Multiboot 1 memory map (mmap_addr / mmap_length): entries of a size
 * (u32, not counting itself), a base and a length (u64) and a type (u32,
 * 1 = RAM), at 4-byte offsets. Pure, host-tested (mb_mmap_test.c);
 * mmu.c checks the fixed physical ranges against it.
 */
#include <types.h>

#define MB_MMAP_RAM 1U

static inline u64 mb_mmap_rd(const u8 *p, u32 n)
{
    u64 v = 0;

    for (u32 i = n; i > 0U; i--) {
        v = (v << 8) | p[i - 1U];
    }
    return v;
}

/* The entry at `off`: false at the end of a good table or where it goes
 * bad -- a size below 20, or an entry past map_len. In u64, so no u32
 * wrap; a walk then advances at least 24 bytes a step and ends. */
static inline bool mb_mmap_entry(const u8 *map, u32 map_len, u32 off, u64 *base, u64 *end,
                                 u32 *type, u32 *next)
{
    u64 size = (u64)off + 4U <= map_len ? mb_mmap_rd(map + off, 4) : 0U;
    bool ok = size >= 20U && (u64)off + 4U + size <= map_len;

    if (ok) {
        *base = mb_mmap_rd(map + off + 4U, 8);
        *end = *base + mb_mmap_rd(map + off + 12U, 8);
        if (*end < *base)
            *end = ~0ULL;                               /* wraps: up to the top */
        *type = (u32)mb_mmap_rd(map + off + 20U, 4);
        *next = (u32)(off + 4U + size);
    }
    return ok;
}

/* The entries a walk reads. */
static inline u32 mb_mmap_count(const u8 *map, u32 map_len)
{
    u64 b, e;
    u32 t, next, n = 0;

    for (u32 off = 0; mb_mmap_entry(map, map_len, off, &b, &e, &t, &next); off = next) {
        n++;
    }
    return n;
}

/* Whether [base, base + len) is RAM: covered by type 1 entries, adjacent
 * or overlapping ones joined, and overlapping no entry of another type
 * (firmware may list overlapping entries: the other type wins). Length
 * 0 is covered; a range that wraps is not. */
static inline bool mb_mmap_covers(const u8 *map, u32 map_len, u64 base, u64 len)
{
    u64 end = base + len, cur = base, b, e;
    u32 t, next;
    bool ok;

    if (len == 0U) {
        ok = true;
    } else if (end < base) {
        ok = false;
    } else {
        /* Each pass that grows cur passes an entry's end for good: at
         * most one pass per entry, plus the last. */
        for (bool grew = true; grew && cur < end; ) {
            grew = false;
            for (u32 off = 0; mb_mmap_entry(map, map_len, off, &b, &e, &t, &next); off = next) {
                if (t == MB_MMAP_RAM && b <= cur && cur < e) {
                    cur = e;
                    grew = true;
                }
            }
        }
        ok = cur >= end;
        for (u32 off = 0; ok && mb_mmap_entry(map, map_len, off, &b, &e, &t, &next); off = next) {
            ok = t == MB_MMAP_RAM || e <= base || end <= b;
        }
    }
    return ok;
}

#endif /* X86_MB_MMAP_H */
