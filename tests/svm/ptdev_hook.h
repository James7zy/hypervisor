/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef SVM_PTDEV_HOOK_H
#define SVM_PTDEV_HOOK_H

/*
 * HV-019/ARM test hook, svm_ptdev profile only. Until HSM-006 gives the
 * Service VM a real assign/release hypercall, this one drives the PTDEV
 * table, and pends a physical SPI through GICD_ISPENDR: QEMU's GIC clears a
 * software-set pending latch when the SPI is acknowledged, so each write to
 * an unwired SPI is exactly one physical interrupt.
 *   x1 = op (0 assign, 1 release, 2 pend, 3 state), x2 = vmid, x3 = phys,
 *   x4 = virt, x5 = level.  x0 <- 0 or -1; for op 3 the physical state:
 *   bit 0 enabled, bit 1 active, bits [15:8] IROUTER Aff0 (the pCPU).
 *   Service VM only.
 */
#include <ptdev.h>
#include <board.h>

#define SVM_PTDEV_HVC 0x8700FFFDU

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
        case 0:
            rc = ptdev_assign(t, phys, (u32)regs->x[4], regs->x[5] != 0U);
            break;
        case 1:
            rc = ptdev_release(t, phys);
            break;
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
                u32 act = *(volatile u32 *)(BOARD_GIC_DIST_BASE + 0x300UL + w);
                u64 rt = *(volatile u64 *)(BOARD_GIC_DIST_BASE + 0x6000UL +
                                           phys * 8UL);

                rc = (long)(((en & bit) != 0U ? 1U : 0U) |
                            ((act & bit) != 0U ? 2U : 0U) |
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
