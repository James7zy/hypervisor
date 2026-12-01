/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef DM_DM_H
#define DM_DM_H

#include <signal.h>
#include "vmmapi.h"

struct dm_stats {
    unsigned long long handled;     /* requests returned to the HSM */
    unsigned long long unhandled;   /* of those, no device at the address */
    unsigned long long hsm_handled; /* the HSM's own count, at stop */
};

/* dm_run: the consumer was stopped by someone else (nothing left to stop). */
#define DM_STOPPED_ELSEWHERE 1

/* Emulate one MMIO request in place through the range table (mem.h); -1
 * when no device claims it or the device fails: a read then sees an empty
 * bus (all ones). Only the first DM_MISS_LOG_MAX misses are logged. */
#define DM_MISS_LOG_MAX 16U
int dm_emulate_mmio(struct vmctx *ctx, struct hv_hsm_io_req *req);

/* DM-010/DM-006: the test devices (--test-dev): the HSM test address and a
 * virtio-mmio device for VM1. */
int testdev_init(struct vmctx *ctx);

/* Serve requests until *stop is set, then stop the consumer: 0 once it is
 * stopped with nothing owed. A request that arrives while stopping is
 * still served, so no vCPU is left blocked on this DM. Returns
 * DM_STOPPED_ELSEWHERE if the consumer was stopped from outside, or a
 * negative errno on any other failure. A signal only needs to set *stop
 * and interrupt the wait. */
int dm_run(struct vmctx *ctx, struct dm_stats *st, volatile sig_atomic_t *stop);

#endif /* DM_DM_H */
