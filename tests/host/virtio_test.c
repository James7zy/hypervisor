/* SPDX-License-Identifier: BSD-3-Clause */
/* the transport-neutral virtio core -- feature negotiation,
 * status, queue enable and the split ring (ported from ACRN) -- against a
 * fake guest memory: guest-physical [0, GMEM) is this file's buffer. */
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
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

/* The DM loop: the source the core adds for queues served again. */
static int again_fd = -1;
static void (*again_cb)(void *);

int dm_add_fd(int fd, void (*cb)(void *), void *arg)
{
    (void)arg;
    if (again_cb != NULL)
        return -ENOSPC;
    again_fd = fd;
    again_cb = cb;
    return 0;
}

void dm_enable_fd(int fd, int on)
{
    (void)fd; (void)on;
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

static const struct virtio_transport tr = { t_notify, NULL };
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
    /* A descriptor table or avail ring not aligned as virtio 1.x 2.7
     * asks (16 and 2 bytes) is refused: the DM reads and writes the rings
     * as aligned objects, which is undefined behaviour in C otherwise. */
    vq[0].desc_gpa = 0x8;
    TEST_ASSERT(virtio_vq_enable(&base, &vq[0]) != 0 && !vq[0].enabled);
    vq[0].desc_gpa = 0x0;
    vq[0].avail_gpa = 0x101;
    TEST_ASSERT(virtio_vq_enable(&base, &vq[0]) != 0 && !vq[0].enabled);
    vq[0].avail_gpa = 0x100;
    vq[0].used_gpa = 0x202;             /* the used ring: 4 bytes */
    TEST_ASSERT(virtio_vq_enable(&base, &vq[0]) != 0 && !vq[0].enabled && vq[0].desc == NULL);
    vq[0].used_gpa = 0x200;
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

/* the device side of EVENT_IDX: the used ring's last word (virtio 1.x
 * 2.7.10), written by the device, read by the driver before a kick. */
static volatile uint16_t *avail_event(uint64_t used_gpa)
{
    return (volatile uint16_t *)(gmem + used_gpa + 4 + 8 * QS);
}

static void test_indirect(void)
{
    const uint64_t v1 = 1ULL << VIRTIO_F_VERSION_1, ind = 1ULL << VIRTIO_RING_F_INDIRECT_DESC;
    struct iovec iov[4];
    uint16_t flags[4], idx;
    struct vring_desc *tbl = (struct vring_desc *)(gmem + 0x3000);

    /* Not offered: an indirect descriptor is a driver error. */
    setup(v1);
    TEST_ASSERT(virtio_vq_enable(&base, &vq[0]) == 0);
    desc(0, 0x3000, 32, VRING_DESC_F_INDIRECT, 0);
    post(0);
    TEST_ASSERT(vq_getchain(&vq[0], &idx, iov, 4, NULL) == -1);

    /* Offered but not negotiated: refused too (2.7.5.3.1: the driver
     * MUST NOT use it unless negotiated). */
    setup(v1 | ind);
    TEST_ASSERT(virtio_vq_enable(&base, &vq[0]) == 0);
    tbl[0] = (struct vring_desc){ .addr = 0x1000, .len = 4 };
    desc(0, 0x3000, sizeof(struct vring_desc), VRING_DESC_F_INDIRECT, 0);
    post(0);
    TEST_ASSERT(vq_getchain(&vq[0], &idx, iov, 4, NULL) == -1);

    /* Negotiated: the table's own chain is followed, its flags reported
     * (the WRITE of the descriptor pointing at the table is not). */
    setup(v1 | ind);
    base.negotiated_caps = base.device_caps;
    TEST_ASSERT(virtio_vq_enable(&base, &vq[0]) == 0);
    tbl[0] = (struct vring_desc){ .addr = 0x1000, .len = 4, .flags = VRING_DESC_F_NEXT, .next = 1 };
    tbl[1] = (struct vring_desc){ .addr = 0x2000, .len = 8, .flags = VRING_DESC_F_WRITE };
    desc(0, 0x3000, 2 * sizeof(struct vring_desc), VRING_DESC_F_INDIRECT | VRING_DESC_F_WRITE, 0);
    post(0);
    TEST_ASSERT(vq_getchain(&vq[0], &idx, iov, 4, flags) == 2 && idx == 0);
    TEST_ASSERT(iov[0].iov_base == gmem + 0x1000 && iov[0].iov_len == 4 && flags[0] == VRING_DESC_F_NEXT);
    TEST_ASSERT(iov[1].iov_base == gmem + 0x2000 && iov[1].iov_len == 8 && flags[1] == VRING_DESC_F_WRITE);

    /* A table at any alignment (2.7.5.3 asks none): read as one copy. */
    memmove(gmem + 0x3005, tbl, 2 * sizeof(struct vring_desc));
    desc(1, 0x3005, 2 * sizeof(struct vring_desc), VRING_DESC_F_INDIRECT, 0);
    post(1);
    TEST_ASSERT(vq_getchain(&vq[0], &idx, iov, 4, flags) == 2 && idx == 1);
    TEST_ASSERT(iov[0].iov_base == gmem + 0x1000 && iov[1].iov_base == gmem + 0x2000 &&
                iov[1].iov_len == 8 && flags[1] == VRING_DESC_F_WRITE);

    /* A table length that is not a whole number of descriptors, or 0. */
    desc(1, 0x3000, 20, VRING_DESC_F_INDIRECT, 0);
    post(1);
    TEST_ASSERT(vq_getchain(&vq[0], &idx, iov, 4, NULL) == -1);
    desc(1, 0x3000, 0, VRING_DESC_F_INDIRECT, 0);
    post(1);
    TEST_ASSERT(vq_getchain(&vq[0], &idx, iov, 4, NULL) == -1);

    /* A table outside guest memory. */
    desc(1, GMEM - 16, 32, VRING_DESC_F_INDIRECT, 0);
    post(1);
    TEST_ASSERT(vq_getchain(&vq[0], &idx, iov, 4, NULL) == -1);

    /* A table entry that is itself indirect: one table per descriptor. */
    tbl[0] = (struct vring_desc){ .addr = 0x3100, .len = 16, .flags = VRING_DESC_F_INDIRECT };
    desc(1, 0x3000, sizeof(struct vring_desc), VRING_DESC_F_INDIRECT, 0);
    post(1);
    TEST_ASSERT(vq_getchain(&vq[0], &idx, iov, 4, NULL) == -1);

    /* A next past the table's end. */
    tbl[0] = (struct vring_desc){ .addr = 0x1000, .len = 4, .flags = VRING_DESC_F_NEXT, .next = 2 };
    desc(1, 0x3000, 2 * sizeof(struct vring_desc), VRING_DESC_F_INDIRECT, 0);
    post(1);
    TEST_ASSERT(vq_getchain(&vq[0], &idx, iov, 4, NULL) == -1);

    /* A table longer than the caller's iov[]. */
    for (unsigned int i = 0; i < 5; i++)
        tbl[i] = (struct vring_desc){ .addr = 0x1000, .len = 4,
                                      .flags = i < 4 ? VRING_DESC_F_NEXT : 0, .next = (uint16_t)(i + 1) };
    desc(1, 0x3000, 5 * sizeof(struct vring_desc), VRING_DESC_F_INDIRECT, 0);
    post(1);
    TEST_ASSERT(vq_getchain(&vq[0], &idx, iov, 4, NULL) == -1);

    /* Direct descriptors, then a table at the chain's end: one chain,
     * in order (as the ACRN code walks it). */
    tbl[0] = (struct vring_desc){ .addr = 0x2000, .len = 8, .flags = VRING_DESC_F_NEXT | VRING_DESC_F_WRITE, .next = 1 };
    tbl[1] = (struct vring_desc){ .addr = 0x2100, .len = 1, .flags = VRING_DESC_F_WRITE };
    desc(2, 0x1000, 16, VRING_DESC_F_NEXT, 3);
    desc(3, 0x3000, 2 * sizeof(struct vring_desc), VRING_DESC_F_INDIRECT, 0);
    post(2);
    TEST_ASSERT(vq_getchain(&vq[0], &idx, iov, 4, flags) == 3 && idx == 2);
    TEST_ASSERT(iov[0].iov_base == gmem + 0x1000 && iov[0].iov_len == 16 && !(flags[0] & VRING_DESC_F_WRITE));
    TEST_ASSERT(iov[1].iov_base == gmem + 0x2000 && iov[1].iov_len == 8 && (flags[1] & VRING_DESC_F_WRITE));
    TEST_ASSERT(iov[2].iov_base == gmem + 0x2100 && iov[2].iov_len == 1 && (flags[2] & VRING_DESC_F_WRITE));
}

/* EVENT_IDX: interrupt only when used->idx moved past used_event, i.e.
 * used_event in [old, new) mod 2^16 (vring_need_event). */
static void test_used_event(void)
{
    static const struct { uint16_t old, now, event; int intr; } t[] = {
        { 5, 8, 4, 0 },                 /* below the batch: already passed */
        { 5, 8, 5, 1 },                 /* the batch's first entry */
        { 5, 8, 7, 1 },                 /* its last: new - 1 */
        { 5, 8, 8, 0 },                 /* at the new index: not yet */
        { 5, 8, 9, 0 },                 /* above it */
        { 7, 7, 7, 0 },                 /* nothing new */
        { 0xFFFE, 1, 0xFFFF, 1 },       /* a batch across the 16-bit wrap */
        { 0xFFFE, 1, 0, 1 },
        { 0xFFFE, 1, 1, 0 },
        { 0xFFFE, 1, 0xFFFD, 0 },
    };
    const uint64_t caps = (1ULL << VIRTIO_F_VERSION_1) | (1ULL << VIRTIO_RING_F_EVENT_IDX);

    setup(caps);
    base.negotiated_caps = caps;
    TEST_ASSERT(virtio_vq_enable(&base, &vq[0]) == 0);
    for (unsigned int i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        notified = 0;
        vq[0].save_used = t[i].old;
        USED->idx = t[i].now;
        USED_EVENT = t[i].event;
        vq_endchains(&vq[0], 0);
        TEST_ASSERT(notified == t[i].intr && vq[0].save_used == t[i].now);
    }
    /* The driver's NO_INTERRUPT flag is ignored under EVENT_IDX (2.7.7.2). */
    AVAIL->flags = VRING_AVAIL_F_NO_INTERRUPT;
    notified = 0;
    vq[0].save_used = 5;
    USED->idx = 6;
    USED_EVENT = 5;
    vq_endchains(&vq[0], 0);
    TEST_ASSERT(notified == 1);

    /* Offered, not negotiated: used_event means nothing, each batch
     * interrupts as before. */
    setup(caps);
    TEST_ASSERT(virtio_vq_enable(&base, &vq[0]) == 0);
    vq[0].save_used = 5;
    USED->idx = 6;
    USED_EVENT = 100;
    vq_endchains(&vq[0], 0);
    TEST_ASSERT(notified == 1);
}

/* The driver's side of the race: the device's avail_event write faults on
 * the read-only used page, and the driver publishes a buffer right then --
 * after the device last looked, before it said where to kick. */
#define UPAGE 0x3000U                   /* the used ring alone on this page */
static volatile int raced;

static void on_used_write(int sig, siginfo_t *si, void *uc)
{
    uint8_t *a = si->si_addr;

    (void)sig; (void)uc;
    if (a < gmem + UPAGE || a >= gmem + UPAGE + 4096) {
        signal(SIGSEGV, SIG_DFL);       /* not ours: fault again, for real */
        return;
    }
    raced++;
    post(1);
    mprotect(gmem + UPAGE, 4096, PROT_READ | PROT_WRITE);
}

/* The device's half of EVENT_IDX: once it has taken everything, avail_event
 * names the next avail index, so the driver kicks for the next buffer;
 * having written it, it looks again. Not negotiated: never written. */
static void test_avail_event(void)
{
    const uint64_t caps = (1ULL << VIRTIO_F_VERSION_1) | (1ULL << VIRTIO_RING_F_EVENT_IDX);
    struct sigaction sa = { .sa_sigaction = on_used_write, .sa_flags = SA_SIGINFO };
    struct sigaction old;
    struct iovec iov[2];
    uint16_t idx;
    int n;

    /* Drained, across the 16-bit wrap: avail_event is the next index. */
    setup(caps);
    base.negotiated_caps = caps;
    TEST_ASSERT(virtio_vq_enable(&base, &vq[0]) == 0);
    desc(0, 0x1000, 8, 0, 0);
    desc(1, 0x1000, 8, 0, 0);
    AVAIL->idx = 0xFFFF;
    vq[0].last_avail = 0xFFFF;
    *avail_event(0x200) = 0xA5A5;
    post(0);
    post(1);
    n = 0;
    while (vq_has_descs(&vq[0]) && vq_getchain(&vq[0], &idx, iov, 2, NULL) == 1) {
        vq_relchain(&vq[0], idx, 0);
        n++;
    }
    TEST_ASSERT(n == 2 && AVAIL->idx == 1 && *avail_event(0x200) == 1);

    /* A buffer the driver adds while the device writes avail_event is
     * taken, not left waiting for a kick that will not come. */
    setup(caps);
    base.negotiated_caps = caps;
    vq[0].used_gpa = UPAGE;
    TEST_ASSERT(virtio_vq_enable(&base, &vq[0]) == 0);
    desc(1, 0x1000, 8, 0, 0);
    raced = 0;
    TEST_ASSERT(sigaction(SIGSEGV, &sa, &old) == 0);
    TEST_ASSERT(mprotect(gmem + UPAGE, 4096, PROT_READ) == 0);
    n = vq_has_descs(&vq[0]);
    mprotect(gmem + UPAGE, 4096, PROT_READ | PROT_WRITE);
    sigaction(SIGSEGV, &old, NULL);
    TEST_ASSERT(raced == 1 && AVAIL->idx == 1);
    TEST_ASSERT(n == 1);
    TEST_ASSERT(vq_getchain(&vq[0], &idx, iov, 2, NULL) == 1 && idx == 1);
    vq_relchain(&vq[0], idx, 0);
    TEST_ASSERT(!vq_has_descs(&vq[0]) && *avail_event(UPAGE) == 1);

    /* Offered, not negotiated: the device never writes the field. */
    setup(caps);
    TEST_ASSERT(virtio_vq_enable(&base, &vq[0]) == 0);
    *avail_event(0x200) = 0xA5A5;
    TEST_ASSERT(!vq_has_descs(&vq[0]));
    desc(0, 0x1000, 8, 0, 0);
    post(0);
    while (vq_has_descs(&vq[0]) && vq_getchain(&vq[0], &idx, iov, 2, NULL) == 1)
        vq_relchain(&vq[0], idx, 0);
    vq_endchains(&vq[0], 1);
    TEST_ASSERT(!vq_has_descs(&vq[0]) && *avail_event(0x200) == 0xA5A5 && notified == 1);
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

/* A second vCPU that publishes another chain each time the device returns
 * one keeps a notification going: the device stops after a ring's worth
 * (QS) and asks the DM loop, through the source it adds, to come back; the
 * loop's next pass serves the rest, as a notify would, until caught up. */
static unsigned int more, served, qnotified;

static void t_qnotify(void *dev, struct virtio_vq_info *q)
{
    struct iovec iov[1];
    uint16_t idx;

    (void)dev;
    qnotified++;
    while (vq_has_descs(q) && vq_getchain(q, &idx, iov, 1, NULL) == 1) {
        vq_relchain(q, idx, 0);
        served++;
        if (more > 0) {
            more--;
            post(0);
        }
    }
}

/* Another device's work, queued after the queue's: run after it. */
static unsigned int x_runs, x_saw;

static void x_cb(void *arg)
{
    (void)arg;
    x_runs++;
    x_saw = served;
}

static struct dm_later x_later = { x_cb, NULL, 0, NULL };

static void test_again(void)
{
    /* the source, added once before any device */
    TEST_ASSERT(dm_later_init() == 0 && again_cb != NULL && dm_later_init() == 0);
    setup(1ULL << VIRTIO_F_VERSION_1);
    ops.qnotify = t_qnotify;
    TEST_ASSERT(virtio_vq_enable(&base, &vq[0]) == 0);
    base.status = VIRTIO_CONFIG_S_FEATURES_OK | VIRTIO_CONFIG_S_DRIVER_OK;
    desc(0, 0x1000, 8, VRING_DESC_F_WRITE, 0);
    post(0);
    more = QS + 2;
    served = 0;
    t_qnotify(&base, &vq[0]);
    TEST_ASSERT(served == QS && vq[0].again.queued && again_cb != NULL);
    /* another's work, then the queue notified again in the same pass:
     * the queue served once, each in the order queued */
    TEST_ASSERT(dm_later(&x_later) == 0 && x_later.queued);
    t_qnotify(&base, &vq[0]);
    TEST_ASSERT(served == QS && vq[0].again.queued);
    struct pollfd p = { again_fd, POLLIN, 0 };
    TEST_ASSERT(poll(&p, 1, 0) == 1);
    qnotified = 0;
    again_cb(NULL);
    TEST_ASSERT(served == QS + 3 && !vq[0].again.queued && vq[0].taken == 0);
    TEST_ASSERT(qnotified == 1 && x_runs == 1 && x_saw == QS + 3 && !x_later.queued);
    TEST_ASSERT(poll(&p, 1, 0) == 0);   /* drained */
    /* caught up: a full ring's worth again, without the loop */
    more = QS - 1;
    post(0);
    t_qnotify(&base, &vq[0]);
    TEST_ASSERT(served == 2 * QS + 3 && !vq[0].again.queued);
    /* stopped, nothing is answered and the loop has nothing to come to */
    more = 0;
    post(0);
    virtio_vq_disable(&base, &vq[0]);
    again_cb(NULL);
    TEST_ASSERT(served == 2 * QS + 3 && vq[0].used == NULL && !vq[0].again.queued);
    ops.qnotify = NULL;
}

int main(void)
{
    test_features();
    test_enable();
    test_chains();
    test_event_idx();
    test_indirect();
    test_used_event();
    test_avail_event();
    test_bad_rings();
    test_again();
    printf("virtio %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
