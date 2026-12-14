/* SPDX-License-Identifier: BSD-3-Clause */
/* virtio-net on vhost-net (devicemodel/hw/virtio_net.c), host-side: what
 * the DM tells vhost at DRIVER_OK, that it stops reading the kicks it
 * gave away, turns vhost's completions into interrupts, forwards a notify
 * that came as an io_req, and takes the rings back on reset. vhost-net
 * itself is an ioctl stand-in; the eventfds are real. */
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <linux/if_tun.h>
#include <linux/vhost.h>
#include <linux/virtio_mmio.h>
#include <linux/virtio_net.h>
#include "host_test.h"
#include "dm.h"
#include "mem.h"
#include "virtio.h"
#include "virtio_net.h"

int tests_run;
int tests_failed;

#define GMEM 0x10000U
#define GPA  0x80000000ULL
static _Alignas(4096) uint8_t gmem[GMEM];

void *paddr_guest2host(struct vmctx *ctx, uint64_t gpa, size_t len)
{
    (void)ctx;
    if (gpa < GPA || gpa - GPA >= GMEM || len > GMEM - (gpa - GPA))
        return NULL;
    return gmem + (gpa - GPA);
}

int vm_set_gsi_irq(struct vmctx *ctx, uint32_t gsi, uint32_t op)
{
    (void)ctx; (void)gsi; (void)op;
    return 0;
}

/* the transport's ioeventfds (queue = data) and irqfd. */
static int kick[2] = { -1, -1 }, irq = -1;
int vm_ioeventfd(struct vmctx *ctx, struct hv_hsm_ioeventfd *a)
{
    (void)ctx;
    kick[a->data] = a->fd;
    return 0;
}
int vm_irqfd(struct vmctx *ctx, struct hv_hsm_irqfd *a)
{
    (void)ctx;
    irq = a->fd;
    return 0;
}

/* the DM's event sources: fd, callback, whether it is waited on (not
 * until enabled, as in dm.c). */
struct src { int fd; void (*cb)(void *); void *arg; int on; };
static struct src src[16];
static int nsrc;
int dm_add_fd(int fd, void (*cb)(void *), void *arg)
{
    src[nsrc++] = (struct src){ fd, cb, arg, 0 };
    return 0;
}
void dm_enable_fd(int fd, int on)
{
    for (int i = 0; i < nsrc; i++)
        if (src[i].fd == fd)
            src[i].on = on;
}
static int watched(int fd)
{
    for (int i = 0; i < nsrc; i++)
        if (src[i].fd == fd)
            return src[i].on;
    return -1;                  /* not a source */
}

/* vhost-net: the fd below, every ioctl logged; one may be made to fail. */
#define VHOST 1000
static uint64_t vfeat = 1ULL << VIRTIO_F_VERSION_1;
static unsigned long fail_req;
static struct call { unsigned long req; uint64_t a[4]; } calls[64];
static int ncalls;
static struct vhost_memory_region region;
static long tap_offload = -1;

int ioctl(int fd, unsigned long req, ...)
{
    va_list ap;
    void *p;

    va_start(ap, req);
    p = va_arg(ap, void *);
    va_end(ap);
    if (fd != VHOST) {
        if (req == TUNSETOFFLOAD) {
            tap_offload = (long)(unsigned long)p;
            return 0;
        }
        return (int)syscall(SYS_ioctl, fd, req, p);
    }
    struct call c = { req, { 0 } };

    if (req == VHOST_GET_FEATURES)
        *(uint64_t *)p = vfeat;
    else if (req == VHOST_SET_FEATURES)
        c.a[0] = *(uint64_t *)p;
    else if (req == VHOST_SET_MEM_TABLE) {
        const struct vhost_memory *m = p;

        c.a[0] = m->nregions;
        region = m->regions[0];
    } else if (req == VHOST_SET_VRING_NUM || req == VHOST_SET_VRING_BASE ||
               req == VHOST_GET_VRING_BASE) {
        const struct vhost_vring_state *s = p;

        c.a[0] = s->index;
        c.a[1] = s->num;
    } else if (req == VHOST_SET_VRING_ADDR) {
        const struct vhost_vring_addr *a = p;

        c.a[0] = a->index;
        c.a[1] = a->desc_user_addr;
        c.a[2] = a->avail_user_addr;
        c.a[3] = a->used_user_addr;
    } else if (req == VHOST_SET_VRING_KICK || req == VHOST_SET_VRING_CALL ||
               req == VHOST_NET_SET_BACKEND) {
        const struct vhost_vring_file *f = p;

        c.a[0] = f->index;
        c.a[1] = (uint64_t)(int64_t)f->fd;
    }
    if (ncalls < 64)
        calls[ncalls++] = c;
    if (req == fail_req) {
        errno = EFAULT;
        return -1;
    }
    return 0;
}

/* the index of the n-th logged call of `req` (from 0), or -1. */
static int nth(unsigned long req, int n)
{
    for (int i = 0; i < ncalls; i++)
        if (calls[i].req == req && n-- == 0)
            return i;
    return -1;
}

/* The count an eventfd holds (0: none), read empty without blocking. */
static uint64_t take(int fd)
{
    uint64_t n = 0;

    (void)fcntl(fd, F_SETFL, O_NONBLOCK);
    return read(fd, &n, sizeof(n)) == (ssize_t)sizeof(n) ? n : 0;
}

#define IPA 0x0b000400ULL
#define QS  32U
static const uint64_t ring_base[2] = { 0x0000, 0x1000 };    /* RX, TX */

static uint64_t rd(uint64_t off)
{
    struct hv_hsm_io_req r = { .dir = HV_HSM_IO_DIR_READ, .addr = IPA + off, .size = 4 };
    TEST_ASSERT(emulate_mem(NULL, &r) == 0);
    return r.value;
}
static void wr(uint64_t off, uint64_t v)
{
    struct hv_hsm_io_req r = { .dir = HV_HSM_IO_DIR_WRITE, .addr = IPA + off, .size = 4, .value = v };
    TEST_ASSERT(emulate_mem(NULL, &r) == 0);
}

#define S_UP (VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER | VIRTIO_CONFIG_S_FEATURES_OK)

/* Reset, negotiate `feat` (low word) and VERSION_1, set up the queues in
 * `queues` (a bit each), then DRIVER_OK. */
static void bring_up(uint32_t feat, unsigned queues)
{
    wr(VIRTIO_MMIO_STATUS, 0);
    wr(VIRTIO_MMIO_STATUS, VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER);
    wr(VIRTIO_MMIO_DRIVER_FEATURES_SEL, 0);
    wr(VIRTIO_MMIO_DRIVER_FEATURES, feat);
    wr(VIRTIO_MMIO_DRIVER_FEATURES_SEL, 1);
    wr(VIRTIO_MMIO_DRIVER_FEATURES, 1);
    wr(VIRTIO_MMIO_STATUS, S_UP);
    for (unsigned q = 0; q < 2; q++) {
        if (!(queues & (1U << q)))
            continue;
        wr(VIRTIO_MMIO_QUEUE_SEL, q);
        wr(VIRTIO_MMIO_QUEUE_NUM, QS);
        wr(VIRTIO_MMIO_QUEUE_DESC_LOW, GPA + ring_base[q]);
        wr(VIRTIO_MMIO_QUEUE_AVAIL_LOW, GPA + ring_base[q] + 0x200);
        wr(VIRTIO_MMIO_QUEUE_USED_LOW, GPA + ring_base[q] + 0x400);
        wr(VIRTIO_MMIO_QUEUE_DESC_HIGH, (GPA + ring_base[q]) >> 32);
        wr(VIRTIO_MMIO_QUEUE_AVAIL_HIGH, (GPA + ring_base[q]) >> 32);
        wr(VIRTIO_MMIO_QUEUE_USED_HIGH, (GPA + ring_base[q]) >> 32);
        wr(VIRTIO_MMIO_QUEUE_READY, 1);
    }
    ncalls = 0;
    wr(VIRTIO_MMIO_STATUS, S_UP | VIRTIO_CONFIG_S_DRIVER_OK);
}

int main(void)
{
    static struct vmctx ctx = { .fd = -1, .vmid = 2, .abi_minor = 6,
                                .ram = gmem, .ram_gpa = GPA, .ram_size = GMEM };
    struct virtio_where w = { .ipa = IPA, .irq = 99, .slot = -1, .eventfds = 1 };
    int tap = 77, call = -1;

    /* refused: vhost without VERSION_1, or no ioeventfds to give it. */
    vfeat = 0;
    TEST_ASSERT(virtio_net_init(&ctx, &(struct virtio_where){ .ipa = IPA + 0x1000, .irq = 90,
                                .slot = -1, .eventfds = 1 }, tap, VHOST) == -ENOTSUP);
    TEST_ASSERT(nth(VHOST_SET_OWNER, 0) == 0);
    vfeat = (1ULL << VIRTIO_F_VERSION_1) | (1ULL << VIRTIO_RING_F_EVENT_IDX) |
            (1ULL << VIRTIO_NET_F_MRG_RXBUF);
    TEST_ASSERT(virtio_net_init(&ctx, &(struct virtio_where){ .ipa = IPA + 0x2000, .irq = 91,
                                .slot = -1 }, tap, VHOST) == -ENOTSUP);

    /* set up: owned, its completion eventfd watched, the tap not (vhost
     * reads it), and the transport's two kicks no longer the DM's. */
    nsrc = 0;
    ncalls = 0;
    TEST_ASSERT(virtio_net_init(&ctx, &w, tap, VHOST) == 0);
    TEST_ASSERT(nth(VHOST_SET_OWNER, 0) == 0 && nth(VHOST_GET_FEATURES, 0) == 1);
    TEST_ASSERT(watched(tap) == -1);
    TEST_ASSERT(kick[0] >= 0 && kick[1] >= 0 && irq >= 0);
    TEST_ASSERT(watched(kick[0]) == 0 && watched(kick[1]) == 0);
    for (int i = 0; i < nsrc; i++)
        if (src[i].fd != kick[0] && src[i].fd != kick[1])
            call = src[i].fd;
    TEST_ASSERT(call >= 0 && watched(call) == 1);
    TEST_ASSERT(ncalls == 2);                   /* nothing else before DRIVER_OK */
    wr(VIRTIO_MMIO_DEVICE_FEATURES_SEL, 0);
    TEST_ASSERT(rd(VIRTIO_MMIO_DEVICE_FEATURES) & (1U << VIRTIO_NET_F_MRG_RXBUF));
    TEST_ASSERT(!(rd(VIRTIO_MMIO_DEVICE_FEATURES) & (1U << VIRTIO_RING_F_EVENT_IDX)));

    /* DRIVER_OK without FEATURES_OK: the driver's bits were never
     * checked, so vhost gets nothing. */
    wr(VIRTIO_MMIO_STATUS, VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER |
                           VIRTIO_CONFIG_S_DRIVER_OK);
    TEST_ASSERT(ncalls == 2);

    /* DRIVER_OK: features (the ring ones vhost has: VERSION_1, not the
     * offloads, which are the tap's), memory, then per queue the ring
     * where the DM maps it, the kick, the one call, the tap. */
    bring_up((1U << VIRTIO_NET_F_CSUM) | (1U << VIRTIO_NET_F_GUEST_CSUM) |
             (1U << VIRTIO_NET_F_MRG_RXBUF), 3);
    TEST_ASSERT(calls[0].req == VHOST_SET_FEATURES &&
                calls[0].a[0] == ((1ULL << VIRTIO_F_VERSION_1) | (1ULL << VIRTIO_NET_F_MRG_RXBUF)));
    TEST_ASSERT(calls[1].req == VHOST_SET_MEM_TABLE && calls[1].a[0] == 1);
    TEST_ASSERT(region.guest_phys_addr == GPA && region.memory_size == GMEM &&
                region.userspace_addr == (uintptr_t)gmem);
    TEST_ASSERT(tap_offload == TUN_F_CSUM);     /* the guest's receive offload, still the tap's */
    TEST_ASSERT(ncalls == 2 + 2 * 6);
    for (unsigned q = 0; q < 2; q++) {
        const struct call *c = &calls[2 + 6 * q];
        uintptr_t r = (uintptr_t)gmem + ring_base[q];

        TEST_ASSERT(c[0].req == VHOST_SET_VRING_NUM && c[0].a[0] == q && c[0].a[1] == QS);
        TEST_ASSERT(c[1].req == VHOST_SET_VRING_BASE && c[1].a[0] == q && c[1].a[1] == 0);
        TEST_ASSERT(c[2].req == VHOST_SET_VRING_ADDR && c[2].a[0] == q && c[2].a[1] == r &&
                    c[2].a[2] == r + 0x200 && c[2].a[3] == r + 0x400);
        TEST_ASSERT(c[3].req == VHOST_SET_VRING_KICK && c[3].a[0] == q && c[3].a[1] == (uint64_t)kick[q]);
        TEST_ASSERT(c[4].req == VHOST_SET_VRING_CALL && c[4].a[0] == q && c[4].a[1] == (uint64_t)call);
        TEST_ASSERT(c[5].req == VHOST_NET_SET_BACKEND && c[5].a[0] == q && c[5].a[1] == (uint64_t)tap);
    }
    /* DRIVER_OK written again: no second setup. */
    ncalls = 0;
    wr(VIRTIO_MMIO_STATUS, S_UP | VIRTIO_CONFIG_S_DRIVER_OK);
    TEST_ASSERT(ncalls == 0);

    /* vhost used a ring: the DM raises the queue interrupt, once per
     * signal it reads. */
    const uint64_t one = 1;
    void (*cb)(void *) = NULL;

    for (int i = 0; i < nsrc; i++)
        if (src[i].fd == call)
            cb = src[i].cb;
    TEST_ASSERT(cb != NULL);
    TEST_ASSERT(write(call, &one, sizeof(one)) == sizeof(one));
    cb(NULL);
    TEST_ASSERT(take(irq) == 1 && rd(VIRTIO_MMIO_INTERRUPT_STATUS) == 1);
    wr(VIRTIO_MMIO_INTERRUPT_ACK, 1);
    cb(NULL);                                   /* nothing pending: no interrupt */
    TEST_ASSERT(take(irq) == 0);

    /* a QueueNotify that came as an io_req goes on to vhost; the DM
     * touches neither ring. */
    take(kick[0]);
    take(kick[1]);
    wr(VIRTIO_MMIO_QUEUE_NOTIFY, 1);
    wr(VIRTIO_MMIO_QUEUE_NOTIFY, 0);
    TEST_ASSERT(take(kick[1]) == 1 && take(kick[0]) == 1);
    TEST_ASSERT(((struct vring_used *)(gmem + ring_base[1] + 0x400))->idx == 0);

    /* reset: both backends gone and the rings stopped; a notify then
     * reaches nobody. */
    ncalls = 0;
    wr(VIRTIO_MMIO_STATUS, 0);
    TEST_ASSERT(tap_offload == 0);
    TEST_ASSERT(nth(VHOST_NET_SET_BACKEND, 0) >= 0 && nth(VHOST_NET_SET_BACKEND, 1) >= 0);
    TEST_ASSERT(calls[nth(VHOST_NET_SET_BACKEND, 0)].a[1] == (uint64_t)-1 &&
                calls[nth(VHOST_NET_SET_BACKEND, 1)].a[1] == (uint64_t)-1);
    TEST_ASSERT(calls[nth(VHOST_NET_SET_BACKEND, 0)].a[0] != calls[nth(VHOST_NET_SET_BACKEND, 1)].a[0]);
    TEST_ASSERT(nth(VHOST_GET_VRING_BASE, 1) >= 0);
    ncalls = 0;
    wr(VIRTIO_MMIO_STATUS, 0);                  /* again: nothing more to stop */
    TEST_ASSERT(ncalls == 0);
    /* one vhost signalled just before the reset: drained, no interrupt */
    TEST_ASSERT(write(call, &one, sizeof(one)) == sizeof(one));
    cb(NULL);
    TEST_ASSERT(take(irq) == 0 && take(call) == 0 && rd(VIRTIO_MMIO_INTERRUPT_STATUS) == 0);

    /* up again after the reset: set up anew. */
    bring_up(0, 3);
    TEST_ASSERT(nth(VHOST_NET_SET_BACKEND, 1) >= 0 && calls[nth(VHOST_NET_SET_BACKEND, 1)].a[1] == (uint64_t)tap);
    wr(VIRTIO_MMIO_STATUS, 0);

    /* vhost refuses a ring: it is stopped, the device left to the reset. */
    fail_req = VHOST_SET_VRING_ADDR;
    bring_up(0, 3);
    fail_req = 0;
    TEST_ASSERT(nth(VHOST_SET_VRING_ADDR, 1) == -1);       /* gave up at the first */
    TEST_ASSERT(nth(VHOST_NET_SET_BACKEND, 0) >= 0 &&
                calls[nth(VHOST_NET_SET_BACKEND, 0)].a[1] == (uint64_t)-1);
    take(kick[0]);
    wr(VIRTIO_MMIO_QUEUE_NOTIFY, 0);
    TEST_ASSERT(take(kick[0]) == 0);
    ncalls = 0;
    wr(VIRTIO_MMIO_STATUS, 0);
    TEST_ASSERT(ncalls == 0);                   /* not running: nothing to stop */

    /* DRIVER_OK with the TX queue never set up: no backend for either. */
    bring_up(0, 1);
    TEST_ASSERT(nth(VHOST_NET_SET_BACKEND, 0) >= 0 &&
                calls[nth(VHOST_NET_SET_BACKEND, 0)].a[1] == (uint64_t)-1);
    for (int i = 0; i < ncalls; i++)
        TEST_ASSERT(calls[i].req != VHOST_NET_SET_BACKEND || calls[i].a[1] == (uint64_t)-1);

    printf("virtio_vhost %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
