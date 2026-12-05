/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef X86_PT_H
#define X86_PT_H

/*
 * The hypervisor's own page-table arithmetic (HV-038/x86): no control
 * registers, so the host tests compile it as is (tests/host/x86_pt_test.c);
 * mmu.c writes what it computes. 4-level paging, ring 0 only.
 */
#include <types.h>

#define X86_PTE_P       (1ULL << 0)
#define X86_PTE_RW      (1ULL << 1)
#define X86_PTE_PS      (1ULL << 7)     /* PDE: a 2 MB page */
#define X86_PTE_NX      (1ULL << 63)    /* EFER.NXE must be on */
#define X86_PTE_ADDR    0x000FFFFFFFFFF000ULL

#define X86_PAGE        0x1000ULL
#define X86_BLOCK_SHIFT 21
#define X86_BLOCK       (1ULL << X86_BLOCK_SHIFT)   /* 2 MB */
#define X86_WIN_SIZE    (1ULL << 30)                /* one PD */

/* The AP trampoline's page and the image's sections, from the linker
 * script; every bound page-aligned, all below the image's end. */
struct x86_image {
    u64 tramp, text, rodata, data, end;
};

/* PTE for the 4 KB page at pa, below the end of the image's last 2 MB:
 * the trampoline and text read-only and executable, the low memory below
 * the image and rodata read-only, the rest (data, bss, stacks, the RAM
 * after the image) read-write; all but the two executable ones NX. */
u64 x86_pt_low_page(u64 pa, const struct x86_image *img);

/* How many 2 MB pages a window onto [pa, pa + len) needs (in *n); -1 if
 * len is 0 or the span, rounded out to 2 MB, exceeds one window. */
int x86_pt_span(u64 pa, u64 len, u32 *n);

#endif /* X86_PT_H */
