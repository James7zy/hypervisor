/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef SVM_FWB_HOOK_H
#define SVM_FWB_HOOK_H

/*
 * FWB test hook, svm_fwb profile only: EL2 translates three guest VAs
 * with AT S12E1R -- the guest's own stage 1, then its Stage-2 -- and
 * prints the combined memory type (PAR_EL1.ATTR, MAIR format) of each.
 * x1, x2, x3: one RAM page that stage 1 maps Device-nGnRnE, Normal
 * Non-cacheable and Normal WB. With FEAT_S2FWB every one reads 0xff
 * (Stage-2 forces write-back); without it 0x0, 0x44, 0xff. A failed
 * translation reads 0xbad. Then the WB page (its VA is its IPA) is
 * re-protected through vm_arch_mem_region -- the run-time path a DM's
 * MAP takes too -- and probed again: still 0xff only if that path writes
 * the FWB format (a plain 0b1111 leaf is reserved under FWB and reads as
 * Device). Prints "[hv] fwb probe: ..." twice; x0 <- 0.
 */
#include <printk.h>
#include <vm_mem.h>

#define SVM_FWB_HVC 0x8600FFFBU

/* The combined attribute of va, or 0xbad. PAR_EL1 is the guest's: kept
 * across the AT, as wx_hook.h does. */
static inline unsigned fwb_attr(u64 va)
{
    u64 saved, par;

    __asm__ volatile("mrs %0, par_el1" : "=r"(saved));
    __asm__ volatile("at s12e1r, %0" :: "r"(va) : "memory");
    __asm__ volatile("isb\n\tmrs %0, par_el1" : "=r"(par));
    __asm__ volatile("msr par_el1, %0" :: "r"(saved));
    return (par & 1U) != 0U ? 0xbadU : (unsigned)(par >> 56);
}

static inline void svm_fwb_hook(struct arch_regs *regs)
{
    printk("[hv] fwb probe: device 0x%x nc 0x%x wb 0x%x\n", fwb_attr(regs->x[1]),
           fwb_attr(regs->x[2]), fwb_attr(regs->x[3]));
    int rc = vm_arch_mem_region(current_vcpu()->owner, STAGE2_OP_PROTECT,
                                regs->x[3] & ~0xFFFULL, 0, 0x1000,
                                VM_MEM_R | VM_MEM_W | VM_MEM_X);
    printk("[hv] fwb probe: re-protected rc %d wb 0x%x\n", rc, fwb_attr(regs->x[3]));
    regs->x[0] = 0;
}

#endif /* SVM_FWB_HOOK_H */
