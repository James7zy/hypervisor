/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_ARCH_VM_CONFIG_H
#define HV_ARCH_VM_CONFIG_H

/*
 * XL-003/common: the arm64 part of a VM's static configuration, embedded as
 * struct vm_config.arch (<vm_config.h>). Common code does not read it.
 */
#include <types.h>

struct vm_config_arch {
    u16       vmid;          /* Stage-2 VMID (VTTBR_EL2[63:48]); allocated
                                at run time from HV-045 on */
    uintptr_t bootinfo_ipa;  /* guest address of the device tree: x0 at
                                entry (arm64 Linux boot protocol) */
    /* HV-030: physical SPIs passed through at create, level, as the same
     * INTID (HW=1, ptdev); 0 ends the list. arm64's twin of x86 arch.pt[]. */
    u32       pt_spi[2];
    /* HV-037/ARM: PCI functions passed through at create, by BDF: DMA
     * through the SMMU (StreamID = requester id on this board, HV-028/ARM),
     * BARs GPA = HPA, configuration space through the trapped ECAM
     * (pt_pci.c); 0 ends the list (00:00.0 is the host bridge). arm64's
     * twin of x86 arch.pt[].bdf. */
    u32       pt_bdf[2];
};

#endif /* HV_ARCH_VM_CONFIG_H */
