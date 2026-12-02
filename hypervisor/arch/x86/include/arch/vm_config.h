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

struct vm_config_arch {
    u16       vmid;          /* AMD: ASID */
    uintptr_t bootinfo_ipa;  /* AMD: boot parameters page */
};

#endif /* HV_ARCH_VM_CONFIG_H */
