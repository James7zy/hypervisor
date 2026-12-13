/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef ARM64_OPTEE_MED_H
#define ARM64_OPTEE_MED_H

#include <types.h>

/* Re-issue x[0..7] to the firmware with w7[15:0] = client (the SMCCC
 * Client ID; 0 is the hypervisor); the answer comes back in x[0..3]. */
typedef void (*optee_fwd_fn)(u64 *x, u16 client);

#define OPTEE_RETURN_OK           0x0U
#define OPTEE_RETURN_ENOTAVAIL    0x7U

/* The EL2 conduit (vmexit.c). */
void smc_forward(u64 *x, u16 client);

struct vm;
/* m's Trusted OS calls go to the firmware: the Service VM, or a VM whose
 * configuration makes it a client (vm.c). */
bool vm_tee_client(const struct vm *m);

/* Per VM: CALL_WITH_ARGs in flight at once, and RPC argument pages (one
 * per thread): OP-TEE's QEMU build runs 2 threads per guest partition. */
#define OPTEE_CALLS               2U
/* Page-list pages a NONCONTIG buffer may chain, 511 pages each: 4 make
 * 2044 pages, about 8 MB, for a registered buffer or a TA's SHM_ALLOC. */
#define OPTEE_LIST_PAGES          4U

/* What the mediator needs from the hypervisor: the conduit, the VM's RAM
 * -- each refuses (non-zero) anything but the VM's read-write RAM -- and
 * pages for its shadows. */
struct optee_port {
    optee_fwd_fn fwd;
    /* PA of the page at page-aligned `ipa` */
    int (*ram_pa)(u32 vm_id, u64 ipa, u64 *pa);
    /* copy len bytes, within one page, from (to_vm false) or to ipa */
    int (*copy)(u32 vm_id, u64 ipa, void *buf, u32 len, bool to_vm);
    /* a zeroed page whose address is its PA, kept for good; NULL if none */
    u64 *(*page)(void);
};

/* A Trusted OS call that smc_route() would forward (x = the guest's x0-x7).
 * Returns true with the guest's answer in x[0..3] -- forwarded through
 * port->fwd or answered here; false if the call is refused and must not
 * reach EL3. Asm-free (host-tested). */
bool optee_mediate(u64 *x, u32 vm_id, const struct optee_port *port);

/* Tell the Trusted OS that vm_id is a new client (OP-TEE VM_CREATED, issued
 * as the hypervisor). Returns its x0: OK when registered; an OP-TEE built
 * without virtualization, or no Trusted OS, answers it as unknown. */
u32 optee_vm_created(u32 vm_id, optee_fwd_fn fwd);

/* vm_id is going: tell the Trusted OS (OP-TEE VM_DESTROYED, as the
 * hypervisor) and drop its calls and RPC pages. Nothing for a VM that is
 * not a client. */
void optee_vm_destroyed(u32 vm_id, optee_fwd_fn fwd);

#endif
