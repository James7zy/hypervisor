/* SPDX-License-Identifier: BSD-3-Clause */
/* DM-001: vmmapi over the HSM ioctls (see vmmapi.h). */
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include "vmmapi.h"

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
    if (rc != 0)
        vm_close(ctx);
    return rc;
}

void vm_close(struct vmctx *ctx)
{
    if (ctx->fd >= 0)
        close(ctx->fd);
    ctx->fd = -1;
}

int vm_set_gsi_irq(struct vmctx *ctx, uint32_t gsi, uint32_t op)
{
    struct hv_hsm_irqline l = { .vmid = ctx->vmid, .virq = gsi, .op = op };

    return hsm_ioctl(ctx, HV_HSM_IOCTL_SET_IRQLINE, &l);
}

void *paddr_guest2host(struct vmctx *ctx, uint64_t gpa, size_t len)
{
    /* ponytail: the Service VM cannot reach a static VM's RAM yet, so every
     * lookup fails and virtio queues stay disabled. H-246 (XL-017) maps the
     * RAM and replaces this. */
    (void)ctx; (void)gpa; (void)len;
    return NULL;
}

int vm_attach_ioreq_client(struct vmctx *ctx)
{
    return hsm_ioctl(ctx, HV_HSM_IOCTL_IO_REQ_ATTACH, &ctx->vmid);
}

int vm_wait_ioreq(struct vmctx *ctx, struct hv_hsm_io_req *req)
{
    return hsm_ioctl(ctx, HV_HSM_IOCTL_IO_REQ_WAIT, req);
}

int vm_notify_request_done(struct vmctx *ctx, const struct hv_hsm_io_req *req)
{
    return hsm_ioctl(ctx, HV_HSM_IOCTL_IO_REQ_COMPLETE, (void *)req);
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
