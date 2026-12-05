/* SPDX-License-Identifier: BSD-3-Clause */
/* HV-053: reading guest instruction bytes through the guest's page tables
 * -- paging off, 1 GB / 2 MB / 4 KB leaves, a fetch across pages that are
 * not contiguous, a fetch cut short, and the paging modes refused.
 * HV-024/x86: x86_gla2gpa's permission check (MOVS's RAM operand). */
#include <string.h>
#include "../../hypervisor/arch/x86/common/guest_fetch.h"
#include "host_test.h"

int tests_run, tests_failed;

#define MEM   0x40000U              /* guest RAM: GPA [0, 256 KB) */
#define PML4  0x1000U
#define PDPT  0x2000U
#define PD    0x3000U
#define PT    0x4000U
#define TBL   0x7ULL                /* P RW U */
#define PS    0x80ULL

static u8 mem[MEM];
static int reads, crossed;

static bool rd(void *ctx, u64 gpa, void *dst, u32 n)
{
    (void)ctx;
    reads++;
    if ((gpa & 0xFFFU) + n > 0x1000U)
        crossed++;
    if (gpa >= MEM || n > MEM - gpa)
        return false;
    memcpy(dst, mem + gpa, n);
    return true;
}

static void pte(u32 table, u32 i, u64 v)
{
    memcpy(mem + table + i * 8U, &v, 8);
}

static u8 want(u64 gpa) { return (u8)(gpa * 7U + (gpa >> 8)); }

/* buf holds n bytes of guest memory from gpa on. */
static bool same(const u8 *buf, u64 gpa, u32 n)
{
    for (u32 i = 0; i < n; i++)
        if (buf[i] != want(gpa + i))
            return false;
    return true;
}

int main(void)
{
    struct x86_paging off = { .cr0 = 1 }, lm = { 0x80000001ULL, PML4, 0x20, 0x500 };
    u8 buf[15];

    for (u32 i = PT + 0x1000U; i < MEM; i++)
        mem[i] = want(i);
    pte(PML4, 0, PDPT | TBL);
    pte(PDPT, 0, PD | TBL);
    pte(PDPT, 1, 0x0 | TBL | PS);                       /* 1 GB at gla 1 GB -> GPA 0 */
    pte(PD, 0, PT | TBL);
    pte(PD, 1, 0x0 | TBL | PS);                         /* 2 MB at gla 2 MB -> GPA 0 */
    pte(PD, 3, 0x1000 | TBL | PS);                      /* bit 12 is PAT, not address */
    pte(PT, 0x20, 0x20000 | TBL);
    pte(PT, 0x21, 0x30000 | TBL);                       /* not after 0x20000 */
    pte(PT, 0x23, 0x50000 | TBL);                       /* not RAM */
    pte(PT, 0x24, 0x8000000000000000ULL | 0x25000 | TBL);   /* NX: ignored */

    /* Paging off: the linear address is the GPA. */
    TEST_ASSERT(x86_insn_fetch(&off, rd, NULL, 0x10005, buf, 15) == 15 && same(buf, 0x10005, 15));
    /* 1 GB, 2 MB and 4 KB leaves. */
    TEST_ASSERT(x86_insn_fetch(&lm, rd, NULL, 0x40010003ULL, buf, 15) == 15 && same(buf, 0x10003, 15));
    TEST_ASSERT(x86_insn_fetch(&lm, rd, NULL, 0x211000, buf, 15) == 15 && same(buf, 0x11000, 15));
    TEST_ASSERT(x86_insn_fetch(&lm, rd, NULL, 0x20100, buf, 15) == 15 && same(buf, 0x20100, 15));
    TEST_ASSERT(x86_insn_fetch(&lm, rd, NULL, 0x24010, buf, 4) == 4 && same(buf, 0x25010, 4));
    TEST_ASSERT(x86_insn_fetch(&lm, rd, NULL, 0x620100, buf, 15) == 15 && same(buf, 0x20100, 15));
    /* CR3 carries a PCID in bits 11:0; a table entry carries NX. */
    struct x86_paging pcid = lm;
    pcid.cr3 |= 0x5;
    TEST_ASSERT(x86_insn_fetch(&pcid, rd, NULL, 0x20100, buf, 15) == 15 && same(buf, 0x20100, 15));
    pte(PDPT, 0, 0x8000000000000000ULL | PD | TBL);
    TEST_ASSERT(x86_insn_fetch(&lm, rd, NULL, 0x20100, buf, 15) == 15 && same(buf, 0x20100, 15));
    /* Indexes take 9 bits: through PML4[1] the PDPT index is 0, not 512. */
    pte(PML4, 1, PDPT | TBL);
    TEST_ASSERT(x86_insn_fetch(&lm, rd, NULL, 0x8000020100ULL, buf, 15) == 15 && same(buf, 0x20100, 15));
    pte(PML4, 1, 0);
    /* Across a 4 KB boundary: 4 bytes of one page, 11 of a page elsewhere,
     * and no single read crosses a page. */
    crossed = 0;
    TEST_ASSERT(x86_insn_fetch(&lm, rd, NULL, 0x20FFC, buf, 15) == 15);
    TEST_ASSERT(same(buf, 0x20FFC, 4) && same(buf + 4, 0x30000, 11) && crossed == 0);
    /* Cut short: the next page is not present, or not RAM. */
    TEST_ASSERT(x86_insn_fetch(&lm, rd, NULL, 0x21FFD, buf, 15) == 3 && same(buf, 0x30FFD, 3));
    TEST_ASSERT(x86_insn_fetch(&lm, rd, NULL, 0x22000, buf, 15) == 0);
    TEST_ASSERT(x86_insn_fetch(&lm, rd, NULL, 0x23000, buf, 15) == 0);
    /* PS means nothing in a PML4 entry: still a table. */
    pte(PML4, 0, PDPT | TBL | PS);
    TEST_ASSERT(x86_insn_fetch(&lm, rd, NULL, 0x20100, buf, 1) == 1 && same(buf, 0x20100, 1));
    /* Absent upper levels. */
    TEST_ASSERT(x86_insn_fetch(&lm, rd, NULL, 0x8000000000ULL, buf, 15) == 0);   /* PML4[1] */
    TEST_ASSERT(x86_insn_fetch(&lm, rd, NULL, 0x80000000ULL, buf, 15) == 0);     /* PDPT[2] */
    TEST_ASSERT(x86_insn_fetch(&lm, rd, NULL, 0x400000ULL, buf, 15) == 0);       /* PD[2] */
    /* Refused paging modes: no long mode, LA57. */
    struct x86_paging pae = lm, la57 = lm;
    pae.efer = 0;
    la57.cr4 |= 1ULL << 12;
    TEST_ASSERT(x86_insn_fetch(&pae, rd, NULL, 0x20100, buf, 15) == 0);
    TEST_ASSERT(x86_insn_fetch(&la57, rd, NULL, 0x20100, buf, 15) == 0);
    /* max bounds the count. */
    TEST_ASSERT(x86_insn_fetch(&off, rd, NULL, 0x10000, buf, 0) == 0);

    /* Permissions: every level must have U for a user access, RW for a
     * user write or one under CR0.WP; a fetch checks neither. */
    struct x86_paging wp = lm;
    u64 gpa = 0;
    wp.cr0 |= 1ULL << 16;
    pte(PML4, 0, PDPT | TBL);
    pte(PT, 0x20, 0x20000 | 0x1);                       /* P only */
    TEST_ASSERT(x86_gla2gpa(&wp, rd, NULL, 0x20100, false, false, &gpa) && gpa == 0x20100);
    TEST_ASSERT(!x86_gla2gpa(&wp, rd, NULL, 0x20100, true, false, &gpa));
    TEST_ASSERT(x86_gla2gpa(&lm, rd, NULL, 0x20100, true, false, &gpa));   /* WP clear */
    TEST_ASSERT(!x86_gla2gpa(&lm, rd, NULL, 0x20100, true, true, &gpa));
    TEST_ASSERT(!x86_gla2gpa(&lm, rd, NULL, 0x20100, false, true, &gpa));
    pte(PT, 0x20, 0x20000 | 0x5);                       /* P U */
    TEST_ASSERT(x86_gla2gpa(&lm, rd, NULL, 0x20100, false, true, &gpa));
    TEST_ASSERT(!x86_gla2gpa(&lm, rd, NULL, 0x20100, true, true, &gpa));
    pte(PD, 0, PT | 0x3);                               /* an upper level without U */
    TEST_ASSERT(!x86_gla2gpa(&lm, rd, NULL, 0x20100, false, true, &gpa));
    TEST_ASSERT(x86_insn_fetch(&wp, rd, NULL, 0x20100, buf, 1) == 1);
    /* Not canonical: bits 63:48 must copy bit 47 */
    TEST_ASSERT(!x86_gla2gpa(&lm, rd, NULL, 0x0001000000020100ULL, false, false, &gpa));

    printf("guest_fetch %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
