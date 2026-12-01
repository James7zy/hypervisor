/* SPDX-License-Identifier: BSD-3-Clause */
/* DM-010: the HSM test device (hyper-dm --test-dev). It answers the 4-byte
 * test address of the HSM contract -- test-only per ADR-0035 -- so the gate
 * can prove a request reaches a registered device: reads return the test
 * magic, writes are accepted and dropped. */
#include "dm.h"
#include "mem.h"
#include "virtio_mmio.h"

static int testdev_access(struct vmctx *ctx, int vcpu, int dir, uint64_t addr,
                          int size, uint64_t *val, void *arg1, long arg2)
{
    (void)ctx; (void)vcpu; (void)addr; (void)size; (void)arg1; (void)arg2;
    if (dir == MEM_F_READ)
        *val = HV_HSM_IO_READ_MAGIC;
    return 0;
}

/* DM-006/ARM: a virtio-mmio device no guest driver claims, at an IPA the
 * user VM's Stage-2 leaves unmapped (so it is forwarded here), on VM1's
 * line 97 (SPI 65). The VM1 device tree carries the matching node. */
#define VTEST_IPA  0x0b000000ULL
#define VTEST_IRQ  97U
#define VTEST_ID   0xffffU

static struct {
    struct virtio_base base;            /* first: the backend's handle */
    struct virtio_vq_info vq[1];
} vtest;

static void vtest_reset(void *dev)
{
    virtio_reset_dev(dev);
}

static struct virtio_ops vtest_ops = { .name = "virtio-test", .nvq = 1,
                                       .reset = vtest_reset };
static struct virtio_mmio_dev vtest_mmio;

int testdev_init(struct vmctx *ctx)
{
    static const struct mem_range r = {
        .name = "hsm-testdev", .flags = MEM_F_RW, .handler = testdev_access,
        .base = HV_HSM_IO_TEST_IPA, .size = 4 };
    int rc = register_mem(&r);

    if (rc != 0)
        return rc;
    virtio_linkup(&vtest.base, &vtest_ops, NULL, ctx, vtest.vq);
    vtest.base.device_caps = 1ULL << VIRTIO_F_VERSION_1;
    vtest.vq[0].qsize = 8;
    return virtio_mmio_init(&vtest_mmio, &vtest.base, VTEST_ID, VTEST_IPA, VTEST_IRQ);
}
