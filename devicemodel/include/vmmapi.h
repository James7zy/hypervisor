/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef DM_VMMAPI_H
#define DM_VMMAPI_H

/*
 * vmmapi: the device model's only door to the HSM (ACRN's vmmapi, reduced
 * to what a DM attached to a static VM needs). Every ioctl goes through
 * here; callers see 0 or -errno.
 */
#include <stddef.h>
#include <stdint.h>
#include <sys/ioctl.h>
#include "hsm_uapi.h"

struct vmctx {
    int fd;              /* /dev/acrn_hsm */
    unsigned int vmid;   /* the VM whose io_reqs this DM serves */
    void *ram;           /* that VM's RAM mapped here (vm_setup_memory) */
    uint64_t ram_gpa;    /* its guest-physical base */
    size_t ram_size;
};

/* Open the HSM and check the ABI major (ADR-0035); *ver gets major.minor. */
int vm_open(struct vmctx *ctx, unsigned int vmid, unsigned int *ver);
void vm_close(struct vmctx *ctx);

/* Start serving ctx->vmid's io_reqs in userspace (HSM DM mode). */
int vm_attach_ioreq_client(struct vmctx *ctx);
/* Block until a request is ready; -EINTR on a signal, -ENODEV once stopped. */
int vm_wait_ioreq(struct vmctx *ctx, struct hv_hsm_io_req *req);
/* Hand a request back: its value is the read result for a read. */
int vm_notify_request_done(struct vmctx *ctx, const struct hv_hsm_io_req *req);
/* Stop serving; waits briefly for the last completion to reach the VM.
 * -EBUSY: a request is still owed and must be served first. *handled gets
 * the number of requests the HSM saw through. */
int vm_destroy_ioreq_client(struct vmctx *ctx, unsigned long long *handled);

/* Map the VM's RAM into this process (ACRN's name). -ENODEV when the
 * hypervisor gives this Service VM no window onto it (ADR-0036). */
int vm_setup_memory(struct vmctx *ctx);

/* Drive the VM's interrupt line `gsi` (ACRN's name): op is
 * HV_HSM_IRQLINE_LOW / HIGH / PULSE. */
int vm_set_gsi_irq(struct vmctx *ctx, uint32_t gsi, uint32_t op);

/* Host address of guest-physical [gpa, gpa + len) of ctx's VM, or NULL
 * when that range is not mapped into this process (ACRN's name). */
void *paddr_guest2host(struct vmctx *ctx, uint64_t gpa, size_t len);

#endif /* DM_VMMAPI_H */
