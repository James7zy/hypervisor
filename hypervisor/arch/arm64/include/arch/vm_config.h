/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_ARCH_VM_CONFIG_H
#define HV_ARCH_VM_CONFIG_H

/*
 * the arm64 part of a VM's static configuration, embedded as
 * struct vm_config.arch (<vm_config.h>). Common code does not read it.
 */
#include <types.h>

struct vm_config_arch {
    u16       vmid;          /* Stage-2 VMID (VTTBR_EL2[63:48]); allocated
                                at run time */
    uintptr_t bootinfo_ipa;  /* guest address of the device tree: x0 at
                                entry (arm64 Linux boot protocol) */
    /* physical SPIs passed through at create, level, as the same
     * INTID (HW=1, ptdev); 0 ends the list. arm64's twin of x86 arch.pt[]. */
    u32       pt_spi[2];
    /* PCI functions passed through at create, by BDF: DMA
     * through the SMMU (StreamID = requester id on this board),
     * BARs GPA = HPA, configuration space through the trapped ECAM
     * (pt_pci.c); 0 ends the list (00:00.0 is the host bridge). arm64's
     * twin of x86 arch.pt[].bdf. */
    u32       pt_bdf[2];
    /* a client of the Trusted OS besides the Service VM: its Trusted OS
     * calls reach the firmware through the OP-TEE mediator (optee_med.c),
     * and OP-TEE is told of it at create, reset and destroy. */
    bool      tee_client;
    /* a static VM's device-model addresses (the DM devices its tree
     * names): an access no window maps and the hypervisor does not
     * emulate goes to the Service VM only when wholly inside one, any
     * other takes an external abort (data_abort_mmio.c). size 0 = unused.
     * shortcut: two windows, VM1's HSM probe and its virtio-mmio slots on
     * QEMU virt; grow it when a static VM's tree gives a DM a third range. */
    struct { uintptr_t base; size_t size; } fwd_win[2];
};

#endif /* HV_ARCH_VM_CONFIG_H */
