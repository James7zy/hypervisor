/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_VM_MEM_H
#define HV_VM_MEM_H

/*
 * XL-010 (ADR-0034): the arch-neutral protection of one guest-physical
 * mapping -- HC_VM_MEM_REGION's a2 >> 2. R is mandatory on MAP/PROTECT; the
 * memory type picks the arch's attribute (stage-2 MemAttr, NPT/EPT PAT).
 */
#define VM_MEM_R          0x1U
#define VM_MEM_W          0x2U
#define VM_MEM_X          0x4U
#define VM_MEM_TYPE_SHIFT 3
#define VM_MEM_TYPE_MASK  (0x3U << VM_MEM_TYPE_SHIFT)
#define VM_MEM_WB         (0U << VM_MEM_TYPE_SHIFT)   /* normal, write-back */
#define VM_MEM_DEVICE     (1U << VM_MEM_TYPE_SHIFT)   /* device / uncached  */
#define VM_MEM_WC         (2U << VM_MEM_TYPE_SHIFT)   /* write-combining    */
#define VM_MEM_PROT_MASK  (VM_MEM_R | VM_MEM_W | VM_MEM_X | VM_MEM_TYPE_MASK)

#endif /* HV_VM_MEM_H */
