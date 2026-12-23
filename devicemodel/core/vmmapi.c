/* SPDX-License-Identifier: BSD-3-Clause */
/* vmmapi over the HSM ioctls (see vmmapi.h). */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include "vmmapi.h"

#define HUGE_2M 0x200000U   /* a MAP_HUGETLB page (arm64 and x86 default) */

#define HSM_DEV       "/dev/acrn_hsm"
#define DM_ABI_MAJOR  1U

static int hsm_ioctl(struct vmctx *ctx, unsigned long cmd, void *arg)
{
    return ioctl(ctx->fd, cmd, arg) < 0 ? -errno : 0;
}

int vm_open(struct vmctx *ctx, unsigned int vmid, unsigned int *ver)
{
    int rc;

    ctx->vmid = vmid;
    ctx->fd = open(HSM_DEV, O_RDWR | O_CLOEXEC);
    if (ctx->fd < 0)
        return -errno;
    rc = hsm_ioctl(ctx, HV_HSM_IOCTL_VERSION, ver);
    if (rc == 0 && (*ver >> 16) != DM_ABI_MAJOR)
        rc = -EPROTONOSUPPORT;
    ctx->abi_minor = *ver & 0xFFFFU;
    if (rc != 0)
        vm_close(ctx);
    return rc;
}

void vm_close(struct vmctx *ctx)
{
    vm_unsetup_memory(ctx);
    if (ctx->fd >= 0)
        close(ctx->fd);
    ctx->fd = -1;
}

/* Guest RAM at p, of size bytes, left out of the processes the DM forks
 * (usb_pt.c's keeper, possibly after launch): pinned private memory a
 * fork would copy, and the HSM's mapping it would hold. Failing, one
 * line: the DM runs on, a later fork copies it. */
static void vm_ram_dontfork(struct vmctx *ctx, void *p, size_t size)
{
    if (madvise(p, size, MADV_DONTFORK) != 0)
        fprintf(stderr, "dm: vm%u: guest RAM MADV_DONTFORK: %s\n", ctx->vmid, strerror(errno));
}

int vm_setup_memory(struct vmctx *ctx)
{
    struct hv_hsm_vm_ram r = { .vmid = ctx->vmid };
    void *p;
    int rc;

    if (ctx->launched) {
        /* ADR-0038: private anonymous memory, faulted in up front; the HSM
         * pins it for as long as the VM exists. 2 MB pages when the Service
         * VM has enough reserved (vm.nr_hugepages): each is one physically
         * contiguous run, which the hypervisor maps as a block. Otherwise
         * 4 KB pages, as before. */
        int flags = MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE;

        p = MAP_FAILED;
        if (ctx->ram_size % HUGE_2M == 0U)
            p = mmap(NULL, ctx->ram_size, PROT_READ | PROT_WRITE, flags | MAP_HUGETLB, -1, 0);
        if (p != MAP_FAILED)
            printf("dm: vm%u: RAM in 2 MB pages\n", ctx->vmid);
        else
            p = mmap(NULL, ctx->ram_size, PROT_READ | PROT_WRITE, flags, -1, 0);
        if (p == MAP_FAILED)
            return -errno;
        vm_ram_dontfork(ctx, p, ctx->ram_size);
        rc = vm_map_memseg_vma(ctx, ctx->ram_size, ctx->ram_gpa, p);
        if (rc != 0) {
            munmap(p, ctx->ram_size);
            return rc;
        }
        ctx->ram = p;
        return 0;
    }

    rc = hsm_ioctl(ctx, HV_HSM_IOCTL_VM_RAM, &r);

    if (rc != 0)
        return rc;
    if (r.size == 0 || r.size > SIZE_MAX)
        return -EINVAL;
    p = mmap(NULL, (size_t)r.size, PROT_READ | PROT_WRITE, MAP_SHARED, ctx->fd, 0);
    if (p == MAP_FAILED)
        return -errno;
    vm_ram_dontfork(ctx, p, (size_t)r.size);
    ctx->ram = p;
    ctx->ram_gpa = r.gpa;
    ctx->ram_size = (size_t)r.size;
    return 0;
}

void vm_unsetup_memory(struct vmctx *ctx)
{
    if (ctx->ram != NULL)
        munmap(ctx->ram, ctx->ram_size);
    ctx->ram = NULL;
}

int vm_map_memseg_vma(struct vmctx *ctx, size_t len, uint64_t gpa, void *vma)
{
    struct hv_hsm_memseg m = { .vmid = ctx->vmid, .user_vm_pa = gpa,
                               .vma_base = (uintptr_t)vma, .len = len };

    return hsm_ioctl(ctx, HV_HSM_IOCTL_SET_MEMSEG, &m);
}

int vm_unmap_memseg(struct vmctx *ctx, uint64_t gpa, size_t len)
{
    struct hv_hsm_memseg m = { .vmid = ctx->vmid, .user_vm_pa = gpa, .len = len };

    return hsm_ioctl(ctx, HV_HSM_IOCTL_UNSET_MEMSEG, &m);
}

int vm_set_mmio_window(struct vmctx *ctx, uint64_t base, uint64_t size)
{
    struct hv_hsm_mmio_window w = { .vmid = ctx->vmid, .base = base, .size = size };

    return hsm_ioctl(ctx, HV_HSM_IOCTL_VM_SET_MMIO_WINDOW, &w);
}

int vm_create(struct vmctx *ctx)
{
    return hsm_ioctl(ctx, HV_HSM_IOCTL_VM_CREATE, &ctx->vmid);
}

int vm_run(struct vmctx *ctx)
{
    return hsm_ioctl(ctx, HV_HSM_IOCTL_VM_START, &ctx->vmid);
}

int vm_pause(struct vmctx *ctx)
{
    return hsm_ioctl(ctx, HV_HSM_IOCTL_VM_PAUSE, &ctx->vmid);
}

int vm_resume(struct vmctx *ctx)
{
    return hsm_ioctl(ctx, HV_HSM_IOCTL_VM_RESUME, &ctx->vmid);
}

int vm_wait_quiesced(struct vmctx *ctx)
{
    struct timespec ms = { 0, 1000000 };
    unsigned long long s = 0;

    for (int i = 0; i < 2000; i++) {
        if (vm_query(ctx, &s) == 0 && (s & HV_HSM_VM_QUERY_QUIESCED))
            return 0;
        nanosleep(&ms, NULL);
    }
    return -ETIMEDOUT;
}

int vm_pause_quiesced(struct vmctx *ctx)
{
    int rc = vm_pause(ctx);

    return rc != 0 ? rc : vm_wait_quiesced(ctx);
}

int vm_reset(struct vmctx *ctx)
{
    return hsm_ioctl(ctx, HV_HSM_IOCTL_VM_RESET, &ctx->vmid);
}

int vm_setup_event_fd(struct vmctx *ctx, int fd)
{
    struct hv_hsm_vm_event_fd e = { .vmid = ctx->vmid, .fd = fd };

    return hsm_ioctl(ctx, HV_HSM_IOCTL_SETUP_VM_EVENT_FD, &e);
}

int vm_destroy(struct vmctx *ctx)
{
    return hsm_ioctl(ctx, HV_HSM_IOCTL_VM_DESTROY, &ctx->vmid);
}

int vm_set_affinity(struct vmctx *ctx, const char *cpus, unsigned int flags)
{
    struct hv_hsm_vm_affinity a = { .vmid = ctx->vmid, .flags = flags };
    const char *p = cpus;

    if (ctx->abi_minor < 8U)
        return -ENOSYS;
    do {
        char *end;
        unsigned long c;

        if (*p < '0' || *p > '9' || a.nr_vcpus == 8)
            return -EINVAL;
        errno = 0;
        c = strtoul(p, &end, 10);
        if (errno != 0 || c > 0xFF || (*end != ',' && *end != '\0'))
            return -EINVAL;
        a.pcpus |= (unsigned long long)c << (8 * a.nr_vcpus++);
        p = end;
    } while (*p++ == ',');
    int rc = hsm_ioctl(ctx, HV_HSM_IOCTL_VM_SET_AFFINITY, &a);

    if (rc == 0)
        ctx->nr_vcpus = a.nr_vcpus;
    return rc;
}

int vm_query(struct vmctx *ctx, unsigned long long *state)
{
    struct hv_hsm_vm_query q = { .vmid = ctx->vmid };
    int rc = hsm_ioctl(ctx, HV_HSM_IOCTL_VM_QUERY, &q);

    *state = q.state;
    return rc;
}

int vm_assign_device(struct vmctx *ctx, uint64_t dev)
{
    struct hv_hsm_dev d = { .vmid = ctx->vmid, .dev = dev };

    return hsm_ioctl(ctx, HV_HSM_IOCTL_ASSIGN_DEVICE, &d);
}

int vm_deassign_device(struct vmctx *ctx, uint64_t dev)
{
    struct hv_hsm_dev d = { .vmid = ctx->vmid, .dev = dev };

    return hsm_ioctl(ctx, HV_HSM_IOCTL_DEASSIGN_DEVICE, &d);
}

int vm_set_ptdev_intr(struct vmctx *ctx, uint32_t phys, uint32_t virq, uint32_t flags)
{
    struct hv_hsm_ptdev_intr p = { .vmid = ctx->vmid, .phys = phys, .virq = virq, .flags = flags };

    return hsm_ioctl(ctx, HV_HSM_IOCTL_SET_PTDEV_INTR, &p);
}

int vm_set_gsi_irq(struct vmctx *ctx, uint32_t gsi, uint32_t op)
{
    struct hv_hsm_irqline l = { .vmid = ctx->vmid, .virq = gsi, .op = op };

    return hsm_ioctl(ctx, HV_HSM_IOCTL_SET_IRQLINE, &l);
}

int vm_inject_msi(struct vmctx *ctx, uint64_t addr, uint32_t data, uint32_t devid)
{
    struct hv_hsm_msi m = { .vmid = ctx->vmid, .devid = devid, .addr = addr, .data = data };

    if (ctx->abi_minor < 10U)
        return -ENOSYS;
    return hsm_ioctl(ctx, HV_HSM_IOCTL_INJECT_MSI, &m);
}

int vm_ioeventfd(struct vmctx *ctx, struct hv_hsm_ioeventfd *args)
{
    args->vmid = ctx->vmid;
    return hsm_ioctl(ctx, HV_HSM_IOCTL_IOEVENTFD, args);
}

int vm_irqfd(struct vmctx *ctx, struct hv_hsm_irqfd *args)
{
    args->vmid = ctx->vmid;
    return hsm_ioctl(ctx, HV_HSM_IOCTL_IRQFD, args);
}

void *paddr_guest2host(struct vmctx *ctx, uint64_t gpa, size_t len)
{
    uint64_t off;

    /* Guest-controlled (gpa, len): subtract, never add, so nothing wraps. */
    if (ctx->ram == NULL || gpa < ctx->ram_gpa)
        return NULL;
    off = gpa - ctx->ram_gpa;
    if (off >= ctx->ram_size || len > ctx->ram_size - off)
        return NULL;
    return (uint8_t *)ctx->ram + off;
}

int vm_attach_ioreq_client(struct vmctx *ctx)
{
    return hsm_ioctl(ctx, HV_HSM_IOCTL_IO_REQ_ATTACH, &ctx->vmid);
}

/* ADR-0035 rule 1: an HSM before 1.3 has only the 32-byte calls, and all
 * its requests are MMIO -- the type it cannot report is set here, as 0
 * would read as a port. */
int vm_wait_ioreq(struct vmctx *ctx, struct hv_hsm_io_req *req)
{
    if (ctx->abi_minor >= 3U)
        return hsm_ioctl(ctx, HV_HSM_IOCTL_IO_REQ_WAIT, req);
    req->type = HV_HSM_IO_TYPE_MMIO;
    req->reserved = 0;
    return hsm_ioctl(ctx, HV_HSM_IOCTL_IO_REQ_WAIT_V10, req);
}

int vm_notify_request_done(struct vmctx *ctx, const struct hv_hsm_io_req *req)
{
    return hsm_ioctl(ctx, ctx->abi_minor >= 3U ? HV_HSM_IOCTL_IO_REQ_COMPLETE
                                               : HV_HSM_IOCTL_IO_REQ_COMPLETE_V10,
                     (void *)req);
}

int vm_destroy_ioreq_client(struct vmctx *ctx, unsigned long long *handled)
{
    int rc;

    /* The last completion's DONE leaves the HSM after COMPLETE returns:
     * STOP answers EBUSY until then. After about 1 s EBUSY means a request
     * is still owed (ready or handed out) and the caller must serve it. */
    for (int tries = 1000; tries > 0; tries--) {
        rc = hsm_ioctl(ctx, HV_HSM_IOCTL_IO_REQ_STOP, handled);
        if (rc == -EINTR)
            continue;
        if (rc != -EBUSY)
            break;
        usleep(1000);
    }
    return rc;
}
