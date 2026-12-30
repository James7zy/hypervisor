/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_INCLUDE_HYPERCALL_H
#define HV_INCLUDE_HYPERCALL_H

/*
 * the guest <-> hypervisor call ABI, generic side. The call table
 * lives outside arch/ so it is host-testable and a second architecture only
 * swaps the trap entry around the same dispatch.
 *
 * ADR-0034: the generic layer knows only the call number,
 * (module << 8) | index; how a guest encodes it in its trap instruction is
 * the arch's (<arch/hypercall.h>). Numbers are append-only: one that has
 * shipped keeps its value and its meaning, a retired one is never reused.
 */

#include <types.h>

struct vm;

/* Return convention: the status is HC_OK or a negative errno; a call that
 * answers a value returns it as a second word. */
#define HC_OK        0
#define HC_EINVAL   -1
#define HC_EPERM    -2
#define HC_ENOSYS   -3
#define HC_ENODEV   -4
#define HC_EBUSY    -5   /* repeated state, CAS contention or epoch exhaustion */
#define HC_ENOSPC   -6   /* ABI 1.14: the TEE has no room for another client */

#define HC_NR(module, index) (((u32)(module) << 8) | (u32)(index))

#define HC_MOD_GENERIC 0
#define HC_MOD_VM      1
#define HC_MOD_IO      2

#define HC_VERSION      HC_NR(HC_MOD_GENERIC, 0)
/* Test-only, not in the dispatch table: it never returns (the arch's trap
 * handler keeps it and unwinds to the run loop). Not part of ABI v1. */
#define HC_GUEST_DONE   HC_NR(HC_MOD_GENERIC, 1)
#define HC_VM_QUERY     HC_NR(HC_MOD_VM, 0)
#define HC_VM_PAUSE     HC_NR(HC_MOD_VM, 1)
#define HC_VM_RESUME    HC_NR(HC_MOD_VM, 2)
/* ABI 1.2, Service VM only, a1 = target vmid (never the caller), ADR-0037.
 * CREATE builds an EMPTY slot from its static configuration; START runs a
 * CREATED VM; RESET returns a paused, quiesced VM to CREATED; DESTROY empties
 * it (paused and quiesced if STARTED). EINVAL: not legal from the current
 * state; EBUSY: not paused/quiesced, or no resources; ENOSYS: the arch
 * cannot destroy yet. The device model drains the VM's io requests and
 * lowers its lines before RESET/DESTROY (ADR-0037). */
#define HC_VM_CREATE    HC_NR(HC_MOD_VM, 3)
#define HC_VM_START     HC_NR(HC_MOD_VM, 4)
#define HC_VM_RESET     HC_NR(HC_MOD_VM, 5)
#define HC_VM_DESTROY   HC_NR(HC_MOD_VM, 6)
/* ABI 1.8, Service VM only: a1 = target vmid, a2 = the pCPU
 * (logical number) of vCPU i in bits [8i+7:8i], a3 = how many vCPUs a2
 * describes, 1..VCPUS_PER_VM, which the VM then has (its board count until
 * then), a4 = flags (HC_AFFINITY_RT; ABI 1.12 HC_AFFINITY_PMU, the PMU
 * passed through, with HC_AFFINITY_RT only; ABI 1.13 HC_AFFINITY_TEE, an
 * OP-TEE client, cleared: no longer one; others MBZ);
 * a2's bytes past a3 MBZ. The target must be a CREATED post-launched VM;
 * the next create puts back its board affinity and count. EPERM: a static VM;
 * EINVAL: not CREATED, malformed, a pCPU out of range, or real-time with
 * two vCPUs on one pCPU, or the PMU without real-time or on a CPU without
 * one, or the TEE where there is none; EBUSY: a pCPU of the Service VM or
 * of a real-time VM, or, real-time, one any other VM holds (a static VM
 * always, a post-launched one from this call or VM_START to VM_DESTROY);
 * ENOSPC (1.14; EBUSY before): the TEE has no room. VM_START of a VM this
 * was not called for answers EBUSY too, for its board's pCPUs. */
#define HC_VM_SET_AFFINITY HC_NR(HC_MOD_VM, 7)
#define HC_AFFINITY_RT     1ULL
#define HC_AFFINITY_PMU    2ULL
#define HC_AFFINITY_TEE    4ULL
/* ABI 1.9 (ADR-0038 amendment), Service VM only: a1 = target vmid, a2 =
 * base, a3 = size of the PCI MMIO window MAP may target besides the
 * target's RAM window (size 0: none). Page-aligned, not wrapping; the
 * target must be a CREATED post-launched VM, and its next create drops
 * the window. EPERM: a static VM; EINVAL: not CREATED, or malformed. */
#define HC_VM_SET_MMIO_WINDOW HC_NR(HC_MOD_VM, 8)
/* Service VM only: a1 = target vmid; returns the guest-physical address of
 * the target's io_req page in the caller's address space. */
#define HC_IO_REQ_PAGE  HC_NR(HC_MOD_IO, 0)
/* Service VM only: a1 = target vmid, a2 = target vCPU index. The slot must
 * be COMPLETE and the vCPU BLOCKED_IO; consumes the result and wakes it.
 * HC_EBUSY means "not yet" and may be retried. HC_ENODEV
 * also answers a completion nobody waits for any more -- its vCPU was
 * reset or rebooted under it -- after freeing the slot: drop it. */
#define HC_IO_REQ_DONE  HC_NR(HC_MOD_IO, 1)
/* Service VM only. MEM_REGION: a1 = target vmid, a2 = op[1:0] |
 * R/W/X | memtype (ADR-0034; MAP and PROTECT need R, UNMAP takes no
 * attribute bits), a3 = ipa, a4 = source GPA in the caller's space (MAP),
 * a5 = len. The target
 * must be paused and not the caller; the op is atomic and 4 KB granular, and
 * MAP translates every source page with the caller's second-stage mapping.
 * EBUSY also: any op on the RAM window of a started OP-TEE client
 * (vm_tee_client), until it is reset, no longer a client, or destroyed;
 * MAP or PROTECT without W touching the RAM window of a VM that holds a
 * device that can DMA (its DMA may write all of that RAM), until it is
 * deassigned. OK also if the IOMMU could not follow a MAP or UNMAP: the
 * op is done, and all DMA of the target's devices is blocked from then on.
 * EINVAL also: on a post-launched VM, any op -- MAP, UNMAP or PROTECT --
 * not wholly inside its RAM window or its declared PCI MMIO window; on
 * any VM, any op touching a memory BAR of a function passed through to
 * it, MSI-X pages included (the hypervisor's mapping, undone only when
 * the function goes).
 * GPA2HPA: a1 = vmid, a2 = gpa; returns the host PA. */
#define HC_MOD_MEM      3
#define HC_VM_MEM_REGION HC_NR(HC_MOD_MEM, 0)
#define HC_VM_GPA2HPA    HC_NR(HC_MOD_MEM, 1)
#define HC_MEM_OP_MAP     0ULL
#define HC_MEM_OP_UNMAP   1ULL
#define HC_MEM_OP_PROTECT 2ULL
#define HC_MEM_R          (1ULL << 2)
#define HC_MEM_W          (1ULL << 3)
#define HC_MEM_X          (1ULL << 4)
#define HC_MEM_TYPE(t)    ((u64)(t) << 5)
#define HC_MEM_TYPE_WB     0ULL
#define HC_MEM_TYPE_DEVICE 1ULL
#define HC_MEM_TYPE_WC     2ULL
#define HC_MEM_PAGE       0x1000ULL
/* ABI 1.5, Service VM only, debug builds only -- a release build answers
 * HC_ENOSYS (ACRN HC_SETUP_SBUF): a1 = pCPU, a2 = buffer id (<sbuf.h>:
 * 0 trace, 1 log), a3 = GPA of a page-aligned shared_buf the caller has
 * initialised in its own RAM (at most 128 KB with the header), or 0 to
 * drop the registration. Returns the word of the registration it replaced
 * (0 if none): entries the hypervisor could not put [31:0], and
 * HC_SBUF_STOPPED if it stopped on a corrupt head or tail. ABI 1.15:
 * HC_SBUF_REGISTERED, set for any earlier registration, so a word of 0
 * means there was none (before, one that dropped nothing gave 0 too).
 * Drop the registration before freeing the buffer. */
#define HC_SETUP_SBUF     HC_NR(HC_MOD_MEM, 2)
#define HC_SBUF_STOPPED   (1ULL << 32)
#define HC_SBUF_REGISTERED (1ULL << 33)
#define HC_MOD_IRQ       4
/* HC_NR(HC_MOD_IRQ, 0), the 0.4 pulse-only INJECT_IRQ, is retired (ADR-0034):
 * it answers HC_ENOSYS and the number is never reused. */
/* Service VM only: a1 = physical interrupt number; returns the owner word
 * (bits[1:0] owner, bits[15:8] vmid). Unassigned is a valid answer, out of
 * range is EINVAL. */
#define HC_IRQ_OWNER_QUERY HC_NR(HC_MOD_IRQ, 1)
#define HC_IRQ_OWNER_UNASSIGNED 0ULL
#define HC_IRQ_OWNER_HYP        1ULL
#define HC_IRQ_OWNER_SERVICE    2ULL
#define HC_IRQ_OWNER_USER_VM    3ULL
/* Service VM only: a1 = target vmid, a2 = virq (the target's line
 * number; which controller input it is, is the arch's), a3 = op. LOW/HIGH
 * drive a level line, PULSE delivers one edge; an unclaimed line is claimed
 * by this first use (ACRN set_irqline). */
#define HC_VM_IRQLINE    HC_NR(HC_MOD_IRQ, 2)
#define HC_IRQLINE_LOW   0ULL
#define HC_IRQLINE_HIGH  1ULL
#define HC_IRQLINE_PULSE 2ULL
/* ABI 1.10, Service VM only (ACRN inject_msi): a1 = target vmid
 * (never the caller), a2 = the MSI's address, a3 = its data, a4 = the
 * sending device -- arm64 the ITS DeviceID, the PCI BDF (bus << 8 | dev <<
 * 3 | fn). arm64: a2 must be the target's GITS_TRANSLATER and a3 the
 * EventID; ENODEV: no vCPU on, or the guest's ITS tables do not translate
 * it (dropped, counted); EINVAL: anything else malformed. x86: HC_ENOSYS. */
#define HC_VM_INJECT_MSI HC_NR(HC_MOD_IRQ, 3)
/* Service VM only (ACRN set/reset_ptdev_intr_info). ASSIGN: a1 =
 * target vmid, a2 = physical interrupt number, a3 = the target's virq, a4 =
 * flags (bit0 = level, bit1 = PCI; others MBZ). RELEASE: a1 = vmid, a2 =
 * physical number. Which physical numbers can pass through is the arch's
 * call. With PCI (level too), a2 is a PCI function the target holds (its
 * HC_DEV_ASSIGN id) and a3 is 0: the hypervisor picks both lines -- the
 * function's INTx as the board wires it, and the line the target sees it
 * on; ENODEV: the function has no INTx. Where the arch does not, EINVAL.
 * EBUSY: another VM released the line and has not yet let go of it in
 * hardware (arm64: a vCPU of it running still lists it HW=1); retry. Never
 * for a line from a destroyed VM, or one given back to the VM it came
 * from. The PCI form returns EINVAL in that case. */
#define HC_PTDEV_ASSIGN  HC_NR(HC_MOD_IRQ, 4)
#define HC_PTDEV_RELEASE HC_NR(HC_MOD_IRQ, 5)
#define HC_PTDEV_LEVEL   1ULL
#define HC_PTDEV_PCI     2ULL
/* ABI 1.4, Service VM only (ACRN's intr_monitor DELAY_INT): a1 = target
 * vmid (never the caller), a2 = minimum interval between the target's
 * interrupt deliveries in microseconds, at most HC_IRQ_THROTTLE_MAX_US; 0 =
 * off. Throttles the device model's and passthrough lines; held interrupts
 * are coalesced (an edge once, a level line if still high) and delivered
 * when the interval ends. Cleared when the target is reset or destroyed. */
#define HC_VM_IRQ_THROTTLE HC_NR(HC_MOD_IRQ, 6)
#define HC_IRQ_THROTTLE_MAX_US 1000000ULL
/* ABI 1.7, Service VM only (ACRN assign/deassign_pcidev and
 * _mmiodev): a1 = target vmid (never the caller), a2 = the device -- arm64
 * the physical MMIO base of a platform device the board lists, x86 the PCI
 * BDF (segment 0). The target must be CREATED: a device arrives before the
 * guest boots, never under a running one. ASSIGN maps its registers into
 * the target (GPA = HPA) and, if it can DMA, puts it in the target's IOMMU
 * domain; DEASSIGN undoes that. Interrupts stay HC_PTDEV_*'s. DESTROY
 * takes every device back, RESET keeps them and quiesces each where the
 * arch can (x86: decoding and bus mastering off). ENODEV: no such VM or
 * device (DEASSIGN: the target does not hold it); EPERM: the hypervisor's
 * own (console UART, interrupt controller, IOMMU, host and ISA bridges);
 * EBUSY: a VM holds it (by configuration or assignment), or no room, or it
 * can DMA and the target was given read-only RAM since its create;
 * EINVAL: the target is the caller or not CREATED, or cannot take it (x86:
 * a DM-launched VM, no IOMMU, or a BAR that does not fit). */
#define HC_MOD_DEV       5
#define HC_DEV_ASSIGN    HC_NR(HC_MOD_DEV, 0)
#define HC_DEV_DEASSIGN  HC_NR(HC_MOD_DEV, 1)

/* QUERY execution confirmation is not a resource-reclamation guarantee. */
#define HC_VM_QUERY_PAUSED        (1ULL << 32)
#define HC_VM_QUERY_EXEC_QUIESCED (1ULL << 33)
/* ABI 1.2: lifecycle state [35:34] (0 empty, 1 created, 2 started), the last
 * guest-caused lifeline event [39:36] and its sequence number [47:40]. */
#define HC_VM_QUERY_LC(x)        (((x) >> 34) & 0x3ULL)
#define HC_VM_QUERY_EVENT(x)     (((x) >> 36) & 0xFULL)
#define HC_VM_QUERY_EVENT_SEQ(x) (((x) >> 40) & 0xFFULL)
/* ABI 1.8: the VM is real-time (HC_VM_SET_AFFINITY). */
#define HC_VM_QUERY_RT           (1ULL << 48)

/* Width of the vmid field in the answers (bits[15:0]). */
#define HC_VMID_BITS 16

/*
 * Dispatch call number `nr` for `caller`. The arch passes current_vcpu()->owner and
 * nothing from the guest's argument registers identifies the caller; `caller`
 * is therefore a precondition, not a parameter to validate (only an arch entry
 * calls this, and it always has a current vCPU).
 * Returns HC_OK or a negative errno; the value word the caller sees comes
 * back through *ret (left untouched on failure).
 */
s64 hypercall_dispatch(struct vm *caller, u32 nr, const u64 a[5], u64 *ret);

#endif /* HV_INCLUDE_HYPERCALL_H */
