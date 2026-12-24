/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef ARCH_STAGE2_H
#define ARCH_STAGE2_H

#include <types.h>
#include <vm.h>

/* Build this VM's initial Stage-2 mappings from the board config. Returns 0,
 * or a negative code when the table pool is exhausted or the G6 equivalence
 * self-check fails (the VM then never runs). */
int  stage2_init(struct vm *m);
void stage2_destroy(struct vm *m);
void stage2_activate(const struct vcpu *vcpu);

/* dynamic Stage-2 maintenance for one VM. The caller must have the
 * target paused (no other PE can be running it). Operations are atomic: a
 * failure leaves the VM's mappings as they were. 4 KB granularity only. */
#define STAGE2_OP_MAP     0U
#define STAGE2_OP_UNMAP   1U
#define STAGE2_OP_PROTECT 2U
int stage2_region_op(struct vm *m, u32 op, u64 ipa, u64 pa, u64 len, u32 attr);
int stage2_gpa2hpa(struct vm *m, u64 gpa, u64 *pa);
/* Stage-2 table pages in use, of *total in the pool. */
u32 stage2_pool_pages(u32 *total);
/* stage2_gpa2hpa limited to the VM's read-write RAM (s2_lookup_ram). */
int stage2_ram_gpa2hpa(struct vm *m, u64 gpa, u64 *pa);
/* A zeroed page of the table pool for EL2's own use, never given back
 * (EL2 maps its image 1:1, so its address is its PA); NULL if none. */
u64 *stage2_page_take(void);

/* Clean + invalidate to PoC the Normal-WB pages the VM maps (guest set/way
 * maintenance), from ipa up to at most 2 MB of them, adding the bytes to
 * *done. Returns where the next call starts, 0 once the VM is all clean. */
u64 stage2_clean_ram(struct vm *m, u64 ipa, u64 *done);

#endif /* ARCH_STAGE2_H */
