/* SPDX-License-Identifier: BSD-3-Clause */
/* DM-006/ARM: the virtio-mmio v2 transport, driven through the DM's MMIO
 * range table exactly as forwarded guest accesses arrive. Guest memory and
 * the interrupt line are faked by this file. */
#include <errno.h>
#include <string.h>
#include <linux/virtio_mmio.h>
#include "host_test.h"
#include "mem.h"
#include "virtio.h"
#include "virtio_mmio.h"

int tests_run;
int tests_failed;

#define GMEM 0x4000U
static _Alignas(4096) uint8_t gmem[GMEM];

void *paddr_guest2host(struct vmctx *ctx, uint64_t gpa, size_t len)
{
    (void)ctx;
    if (gpa >= GMEM || len > GMEM - gpa)
        return NULL;
    return gmem + gpa;
}

static int pulses;
static uint32_t last_gsi, last_op;

int vm_set_gsi_irq(struct vmctx *ctx, uint32_t gsi, uint32_t op)
{
    (void)ctx;
    pulses++;
    last_gsi = gsi;
    last_op = op;
    return 0;
}

#define IPA 0x0b000000ULL
#define IRQ 97U

static int qnotifies, resets, cfgreads, cfgwrites;
static int cfg_off, cfg_size;
static uint32_t cfg_val;

static struct { struct virtio_base base; struct virtio_vq_info vq[1]; } dev;

static void b_reset(void *d) { resets++; virtio_reset_dev(d); }
static void b_qnotify(void *d, struct virtio_vq_info *vq)
{
    qnotifies++;
    vq_interrupt(d, vq);            /* as if a chain had completed */
}
static int b_cfgread(void *d, int off, int size, uint32_t *v)
{
    (void)d;
    cfgreads++; cfg_off = off; cfg_size = size;
    *v = 0xAB;
    return 0;
}
static int b_cfgwrite(void *d, int off, int size, uint32_t v)
{
    (void)d;
    cfgwrites++; cfg_off = off; cfg_size = size; cfg_val = v;
    return 0;
}

static struct virtio_ops ops = { .name = "vmtest", .nvq = 1, .cfgsize = 8,
                                 .reset = b_reset,
                                 .qnotify = b_qnotify, .cfgread = b_cfgread,
                                 .cfgwrite = b_cfgwrite };
static struct virtio_mmio_dev t;

static uint64_t rd(uint64_t off, uint64_t size)
{
    struct hv_hsm_io_req r = { .dir = HV_HSM_IO_DIR_READ, .addr = IPA + off,
                               .size = size };
    TEST_ASSERT(emulate_mem(NULL, &r) == 0);
    return r.value;
}

static void wr(uint64_t off, uint64_t v, uint64_t size)
{
    struct hv_hsm_io_req r = { .dir = HV_HSM_IO_DIR_WRITE, .addr = IPA + off,
                               .size = size, .value = v };
    TEST_ASSERT(emulate_mem(NULL, &r) == 0);
}
#define RD(off)     rd(off, 4)
#define WR(off, v)  wr(off, v, 4)

int main(void)
{
    const uint64_t v1 = 1ULL << VIRTIO_F_VERSION_1;

    virtio_linkup(&dev.base, &ops, NULL, NULL, dev.vq);
    dev.base.device_caps = v1 | 2ULL;
    dev.vq[0].qsize = 8;            /* the backend's ring maximum */
    TEST_ASSERT(virtio_mmio_init(&t, &dev.base, 5, IPA, IRQ) == 0);
    /* The window is registered once; a second device on it is refused. */
    TEST_ASSERT(virtio_mmio_init(&(struct virtio_mmio_dev){ 0 }, &dev.base, 5, IPA, IRQ) != 0);

    /* Identification. */
    TEST_ASSERT(RD(VIRTIO_MMIO_MAGIC_VALUE) == 0x74726976);
    TEST_ASSERT(RD(VIRTIO_MMIO_VERSION) == 2);
    TEST_ASSERT(RD(VIRTIO_MMIO_DEVICE_ID) == 5);
    TEST_ASSERT(RD(VIRTIO_MMIO_VENDOR_ID) == DM_VIRTIO_VENDOR);
    TEST_ASSERT(RD(VIRTIO_MMIO_CONFIG_GENERATION) == 0);

    /* Feature windows: word 0 low, word 1 high, others 0. */
    WR(VIRTIO_MMIO_DEVICE_FEATURES_SEL, 0);
    TEST_ASSERT(RD(VIRTIO_MMIO_DEVICE_FEATURES) == 2);
    WR(VIRTIO_MMIO_DEVICE_FEATURES_SEL, 1);
    TEST_ASSERT(RD(VIRTIO_MMIO_DEVICE_FEATURES) == 1);
    WR(VIRTIO_MMIO_DEVICE_FEATURES_SEL, 2);
    TEST_ASSERT(RD(VIRTIO_MMIO_DEVICE_FEATURES) == 0);

    /* Negotiation through both driver windows, then FEATURES_OK. */
    WR(VIRTIO_MMIO_STATUS, VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER);
    WR(VIRTIO_MMIO_DRIVER_FEATURES_SEL, 0);
    WR(VIRTIO_MMIO_DRIVER_FEATURES, 2);
    WR(VIRTIO_MMIO_DRIVER_FEATURES_SEL, 1);
    WR(VIRTIO_MMIO_DRIVER_FEATURES, 1);
    WR(VIRTIO_MMIO_STATUS, VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER |
                           VIRTIO_CONFIG_S_FEATURES_OK);
    TEST_ASSERT(RD(VIRTIO_MMIO_STATUS) & VIRTIO_CONFIG_S_FEATURES_OK);
    TEST_ASSERT(dev.base.negotiated_caps == (v1 | 2ULL));

    /* Queue sizing: the maximum is the backend's; too big or not a power
     * of two is ignored; a queue that does not exist reads 0. */
    WR(VIRTIO_MMIO_QUEUE_SEL, 1);
    TEST_ASSERT(RD(VIRTIO_MMIO_QUEUE_NUM_MAX) == 0);
    WR(VIRTIO_MMIO_QUEUE_SEL, 0);
    TEST_ASSERT(RD(VIRTIO_MMIO_QUEUE_NUM_MAX) == 8);
    WR(VIRTIO_MMIO_QUEUE_NUM, 16);
    TEST_ASSERT(dev.vq[0].qsize == 8);
    WR(VIRTIO_MMIO_QUEUE_NUM, 3);
    TEST_ASSERT(dev.vq[0].qsize == 8);
    WR(VIRTIO_MMIO_QUEUE_NUM, 4);
    TEST_ASSERT(dev.vq[0].qsize == 4);

    /* Ring addresses, then ready: the queue is enabled at those GPAs. */
    WR(VIRTIO_MMIO_QUEUE_DESC_LOW, 0x0);
    WR(VIRTIO_MMIO_QUEUE_DESC_HIGH, 0);
    WR(VIRTIO_MMIO_QUEUE_AVAIL_LOW, 0x100);
    WR(VIRTIO_MMIO_QUEUE_AVAIL_HIGH, 0);
    WR(VIRTIO_MMIO_QUEUE_USED_LOW, 0x200);
    WR(VIRTIO_MMIO_QUEUE_USED_HIGH, 0);
    WR(VIRTIO_MMIO_QUEUE_READY, 1);
    TEST_ASSERT(RD(VIRTIO_MMIO_QUEUE_READY) == 1 && dev.vq[0].enabled);
    TEST_ASSERT((void *)dev.vq[0].used == (void *)(gmem + 0x200));
    /* Moving a ready queue is ignored. */
    WR(VIRTIO_MMIO_QUEUE_USED_LOW, 0x300);
    TEST_ASSERT(dev.vq[0].used_gpa == 0x200);

    /* Notify before DRIVER_OK is dropped; after, it reaches the backend,
     * whose completion pulses VM1's line and sets InterruptStatus. */
    WR(VIRTIO_MMIO_QUEUE_NOTIFY, 0);
    TEST_ASSERT(qnotifies == 0 && pulses == 0);
    WR(VIRTIO_MMIO_STATUS, VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER |
                           VIRTIO_CONFIG_S_FEATURES_OK | VIRTIO_CONFIG_S_DRIVER_OK);
    WR(VIRTIO_MMIO_QUEUE_NOTIFY, 0);
    TEST_ASSERT(qnotifies == 1 && pulses == 1);
    TEST_ASSERT(last_gsi == IRQ && last_op == HV_HSM_IRQLINE_PULSE);
    TEST_ASSERT(RD(VIRTIO_MMIO_INTERRUPT_STATUS) == VIRTIO_ISR_QUEUE);
    WR(VIRTIO_MMIO_INTERRUPT_ACK, VIRTIO_ISR_QUEUE);
    TEST_ASSERT(RD(VIRTIO_MMIO_INTERRUPT_STATUS) == 0);
    WR(VIRTIO_MMIO_QUEUE_NOTIFY, 3);            /* no such queue */
    TEST_ASSERT(qnotifies == 1);

    /* Ready 0 turns the queue off. */
    WR(VIRTIO_MMIO_QUEUE_READY, 0);
    TEST_ASSERT(!dev.vq[0].enabled && RD(VIRTIO_MMIO_QUEUE_READY) == 0);
    WR(VIRTIO_MMIO_QUEUE_NOTIFY, 0);
    TEST_ASSERT(qnotifies == 1);

    /* Device configuration space goes to the backend, offset from 0x100. */
    TEST_ASSERT(rd(VIRTIO_MMIO_CONFIG, 1) == 0xAB);
    TEST_ASSERT(cfgreads == 1 && cfg_off == 0 && cfg_size == 1);
    wr(VIRTIO_MMIO_CONFIG + 4, 0x1234, 2);
    TEST_ASSERT(cfgwrites == 1 && cfg_off == 4 && cfg_size == 2 && cfg_val == 0x1234);

    /* The transport bounds configuration accesses before the backend sees
     * them: an 8-byte access, or one running past cfgsize, never reaches it. */
    TEST_ASSERT(rd(VIRTIO_MMIO_CONFIG, 8) == 0);
    TEST_ASSERT(rd(VIRTIO_MMIO_CONFIG + 6, 4) == 0);
    wr(VIRTIO_MMIO_CONFIG + 8, 1, 1);
    TEST_ASSERT(cfgreads == 1 && cfgwrites == 1);
    /* A backend whose config would not fit the window is refused. */
    static struct virtio_ops big = { .name = "big", .nvq = 1, .cfgsize = 0x101 };
    static struct { struct virtio_base base; struct virtio_vq_info vq[1]; } bdev;
    virtio_linkup(&bdev.base, &big, NULL, NULL, bdev.vq);
    TEST_ASSERT(virtio_mmio_init(&(struct virtio_mmio_dev){ 0 }, &bdev.base, 9,
                                 IPA + 0x1000, IRQ) != 0);

    /* No shared memory regions: their length reads -1. */
    TEST_ASSERT(RD(VIRTIO_MMIO_SHM_LEN_LOW) == 0xffffffff);
    TEST_ASSERT(RD(VIRTIO_MMIO_SHM_LEN_HIGH) == 0xffffffff);

    /* Registers take aligned 32-bit accesses only. */
    TEST_ASSERT(rd(VIRTIO_MMIO_MAGIC_VALUE, 2) == 0);
    TEST_ASSERT(rd(VIRTIO_MMIO_MAGIC_VALUE + 1, 4) == 0);
    wr(VIRTIO_MMIO_STATUS, 0, 1);
    TEST_ASSERT(RD(VIRTIO_MMIO_STATUS) != 0);

    /* Status 0 resets: the backend's reset runs, the queue is off and back
     * at its maximum size, the selectors and driver features are cleared. */
    WR(VIRTIO_MMIO_QUEUE_SEL, 0);
    WR(VIRTIO_MMIO_STATUS, 0);
    TEST_ASSERT(resets == 1 && RD(VIRTIO_MMIO_STATUS) == 0);
    TEST_ASSERT(!dev.vq[0].enabled && dev.vq[0].qsize == 8);
    TEST_ASSERT(t.drv_features == 0 && t.queue_sel == 0 && dev.base.negotiated_caps == 0);
    TEST_ASSERT(RD(VIRTIO_MMIO_INTERRUPT_STATUS) == 0);

    /* A status write whose low byte is 0 is a reset for the transport too. */
    WR(VIRTIO_MMIO_QUEUE_SEL, 0);
    WR(VIRTIO_MMIO_QUEUE_NUM, 4);
    TEST_ASSERT(dev.vq[0].qsize == 4);
    WR(VIRTIO_MMIO_STATUS, 0x100);
    TEST_ASSERT(resets == 2 && dev.vq[0].qsize == 8);

    /* DM-003: a guest reset the guest did not write -- every registered
     * device goes back to status 0, its queues to their maximum size. */
    WR(VIRTIO_MMIO_STATUS, 1);
    WR(VIRTIO_MMIO_QUEUE_SEL, 0);
    WR(VIRTIO_MMIO_QUEUE_NUM, 4);
    virtio_mmio_reset_all();
    TEST_ASSERT(resets == 3 && RD(VIRTIO_MMIO_STATUS) == 0 && dev.vq[0].qsize == 8);
    /* The registry holds 32 devices; the 33rd is refused. */
    static struct virtio_ops small = { .name = "small", .nvq = 1 };
    static struct { struct virtio_base base; struct virtio_vq_info vq[1]; } sdev;
    static struct virtio_mmio_dev more[32];
    virtio_linkup(&sdev.base, &small, NULL, NULL, sdev.vq);
    for (unsigned int i = 0; i < 31; i++)
        TEST_ASSERT(virtio_mmio_init(&more[i], &sdev.base, 9,
                                     IPA + 0x10000 + i * 0x1000, IRQ) == 0);
    TEST_ASSERT(virtio_mmio_init(&more[31], &sdev.base, 9,
                                 IPA + 0x10000 + 31 * 0x1000, IRQ) == -EINVAL);

    printf("virtio_mmio %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
