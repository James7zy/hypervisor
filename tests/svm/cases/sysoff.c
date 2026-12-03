/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * SVM case "sysoff" (HV-033), VM0 of the svm_dual profile: the Service VM
 * powers off first. VM1 (sysoff_peer.c) is still on, so the platform must
 * stay up until VM1 powers off too.
 */
#include "../svm_lib.h"

#define PSCI_SYSTEM_OFF 0x84000008UL

void SVM_ENTRY _start(void)
{
    svm_puts("[svm] sysoff: VM0 powering off\n");
    svm_hvc(PSCI_SYSTEM_OFF, 0UL);
    svm_puts("[svm] sysoff: VM0 SYSTEM_OFF returned\n");
    svm_done(1);
}
