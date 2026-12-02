/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef X86_PIO_FWD_H
#define X86_PIO_FWD_H

/*
 * DM-012/AMD: a DM-launched VM's unclaimed port access goes to its device
 * model as a port I/O io_req (ABI 1.3). Vendor-neutral (ADR-0032): the
 * backend decodes its exit (SVM EXITINFO1, VMX exit qualification) into a
 * struct mmio_access, calls x86_pio_forward, and on success moves RIP past
 * the instruction; at HC_IO_REQ_DONE its vcpu_arch_io_complete takes the
 * width back with x86_pio_take and merges an IN into its RAX (the VMCB's,
 * or VMX's saved GPRs) with x86_pio_in_rax.
 */
#include <types.h>
#include <mmio.h>
#include <vm.h>

/* Publish acc for v's device model and block v on it: true. false: not a
 * DM-launched VM, a port the DM does not take (only CF8-CFF), no io_req
 * page, a busy slot or a lost state race -- nothing changed, the caller
 * treats the port as empty. */
bool x86_pio_forward(struct vcpu *v, const struct mmio_access *acc);
/* The width of the port access v waits on, cleared; 0: none (an MMIO wait). */
u32 x86_pio_take(struct vcpu *v);
/* RAX after an IN of `size` bytes: 4 zero-extends, 1 and 2 merge. */
u64 x86_pio_in_rax(u64 rax, u32 size, u64 data);

#endif
