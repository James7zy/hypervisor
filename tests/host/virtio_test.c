/* SPDX-License-Identifier: BSD-3-Clause */
/* DM-006/common: the transport-neutral virtio core -- feature negotiation,
 * status, queue enable and the split ring (vendored from ACRN) -- against a
 * fake guest memory: guest-physical [0, GMEM) is this file's buffer. */
#include <stdint.h>
#include <string.h>
#include "host_test.h"
#include "virtio.h"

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

/* Ring layout (qsize 8): desc 0x0, avail 0x100, used 0x200; data 0x1000+. */
#define QS 8U
#define DESC(i) (((struct vring_desc *)(gmem + 0x0))[i])
#define AVAIL   ((struct vring_avail *)(gmem + 0x100))
#define USED    ((struct vring_used *)(gmem + 0x200))
#define USED_EVENT (AVAIL->ring[QS])

static int notified, resets, applied;
static uint64_t applied_caps;

static void t_notify(struct virtio_base *b, struct virtio_vq_info *vq)
{
    (void)b; (void)vq;
    notified++;
}
static void t_reset(void *dev)
{
    resets++;
    virtio_reset_dev(dev);          /* ACRN backends do this themselves */
}
static void t_apply(void *dev, uint64_t caps) { (void)dev; applied++; applied_caps = caps; }

static const struct virtio_transport tr = { t_notify };
static struct virtio_ops ops = { .name = "vtest", .nvq = 1, .reset = t_reset,
                                 .apply_features = t_apply };
static struct virtio_base base;
static struct virtio_vq_info vq[1];

static void setup(uint64_t caps)
{
    memset(gmem, 0, sizeof(gmem));
    memset(vq, 0, sizeof(vq));
    virtio_linkup(&base, &ops, &tr, NULL, vq);
    base.device_caps = caps;
    vq[0].qsize = QS;
    vq[0].desc_gpa = 0x0;
    vq[0].avail_gpa = 0x100;
    vq[0].used_gpa = 0x200;
    notified = resets = applied = 0;
}

static void desc(unsigned int i, uint64_t addr, uint32_t len, uint16_t flags,
                 uint16_t next)
{
    DESC(i) = (struct vring_desc){ .addr = addr, .len = len, .flags = flags,
                                   .next = next };
}

static void post(uint16_t head)
{
    AVAIL->ring[AVAIL->idx % QS] = head;
    AVAIL->idx++;
}

static void test_features(void)
{
    const uint64_t v1 = 1ULL << VIRTIO_F_VERSION_1;
    const uint8_t pre = VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER;

    /* A subset that includes VERSION_1 is accepted and applied. */
    setup(v1 | (1ULL << VIRTIO_RING_F_INDIRECT_DESC));
    virtio_set_status(&base, pre);
    virtio_set_driver_features(&base, v1);
    virtio_set_status(&base, pre | VIRTIO_CONFIG_S_FEATURES_OK);
    TEST_ASSERT(base.status & VIRTIO_CONFIG_S_FEATURES_OK);
    TEST_ASSERT(applied == 1 && applied_caps == v1 && base.negotiated_caps == v1);
    /* Once accepted, the feature choice cannot be edited. */
    virtio_set_driver_features(&base, v1 | (1ULL << VIRTIO_RING_F_INDIRECT_DESC));
    TEST_ASSERT(base.negotiated_caps == v1);

    /* A bit the device never offered: FEATURES_OK does not stick. */
    setup(v1);
    virtio_set_status(&base, pre);
    virtio_set_driver_features(&base, v1 | (1ULL << 5));
    virtio_set_status(&base, pre | VIRTIO_CONFIG_S_FEATURES_OK);
    TEST_ASSERT(!(base.status & VIRTIO_CONFIG_S_FEATURES_OK) && applied == 0);

    /* Modern-only: a driver without VERSION_1 is refused too. */
    setup(v1 | (1ULL << VIRTIO_RING_F_INDIRECT_DESC));
    virtio_set_status(&base, pre);
    virtio_set_driver_features(&base, 1ULL << VIRTIO_RING_F_INDIRECT_DESC);
    virtio_set_status(&base, pre | VIRTIO_CONFIG_S_FEATURES_OK);
    TEST_ASSERT(!(base.status & VIRTIO_CONFIG_S_FEATURES_OK));

    /* Writing 0 resets the device: status, features, isr, queues. */
    setup(v1);
    virtio_set_status(&base, pre);
    virtio_set_driver_features(&base, v1);
    virtio_set_status(&base, pre | VIRTIO_CONFIG_S_FEATURES_OK);
    TEST_ASSERT(virtio_vq_enable(&base, &vq[0]) == 0);
    vq[0].last_avail = 3;
    base.isr = VIRTIO_ISR_QUEUE;
    virtio_set_status(&base, 0);
    TEST_ASSERT(base.status == 0 && base.negotiated_caps == 0 && base.isr == 0);
    TEST_ASSERT(!vq[0].enabled && vq[0].last_avail == 0 && vq[0].used == NULL);
    TEST_ASSERT(resets == 1);
}

static void test_enable(void)
{
    setup(1ULL << VIRTIO_F_VERSION_1);
    vq[0].used_gpa = GMEM - 8;          /* the used ring would not fit */
    TEST_ASSERT(virtio_vq_enable(&base, &vq[0]) != 0 && !vq[0].enabled);
    vq[0].used_gpa = 0x200;
    vq[0].qsize = 6;                    /* not a power of two */
    TEST_ASSERT(virtio_vq_enable(&base, &vq[0]) != 0 && !vq[0].enabled);
    vq[0].qsize = QS;
    TEST_ASSERT(virtio_vq_enable(&base, &vq[0]) == 0 && vq[0].enabled);
    TEST_ASSERT((void *)vq[0].avail == (void *)AVAIL && (void *)vq[0].used == (void *)USED);

    /* Re-enabling an enabled queue at a bad address turns it off: no
     * enabled queue with unmapped rings. */
    vq[0].used_gpa = GMEM - 8;
    TEST_ASSERT(virtio_vq_enable(&base, &vq[0]) != 0);
    TEST_ASSERT(!vq[0].enabled && vq[0].used == NULL && !vq_has_descs(&vq[0]));
}

static void test_chains(void)
{
    struct iovec iov[4];
    uint16_t flags[4], idx = 0xFFFF;

    setup(1ULL << VIRTIO_F_VERSION_1);
    TEST_ASSERT(virtio_vq_enable(&base, &vq[0]) == 0);

    /* Nothing posted. */
    TEST_ASSERT(!vq_has_descs(&vq[0]));
    TEST_ASSERT(vq_getchain(&vq[0], &idx, iov, 4, flags) == 0);

    /* A two-descriptor chain: read 16 bytes, then a 32-byte writable one. */
    desc(0, 0x1000, 16, VRING_DESC_F_NEXT, 1);
    desc(1, 0x2000, 32, VRING_DESC_F_WRITE, 0);
    post(0);
    TEST_ASSERT(vq_has_descs(&vq[0]));
    TEST_ASSERT(vq_getchain(&vq[0], &idx, iov, 4, flags) == 2);
    TEST_ASSERT(idx == 0);
    TEST_ASSERT(iov[0].iov_base == gmem + 0x1000 && iov[0].iov_len == 16);
    TEST_ASSERT(iov[1].iov_base == gmem + 0x2000 && iov[1].iov_len == 32);
    TEST_ASSERT(flags[1] & VRING_DESC_F_WRITE);

    /* Giving it back and asking again yields the same chain. */
    vq_retchain(&vq[0]);
    TEST_ASSERT(vq_getchain(&vq[0], &idx, iov, 4, flags) == 2 && idx == 0);

    /* Complete it: the used ring records (id, len), then the guest is
     * notified through the transport and the queue bit is set in isr. */
    vq_relchain(&vq[0], idx, 32);
    TEST_ASSERT(USED->idx == 1 && USED->ring[0].id == 0 && USED->ring[0].len == 32);
    vq_endchains(&vq[0], 1);
    TEST_ASSERT(notified == 1 && (base.isr & VIRTIO_ISR_QUEUE));

    /* The driver asked for no interrupts: completion is silent. */
    AVAIL->flags = VRING_AVAIL_F_NO_INTERRUPT;
    desc(2, 0x1000, 8, 0, 0);
    post(2);
    TEST_ASSERT(vq_getchain(&vq[0], &idx, iov, 4, NULL) == 1 && idx == 2);
    vq_relchain(&vq[0], idx, 0);
    vq_endchains(&vq[0], 1);
    TEST_ASSERT(notified == 1 && USED->idx == 2);
}

static void test_event_idx(void)
{
    struct iovec iov[2];
    uint16_t idx;

    setup((1ULL << VIRTIO_F_VERSION_1) | (1ULL << VIRTIO_RING_F_EVENT_IDX));
    base.negotiated_caps = base.device_caps;
    TEST_ASSERT(virtio_vq_enable(&base, &vq[0]) == 0);
    desc(0, 0x1000, 8, 0, 0);

    USED_EVENT = 4;                     /* wake me once used passes 4 */
    post(0);
    TEST_ASSERT(vq_getchain(&vq[0], &idx, iov, 2, NULL) == 1);
    vq_relchain(&vq[0], idx, 0);
    vq_endchains(&vq[0], 1);
    TEST_ASSERT(notified == 0);

    USED_EVENT = 1;                     /* used went 1 -> 2: crossed */
    post(0);
    TEST_ASSERT(vq_getchain(&vq[0], &idx, iov, 2, NULL) == 1);
    vq_relchain(&vq[0], idx, 0);
    vq_endchains(&vq[0], 1);
    TEST_ASSERT(notified == 1);
}

static void test_indirect(void)
{
    struct iovec iov[4];
    uint16_t idx;
    struct vring_desc *tbl = (struct vring_desc *)(gmem + 0x3000);

    /* Not offered: an indirect descriptor is a driver error. */
    setup(1ULL << VIRTIO_F_VERSION_1);
    TEST_ASSERT(virtio_vq_enable(&base, &vq[0]) == 0);
    desc(0, 0x3000, 32, VRING_DESC_F_INDIRECT, 0);
    post(0);
    TEST_ASSERT(vq_getchain(&vq[0], &idx, iov, 4, NULL) == -1);

    /* Offered: the table's own chain is followed. */
    setup((1ULL << VIRTIO_F_VERSION_1) | (1ULL << VIRTIO_RING_F_INDIRECT_DESC));
    TEST_ASSERT(virtio_vq_enable(&base, &vq[0]) == 0);
    tbl[0] = (struct vring_desc){ .addr = 0x1000, .len = 4, .flags = VRING_DESC_F_NEXT, .next = 1 };
    tbl[1] = (struct vring_desc){ .addr = 0x2000, .len = 8, .flags = VRING_DESC_F_WRITE };
    desc(0, 0x3000, 2 * sizeof(struct vring_desc), VRING_DESC_F_INDIRECT, 0);
    post(0);
    TEST_ASSERT(vq_getchain(&vq[0], &idx, iov, 4, NULL) == 2);
    TEST_ASSERT(iov[1].iov_base == gmem + 0x2000 && iov[1].iov_len == 8);

    /* A table length that is not a whole number of descriptors. */
    desc(1, 0x3000, 20, VRING_DESC_F_INDIRECT, 0);
    post(1);
    TEST_ASSERT(vq_getchain(&vq[0], &idx, iov, 4, NULL) == -1);
}

static void test_bad_rings(void)
{
    struct iovec iov[4];
    uint16_t idx;

    /* Descriptor index beyond the queue. */
    setup(1ULL << VIRTIO_F_VERSION_1);
    TEST_ASSERT(virtio_vq_enable(&base, &vq[0]) == 0);
    desc(0, 0x1000, 8, VRING_DESC_F_NEXT, QS);
    post(0);
    TEST_ASSERT(vq_getchain(&vq[0], &idx, iov, 4, NULL) == -1);

    /* More available than the queue holds. */
    setup(1ULL << VIRTIO_F_VERSION_1);
    TEST_ASSERT(virtio_vq_enable(&base, &vq[0]) == 0);
    AVAIL->idx = QS + 1;
    TEST_ASSERT(vq_getchain(&vq[0], &idx, iov, 4, NULL) == -1);

    /* A buffer outside guest memory. */
    setup(1ULL << VIRTIO_F_VERSION_1);
    TEST_ASSERT(virtio_vq_enable(&base, &vq[0]) == 0);
    desc(0, GMEM - 4, 8, 0, 0);
    post(0);
    TEST_ASSERT(vq_getchain(&vq[0], &idx, iov, 4, NULL) == -1);

    /* A chain longer than the caller's iov[] is an error. */
    setup(1ULL << VIRTIO_F_VERSION_1);
    TEST_ASSERT(virtio_vq_enable(&base, &vq[0]) == 0);
    for (unsigned int i = 0; i < 5; i++)
        desc(i, 0x1000, 8, i < 4 ? VRING_DESC_F_NEXT : 0, (uint16_t)(i + 1));
    post(0);
    TEST_ASSERT(vq_getchain(&vq[0], &idx, iov, 4, NULL) == -1);

    /* A chain that loops on itself ends at the 512-descriptor cap with an
     * error, not a hang -- with an iov[] big enough never to be the limit. */
    static struct iovec big[600];
    setup(1ULL << VIRTIO_F_VERSION_1);
    TEST_ASSERT(virtio_vq_enable(&base, &vq[0]) == 0);
    desc(0, 0x1000, 8, VRING_DESC_F_NEXT, 0);
    post(0);
    TEST_ASSERT(vq_getchain(&vq[0], &idx, big, 600, NULL) == -1);
}

int main(void)
{
    test_features();
    test_enable();
    test_chains();
    test_event_idx();
    test_indirect();
    test_bad_rings();
    printf("virtio %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
