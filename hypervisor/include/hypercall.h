/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_INCLUDE_HYPERCALL_H
#define HV_INCLUDE_HYPERCALL_H

/*
 * HV-005: the guest <-> hypervisor call ABI, generic side. The call table
 * lives outside arch/ so it is host-testable and a second architecture only
 * swaps the trap entry around the same dispatch.
 *
 * Id space: SMCCC vendor-specific service range (DEN 0028 B),
 * base + (module << 8) + index. Ids are append-only: one that has shipped
 * keeps its value and its meaning.
 */

#include <types.h>

struct vm;

/* Return convention: x0 = HC_OK, or a negative errno. */
#define HC_OK        0
#define HC_EINVAL   -1
#define HC_EPERM    -2
#define HC_ENOSYS   -3
#define HC_ENODEV   -4
#define HC_EBUSY    -5   /* repeated state, CAS contention or epoch exhaustion */

#define HVC_VENDOR_BASE 0x87000000U
#define HC_ID(module, index) \
    (HVC_VENDOR_BASE + ((u32)(module) << 8) + (u32)(index))

#define HC_MOD_GENERIC 0
#define HC_MOD_VM      1
#define HC_MOD_IO      2

#define HC_VERSION      HC_ID(HC_MOD_GENERIC, 0)
/* Not in the dispatch table: it never returns (the arch's HVC handler keeps
 * it and unwinds to the run loop). Its value predates this ABI. */
#define HC_GUEST_DONE   HC_ID(HC_MOD_GENERIC, 1)
#define HC_VM_QUERY     HC_ID(HC_MOD_VM, 0)
#define HC_VM_PAUSE     HC_ID(HC_MOD_VM, 1)
#define HC_VM_RESUME    HC_ID(HC_MOD_VM, 2)
/* Service VM only: a1 = target vmid; x1 = target's io_req page IPA in the
 * caller's address space (HV-025b). */
#define HC_IO_REQ_PAGE  HC_ID(HC_MOD_IO, 0)
/* Service VM only: a1 = target vmid, a2 = target vCPU index. The slot must
 * be COMPLETE and the vCPU BLOCKED_IO; consumes the result and wakes it
 * (HV-023b). HC_EBUSY means "not yet" and may be retried. */
#define HC_IO_REQ_DONE  HC_ID(HC_MOD_IO, 1)
/* Service VM only, HSM-004. MEM_REGION: a1 = target vmid, a2 = op | RO flag,
 * a3 = ipa, a4 = source GPA in the caller's space (MAP), a5 = len. The target
 * must be paused and not the caller; the op is atomic and 4 KB granular, and
 * MAP translates every source page with the caller's Stage-2 (HV-039).
 * GPA2HPA: a1 = vmid, a2 = gpa; the PA comes back in x1. */
#define HC_MOD_MEM      3
#define HC_VM_MEM_REGION HC_ID(HC_MOD_MEM, 0)
#define HC_VM_GPA2HPA    HC_ID(HC_MOD_MEM, 1)
#define HC_MEM_OP_MAP     0ULL
#define HC_MEM_OP_UNMAP   1ULL
#define HC_MEM_OP_PROTECT 2ULL
#define HC_MEM_PROT_RO    (1ULL << 2)   /* PROTECT only */
#define HC_MEM_PAGE       0x1000ULL
/* Service VM only, HSM-005. INJECT_IRQ: a1 = target vmid, a2 = SPI INTID
 * (32..1019). The vIRQ is delivered to the target's vCPU0 through the same
 * vGIC path as the vuart's SPI. */
#define HC_MOD_IRQ       4
#define HC_VM_INJECT_IRQ HC_ID(HC_MOD_IRQ, 0)
/* XL-004, Service VM only: a1 = INTID; x1 = owner word (bits[1:0] owner,
 * bits[15:8] vmid). Unassigned is a valid answer, out of range is EINVAL. */
#define HC_INTID_QUERY   HC_ID(HC_MOD_IRQ, 1)
#define HC_INTID_OWNER_UNASSIGNED 0ULL
#define HC_INTID_OWNER_HYP        1ULL
#define HC_INTID_OWNER_SERVICE    2ULL
#define HC_INTID_OWNER_USER_VM    3ULL

/* QUERY execution confirmation is not a resource-reclamation guarantee. */
#define HC_VM_QUERY_PAUSED        (1ULL << 32)
#define HC_VM_QUERY_EXEC_QUIESCED (1ULL << 33)

/* Width of the vmid field in the answers (bits[15:0]). */
#define HC_VMID_BITS 16

/*
 * Dispatch `func_id` for `caller`. The arch passes current_vcpu()->owner and
 * nothing from the guest's argument registers identifies the caller; `caller`
 * is therefore a precondition, not a parameter to validate (only an arch entry
 * calls this, and it always has a current vCPU).
 * Returns HC_OK or a negative errno; a word the caller should see in x1 comes
 * back through *ret (left untouched on failure).
 */
s64 hypercall_dispatch(struct vm *caller, u32 func_id, const u64 a[5],
                       u64 *ret);

#endif /* HV_INCLUDE_HYPERCALL_H */
