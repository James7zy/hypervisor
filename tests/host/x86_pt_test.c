/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * The x86 hypervisor's own page-table arithmetic (HV-038/x86): the W^X
 * attributes of the image's 4 KB pages and the span of a per-pCPU RAM
 * window (arch/x86/common/x86_pt.c).
 */
#include <x86_pt.h>
#include "host_test.h"

int tests_run;
int tests_failed;

#define RW_NX (X86_PTE_P | X86_PTE_RW | X86_PTE_NX)
#define RO_NX (X86_PTE_P | X86_PTE_NX)
#define RX    X86_PTE_P

/* Permission bits only: the address is checked once. */
static u64 perm(u64 pa, const struct x86_image *img)
{
    return x86_pt_low_page(pa, img) & ~X86_PTE_ADDR;
}

static void image_case(void)
{
    const struct x86_image img = { 0x8000, 0x100000, 0x113000, 0x116000, 0x481000 };

    TEST_ASSERT((x86_pt_low_page(0x115000, &img) & X86_PTE_ADDR) == 0x115000);
    TEST_ASSERT(perm(0, &img) == RO_NX);                    /* BIOS data area */
    TEST_ASSERT(perm(0x7000, &img) == RO_NX);
    TEST_ASSERT(perm(img.tramp, &img) == RX);               /* AP trampoline */
    TEST_ASSERT(perm(0x9000, &img) == RO_NX);
    TEST_ASSERT(perm(img.text - X86_PAGE, &img) == RO_NX);  /* BIOS ROM */
    TEST_ASSERT(perm(img.text, &img) == RX);                /* text */
    TEST_ASSERT(perm(img.rodata - X86_PAGE, &img) == RX);
    TEST_ASSERT(perm(img.rodata, &img) == RO_NX);           /* rodata */
    TEST_ASSERT(perm(img.data - X86_PAGE, &img) == RO_NX);
    TEST_ASSERT(perm(img.data, &img) == RW_NX);             /* data, bss, stacks */
    TEST_ASSERT(perm(img.end - X86_PAGE, &img) == RW_NX);
    TEST_ASSERT(perm(img.end, &img) == RW_NX);              /* RAM after it */
    TEST_ASSERT(perm(0x5ff000, &img) == RW_NX);
}

static void span_case(void)
{
    u32 n = 0;

    TEST_ASSERT(x86_pt_span(0x40000000, 0, &n) != 0);          /* nothing */
    TEST_ASSERT(x86_pt_span(0x40001000, 8, &n) == 0 && n == 1);
    TEST_ASSERT(x86_pt_span(0x401ffffc, 8, &n) == 0 && n == 2); /* straddles */
    TEST_ASSERT(x86_pt_span(0x40000000, X86_BLOCK, &n) == 0 && n == 1);
    TEST_ASSERT(x86_pt_span(0x40000000, X86_BLOCK + 1, &n) == 0 && n == 2);
    TEST_ASSERT(x86_pt_span(0x40000000, 0x10000000, &n) == 0 && n == 128); /* a Linux VM */
    TEST_ASSERT(x86_pt_span(0x40000000, X86_WIN_SIZE, &n) == 0 && n == 512);
    TEST_ASSERT(x86_pt_span(0x40000000, X86_WIN_SIZE + 1, &n) != 0);
    TEST_ASSERT(x86_pt_span(0x40001000, X86_WIN_SIZE, &n) != 0); /* 513 pages */
    TEST_ASSERT(x86_pt_span(0x40001000, ~0ULL, &n) != 0);      /* no wrap */
}

int main(void)
{
    image_case();
    span_case();
    printf("x86 pt %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
