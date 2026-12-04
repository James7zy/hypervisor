/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef ARM64_PT_MMIO_H
#define ARM64_PT_MMIO_H

struct vm;

/* HSM-009/ARM: forget every platform device `m` was given at run time
 * (vm_arch_destroy: its Stage-2, the mappings, is gone already). */
void pt_mmio_vm_release(struct vm *m);

#endif
