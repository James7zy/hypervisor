/* SPDX-License-Identifier: BSD-3-Clause */
#include "exit_reason.h"

/*
 * HV-043: ESR_EL2.EC (ARM DDI0487 D17.2.37) -> the generic exit reason. The
 * syndrome is arm64's; common code only counts the reason. Asm-free, so the
 * host test compiles this file directly.
 */
enum vcpu_exit_reason arm64_exit_reason(u32 ec)
{
    switch (ec) {
    case 0x01U: return VCPU_EXIT_WFX;    /* WFI and WFE */
    case 0x16U: return VCPU_EXIT_HVC;
    case 0x17U: return VCPU_EXIT_SMC;
    case 0x18U: return VCPU_EXIT_SYS;
    case 0x20U: return VCPU_EXIT_IABT;
    case 0x24U: return VCPU_EXIT_DABT;
    case 0x2FU: return VCPU_EXIT_SERROR;
    default:    return VCPU_EXIT_OTHER;
    }
}
