/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef SVM_PTDEV_HOOK_H
#define SVM_PTDEV_HOOK_H

/*
 * Passthrough test hook, svm_ptdev profile only. Assign/release go through
 * the real HC_PTDEV_* calls; this hook only pends a physical SPI
 * through GICD_ISPENDR -- QEMU's GIC clears a software-set pending latch when
 * the SPI is acknowledged, so each write to an unwired SPI is exactly one
 * physical interrupt -- and reads back its distributor state.
 *   x1 = op (2 pend, 3 state), x2 = vmid, x3 = phys.  x0 <- 0 or -1; for
 *   op 3 the physical state: bit 0 enabled, bit 1 active, bit 2 edge
 *   (GICD_ICFGR), bit 3 pending, bits [15:8] IROUTER Aff0 (the pCPU).
 *   Service VM only.
 */
#include <board.h>

#define SVM_PTDEV_HVC 0x8600FFFDU

static inline void svm_ptdev_hook(struct arch_regs *regs)
{
    struct vm *t = NULL;
    u32 phys = (u32)regs->x[3];
    long rc = -1;

    for (u32 i = 0; i < (u32)NR_VMS; i++)
        if (vm[i].id == (u32)regs->x[2])
            t = &vm[i];
    if (vm_is_service(current_vcpu()->owner) && t != NULL) {
        switch (regs->x[1]) {
        case 2:
            if (phys >= 32U && phys < 1020U) {
                *(volatile u32 *)(BOARD_GIC_DIST_BASE + 0x200UL +
                                  (phys / 32U) * 4U) = 1U << (phys % 32U);
                rc = 0;
            }
            break;
        case 3:
            if (phys >= 32U && phys < 1020U) {
                u32 bit = 1U << (phys % 32U), w = (phys / 32U) * 4U;
                u32 en = *(volatile u32 *)(BOARD_GIC_DIST_BASE + 0x100UL + w);
                /* pending first: one in flight goes pending -> active ->
                 * inactive, so it never reads as neither */
                u32 pend = *(volatile u32 *)(BOARD_GIC_DIST_BASE + 0x200UL + w);
                u32 act = *(volatile u32 *)(BOARD_GIC_DIST_BASE + 0x300UL + w);
                u64 rt = *(volatile u64 *)(BOARD_GIC_DIST_BASE + 0x6000UL +
                                           phys * 8UL);
                u32 cfg = *(volatile u32 *)(BOARD_GIC_DIST_BASE + 0xC00UL +
                                            (phys / 16U) * 4U);

                rc = (long)(((en & bit) != 0U ? 1U : 0U) |
                            ((act & bit) != 0U ? 2U : 0U) |
                            (((cfg >> ((phys % 16U) * 2U + 1U)) & 1U) << 2) |
                            ((pend & bit) != 0U ? 8U : 0U) |
                            (u32)((rt & 0xFFU) << 8));
            }
            break;
        default:
            break;
        }
    }
    regs->x[0] = (u64)rc;
}

#endif
