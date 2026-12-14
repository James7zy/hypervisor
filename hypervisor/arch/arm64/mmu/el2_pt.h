/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_ARCH_ARM64_EL2_PT_H
#define HV_ARCH_ARM64_EL2_PT_H

/*
 * EL2 Stage-1 descriptor arithmetic: no system registers, so the
 * host tests compile it as is (tests/host/el2_pt_test.c); el2_mmu.c writes
 * what it computes. VMSAv8-64, EL2 regime (one privilege level).
 */

/* Each pCPU's EL2 stack sits above an unmapped guard page, so running off
 * its bottom faults instead of writing the next stack down: NR_CPUS slots
 * from hv_stacks (head.S), pCPU n's top at hv_stacks + (n + 1) * slot.
 * Plain numbers: head.S and vectors.S use them too. */
#define EL2_STACK_SIZE  0x3000          /* 12 KB: the Linux gate peaks near 1.3 KB */
#define EL2_STACK_SLOT  (0x1000 + EL2_STACK_SIZE)   /* guard page, stack */

#ifndef __ASSEMBLER__
#include <types.h>

#define S1_BLOCK        0x1ULL          /* L1/L2 block */
#define S1_TABLE        0x3ULL          /* L1/L2 next-level table */
#define S1_PAGE         0x3ULL          /* L3 page */
#define S1_ATTRIDX(i)   ((u64)(i) << 2) /* MAIR_EL2 slot: 0 Device, 1 Normal, 2 Normal NC */
/* AP[1] is RES1 in a regime with one privilege level (ARM ARM D8.4; Xen's
 * mfn_to_xen_entry sets it too); AP[2] set = read-only. */
#define S1_AP_RES1      (1ULL << 6)
#define S1_RO           (1ULL << 7)
#define S1_SH_OSH       (2ULL << 8)
#define S1_SH_ISH       (3ULL << 8)
#define S1_AF           (1ULL << 10)
#define S1_XN           (1ULL << 54)    /* one XN bit at this regime */
#define S1_OA_MASK      0x0000FFFFFFFFF000ULL

/* Normal write-back memory, read-write, executable unless S1_XN is added. */
#define S1_NORMAL       (S1_ATTRIDX(1) | S1_AF | S1_SH_ISH | S1_AP_RES1)
/* Normal non-cacheable: tables a DMA master that may not snoop the CPU's
 * caches walks (the ITS's, the SMMU's), so no cache maintenance is due. */
#define S1_NORMAL_NC    (S1_ATTRIDX(2) | S1_AF | S1_SH_OSH | S1_AP_RES1 | S1_XN)

#define EL2_PAGE        0x1000ULL
#define EL2_BLOCK_SHIFT 21
#define EL2_BLOCK       (1ULL << EL2_BLOCK_SHIFT)   /* 2 MB */
#define EL2_WIN_SIZE    (1ULL << 30)                /* one L2 table */

/* The image's sections, from the linker script; every bound page-aligned.
 * The stack slots run from `stacks` to `end`. */
struct el2_image {
    u64 text, rodata, data, stacks, end;
};

/* L3 descriptor for the 4 KB page at pa: text read-only and executable,
 * rodata read-only, data/bss/stacks read-write, all but text XN; 0
 * (invalid) outside the image and for the stacks' guard pages. */
u64 el2_pt_image_page(u64 pa, const struct el2_image *img);

/* The pCPU whose stack's guard page holds va, else -1. */
int el2_pt_stack_guard(const struct el2_image *img, u64 va);

/* How many 2 MB blocks a window onto [pa, pa + len) needs (in *n); -1 if
 * len is 0 or the span, rounded out to blocks, exceeds one window. */
int el2_pt_span(u64 pa, u64 len, u32 *n);

#endif /* __ASSEMBLER__ */

#endif /* HV_ARCH_ARM64_EL2_PT_H */
