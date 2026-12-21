/* SPDX-License-Identifier: BSD-3-Clause */
/* The Multiboot 1 memory map check (arch/x86/common/mb_mmap.h): whether
 * a fixed physical range is RAM, against maps QEMU's loader gives (pc,
 * 2G / 3G / 512M) and hand-made ones for each rule. */
#include <string.h>
#include "../../hypervisor/arch/x86/common/mb_mmap.h"
#include "host_test.h"

int tests_run, tests_failed;

static u8 map[512];
static u32 map_len;

/* Append one entry: size (not counting itself), base, length, type. */
static void ent(u32 size, u64 base, u64 len, u32 type)
{
    memcpy(map + map_len, &size, 4);
    memcpy(map + map_len + 4, &base, 8);
    memcpy(map + map_len + 12, &len, 8);
    memcpy(map + map_len + 20, &type, 4);
    map_len += size + 4U;
}

static void reset(void)
{
    memset(map, 0, sizeof(map));
    map_len = 0;
}

/* QEMU 9.2 pc under TCG, -m `ram_end` below 4 GB (D, 2026-12-21). */
static void qemu_pc(u64 low_end)
{
    reset();
    ent(20, 0x0, 0x9fc00, 1);
    ent(20, 0x9fc00, 0x400, 2);
    ent(20, 0xf0000, 0x10000, 2);
    ent(20, 0x100000, low_end - 0x20000 - 0x100000, 1);
    ent(20, low_end - 0x20000, 0x20000, 2);
    ent(20, 0xfffc0000, 0x40000, 2);
    ent(20, 0xfd00000000ULL, 0x300000000ULL, 2);
}

static bool ram(u64 base, u64 len)
{
    return mb_mmap_covers(map, map_len, base, len);
}

int main(void)
{
    /* -m 2G (test-x86): the image, the trampoline page and both test VMs. */
    qemu_pc(0x80000000ULL);
    TEST_ASSERT(mb_mmap_count(map, map_len) == 7);
    TEST_ASSERT(ram(0x100000, 0x50e000 - 0x100000));
    TEST_ASSERT(ram(0x8000, 0x1000));
    TEST_ASSERT(ram(0x1000000, 0x200000) && ram(0x40200000, 0x200000));
    /* ... but not the Linux VM1 at 2 GB: the BIOS's top 128 KB, then the hole. */
    TEST_ASSERT(!ram(0x80000000ULL, 0x10000000ULL));
    TEST_ASSERT(!ram(0x7fff0000ULL, 0x1000) && ram(0x7ffd0000ULL, 0x10000));
    /* Below 1 MB: the EBDA and the BIOS are reserved, the hole between unlisted. */
    TEST_ASSERT(!ram(0x9f000, 0x1000) && !ram(0xa0000, 0x1000) && !ram(0xe0000, 0x1000));

    /* -m 3G (the Linux gates): VM0, VM1 and VM1's boot copy. */
    qemu_pc(0xc0000000ULL);
    TEST_ASSERT(ram(0x40000000ULL, 0x10000000ULL) && ram(0x80000000ULL, 0x10000000ULL));
    TEST_ASSERT(ram(0x90000000ULL, 0x06000000ULL));
    TEST_ASSERT(ram(0x100000, 0xbffe0000ULL - 0x100000));         /* to the last byte */
    TEST_ASSERT(!ram(0x100000, 0xbffe0000ULL - 0x100000 + 1));    /* one more: reserved */

    /* -m 512M (the negative scenario): VM0 fits, VM1 at 0x40200000 does not. */
    qemu_pc(0x20000000ULL);
    TEST_ASSERT(ram(0x1000000, 0x200000) && !ram(0x40200000, 0x200000));
    /* Only the start in RAM is not enough. */
    TEST_ASSERT(!ram(0x1ff00000, 0x200000));

    /* Two adjacent RAM entries join, in either order; so do overlapping ones. */
    reset();
    ent(20, 0x200000, 0x100000, 1);
    ent(20, 0x100000, 0x100000, 1);
    TEST_ASSERT(ram(0x180000, 0x100000) && ram(0x100000, 0x200000));
    TEST_ASSERT(!ram(0x100000, 0x200001) && !ram(0xfffff, 0x1000));
    reset();
    ent(20, 0x100000, 0x180000, 1);
    ent(20, 0x200000, 0x100000, 1);
    TEST_ASSERT(ram(0x100000, 0x200000));
    /* A gap between them: not RAM. */
    reset();
    ent(20, 0x100000, 0x100000, 1);
    ent(20, 0x201000, 0x100000, 1);
    TEST_ASSERT(!ram(0x100000, 0x180000) && ram(0x201000, 0x1000));

    /* Any other type overlapping the range: not RAM, even inside a RAM entry
     * (overlapping entries: conservative). Touching it is fine. */
    reset();
    ent(20, 0x0, 0x40000000ULL, 1);
    ent(20, 0x1000, 0x1000, 2);
    TEST_ASSERT(!ram(0x0, 0x10000) && !ram(0x1fff, 2));
    TEST_ASSERT(ram(0x2000, 0x1000) && ram(0x0, 0x1000));
    reset();
    ent(20, 0x0, 0x40000000ULL, 1);
    ent(20, 0x100000, 0x100000, 3);                 /* ACPI reclaimable: not type 1 */
    TEST_ASSERT(!ram(0x100000, 0x1000));
    reset();
    ent(20, 0x100000, 0x100000, 3);
    ent(20, 0x100000, 0x100000, 4);
    TEST_ASSERT(!ram(0x100000, 0x1000));            /* no RAM entry at all */
    reset();
    ent(20, 0x0, 0x40000000ULL, 0x101);             /* all 32 bits of the type */
    TEST_ASSERT(!ram(0x100000, 0x1000));

    /* 64-bit entries: RAM above 4 GB (-m 4G). */
    reset();
    ent(20, 0x100000, 0xbfee0000ULL, 1);
    ent(20, 0x100000000ULL, 0x40000000ULL, 1);
    TEST_ASSERT(ram(0x100000000ULL, 0x1000) && ram(0x13ffff000ULL, 0x1000));
    TEST_ASSERT(!ram(0x13ffff000ULL, 0x1001) && !ram(0xbffe0000ULL, 0x1000));

    /* An entry's size may exceed 20: the walk steps size + 4. */
    reset();
    ent(24, 0x0, 0x9fc00, 1);
    ent(20, 0x100000, 0x100000, 1);
    TEST_ASSERT(mb_mmap_count(map, map_len) == 2 && ram(0x100000, 0x1000) && ram(0x8000, 0x1000));

    /* A bad table stops the walk: a size below 20, or an entry past
     * mmap_length. What follows is not read. */
    reset();
    ent(16, 0x0, 0x9fc00, 1);
    ent(20, 0x100000, 0x100000, 1);
    TEST_ASSERT(mb_mmap_count(map, map_len) == 0 && !ram(0x100000, 0x1000));
    reset();
    ent(20, 0x0, 0x9fc00, 1);
    ent(0, 0x100000, 0x100000, 1);
    ent(20, 0x100000, 0x100000, 1);
    TEST_ASSERT(mb_mmap_count(map, map_len) == 1 && ram(0x8000, 0x1000) && !ram(0x100000, 0x1000));
    reset();
    ent(20, 0x0, 0x9fc00, 1);
    ent(20, 0x100000, 0x100000, 1);
    TEST_ASSERT(mb_mmap_count(map, map_len - 1) == 1 && !mb_mmap_covers(map, map_len - 1, 0x100000, 0x1000));
    reset();
    ent(0xFFFFFFFFU - 3U, 0x0, 0x9fc00, 1);          /* size + 4 wraps a u32 */
    map_len = 48;
    TEST_ASSERT(mb_mmap_count(map, map_len) == 0 && !ram(0x8000, 0x1000));

    /* Empty map: nothing is RAM. Length 0: always covered. A wrapping
     * range: never, even where RAM runs to the top. */
    reset();
    TEST_ASSERT(mb_mmap_count(map, 0) == 0 && !ram(0x100000, 0x1000) && ram(0x100000, 0));
    ent(20, 0x0, ~0ULL, 1);
    TEST_ASSERT(ram(0x100000, 0x1000) && ram(~0ULL - 0x1000, 0x1000));
    TEST_ASSERT(!ram(~0ULL - 0xfff, 0x2000) && !ram(1, ~0ULL));
    /* A RAM entry whose end wraps reaches the top, no further. */
    reset();
    ent(20, 0x100000000ULL, ~0ULL, 1);
    TEST_ASSERT(ram(0x100000000ULL, 0x1000) && !ram(0xfffff000ULL, 0x2000));

    printf("mb_mmap %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
