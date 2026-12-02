/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_ARCH_VM_CONFIG_H
#define HV_ARCH_VM_CONFIG_H

/*
 * XL-003/common: x86 part of a VM's static configuration. Same two fields
 * as arm64 so the shared board table builds: on SVM `vmid` is the ASID
 * (HV-052) and `bootinfo_ipa` goes to the guest's RSI (the boot
 * parameters page, HV-054).
 * Note: the arm64 stage2_build host test compiles against this header
 * (Makefile HOST_STAGE2_BUILD_FLAGS puts arch/x86/include on its path);
 * reshaping it means pointing that test at arch/arm64/include.
 */
#include <types.h>

/* XL-022: a host PCI device given to the VM (static VMs only). bdf 0 is
 * an empty entry: 00:00.0 is the host bridge, never passed through. */
#define X86_PT_MAX 2U
struct x86_pt_dev {
    u16 bdf;
    u8  gsi;                 /* the guest's vIOAPIC pin for its INTx */
    u8  host_gsi;            /* its INTx at the host I/O APIC (the board's
                              * routing); 0: not passed through (GSI 0 is
                              * the timer, never a PCI INTx) */
};

struct vm_config_arch {
    u16       vmid;          /* AMD: ASID */
    uintptr_t bootinfo_ipa;  /* AMD: boot parameters page */
    struct x86_pt_dev pt[X86_PT_MAX];
};

#endif /* HV_ARCH_VM_CONFIG_H */
