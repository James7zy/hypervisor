/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef X86_IO_FWD_H
#define X86_IO_FWD_H

/*
 * DM-012/AMD, DM-006/AMD: a DM-launched VM's accesses that no hypervisor
 * device claims go to its device model as io_reqs -- ports (ABI 1.3) and
 * MMIO. Vendor-neutral (ADR-0032): the backend decodes its exit (SVM
 * EXITINFO, VMX exit qualification) into a struct mmio_access and calls a
 * forward; on success the vCPU is blocked on the request. At HC_IO_REQ_DONE
 * its vcpu_arch_io_complete asks x86_pio_take whether the wait was a port
 * (then merges an IN into its RAX with x86_pio_in_rax) or MMIO (then
 * finishes the decoded instruction itself).
 */
#include <types.h>
#include <mmio.h>
#include <vm.h>

/* Does v's VM have a device model (VM_LOAD_POST_LAUNCHED, not real-time)? */
bool x86_io_forwards(const struct vcpu *v);
/* Publish acc for v's device model and block v on it: true. false: no
 * device model, a port it does not take (only CF8-CFF), no io_req page, a
 * busy slot or a lost state race -- nothing changed. */
bool x86_pio_forward(struct vcpu *v, const struct mmio_access *acc);
/* The same for an MMIO access (any GPA: the device model's tables decide). */
bool x86_mmio_forward(struct vcpu *v, const struct mmio_access *acc);
/* The width of the port access v waits on, cleared; 0: an MMIO wait. */
u32 x86_pio_take(struct vcpu *v);
/* RAX after an IN of `size` bytes: 4 zero-extends, 1 and 2 merge. */
u64 x86_pio_in_rax(u64 rax, u32 size, u64 data);

#endif
