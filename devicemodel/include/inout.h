/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef DM_INOUT_H
#define DM_INOUT_H

/*
 * DM-012/AMD: the port I/O table, the MMIO table's (mem.h) twin for port
 * requests (ABI 1.3) -- ACRN devicemodel inout.h: the same names, struct
 * inout_port field order and handler signature (ADR-0024). A range table
 * like mem.c, not ACRN's per-port array: a handful of ranges.
 */
#include <stdint.h>
#include "vmmapi.h"

#define IOPORT_F_IN     0x1
#define IOPORT_F_OUT    0x2
#define IOPORT_F_INOUT  (IOPORT_F_IN | IOPORT_F_OUT)

#define INOUT_PORTS_MAX 16U

/* in: 1 for IN (fill *eax), 0 for OUT (*eax holds the value). 0 or -1. */
typedef int (*inout_func_t)(struct vmctx *ctx, int vcpu, int in, int port,
                            int bytes, uint32_t *eax, void *arg);

struct inout_port {
    const char  *name;
    int          port;
    int          size;
    int          flags;     /* IOPORT_F_*: which directions the handler takes */
    inout_func_t handler;
    void        *arg;
};

/* 0, -EINVAL (empty, past 0xFFFF, no handler or no direction), -EEXIST
 * (overlap), -ENOSPC. */
int register_inout(const struct inout_port *iop);
/* 0, or -ENOENT unless port and size match a registered range. */
int unregister_inout(const struct inout_port *iop);
/* Hand a port request to the range holding all of it, if it takes that
 * direction: the handler's result, or -ESRCH. vcpu = req->slot. */
int emulate_inout(struct vmctx *ctx, struct hv_hsm_io_req *req);

#endif /* DM_INOUT_H */
