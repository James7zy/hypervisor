/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_ARM64_DATA_ABORT_H
#define HV_ARM64_DATA_ABORT_H

#include <types.h>
#include <arch/vm.h>

struct abort_snapshot {
    u64 esr;
    u64 far;
    u64 hpfar;
    u64 elr;
};

void abort_snapshot_read(struct abort_snapshot *fault, u64 esr, u64 elr);

struct abort_info {
    u32 ec;
    u32 fsc;
    const char *class_name;
    u64 ipa;
    bool far_valid;
    bool ipa_valid;
    bool wnr_valid;
    bool isv;
    bool mmio_allowed;
};

struct abort_info abort_classify(const struct abort_snapshot *fault);

struct vcpu;

/* HV-023a: read the faulting instruction word for an ISV=0 Data Abort.
 * Translates the guest VA through Stage-1+Stage-2 (AT S12E1R) and reads the
 * result through this pCPU's EL2 RAM window (cpu_arch_map_ram). False on a
 * translation fault, when the page is not readable at EL1, or when the
 * window cannot be mapped. */
bool guest_insn_fetch(u64 va, u32 *insn);

/* Only a successful dispatch changes GPRs or advances ELR. `v` is the
 * faulting vCPU (HV-023b forwarding needs owner/slot/wait state); host tests
 * pass a constructed vCPU instead of relying on current_vcpu(). */
int mmio_handle_data_abort(struct vcpu *v, struct arch_regs *regs,
                           const struct abort_snapshot *fault);
void data_abort_report(const struct abort_snapshot *fault);

#endif /* HV_ARM64_DATA_ABORT_H */
