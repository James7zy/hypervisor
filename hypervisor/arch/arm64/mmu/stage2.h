/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef ARCH_STAGE2_H
#define ARCH_STAGE2_H

#include <types.h>
#include <vm.h>

/* Build this VM's initial Stage-2 mappings from the board config. Returns 0,
 * or a negative code when the table pool is exhausted or the G6 equivalence
 * self-check fails (the VM then never runs). */
int  stage2_init(struct vm *m);
void stage2_activate(const struct vcpu *vcpu);
/* Invalidate every stage-2 entry of every VMID on this PE (VM-level, that is:
 * no range tracking). Call after any map/unmap/protect. */
void stage2_flush_vm(void);

/* HSM-004: dynamic Stage-2 maintenance for one VM. The caller must have the
 * target paused (no other PE can be running it). Operations are atomic: a
 * failure leaves the VM's mappings as they were. 4 KB granularity only. */
#define STAGE2_OP_MAP     0U
#define STAGE2_OP_UNMAP   1U
#define STAGE2_OP_PROTECT 2U
int stage2_region_op(struct vm *m, u32 op, u64 ipa, u64 pa, u64 len, u32 attr);
int stage2_gpa2hpa(struct vm *m, u64 gpa, u64 *pa);

#endif /* ARCH_STAGE2_H */
