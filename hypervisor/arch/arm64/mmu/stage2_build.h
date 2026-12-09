/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef ARM64_STAGE2_BUILD_H
#define ARM64_STAGE2_BUILD_H

#include "s2_table.h"

struct vm_config;

/* S2_FWB when the CPU's Stage-2 uses the FEAT_S2FWB format (set once
 * by stage2_init), else 0: OR-ed into every Normal-WB attr of a VM table. */
extern u32 stage2_fwb_attr;

/* Initial tables only: caller supplies an empty root; failure abandons the VM. */
int stage2_build(u64 *root, struct pg_pool *pool, const struct vm_config *config);

/* Validate all initial leaves against the RAM triple and fixed device windows. */
bool stage2_build_check(const u64 *root, const struct vm_config *config);

#endif /* ARM64_STAGE2_BUILD_H */
