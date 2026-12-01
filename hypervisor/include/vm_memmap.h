/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_VM_MEMMAP_H
#define HV_VM_MEMMAP_H

/*
 * HV-046/common: what one VM has mapped -- guest-physical ranges, their
 * physical backing and attributes -- independent of any arch's table
 * format. Kept sorted by GPA; contiguous ranges (in GPA and PA) with the
 * same attribute are merged. HV-045 keeps it in step with the tables and
 * uses it to tear a VM down; IOMMU sync reuses it later.
 *
 * ponytail: a fixed table of VM_MEMMAP_MAX ranges with linear scans --
 * merging keeps a DM's page-by-page mappings to a few ranges. Grow it or
 * move to a tree when a VM's map does not fit.
 */
#include <types.h>

#define VM_MEMMAP_MAX 64U

struct vm_memrange {
    u64 gpa, pa, len;
    u32 attr;
};

struct vm_memmap {
    struct vm_memrange r[VM_MEMMAP_MAX];
    u32 n;
};

/* Record [gpa, gpa+len) -> pa. 0; -1 invalid (empty, unaligned, wrapping)
 * or overlapping; -2 no free slot. Nothing changes on failure. */
int vm_memmap_add(struct vm_memmap *m, u64 gpa, u64 pa, u64 len, u32 attr);
/* Forget [gpa, gpa+len), which must be wholly recorded (it may span
 * ranges). -1 if not, -2 if a split needs a slot there is not. */
int vm_memmap_remove(struct vm_memmap *m, u64 gpa, u64 len);
/* Change the attribute of [gpa, gpa+len), same rules as remove. */
int vm_memmap_protect(struct vm_memmap *m, u64 gpa, u64 len, u32 attr);
/* 0 and the PA/attr backing `gpa` (either pointer may be NULL), or -1. */
int vm_memmap_lookup(const struct vm_memmap *m, u64 gpa, u64 *pa, u32 *attr);
u64 vm_memmap_bytes(const struct vm_memmap *m);

#endif /* HV_VM_MEMMAP_H */
