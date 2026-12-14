/* SPDX-License-Identifier: BSD-3-Clause */
/* the MMIO range table (see mem.h). */
#include <errno.h>
#include <stddef.h>
#include "mem.h"

/* ponytail: a fixed table scanned linearly, no lock -- only the DM's main
 * loop touches it (the blk worker uses iovecs the loop translated) and
 * there are a handful of devices. Move to a sorted table or ACRN's RB tree
 * past MEM_RANGES_MAX devices or when lookup shows in the latency profile;
 * add a rwlock when a thread other than the main loop looks ranges up. */
static struct mem_range ranges[MEM_RANGES_MAX];

/* Last byte of [base, base + size), or 0 with *ok = 0 if empty or wrapping. */
static uint64_t last_byte(uint64_t base, uint64_t size, int *ok)
{
    *ok = size != 0 && base + size - 1 >= base;
    return base + size - 1;
}

int register_mem(const struct mem_range *memp)
{
    struct mem_range *slot = NULL;
    int ok;
    uint64_t end = last_byte(memp->base, memp->size, &ok);

    if (!ok || memp->handler == NULL)
        return -EINVAL;
    for (unsigned int i = 0; i < MEM_RANGES_MAX; i++) {
        struct mem_range *r = &ranges[i];
        if (r->handler == NULL) {
            if (slot == NULL)
                slot = r;
            continue;
        }
        if (memp->base <= r->base + r->size - 1 && r->base <= end)
            return -EEXIST;
    }
    if (slot == NULL)
        return -ENOSPC;
    *slot = *memp;
    return 0;
}

int unregister_mem(const struct mem_range *memp)
{
    for (unsigned int i = 0; i < MEM_RANGES_MAX; i++)
        if (ranges[i].handler != NULL && ranges[i].base == memp->base &&
            ranges[i].size == memp->size) {
            ranges[i] = (struct mem_range){ 0 };
            return 0;
        }
    return -ENOENT;
}

int emulate_mem(struct vmctx *ctx, struct hv_hsm_io_req *req)
{
    int ok;
    uint64_t end = last_byte(req->addr, req->size, &ok);

    if (!ok)
        return -ESRCH;
    for (unsigned int i = 0; i < MEM_RANGES_MAX; i++) {
        struct mem_range *r = &ranges[i];
        if (r->handler == NULL || req->addr < r->base ||
            end > r->base + r->size - 1)
            continue;
        int dir = req->dir == HV_HSM_IO_DIR_READ ? MEM_F_READ : MEM_F_WRITE;
        uint64_t val = req->value;
        int rc = r->handler(ctx, (int)req->slot, dir, req->addr,
                            (int)req->size, &val, r->arg1, r->arg2);
        if (rc == 0 && dir == MEM_F_READ)
            req->value = val;
        return rc;
    }
    return -ESRCH;
}
