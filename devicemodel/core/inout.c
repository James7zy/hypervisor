/* SPDX-License-Identifier: BSD-3-Clause */
/* DM-012/AMD: the port I/O table (ACRN inout.c interface, mem.c's shape). */
#include <errno.h>
#include "inout.h"

static struct inout_port ports[INOUT_PORTS_MAX];
static unsigned int nports;

static int overlaps(const struct inout_port *a, const struct inout_port *b)
{
    return a->port < b->port + b->size && b->port < a->port + a->size;
}

int register_inout(const struct inout_port *iop)
{
    if (iop->handler == NULL || iop->size <= 0 || iop->port < 0 ||
        iop->port + iop->size > 0x10000 || (iop->flags & IOPORT_F_INOUT) == 0)
        return -EINVAL;
    for (unsigned int i = 0; i < nports; i++)
        if (overlaps(&ports[i], iop))
            return -EEXIST;
    if (nports == INOUT_PORTS_MAX)
        return -ENOSPC;
    ports[nports++] = *iop;
    return 0;
}

int unregister_inout(const struct inout_port *iop)
{
    for (unsigned int i = 0; i < nports; i++) {
        if (ports[i].port == iop->port && ports[i].size == iop->size) {
            ports[i] = ports[--nports];
            return 0;
        }
    }
    return -ENOENT;
}

int emulate_inout(struct vmctx *ctx, struct hv_hsm_io_req *req)
{
    int in = req->dir == HV_HSM_IO_DIR_READ;

    if (req->size != 1 && req->size != 2 && req->size != 4)
        return -ESRCH;
    for (unsigned int i = 0; i < nports; i++) {
        const struct inout_port *p = &ports[i];

        if (req->addr < (uint64_t)p->port || req->addr + req->size > (uint64_t)(p->port + p->size))
            continue;
        if ((p->flags & (in ? IOPORT_F_IN : IOPORT_F_OUT)) == 0)
            return -ESRCH;
        uint32_t eax = (uint32_t)req->value;
        int rc = p->handler(ctx, (int)req->slot, in, (int)req->addr, (int)req->size, &eax, p->arg);

        if (rc == 0 && in)
            req->value = eax & (req->size == 4 ? 0xFFFFFFFFU : (1U << (8 * req->size)) - 1U);
        return rc;
    }
    return -ESRCH;
}
