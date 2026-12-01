/* SPDX-License-Identifier: BSD-3-Clause */
#include <vcpu_stats.h>

/*
 * ESR_EL2.EC values are architectural (ARM DDI0487 D17.2.37), so this stays in
 * common/ and is host-testable; the arch only supplies the EC number.
 */
enum vcpu_exit_reason vcpu_exit_reason(u32 ec)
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
