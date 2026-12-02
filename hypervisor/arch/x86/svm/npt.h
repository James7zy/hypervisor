/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef X86_SVM_NPT_H
#define X86_SVM_NPT_H

/* HV-045/AMD: nested page tables built from the shared page pool. Four
 * levels, 2 MB leaves only (4 KB pages and editing are HV-046/AMD). The
 * hypervisor is identity-mapped, so table pointers are their addresses. */
#include <types.h>
#include <pgpool.h>

/* Map [gpa, gpa + size) -> hpa with 2 MB pages, taking intermediate tables
 * from `pool`. 0, or -1 on misaligned / out-of-range arguments, an already
 * mapped 2 MB slot, a 1 GB leaf in the way or an empty pool; the tables and
 * 2 MB leaves written so far stay in the tree, and npt_teardown returns the
 * tables. */
int  npt_map_2m(struct pg_pool *pool, u64 *root, u64 gpa, u64 hpa, u64 size);
/* Every table below `root` back to `pool`; the root page is the caller's. */
void npt_teardown(struct pg_pool *pool, u64 *root);

#endif /* X86_SVM_NPT_H */
