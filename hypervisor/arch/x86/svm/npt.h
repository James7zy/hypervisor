/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef X86_SVM_NPT_H
#define X86_SVM_NPT_H

/*
 * Nested page tables from the shared page pool (HV-045/AMD, HV-046/AMD):
 * four levels, 2 MB and 4 KB leaves, the same map / unmap / protect / lookup
 * semantics as arm64's s2_table.h. Pure C: the hypervisor is identity-mapped,
 * so table pointers are their addresses; TLB work is the caller's. Edits
 * happen only while no vCPU of the VM runs; *flush tells the caller a
 * translation changed.
 */
#include <types.h>
#include <pgpool.h>

#define NPT_EINVAL (-1)     /* unaligned / zero / out of range / not as asked */
#define NPT_ENOMEM (-2)     /* the pool is empty */

#define NPT_PAGE   0x1000ULL
#define NPT_2M     0x200000ULL

/* Leaf attribute bits (what npt_protect rewrites): writable, the host PAT
 * index in PWT / PCD (0 WB, 1 WC, 3 UC; x86_virt_cpu_init sets entry 1),
 * no-execute. Present and user are always set. */
#define NPT_RW     (1ULL << 1)
#define NPT_PWT    (1ULL << 3)
#define NPT_PCD    (1ULL << 4)
#define NPT_NX     (1ULL << 63)
#define NPT_ATTR_INVALID (~0ULL)

/* VM_MEM_* (<vm_mem.h>) -> leaf attribute bits, or NPT_ATTR_INVALID when R
 * is missing or the word has an unknown bit or type. */
u64  npt_attr_from_prot(u32 prot);

/* Map [gpa, gpa + len) -> hpa, 2 MB leaves where both addresses and the
 * remaining length allow, 4 KB otherwise. Anything already mapped in the
 * way is NPT_EINVAL. All or nothing: on failure this call's leaves and the
 * empty tables it made are gone again. */
int  npt_map(struct pg_pool *pool, u64 *root, u64 gpa, u64 hpa, u64 len,
             u64 attr, bool *flush);
/* Unmap [gpa, gpa + len), which must be wholly mapped (else NPT_EINVAL,
 * nothing changes). A 2 MB leaf the range starts or ends inside is split
 * first; NPT_ENOMEM if the pool cannot (the translation is then unchanged).
 * Tables left empty go back to the pool. */
int  npt_unmap(struct pg_pool *pool, u64 *root, u64 gpa, u64 len, bool *flush);
/* Set the attribute bits of [gpa, gpa + len), same range and split rules as
 * npt_unmap; output addresses are kept. */
int  npt_protect(struct pg_pool *pool, u64 *root, u64 gpa, u64 len, u64 attr,
                 bool *flush);
/* Software walk: 0 and the host address (offset included), or NPT_EINVAL. */
int  npt_lookup(const u64 *root, u64 gpa, u64 *hpa);
/* Every table below `root` back to `pool`; the root page is the caller's. */
void npt_teardown(struct pg_pool *pool, u64 *root);

#endif /* X86_SVM_NPT_H */
