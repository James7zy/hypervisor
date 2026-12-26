/* SPDX-License-Identifier: BSD-3-Clause */
/* virtio-net on vhost-net (devicemodel/hw/virtio_net.c, vhost.c) and
 * virtio-vsock on vhost-vsock (virtio_vsock.c), host-side: what
 * the DM tells vhost at DRIVER_OK, that it stops reading the kicks it
 * gave away, turns vhost's completions into interrupts, forwards a notify
 * that came as an io_req, takes the rings back on reset, and tells the
 * driver the device needs a reset when vhost will not start. Each ring
 * has its own completion eventfd, which interrupts that ring's queue.
 * vhost-net itself is an ioctl stand-in; the eventfds are real. */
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
#include "virtio_vsock.h"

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

static int pulses[128];                 /* SET_IRQLINE calls per line */
int vm_set_gsi_irq(struct vmctx *ctx, uint32_t gsi, uint32_t op)
{
    (void)ctx; (void)op;
    if (gsi < 128)
        pulses[gsi]++;
    return 0;
}

/* the transport's ioeventfds (queue = data) and irqfd: the NIC's, and
 * the socket device's at VIPA on line VIRQ. */
#define VIPA 0x0b000600ULL
#define VIRQ 97U
static int kick[3] = { -1, -1, -1 }, irq = -1, vkick[3] = { -1, -1, -1 }, virq = -1;
int vm_ioeventfd(struct vmctx *ctx, struct hv_hsm_ioeventfd *a)
{
    (void)ctx;
    (a->addr == VIPA + VIRTIO_MMIO_QUEUE_NOTIFY ? vkick : kick)[a->data] = a->fd;
    return 0;
}
int vm_irqfd(struct vmctx *ctx, struct hv_hsm_irqfd *a)
{
    (void)ctx;
    *(a->virq == VIRQ ? &virq : &irq) = a->fd;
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
static struct src *source(int fd)
{
    for (int i = 0; i < nsrc; i++)
        if (src[i].fd == fd)
            return &src[i];
    return NULL;
}
/* The sources that are none of `kicks` (n of them): the completion
 * eventfds, how many. */
static int others(const int *kicks, int n)
{
    int c = 0;

    for (int i = 0; i < nsrc; i++) {
        int k = 0;

        while (k < n && src[i].fd != kicks[k])
            k++;
        c += k == n;
    }
    return c;
}

/* The queue the DM interrupted last (-1: none since cleared), seen
 * through -Wl,--wrap=vq_interrupt. */
static int irq_vq = -1;
void __real_vq_interrupt(struct virtio_base *base, struct virtio_vq_info *vq);
void __wrap_vq_interrupt(struct virtio_base *base, struct virtio_vq_info *vq);
void __wrap_vq_interrupt(struct virtio_base *base, struct virtio_vq_info *vq)
{
    irq_vq = (int)(vq - base->queues);
    __real_vq_interrupt(base, vq);
}

/* vhost-net: the fd below, every ioctl logged; one may be made to fail. */
#define VHOST 1000
#define VSOCK 1001                      /* vhost-vsock */
static uint64_t vfeat = 1ULL << VIRTIO_F_VERSION_1;
static unsigned long fail_req;
static struct call { unsigned long req; uint64_t a[4]; } calls[64];
static int ncalls;
static struct vhost_memory_region region;
static long tap_offload = -1;
static uint16_t ring_pos[2];            /* what GET_VRING_BASE reports per ring */

int ioctl(int fd, unsigned long req, ...)
{
    va_list ap;
    void *p;

    va_start(ap, req);
    p = va_arg(ap, void *);
    va_end(ap);
    if (fd != VHOST && fd != VSOCK) {
        if (req == TUNSETOFFLOAD) {
            tap_offload = (long)(unsigned long)p;
            return 0;
        }
        return (int)syscall(SYS_ioctl, fd, req, p);
    }
    struct call c = { req, { 0 } };

    if (req == VHOST_GET_FEATURES)
        *(uint64_t *)p = vfeat;
    else if (req == VHOST_SET_FEATURES || req == VHOST_VSOCK_SET_GUEST_CID)
        c.a[0] = *(uint64_t *)p;
    else if (req == VHOST_VSOCK_SET_RUNNING)
        c.a[0] = (uint64_t)*(int *)p;
    else if (req == VHOST_SET_MEM_TABLE) {
        const struct vhost_memory *m = p;

        c.a[0] = m->nregions;
        region = m->regions[0];
    } else if (req == VHOST_SET_VRING_NUM || req == VHOST_SET_VRING_BASE ||
               req == VHOST_GET_VRING_BASE) {
        const struct vhost_vring_state *s = p;

        c.a[0] = s->index;
        c.a[1] = s->num;
        if (req == VHOST_GET_VRING_BASE && s->index < 2)
            ((struct vhost_vring_state *)p)->num = ring_pos[s->index];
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

/* Interrupts on a device's line since the last look, whichever way they
 * went out: its irqfd or a SET_IRQLINE call. */
static uint64_t irqs(int fd, uint32_t gsi)
{
    uint64_t n = take(fd) + (uint64_t)pulses[gsi];

    pulses[gsi] = 0;
    return n;
}

#define IPA 0x0b000400ULL
#define QS  32U
static const uint64_t ring_base[3] = { 0x0000, 0x1000, 0x2000 };    /* rx, tx, (event) */
static uint64_t dev_ipa = IPA;          /* the device rd() and wr() reach */

static uint64_t rd(uint64_t off)
{
    struct hv_hsm_io_req r = { .dir = HV_HSM_IO_DIR_READ, .addr = dev_ipa + off, .size = 4 };
    TEST_ASSERT(emulate_mem(NULL, &r) == 0);
    return r.value;
}
static void wr(uint64_t off, uint64_t v)
{
    struct hv_hsm_io_req r = { .dir = HV_HSM_IO_DIR_WRITE, .addr = dev_ipa + off, .size = 4, .value = v };
    TEST_ASSERT(emulate_mem(NULL, &r) == 0);
}

#define S_UP (VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER | VIRTIO_CONFIG_S_FEATURES_OK)
#define S_LIVE (S_UP | VIRTIO_CONFIG_S_DRIVER_OK)
#define NIRQ 99U                        /* the NIC's line */

/* vhost would not start (virtio 1.x 2.1.2): the device reads NEEDS_RESET,
 * InterruptStatus the configuration change alone, and the line went out
 * once; a status-0 write then clears both. */
static void needs_reset_seen(int fd, uint32_t gsi)
{
    TEST_ASSERT(rd(VIRTIO_MMIO_STATUS) == (S_LIVE | VIRTIO_CONFIG_S_NEEDS_RESET));
    TEST_ASSERT(rd(VIRTIO_MMIO_INTERRUPT_STATUS) == VIRTIO_MMIO_INT_CONFIG);
    TEST_ASSERT(irqs(fd, gsi) == 1);
}
static void reset_clears(void)
{
    wr(VIRTIO_MMIO_STATUS, 0);
    TEST_ASSERT(rd(VIRTIO_MMIO_STATUS) == 0 && rd(VIRTIO_MMIO_INTERRUPT_STATUS) == 0);
}

/* The n-th SET_VRING_BASE logged sets ring q to `pos`. */
static int set_base(int n, unsigned q, unsigned pos)
{
    int i = nth(VHOST_SET_VRING_BASE, n);

    return i >= 0 && calls[i].a[0] == q && calls[i].a[1] == pos;
}

/* The interrupts a completion signalled on ring q's eventfd `fd` raised,
 * each for queue q. */
static int completes(unsigned q, int fd, int irqfd)
{
    const uint64_t one = 1;
    struct src *s = source(fd);
    int n;

    if (s == NULL || write(fd, &one, sizeof(one)) != (ssize_t)sizeof(one))
        return -1;
    irq_vq = -1;
    s->cb(s->arg);
    wr(VIRTIO_MMIO_INTERRUPT_ACK, 1);
    n = (int)take(irqfd);
    TEST_ASSERT(n == 0 || irq_vq == (int)q);
    return n;
}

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
    for (unsigned q = 0; q < 3; q++) {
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
    struct virtio_where w = { .ipa = IPA, .irq = NIRQ, .slot = -1, .eventfds = 1 };
    int tap = 77, nc[2] = { -1, -1 };  /* each ring's completion eventfd */

    /* refused: vhost without VERSION_1, or no ioeventfds to give it. */
    vfeat = 0;
    TEST_ASSERT(virtio_net_init(&ctx, &(struct virtio_where){ .ipa = IPA + 0x1000, .irq = 90,
                                .slot = -1, .eventfds = 1 }, tap, VHOST) == -ENOTSUP);
    TEST_ASSERT(nth(VHOST_SET_OWNER, 0) == 0);
    vfeat = (1ULL << VIRTIO_F_VERSION_1) | (1ULL << VIRTIO_RING_F_EVENT_IDX) |
            (1ULL << VIRTIO_NET_F_MRG_RXBUF);
    TEST_ASSERT(virtio_net_init(&ctx, &(struct virtio_where){ .ipa = IPA + 0x2000, .irq = 91,
                                .slot = -1 }, tap, VHOST) == -ENOTSUP);

    /* set up: owned, a completion eventfd per ring watched, the tap not
     * (vhost reads it), and the transport's two kicks no longer the DM's. */
    nsrc = 0;
    ncalls = 0;
    TEST_ASSERT(virtio_net_init(&ctx, &w, tap, VHOST) == 0);
    TEST_ASSERT(nth(VHOST_SET_OWNER, 0) == 0 && nth(VHOST_GET_FEATURES, 0) == 1);
    TEST_ASSERT(watched(tap) == -1);
    TEST_ASSERT(kick[0] >= 0 && kick[1] >= 0 && irq >= 0);
    TEST_ASSERT(watched(kick[0]) == 0 && watched(kick[1]) == 0);
    TEST_ASSERT(others(kick, 2) == 2);
    TEST_ASSERT(ncalls == 2);                   /* nothing else before DRIVER_OK */
    wr(VIRTIO_MMIO_DEVICE_FEATURES_SEL, 0);
    /* the ring features as vhost has them: EVENT_IDX, not INDIRECT_DESC */
    TEST_ASSERT(rd(VIRTIO_MMIO_DEVICE_FEATURES) & (1U << VIRTIO_NET_F_MRG_RXBUF));
    TEST_ASSERT(rd(VIRTIO_MMIO_DEVICE_FEATURES) & (1U << VIRTIO_RING_F_EVENT_IDX));
    TEST_ASSERT(!(rd(VIRTIO_MMIO_DEVICE_FEATURES) & (1U << VIRTIO_RING_F_INDIRECT_DESC)));

    /* DRIVER_OK without FEATURES_OK: the driver's bits were never
     * checked, so vhost gets nothing. */
    wr(VIRTIO_MMIO_STATUS, VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER |
                           VIRTIO_CONFIG_S_DRIVER_OK);
    TEST_ASSERT(ncalls == 2);
    /* not a failure: vhost was not asked to start */
    TEST_ASSERT(!(rd(VIRTIO_MMIO_STATUS) & VIRTIO_CONFIG_S_NEEDS_RESET));

    /* DRIVER_OK: features (the ring ones vhost has: VERSION_1, EVENT_IDX,
     * not the offloads, which are the tap's), memory, then per queue the
     * ring where the DM maps it, the kick, the ring's own call, the tap. */
    bring_up((1U << VIRTIO_NET_F_CSUM) | (1U << VIRTIO_NET_F_GUEST_CSUM) |
             (1U << VIRTIO_NET_F_MRG_RXBUF) | (1U << VIRTIO_RING_F_EVENT_IDX), 3);
    /* started: no reset asked for, no interrupt */
    TEST_ASSERT(rd(VIRTIO_MMIO_STATUS) == S_LIVE && irqs(irq, NIRQ) == 0);
    TEST_ASSERT(calls[0].req == VHOST_SET_FEATURES &&
                calls[0].a[0] == ((1ULL << VIRTIO_F_VERSION_1) | (1ULL << VIRTIO_NET_F_MRG_RXBUF) |
                                  (1ULL << VIRTIO_RING_F_EVENT_IDX)));
    TEST_ASSERT(calls[1].req == VHOST_SET_MEM_TABLE && calls[1].a[0] == 1);
    TEST_ASSERT(region.guest_phys_addr == GPA && region.memory_size == GMEM &&
                region.userspace_addr == (uintptr_t)gmem);
    TEST_ASSERT(tap_offload == TUN_F_CSUM);     /* the guest's receive offload, still the tap's */
    TEST_ASSERT(ncalls == 2 + 2 * 5 + 2);
    for (unsigned q = 0; q < 2; q++) {
        const struct call *c = &calls[2 + 5 * q];
        uintptr_t r = (uintptr_t)gmem + ring_base[q];

        TEST_ASSERT(c[0].req == VHOST_SET_VRING_NUM && c[0].a[0] == q && c[0].a[1] == QS);
        TEST_ASSERT(c[1].req == VHOST_SET_VRING_BASE && c[1].a[0] == q && c[1].a[1] == 0);
        TEST_ASSERT(c[2].req == VHOST_SET_VRING_ADDR && c[2].a[0] == q && c[2].a[1] == r &&
                    c[2].a[2] == r + 0x200 && c[2].a[3] == r + 0x400);
        TEST_ASSERT(c[3].req == VHOST_SET_VRING_KICK && c[3].a[0] == q && c[3].a[1] == (uint64_t)kick[q]);
        TEST_ASSERT(c[4].req == VHOST_SET_VRING_CALL && c[4].a[0] == q && watched((int)c[4].a[1]) == 1);
        nc[q] = (int)c[4].a[1];
        /* the tap as backend once both rings are vhost's */
        TEST_ASSERT(calls[12 + q].req == VHOST_NET_SET_BACKEND && calls[12 + q].a[0] == q &&
                    calls[12 + q].a[1] == (uint64_t)tap);
    }
    TEST_ASSERT(nc[0] != nc[1]);
    /* DRIVER_OK written again: no second setup. */
    ncalls = 0;
    wr(VIRTIO_MMIO_STATUS, S_UP | VIRTIO_CONFIG_S_DRIVER_OK);
    TEST_ASSERT(ncalls == 0);

    /* vhost used a ring: the DM raises that ring's queue interrupt, once
     * per signal it reads. */
    const uint64_t one = 1;

    for (unsigned q = 0; q < 2; q++) {
        struct src *s = source(nc[q]);

        TEST_ASSERT(s != NULL);
        if (s == NULL)
            continue;
        irq_vq = -1;
        TEST_ASSERT(write(nc[q], &one, sizeof(one)) == sizeof(one));
        s->cb(s->arg);                          /* the arg dm.c hands back */
        TEST_ASSERT(take(irq) == 1 && rd(VIRTIO_MMIO_INTERRUPT_STATUS) == 1);
        TEST_ASSERT(irq_vq == (int)q);
        wr(VIRTIO_MMIO_INTERRUPT_ACK, 1);
        s->cb(s->arg);                          /* nothing pending: no interrupt */
        TEST_ASSERT(take(irq) == 0);
    }

    /* a QueueNotify that came as an io_req goes on to vhost; the DM
     * touches neither ring. */
    take(kick[0]);
    take(kick[1]);
    wr(VIRTIO_MMIO_QUEUE_NOTIFY, 1);
    wr(VIRTIO_MMIO_QUEUE_NOTIFY, 0);
    TEST_ASSERT(take(kick[1]) == 1 && take(kick[0]) == 1);
    TEST_ASSERT(((struct vring_used *)(gmem + ring_base[1] + 0x400))->idx == 0);

    /* The driver clears DRIVER_OK without a reset (FEATURES_OK stays): vhost
     * stops as on a reset -- no backend first, then each ring's position
     * read back and kept -- and its completions raise nothing. DRIVER_OK
     * again starts it from those positions; a second clear while stopped
     * has nothing to stop. Neither ring's completion interrupts while
     * stopped. */
    ring_pos[0] = 5;
    ring_pos[1] = 9;
    ncalls = 0;
    wr(VIRTIO_MMIO_STATUS, S_UP);
    TEST_ASSERT(rd(VIRTIO_MMIO_STATUS) == S_UP);
    TEST_ASSERT(nth(VHOST_NET_SET_BACKEND, 1) >= 0 &&
                calls[nth(VHOST_NET_SET_BACKEND, 0)].a[1] == (uint64_t)-1 &&
                calls[nth(VHOST_NET_SET_BACKEND, 1)].a[1] == (uint64_t)-1);
    TEST_ASSERT(nth(VHOST_GET_VRING_BASE, 1) >= 0 &&
                nth(VHOST_NET_SET_BACKEND, 1) < nth(VHOST_GET_VRING_BASE, 0));
    TEST_ASSERT(completes(0, nc[0], irq) == 0 && completes(1, nc[1], irq) == 0);
    ncalls = 0;
    wr(VIRTIO_MMIO_STATUS, S_UP);
    TEST_ASSERT(ncalls == 0);
    wr(VIRTIO_MMIO_STATUS, S_LIVE);
    TEST_ASSERT(rd(VIRTIO_MMIO_STATUS) == S_LIVE && ncalls == 2 + 2 * 5 + 2);
    TEST_ASSERT(set_base(0, 0, 5) && set_base(1, 1, 9));
    TEST_ASSERT(calls[13].req == VHOST_NET_SET_BACKEND && calls[13].a[1] == (uint64_t)tap);
    TEST_ASSERT(completes(0, nc[0], irq) == 1 && completes(1, nc[1], irq) == 1);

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
    /* no backend first: then vhost touches neither ring */
    TEST_ASSERT(nth(VHOST_NET_SET_BACKEND, 1) < nth(VHOST_GET_VRING_BASE, 0));
    ncalls = 0;
    wr(VIRTIO_MMIO_STATUS, 0);                  /* again: nothing more to stop */
    TEST_ASSERT(ncalls == 0);
    /* each ring vhost signalled just before the reset: drained, no
     * interrupt */
    for (unsigned q = 0; q < 2; q++) {
        TEST_ASSERT(completes(q, nc[q], irq) == 0);
        TEST_ASSERT(take(nc[q]) == 0 && rd(VIRTIO_MMIO_INTERRUPT_STATUS) == 0);
    }

    /* up again after the reset: set up anew, every ring from 0 (the
     * positions vhost gave back on the reset's stop went with it). */
    bring_up(0, 3);
    TEST_ASSERT(nth(VHOST_NET_SET_BACKEND, 1) >= 0 && calls[nth(VHOST_NET_SET_BACKEND, 1)].a[1] == (uint64_t)tap);
    TEST_ASSERT(set_base(0, 0, 0) && set_base(1, 1, 0));
    ring_pos[0] = ring_pos[1] = 0;
    wr(VIRTIO_MMIO_STATUS, 0);

    /* One ring stopped (QUEUE_READY 0) while vhost runs: vhost lets go of
     * both, as on a reset, and their completions raise nothing; the other
     * ring stopped next has nothing more to stop. */
    bring_up(0, 3);
    ncalls = 0;
    wr(VIRTIO_MMIO_QUEUE_SEL, 1);
    wr(VIRTIO_MMIO_QUEUE_READY, 0);
    TEST_ASSERT(nth(VHOST_NET_SET_BACKEND, 1) >= 0 &&
                calls[nth(VHOST_NET_SET_BACKEND, 0)].a[1] == (uint64_t)-1 &&
                calls[nth(VHOST_NET_SET_BACKEND, 1)].a[1] == (uint64_t)-1);
    TEST_ASSERT(nth(VHOST_GET_VRING_BASE, 1) >= 0);
    TEST_ASSERT(completes(0, nc[0], irq) == 0 && completes(1, nc[1], irq) == 0);
    ncalls = 0;
    wr(VIRTIO_MMIO_QUEUE_SEL, 0);
    wr(VIRTIO_MMIO_QUEUE_READY, 0);
    TEST_ASSERT(ncalls == 0);
    /* both enabled again and the status written: vhost starts again */
    for (unsigned q = 0; q < 2; q++) {
        wr(VIRTIO_MMIO_QUEUE_SEL, q);
        wr(VIRTIO_MMIO_QUEUE_READY, 1);
    }
    wr(VIRTIO_MMIO_STATUS, S_LIVE);
    TEST_ASSERT(nth(VHOST_NET_SET_BACKEND, 1) >= 0 &&
                calls[nth(VHOST_NET_SET_BACKEND, 1)].a[1] == (uint64_t)tap);
    wr(VIRTIO_MMIO_STATUS, 0);

    /* vhost refuses a ring: it is stopped, the device left to the reset,
     * which the driver is told it needs. */
    (void)irqs(irq, NIRQ);
    fail_req = VHOST_SET_VRING_ADDR;
    bring_up(0, 3);
    fail_req = 0;
    needs_reset_seen(irq, NIRQ);
    TEST_ASSERT(nth(VHOST_SET_VRING_ADDR, 1) == -1);       /* gave up at the first */
    TEST_ASSERT(nth(VHOST_NET_SET_BACKEND, 0) >= 0 &&
                calls[nth(VHOST_NET_SET_BACKEND, 0)].a[1] == (uint64_t)-1);
    take(kick[0]);
    wr(VIRTIO_MMIO_QUEUE_NOTIFY, 0);
    TEST_ASSERT(take(kick[0]) == 0);
    /* No retry until the reset: DRIVER_OK written again reaches no vhost. */
    ncalls = 0;
    wr(VIRTIO_MMIO_STATUS, S_LIVE);
    TEST_ASSERT(ncalls == 0 && rd(VIRTIO_MMIO_STATUS) == (S_LIVE | VIRTIO_CONFIG_S_NEEDS_RESET));
    reset_clears();
    TEST_ASSERT(ncalls == 0);                   /* not running: nothing to stop */
    /* after the reset it starts as ever, the bit gone */
    bring_up(0, 3);
    TEST_ASSERT(nth(VHOST_NET_SET_BACKEND, 1) >= 0 &&
                calls[nth(VHOST_NET_SET_BACKEND, 1)].a[1] == (uint64_t)tap);
    TEST_ASSERT(rd(VIRTIO_MMIO_STATUS) == S_LIVE && irqs(irq, NIRQ) == 0);

    /* vhost-net will not take the tap: both backends dropped again, the
     * rings taken back, the driver told. */
    fail_req = VHOST_NET_SET_BACKEND;
    bring_up(0, 3);
    fail_req = 0;
    TEST_ASSERT(nth(VHOST_NET_SET_BACKEND, 2) >= 0 &&
                calls[nth(VHOST_NET_SET_BACKEND, 2)].a[1] == (uint64_t)-1);
    TEST_ASSERT(nth(VHOST_GET_VRING_BASE, 1) >= 0);
    needs_reset_seen(irq, NIRQ);
    ncalls = 0;
    reset_clears();
    TEST_ASSERT(ncalls == 0);

    /* DRIVER_OK with the TX queue never set up: no backend for either,
     * and the driver told. */
    bring_up(0, 1);
    TEST_ASSERT(nth(VHOST_NET_SET_BACKEND, 0) >= 0 &&
                calls[nth(VHOST_NET_SET_BACKEND, 0)].a[1] == (uint64_t)-1);
    for (int i = 0; i < ncalls; i++)
        TEST_ASSERT(calls[i].req != VHOST_NET_SET_BACKEND || calls[i].a[1] == (uint64_t)-1);
    needs_reset_seen(irq, NIRQ);
    reset_clears();

    /* virtio-vsock: refused with a reserved CID, one the kernel will
     * not give (another VM's), or no ioeventfds. */
    struct virtio_where vw = { .ipa = VIPA, .irq = VIRQ, .slot = -1, .eventfds = 1 };
    const uint64_t bad[] = { 0, 1, 2, 0xFFFFFFFFULL };

    for (unsigned i = 0; i < 4; i++)
        TEST_ASSERT(virtio_vsock_init(&ctx, &vw, bad[i], VSOCK) == -EINVAL);
    fail_req = VHOST_VSOCK_SET_GUEST_CID;
    TEST_ASSERT(virtio_vsock_init(&ctx, &(struct virtio_where){ .ipa = VIPA + 0x1000, .irq = 92,
                                  .slot = -1, .eventfds = 1 }, 3, VSOCK) == -EFAULT);
    fail_req = 0;
    TEST_ASSERT(virtio_vsock_init(&ctx, &(struct virtio_where){ .ipa = VIPA + 0x2000, .irq = 93,
                                  .slot = -1 }, 3, VSOCK) == -ENOTSUP);

    /* set up with CID 7: owned, the CID given, the CID in the config
     * space, VERSION_1 alone offered; rx and tx kicks vhost's, the event
     * queue's still the DM's, a completion eventfd per vhost ring watched. */
    int vc[2] = { -1, -1 };

    nsrc = 0;
    ncalls = 0;
    vfeat = (1ULL << VIRTIO_F_VERSION_1) | (1ULL << VIRTIO_RING_F_EVENT_IDX);
    TEST_ASSERT(virtio_vsock_init(&ctx, &vw, 7, VSOCK) == 0);
    TEST_ASSERT(virtio_vsock_init(&ctx, &vw, 8, VSOCK) == -EBUSY);
    TEST_ASSERT(ncalls == 3 && calls[0].req == VHOST_SET_OWNER && calls[1].req == VHOST_GET_FEATURES &&
                calls[2].req == VHOST_VSOCK_SET_GUEST_CID && calls[2].a[0] == 7);
    dev_ipa = VIPA;
    TEST_ASSERT(rd(VIRTIO_MMIO_DEVICE_ID) == 19);
    TEST_ASSERT(rd(VIRTIO_MMIO_CONFIG) == 7 && rd(VIRTIO_MMIO_CONFIG + 4) == 0);
    wr(VIRTIO_MMIO_DEVICE_FEATURES_SEL, 0);
    TEST_ASSERT(rd(VIRTIO_MMIO_DEVICE_FEATURES) == 0);
    wr(VIRTIO_MMIO_DEVICE_FEATURES_SEL, 1);
    TEST_ASSERT(rd(VIRTIO_MMIO_DEVICE_FEATURES) == 1);
    TEST_ASSERT(watched(vkick[0]) == 0 && watched(vkick[1]) == 0 && watched(vkick[2]) == 1);
    TEST_ASSERT(others(vkick, 3) == 2);

    /* DRIVER_OK: rx and tx to vhost (5 ring ioctls each), then running;
     * nothing about the event queue. */
    memset(gmem, 0, 0x3000);
    bring_up(0, 7);
    TEST_ASSERT(rd(VIRTIO_MMIO_STATUS) == S_LIVE && irqs(virq, VIRQ) == 0);
    TEST_ASSERT(calls[0].req == VHOST_SET_FEATURES && calls[0].a[0] == 1ULL << VIRTIO_F_VERSION_1);
    TEST_ASSERT(calls[1].req == VHOST_SET_MEM_TABLE);
    TEST_ASSERT(ncalls == 2 + 2 * 5 + 1);
    for (unsigned q = 0; q < 2; q++) {
        const struct call *c = &calls[2 + 5 * q];

        TEST_ASSERT(c[0].a[0] == q && c[3].req == VHOST_SET_VRING_KICK &&
                    c[3].a[1] == (uint64_t)vkick[q]);
        TEST_ASSERT(c[4].req == VHOST_SET_VRING_CALL && c[4].a[0] == q && watched((int)c[4].a[1]) == 1);
        vc[q] = (int)c[4].a[1];
    }
    TEST_ASSERT(vc[0] != vc[1]);
    TEST_ASSERT(calls[12].req == VHOST_VSOCK_SET_RUNNING && calls[12].a[0] == 1);

    /* a completion on each ring: one interrupt on its line, for that
     * ring's queue; an io_req notify of rx goes to vhost, one of the event
     * queue nowhere. */
    for (unsigned q = 0; q < 2; q++)
        TEST_ASSERT(completes(q, vc[q], virq) == 1);
    take(vkick[0]);
    take(vkick[2]);
    wr(VIRTIO_MMIO_QUEUE_NOTIFY, 0);
    wr(VIRTIO_MMIO_QUEUE_NOTIFY, 2);
    TEST_ASSERT(take(vkick[0]) == 1 && take(vkick[2]) == 0);
    TEST_ASSERT(take(vc[0]) == 0 && take(vc[1]) == 0);  /* the event queue has no vhost kick */

    /* DRIVER_OK cleared without a reset: stopped as on a reset, each
     * ring's position kept; DRIVER_OK again runs it from there. */
    ring_pos[0] = 3;
    ring_pos[1] = 11;
    ncalls = 0;
    wr(VIRTIO_MMIO_STATUS, S_UP);
    TEST_ASSERT(rd(VIRTIO_MMIO_STATUS) == S_UP);
    TEST_ASSERT(ncalls == 3 && calls[0].req == VHOST_VSOCK_SET_RUNNING && calls[0].a[0] == 0 &&
                calls[1].req == VHOST_GET_VRING_BASE && calls[1].a[0] == 0 &&
                calls[2].req == VHOST_GET_VRING_BASE && calls[2].a[0] == 1);
    TEST_ASSERT(completes(0, vc[0], virq) == 0 && completes(1, vc[1], virq) == 0);
    ncalls = 0;
    wr(VIRTIO_MMIO_STATUS, S_LIVE);
    TEST_ASSERT(rd(VIRTIO_MMIO_STATUS) == S_LIVE && ncalls == 2 + 2 * 5 + 1);
    TEST_ASSERT(set_base(0, 0, 3) && set_base(1, 1, 11));
    TEST_ASSERT(calls[12].req == VHOST_VSOCK_SET_RUNNING && calls[12].a[0] == 1);
    TEST_ASSERT(completes(0, vc[0], virq) == 1 && completes(1, vc[1], virq) == 1);

    /* reset: stopped, then both rings taken back. */
    ncalls = 0;
    wr(VIRTIO_MMIO_STATUS, 0);
    TEST_ASSERT(ncalls == 3 && calls[0].req == VHOST_VSOCK_SET_RUNNING && calls[0].a[0] == 0 &&
                calls[1].req == VHOST_GET_VRING_BASE && calls[2].req == VHOST_GET_VRING_BASE);

    /* vhost-vsock will not run: stopped again, the rings taken back, the
     * driver told. */
    (void)irqs(virq, VIRQ);
    fail_req = VHOST_VSOCK_SET_RUNNING;
    bring_up(0, 7);
    fail_req = 0;
    TEST_ASSERT(set_base(0, 0, 0) && set_base(1, 1, 0));   /* the reset dropped 3 and 11 */
    ring_pos[0] = ring_pos[1] = 0;
    TEST_ASSERT(nth(VHOST_GET_VRING_BASE, 1) >= 0);
    needs_reset_seen(virq, VIRQ);
    ncalls = 0;
    wr(VIRTIO_MMIO_STATUS, S_LIVE);             /* no retry until the reset */
    TEST_ASSERT(ncalls == 0 && rd(VIRTIO_MMIO_STATUS) == (S_LIVE | VIRTIO_CONFIG_S_NEEDS_RESET));
    reset_clears();
    TEST_ASSERT(ncalls == 0);                   /* not running: nothing to stop */
    bring_up(0, 7);
    TEST_ASSERT(calls[ncalls - 1].req == VHOST_VSOCK_SET_RUNNING && calls[ncalls - 1].a[0] == 1);
    TEST_ASSERT(rd(VIRTIO_MMIO_STATUS) == S_LIVE && irqs(virq, VIRQ) == 0);

    printf("virtio_vhost %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
