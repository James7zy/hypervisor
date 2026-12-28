/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef X86_SVM_NPT_H
#define X86_SVM_NPT_H

/*
 * Nested page tables from the shared page pool:
 * four levels, 2 MB and 4 KB leaves, the same map / unmap / protect / lookup
 * semantics as arm64's s2_table.h. Pure C: the hypervisor is identity-mapped,
 * so table pointers are their addresses; TLB work is the caller's. Edits
 * happen only while no vCPU of the VM runs; *flush tells the caller a
 * translation changed or a linked table page was freed.
 * Intel's EPT has the same shape -- bit 0 present (EPT: R),
 * bit 7 PS, table entries 0x7 (EPT: R W X) -- so the walker is shared and
 * a struct npt_fmt (Strategy) holds what differs: npt_fmt_svm here,
 * ept_fmt in vmx/ept.h.
 */
#include <types.h>
#include <pgpool.h>

#define NPT_EINVAL (-1)     /* unaligned / zero / out of range / not as asked */
#define NPT_ENOMEM (-2)     /* the pool is empty */

#define NPT_PAGE   0x1000ULL
#define NPT_2M     0x200000ULL

/* An entry format's leaves: `leaf` is set in every one (it must hold bit
 * 0); `attrs` are the bits npt_protect rewrites, the bits w / x / nx and a
 * memory type among them; type[] is the type field (in `type_mask`) for
 * VM_MEM_WB, VM_MEM_DEVICE, VM_MEM_WC, the only ones accepted.
 * publish(t), called once new table page t is filled and before the entry
 * naming it is stored, puts t in memory for a walker that does not snoop
 * the caches; NULL when the walker does (a CPU). */
struct npt_fmt {
    u64 leaf, attrs, w, x, nx, type_mask, type[3];
    void (*publish)(const u64 *t);
};

/* NPT leaf attribute bits: writable, the host PAT
 * index in PWT / PCD (0 WB, 1 WC, 3 UC; x86_virt_cpu_init sets entry 1),
 * no-execute. Present and user are always set. */
#define NPT_RW     (1ULL << 1)
#define NPT_PWT    (1ULL << 3)
#define NPT_PCD    (1ULL << 4)
#define NPT_NX     (1ULL << 63)
#define NPT_ATTR_INVALID (~0ULL)
extern const struct npt_fmt npt_fmt_svm;

/* VM_MEM_* (<vm_mem.h>) -> f's leaf attribute bits, or NPT_ATTR_INVALID
 * when R is missing or the word has an unknown bit or type. */
u64  npt_attr_from_prot(const struct npt_fmt *f, u32 prot);

/* Map [gpa, gpa + len) -> hpa, 2 MB leaves where both addresses and the
 * remaining length allow, 4 KB otherwise. Anything already mapped in the
 * way is NPT_EINVAL. All or nothing: on failure this call's leaves and the
 * empty tables it made are gone again. */
int  npt_map(const struct npt_fmt *f, struct pg_pool *pool, u64 *root, u64 gpa,
             u64 hpa, u64 len, u64 attr, bool *flush);
/* Unmap [gpa, gpa + len), which must be wholly mapped (else NPT_EINVAL,
 * nothing changes). A 2 MB leaf the range starts or ends inside is split
 * first; NPT_ENOMEM if the pool cannot (the translation is then unchanged).
 * Tables left empty go back to the pool. */
int  npt_unmap(const struct npt_fmt *f, struct pg_pool *pool, u64 *root, u64 gpa,
               u64 len, bool *flush);
/* Set the attribute bits of [gpa, gpa + len), same range and split rules as
 * npt_unmap; output addresses are kept. */
int  npt_protect(const struct npt_fmt *f, struct pg_pool *pool, u64 *root, u64 gpa,
                 u64 len, u64 attr, bool *flush);
/* Software walk: 0 and the host address (offset included), or NPT_EINVAL. */
int  npt_lookup(const u64 *root, u64 gpa, u64 *hpa);
/* npt_lookup, but a write only through a leaf with f's w bit: what the
 * guest could do itself (MOVS's guest-RAM side). Reads need
 * no check -- every leaf is readable (npt_attr_from_prot requires R). */
int  npt_lookup_access(const struct npt_fmt *f, const u64 *root, u64 gpa, bool write,
                       u64 *hpa);
/* Every table below `root` back to `pool`; the root page is the caller's. */
void npt_teardown(struct pg_pool *pool, u64 *root);

#endif /* X86_SVM_NPT_H */
