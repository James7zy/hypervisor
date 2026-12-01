/* SPDX-License-Identifier: BSD-3-Clause */
/* DM-010: the HSM test device (hyper-dm --test-dev). It answers the 4-byte
 * test address of the HSM contract -- test-only per ADR-0035 -- so the gate
 * can prove a request reaches a registered device: reads return the test
 * magic, writes are accepted and dropped. */
#include "dm.h"
#include "mem.h"

static int testdev_access(struct vmctx *ctx, int vcpu, int dir, uint64_t addr,
                          int size, uint64_t *val, void *arg1, long arg2)
{
    (void)ctx; (void)vcpu; (void)addr; (void)size; (void)arg1; (void)arg2;
    if (dir == MEM_F_READ)
        *val = HV_HSM_IO_READ_MAGIC;
    return 0;
}

int testdev_init(void)
{
    static const struct mem_range r = {
        .name = "hsm-testdev", .flags = MEM_F_RW, .handler = testdev_access,
        .base = HV_HSM_IO_TEST_IPA, .size = 4 };

    return register_mem(&r);
}
