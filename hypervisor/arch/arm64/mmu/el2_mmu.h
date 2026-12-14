/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_ARCH_ARM64_EL2_MMU_H
#define HV_ARCH_ARM64_EL2_MMU_H

#include <board.h>

/*
 * EL2's own Stage-1 MMU (M11 prerequisite A, slice 1 — see
 * docs/superpowers/specs/2026-10-22-m11-pre-a-el2-hardening-design.md).
 * Identity-mapped: VA == PA for everything EL2 touches directly (its own
 * image, page by page and W^X; GICD/GICR, PL011; the boot copies). Guest
 * RAM is not mapped: cpu_arch_map_ram opens it, XN, in this pCPU's
 * window for one access. Stage-2 table walks use physical addresses
 * directly and never go through this translation.
 */

/*
 * MAIR_EL2: index 0 = Device-nGnRE, index 1 = Normal WB, Read-Allocate,
 * Write-Allocate (inner+outer). Shared with mmu/stage2.c, which writes the same
 * pair explicitly: reordering the slots silently changes what address ranges
 * EL2's own Stage-1 identity map treats as Device.
 */
#define MAIR_ATTR_DEV_nGnRE   0x04ULL
#define MAIR_ATTR_NORMAL_WB   0xFFULL
#define MAIR_ATTR_NORMAL_NC   0x44ULL
#define MAIR_EL2_VALUE        (MAIR_ATTR_DEV_nGnRE | (MAIR_ATTR_NORMAL_WB << 8) | \
                               (MAIR_ATTR_NORMAL_NC << 16))

/* EL2 reaches device registers in the board's device region only
 * (Device-nGnRE): pt_pci.c holds the PCIe BAR window to it, as the
 * hypervisor's own BAR accesses (pci_bar_read32 / write32) need. */
#define EL2_DEV_END           ((u64)BOARD_DEV_BASE + BOARD_DEV_SIZE)

/* Build the shared identity-map L1 table. Boot CPU only, once, before any
 * CPU calls el2_mmu_enable(). */
void el2_mmu_init(void);

/* panic_vector's C half, on this pCPU's stack restarted from its top:
 * prints EL2's fault, naming a stack overflow (a guard page hit). */
void el2_panic(u64 esr, u64 elr, u64 far, u64 sp);

/* el2_mmu_init + el2_mmu_enable on the boot CPU, called from head.S before
 * C runs anything else (el2_mmu.c says why). */
void el2_mmu_boot(void);

/* Program this PE's MAIR_EL2/TCR_EL2/TTBR0_EL2/SCTLR_EL2 and turn the MMU
 * on. Every pCPU (boot and PSCI-woken secondary) calls this once, after
 * el2_mmu_init() has built the shared table. */
void el2_mmu_enable(void);

#endif /* HV_ARCH_ARM64_EL2_MMU_H */
