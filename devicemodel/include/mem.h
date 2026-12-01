/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef DM_MEM_H
#define DM_MEM_H

/*
 * DM-010: the MMIO range table -- ACRN devicemodel mem.h: same names, same
 * struct mem_range field order and handler signature, so vendored ACRN
 * device code registers unchanged (ADR-0024). `flags` is kept for those
 * callers and ignored. No fallback table and no MEM_F_IMMUTABLE: no
 * vendored caller needs them yet.
 */
#include <stdint.h>
#include "vmmapi.h"

#define MEM_F_READ   0x1        /* handler `dir` values, as in ACRN */
#define MEM_F_WRITE  0x2
#define MEM_F_RW     (MEM_F_READ | MEM_F_WRITE)

#define MEM_RANGES_MAX 32U

typedef int (*mem_func_t)(struct vmctx *ctx, int vcpu, int dir, uint64_t addr,
                          int size, uint64_t *val, void *arg1, long arg2);

struct mem_range {
    const char *name;
    int         flags;          /* MEM_F_*; accepted, not enforced */
    mem_func_t  handler;
    void       *arg1;
    long        arg2;
    uint64_t    base;
    uint64_t    size;
};

/* 0, -EINVAL (empty, wrapping, no handler), -EEXIST (overlap), -ENOSPC. */
int register_mem(const struct mem_range *memp);
/* 0, or -ENOENT unless base and size match a registered range. */
int unregister_mem(const struct mem_range *memp);
/* Hand req to the range holding all of [addr, addr + size): the handler's
 * result, or -ESRCH when no range does. vcpu = req->slot. */
int emulate_mem(struct vmctx *ctx, struct hv_hsm_io_req *req);

#endif /* DM_MEM_H */
