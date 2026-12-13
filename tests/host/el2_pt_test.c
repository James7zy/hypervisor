/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * EL2 Stage-1 descriptor arithmetic: the image's W^X page
 * attributes, the stacks' guard pages and the span of a per-pCPU RAM
 * window (arch/arm64/mmu/el2_pt.c).
 */
#include <el2_pt.h>
#include "host_test.h"

int tests_run;
int tests_failed;

static void image_case(void)
{
    /* two pCPUs' stack slots at the end */
    const struct el2_image img = { 0x40080000, 0x4008e000, 0x40090000, 0x401b5000,
                                   0x401b5000 + 2U * EL2_STACK_SLOT };
    u64 d;

    TEST_ASSERT(el2_pt_image_page(0x4007f000, &img) == 0);     /* below: QEMU's DTB */
    TEST_ASSERT(el2_pt_image_page(img.end, &img) == 0);        /* above: guest RAM */

    d = el2_pt_image_page(img.text, &img);                     /* text: RO, runs */
    TEST_ASSERT((d & S1_OA_MASK) == img.text && (d & 3U) == S1_PAGE);
    TEST_ASSERT((d & S1_RO) && !(d & S1_XN) && (d & S1_AF) && (d & S1_AP_RES1));
    d = el2_pt_image_page(img.rodata - EL2_PAGE, &img);
    TEST_ASSERT((d & S1_RO) && !(d & S1_XN));

    d = el2_pt_image_page(img.rodata, &img);                   /* rodata: RO, XN */
    TEST_ASSERT((d & S1_RO) && (d & S1_XN));

    d = el2_pt_image_page(img.data, &img);                     /* data: RW, XN */
    TEST_ASSERT(!(d & S1_RO) && (d & S1_XN) && (d & S1_OA_MASK) == img.data);
    d = el2_pt_image_page(img.end - EL2_PAGE, &img);           /* bss/stack top */
    TEST_ASSERT(!(d & S1_RO) && (d & S1_XN));
    TEST_ASSERT(((d >> 2) & 7U) == 1U);                        /* Normal WB slot */
}

/* Each stack's lowest page is its guard: unmapped, and named by the
 * panic as that pCPU's overflow; the stack above it is mapped. */
static void guard_case(void)
{
    const struct el2_image img = { 0x40080000, 0x4008e000, 0x40090000, 0x401b5000,
                                   0x401b5000 + 2U * EL2_STACK_SLOT };
    u64 s = img.stacks;

    TEST_ASSERT(el2_pt_image_page(s, &img) == 0);
    TEST_ASSERT(el2_pt_image_page(s + EL2_STACK_SLOT, &img) == 0);
    TEST_ASSERT(el2_pt_image_page(s + EL2_PAGE, &img) != 0);
    TEST_ASSERT(el2_pt_image_page(s + EL2_STACK_SLOT - EL2_PAGE, &img) != 0);
    TEST_ASSERT(el2_pt_image_page(s - EL2_PAGE, &img) != 0);   /* last bss page */
    TEST_ASSERT(el2_pt_stack_guard(&img, s) == 0);
    TEST_ASSERT(el2_pt_stack_guard(&img, s + EL2_PAGE - 8U) == 0);
    TEST_ASSERT(el2_pt_stack_guard(&img, s + EL2_STACK_SLOT + 0x10U) == 1);
    TEST_ASSERT(el2_pt_stack_guard(&img, s + EL2_PAGE) == -1);   /* a stack */
    TEST_ASSERT(el2_pt_stack_guard(&img, s - 8U) == -1);         /* below */
    TEST_ASSERT(el2_pt_stack_guard(&img, img.end) == -1);        /* above */
    TEST_ASSERT(el2_pt_stack_guard(&img, 0) == -1);
}

static void span_case(void)
{
    u32 n = 0;

    TEST_ASSERT(el2_pt_span(0x80000000, 0, &n) != 0);          /* nothing */
    TEST_ASSERT(el2_pt_span(0x80001000, 4, &n) == 0 && n == 1);
    TEST_ASSERT(el2_pt_span(0x801ffffe, 4, &n) == 0 && n == 2); /* straddles */
    TEST_ASSERT(el2_pt_span(0x80000000, EL2_BLOCK, &n) == 0 && n == 1);
    TEST_ASSERT(el2_pt_span(0x80000000, EL2_BLOCK + 1, &n) == 0 && n == 2);
    TEST_ASSERT(el2_pt_span(0x80000000, 0x30000000, &n) == 0 && n == 384); /* VM0 */
    TEST_ASSERT(el2_pt_span(0x80000000, EL2_WIN_SIZE, &n) == 0 && n == 512);
    TEST_ASSERT(el2_pt_span(0x80000000, EL2_WIN_SIZE + 1, &n) != 0);
    TEST_ASSERT(el2_pt_span(0x80001000, EL2_WIN_SIZE, &n) != 0); /* 513 blocks */
    TEST_ASSERT(el2_pt_span(0x80001000, ~0ULL, &n) != 0);      /* no wrap */
}

int main(void)
{
    image_case();
    guard_case();
    span_case();
    printf("el2 pt %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
