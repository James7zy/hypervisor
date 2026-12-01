/* SPDX-License-Identifier: BSD-3-Clause */
/* DM-001: the device model's main loop (ACRN vm_loop, one thread). */
#include <errno.h>
#include <stdio.h>
#include "dm.h"
#include "mem.h"

int dm_emulate_mmio(struct vmctx *ctx, struct hv_hsm_io_req *req)
{
    static unsigned int logged;     /* a guest can miss as often as it likes */
    int rd = req->dir == HV_HSM_IO_DIR_READ;

    if (emulate_mem(ctx, req) == 0)
        return 0;
    if (rd)
        req->value = req->size >= 8 ? ~0ULL : (1ULL << (8 * req->size)) - 1;
    if (logged < DM_MISS_LOG_MAX)
        printf("dm: vm%u unhandled %s 0x%llx size %llu%s\n", ctx->vmid,
               rd ? "read" : "write", req->addr, req->size,
               ++logged == DM_MISS_LOG_MAX ? " (further misses not logged)" : "");
    return -1;
}

int dm_run(struct vmctx *ctx, struct dm_stats *st, volatile sig_atomic_t *stop)
{
    struct hv_hsm_io_req req;
    int rc;

    for (;;) {
        /* ponytail: a signal landing between this check and the wait is
         * seen at the next request or signal; close it with a signalfd or
         * ppoll loop when the DM grows more event sources. */
        if (*stop) {
            rc = vm_destroy_ioreq_client(ctx, &st->hsm_handled);
            if (rc != -EBUSY)
                return rc;
            /* Still owed a request (one arrived meanwhile): serve it. */
        }
        rc = vm_wait_ioreq(ctx, &req);
        if (rc == -EINTR)
            continue;
        if (rc == -ENODEV)
            return DM_STOPPED_ELSEWHERE;
        if (rc != 0)
            return rc;
        int miss = dm_emulate_mmio(ctx, &req) != 0;
        /* EINTR comes before the HSM takes the request: nothing was done. */
        while ((rc = vm_notify_request_done(ctx, &req)) == -EINTR)
            ;
        if (rc != 0)
            return rc;
        st->handled++;
        st->unhandled += (unsigned long long)miss;
    }
}
