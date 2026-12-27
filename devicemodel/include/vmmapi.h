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
#include "irq.h"

/* --pt devices one VM takes: the hypervisor's limit (x86 X86_PT_MAX,
 * arm64 PT_MAX) */
#define DM_PT_MAX 2U

struct vmctx {
    int fd;              /* /dev/acrn_hsm */
    unsigned int vmid;   /* the VM whose io_reqs this DM serves */
    void *ram;           /* that VM's RAM mapped here (vm_setup_memory) */
    uint64_t ram_gpa;    /* its guest-physical base */
    size_t ram_size;
    /* ADR-0038: the DM launched this VM and supplies its RAM -- set before
     * vm_setup_memory, with ram_gpa / ram_size the RAM to give it. */
    int launched;
    struct dm_irq_table irqs;   /* lines the DM's devices hold */
    unsigned int abi_minor;     /* the HSM's (vm_open): below 3, 32-byte io_reqs */
    /* the devices launch_create assigns (launch_pt_add), the first
     * first; 0 none */
    uint64_t pt_dev[DM_PT_MAX];
    /* --cpu_affinity / --rtvm for a VM this DM launches (NULL:
     * where the hypervisor's configuration puts it). A real-time
     * VM has no device of ours, not even the RTC or the PCI bus. */
    const char *cpu_affinity;
    int rtvm;
    int pmu;                    /* --pmu: the PMU passed through (real-time) */
    int tee;                    /* --tee: an OP-TEE client (HV_HSM_AFFINITY_TEE) */
    /* how many vCPUs --cpu_affinity gave the VM (vm_set_affinity);
     * 0: the configuration's (GUEST_NR_VCPUS). The guest's tree
     * describes that many. */
    unsigned int nr_vcpus;
    /* the eventfd of our power-event registration (launch_create); 0
     * none: descriptor 0 is stdin's or the HSM's */
    int evfd;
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

/* Map the VM's RAM into this process (ACRN's name). A static VM's RAM
 * through the peer window (-ENODEV when there is none, ADR-0036); a VM
 * this DM launched gets fresh memory here, pinned and registered by the HSM
 * at ram_gpa (ADR-0038). */
int vm_setup_memory(struct vmctx *ctx);
/* Drop this process's view of the RAM; a launched VM keeps it until
 * vm_destroy. */
void vm_unsetup_memory(struct vmctx *ctx);
/* ACRN's names (ADR-0038; the unmap and several regions ABI 1.9): map this
 * process's [vma, vma + len) at the VM's gpa -- pinned until the unmap or
 * vm_destroy -- or unmap exactly such a region. The VM is CREATED, or
 * paused and quiesced (-EBUSY otherwise). */
int vm_map_memseg_vma(struct vmctx *ctx, size_t len, uint64_t gpa, void *vma);
int vm_unmap_memseg(struct vmctx *ctx, uint64_t gpa, size_t len);
/* ABI 1.9 (ADR-0038 amendment): the PCI MMIO window the CREATED VM's
 * memory BARs may be mapped in, besides its RAM. */
int vm_set_mmio_window(struct vmctx *ctx, uint64_t base, uint64_t size);

/* The VM lifecycle (ACRN's names, ADR-0037): one HSM ioctl each. The
 * policy -- when to call them -- is the launcher's. */
int vm_create(struct vmctx *ctx);
int vm_run(struct vmctx *ctx);
int vm_pause(struct vmctx *ctx);
int vm_resume(struct vmctx *ctx);
/* Pause and wait (2 s at most) for the quiesce confirmation: 0, the
 * pause's error, or -ETIMEDOUT (the pause stays requested). */
int vm_pause_quiesced(struct vmctx *ctx);
/* The wait alone, for a VM paused already: 0 or -ETIMEDOUT. */
int vm_wait_quiesced(struct vmctx *ctx);
/* ADR-0040: back to CREATED with memory kept (paused and quiesced
 * first); and an eventfd the HSM signals on the VM's lifeline events
 * (fd -1: drop it). */
int vm_reset(struct vmctx *ctx);
int vm_setup_event_fd(struct vmctx *ctx, int fd);
int vm_destroy(struct vmctx *ctx);
/* ABI 1.7, ACRN assign_pcidev / assign_mmiodev: give ctx's VM
 * device `dev` (arm64 its MMIO base, x86 its BDF), or take it back; the VM
 * must be created and not started. */
int vm_assign_device(struct vmctx *ctx, uint64_t dev);
int vm_deassign_device(struct vmctx *ctx, uint64_t dev);
/* ACRN vm_set_ptdev_intx_info: physical interrupt `phys` drives
 * ctx's VM line `virq`; flags HV_HSM_PTDEV_LEVEL. VM_DESTROY unbinds it. */
int vm_set_ptdev_intr(struct vmctx *ctx, uint32_t phys, uint32_t virq, uint32_t flags);
/* ABI 1.8; ACRN's --cpu_affinity, --rtvm: run the CREATED VM's
 * vCPU i on the i-th logical pCPU of `cpus` ("3,2": vCPU0 on pCPU3, vCPU1
 * on pCPU2), flags HV_HSM_AFFINITY_* (real-time, the PMU). -EINVAL for a
 * malformed list, -ENOSYS for an HSM before 1.8; the hypervisor checks the
 * rest. */
int vm_set_affinity(struct vmctx *ctx, const char *cpus, unsigned int flags);
/* The HC_VM_QUERY word of ctx's VM. */
int vm_query(struct vmctx *ctx, unsigned long long *state);

/* Drive the VM's interrupt line `gsi` (ACRN's name): op is
 * HV_HSM_IRQLINE_LOW / HIGH / PULSE. */
int vm_set_gsi_irq(struct vmctx *ctx, uint32_t gsi, uint32_t op);
/* ABI 1.10, ACRN's name: an MSI -- `data` written to `addr` --
 * from the VM's device `devid` (arm64: the ITS DeviceID, the PCI BDF). 0,
 * -ENODEV when the guest's tables do not translate it (dropped), or the
 * HSM's error. */
int vm_inject_msi(struct vmctx *ctx, uint64_t addr, uint32_t data, uint32_t devid);

/* ABI 1.6, ACRN's names: register or (DEASSIGN flag) drop an
 * ioeventfd / irqfd for ctx's VM; args->vmid is filled in. */
int vm_ioeventfd(struct vmctx *ctx, struct hv_hsm_ioeventfd *args);
int vm_irqfd(struct vmctx *ctx, struct hv_hsm_irqfd *args);

/* Host address of guest-physical [gpa, gpa + len) of ctx's VM, or NULL
 * when that range is not mapped into this process (ACRN's name). */
void *paddr_guest2host(struct vmctx *ctx, uint64_t gpa, size_t len);

#endif /* DM_VMMAPI_H */
