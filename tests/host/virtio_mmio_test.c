/* SPDX-License-Identifier: BSD-3-Clause */
/* the virtio-mmio v2 transport, driven through the DM's MMIO
 * range table exactly as forwarded guest accesses arrive. Guest memory and
 * the interrupt line are faked by this file. */
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>
#include <linux/virtio_ids.h>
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

/* what the transport registers with the HSM and the DM loop. */
static struct hv_hsm_ioeventfd last_iofd;
static struct hv_hsm_irqfd last_irqfd;
static int iofds_made, irqfds_made, kick_fd = -1, kick_on;
static void (*kick_cb)(void *);
static void *kick_arg;

int vm_ioeventfd(struct vmctx *ctx, struct hv_hsm_ioeventfd *a)
{
    a->vmid = ctx->vmid;
    last_iofd = *a;
    iofds_made++;
    return 0;
}

int vm_irqfd(struct vmctx *ctx, struct hv_hsm_irqfd *a)
{
    a->vmid = ctx->vmid;
    last_irqfd = *a;
    irqfds_made++;
    return 0;
}

int dm_add_fd(int fd, void (*cb)(void *), void *arg)
{
    kick_fd = fd;
    kick_cb = cb;
    kick_arg = arg;
    return 0;
}

void dm_enable_fd(int fd, int on)
{
    if (fd == kick_fd)
        kick_on = on;
}

/* The count an eventfd holds (0: none), read empty without blocking. */
static uint64_t take(int fd)
{
    uint64_t n = 0;

    (void)fcntl(fd, F_SETFL, O_NONBLOCK);
    return read(fd, &n, sizeof(n)) == (ssize_t)sizeof(n) ? n : 0;
}

#define IPA 0x0b000000ULL
#define IRQ 97U

static int qnotifies, resets, cfgreads, cfgwrites;
static int cfg_off, cfg_size;
static uint32_t cfg_val;

static struct { struct virtio_base base; struct virtio_vq_info vq[1]; } dev;

static void b_reset(void *d) { resets++; virtio_reset_dev(d); }
/* drain: take every chain as a device loop does (vq_has_descs, then
 * vq_getchain, stopping on a refused one) and complete what it took. */
static int drain;
static void b_qnotify(void *d, struct virtio_vq_info *vq)
{
    struct iovec iov[2];
    uint16_t idx;
    int any = 0;

    qnotifies++;
    if (!drain) {
        vq_interrupt(d, vq);        /* as if a chain had completed */
        return;
    }
    while (vq_has_descs(vq) && vq_getchain(vq, &idx, iov, 2, NULL) > 0) {
        vq_relchain(vq, idx, 0);
        any = 1;
    }
    if (any)
        vq_endchains(vq, 0);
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

/* weak: until the core has it, the cases below fail rather than the link */
void virtio_needs_reset(struct virtio_base *base) __attribute__((weak));
static void needs_reset(struct virtio_base *b)
{
    TEST_ASSERT(virtio_needs_reset != NULL);
    if (virtio_needs_reset != NULL)
        virtio_needs_reset(b);
}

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

    /* The device needs a reset (virtio 1.x 2.1.2): Status reads
     * NEEDS_RESET, InterruptStatus the configuration change, the line
     * pulsed once. Only the device sets the bit and only a reset clears
     * it: the driver writing Status back without it keeps it. The reset
     * further down clears it and InterruptStatus. */
    const uint32_t live = VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER |
                          VIRTIO_CONFIG_S_FEATURES_OK | VIRTIO_CONFIG_S_DRIVER_OK;
    int p1 = pulses;

    needs_reset(&dev.base);
    TEST_ASSERT(pulses == p1 + 1 && last_gsi == IRQ && last_op == HV_HSM_IRQLINE_PULSE);
    TEST_ASSERT(RD(VIRTIO_MMIO_STATUS) == (live | VIRTIO_CONFIG_S_NEEDS_RESET));
    TEST_ASSERT(RD(VIRTIO_MMIO_INTERRUPT_STATUS) == VIRTIO_MMIO_INT_CONFIG);
    WR(VIRTIO_MMIO_STATUS, live);
    TEST_ASSERT(RD(VIRTIO_MMIO_STATUS) == (live | VIRTIO_CONFIG_S_NEEDS_RESET));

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
    /* The driver cannot set NEEDS_RESET itself (2.1.2: it MUST NOT). */
    WR(VIRTIO_MMIO_STATUS, VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_NEEDS_RESET);
    TEST_ASSERT(RD(VIRTIO_MMIO_STATUS) == VIRTIO_CONFIG_S_ACKNOWLEDGE);
    /* Before DRIVER_OK the bit is set but no interrupt goes out (2.1.2). */
    WR(VIRTIO_MMIO_STATUS, VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER);
    p1 = pulses;
    needs_reset(&dev.base);
    TEST_ASSERT(pulses == p1);
    TEST_ASSERT(RD(VIRTIO_MMIO_STATUS) == (VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER |
                                           VIRTIO_CONFIG_S_NEEDS_RESET));

    /* a guest reset the guest did not write -- every registered
     * device goes back to status 0, its queues to their maximum size. */
    WR(VIRTIO_MMIO_STATUS, 1);
    WR(VIRTIO_MMIO_QUEUE_SEL, 0);
    WR(VIRTIO_MMIO_QUEUE_NUM, 4);
    virtio_reset_all();
    TEST_ASSERT(resets == 3 && RD(VIRTIO_MMIO_STATUS) == 0 && dev.vq[0].qsize == 8);
    /* a device on eventfds. Below ABI 1.6 the HSM has no such
     * ioctls: refused, and nothing is registered with it. */
    static struct vmctx ectx = { .fd = -1, .vmid = 2, .abi_minor = 5 };
    static struct { struct virtio_base base; struct virtio_vq_info vq[1]; } edev[2];
    struct virtio_where ew = { .ipa = IPA + 0x2000, .irq = IRQ + 1, .slot = -1,
                               .eventfds = 1 };
    const uint64_t one = 1;
    int q0 = qnotifies, p0 = pulses;
    unsigned long long io, kicks, irqs;

    for (int i = 0; i < 2; i++) {
        virtio_linkup(&edev[i].base, &ops, NULL, &ectx, edev[i].vq);
        edev[i].base.device_caps = v1;
        edev[i].vq[0].qsize = 8;
    }
    TEST_ASSERT(virtio_attach(&edev[0].base, 4, &ew) == -ENOSYS);
    TEST_ASSERT(iofds_made == 0 && irqfds_made == 0);
    ectx.abi_minor = 6;
    ew.ipa = IPA + 0x3000;
    TEST_ASSERT(virtio_attach(&edev[1].base, 4, &ew) == 0);
    /* QueueNotify of queue 0, 4 bytes; the line; the DM loop watches it. */
    TEST_ASSERT(iofds_made == 1 && last_iofd.vmid == 2 && last_iofd.fd >= 0 &&
                last_iofd.addr == ew.ipa + VIRTIO_MMIO_QUEUE_NOTIFY &&
                last_iofd.len == 4 && last_iofd.data == 0 &&
                last_iofd.flags == HV_HSM_IOEVENTFD_FLAG_DATAMATCH);
    TEST_ASSERT(irqfds_made == 1 && last_irqfd.virq == IRQ + 1 && last_irqfd.fd >= 0 &&
                last_irqfd.flags == 0);
    TEST_ASSERT(kick_fd == last_iofd.fd && kick_cb != NULL && kick_on == 1);
    /* Up to DRIVER_OK with queue 0 at 0x1000. */
    const uint64_t eb = ew.ipa - IPA;
    WR(eb + VIRTIO_MMIO_STATUS, VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER);
    WR(eb + VIRTIO_MMIO_DRIVER_FEATURES_SEL, 1);
    WR(eb + VIRTIO_MMIO_DRIVER_FEATURES, 1);
    WR(eb + VIRTIO_MMIO_STATUS, VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER |
                                VIRTIO_CONFIG_S_FEATURES_OK);
    WR(eb + VIRTIO_MMIO_QUEUE_NUM, 4);
    WR(eb + VIRTIO_MMIO_QUEUE_DESC_LOW, 0x1000);
    WR(eb + VIRTIO_MMIO_QUEUE_AVAIL_LOW, 0x1100);
    WR(eb + VIRTIO_MMIO_QUEUE_USED_LOW, 0x1200);
    WR(eb + VIRTIO_MMIO_QUEUE_READY, 1);
    /* A kick before DRIVER_OK is taken and dropped, as the register write. */
    TEST_ASSERT(write(kick_fd, &one, sizeof(one)) == (ssize_t)sizeof(one));
    kick_cb(kick_arg);
    TEST_ASSERT(qnotifies == q0 && take(kick_fd) == 0);
    WR(eb + VIRTIO_MMIO_STATUS, VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER |
                                VIRTIO_CONFIG_S_FEATURES_OK | VIRTIO_CONFIG_S_DRIVER_OK);
    /* Nothing pending: no notify. Two signals: one notify of queue 0, and
     * its completion goes out as one irqfd signal, not SET_IRQLINE. */
    kick_cb(kick_arg);
    TEST_ASSERT(qnotifies == q0);
    TEST_ASSERT(write(kick_fd, &one, sizeof(one)) == (ssize_t)sizeof(one));
    TEST_ASSERT(write(kick_fd, &one, sizeof(one)) == (ssize_t)sizeof(one));
    kick_cb(kick_arg);
    TEST_ASSERT(qnotifies == q0 + 1 && take(last_irqfd.fd) == 1 && pulses == p0);
    /* A QueueNotify the HSM did not take (an unmatched value would be one)
     * still arrives as an io_req and is counted as such. */
    WR(eb + VIRTIO_MMIO_QUEUE_NOTIFY, 0);
    TEST_ASSERT(qnotifies == q0 + 2 && take(last_irqfd.fd) == 1 && pulses == p0);
    virtio_mmio_eventfd_counts(VIRTIO_ID_RNG, &io, &kicks, &irqs);
    TEST_ASSERT(io == 1 && kicks == 3 && irqs == 2);
    virtio_mmio_eventfd_counts(VIRTIO_ID_NET, &io, &kicks, &irqs);   /* another device's */
    TEST_ASSERT(io == 0 && kicks == 0 && irqs == 0);
    /* On irqfds too the configuration change goes out once, through the
     * irqfd or as a pulse of the line (the queue bit is still unacked). */
    needs_reset(&edev[1].base);
    TEST_ASSERT(take(last_irqfd.fd) + (uint64_t)(pulses - p0) == 1);
    TEST_ASSERT(RD(eb + VIRTIO_MMIO_STATUS) & VIRTIO_CONFIG_S_NEEDS_RESET);
    TEST_ASSERT(RD(eb + VIRTIO_MMIO_INTERRUPT_STATUS) & VIRTIO_MMIO_INT_CONFIG);

    /* DRIVER_OK takes effect only after FEATURES_OK was taken. With
     * FEATURES_OK refused (a feature the device did not offer) or never
     * set, Status does not read it back and neither a QueueNotify nor a
     * kick reaches the backend; the full handshake after a reset serves. */
    const uint32_t ad = VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER;
    q0 = qnotifies;
    for (int pass = 0; pass < 3; pass++) {      /* refused, never set, taken */
        WR(eb + VIRTIO_MMIO_STATUS, 0);
        WR(eb + VIRTIO_MMIO_STATUS, ad);
        WR(eb + VIRTIO_MMIO_DRIVER_FEATURES_SEL, 0);
        WR(eb + VIRTIO_MMIO_DRIVER_FEATURES, pass == 0 ? 2 : 0);
        WR(eb + VIRTIO_MMIO_DRIVER_FEATURES_SEL, 1);
        WR(eb + VIRTIO_MMIO_DRIVER_FEATURES, 1);
        if (pass != 1)
            WR(eb + VIRTIO_MMIO_STATUS, ad | VIRTIO_CONFIG_S_FEATURES_OK);
        WR(eb + VIRTIO_MMIO_QUEUE_NUM, 4);
        WR(eb + VIRTIO_MMIO_QUEUE_DESC_LOW, 0x1000);
        WR(eb + VIRTIO_MMIO_QUEUE_AVAIL_LOW, 0x1100);
        WR(eb + VIRTIO_MMIO_QUEUE_USED_LOW, 0x1200);
        WR(eb + VIRTIO_MMIO_QUEUE_READY, 1);
        WR(eb + VIRTIO_MMIO_STATUS, RD(eb + VIRTIO_MMIO_STATUS) | VIRTIO_CONFIG_S_DRIVER_OK);
        TEST_ASSERT(edev[1].vq[0].enabled);
        TEST_ASSERT(RD(eb + VIRTIO_MMIO_STATUS) == (pass == 2 ? live : ad));
        WR(eb + VIRTIO_MMIO_QUEUE_NOTIFY, 0);
        TEST_ASSERT(write(kick_fd, &one, sizeof(one)) == (ssize_t)sizeof(one));
        kick_cb(kick_arg);
        TEST_ASSERT(take(kick_fd) == 0 && qnotifies == q0 + (pass == 2 ? 2 : 0));
    }
    /* An accepted FEATURES_OK stays until a reset, as NEEDS_RESET does, and
     * the features it checked with it. A Status write without it keeps the
     * device live; driver features written after (an unoffered bit) are
     * ignored. A write that drops DRIVER_OK as well stops the notifies. */
    WR(eb + VIRTIO_MMIO_STATUS, ad | VIRTIO_CONFIG_S_DRIVER_OK);
    TEST_ASSERT(RD(eb + VIRTIO_MMIO_STATUS) == live);
    WR(eb + VIRTIO_MMIO_DRIVER_FEATURES_SEL, 0);
    WR(eb + VIRTIO_MMIO_DRIVER_FEATURES, 2);
    TEST_ASSERT(edev[1].base.negotiated_caps == v1);
    WR(eb + VIRTIO_MMIO_QUEUE_NOTIFY, 0);
    TEST_ASSERT(write(kick_fd, &one, sizeof(one)) == (ssize_t)sizeof(one));
    kick_cb(kick_arg);
    TEST_ASSERT(take(kick_fd) == 0 && qnotifies == q0 + 4);
    WR(eb + VIRTIO_MMIO_STATUS, ad);
    TEST_ASSERT(RD(eb + VIRTIO_MMIO_STATUS) == (ad | VIRTIO_CONFIG_S_FEATURES_OK));
    WR(eb + VIRTIO_MMIO_DRIVER_FEATURES, 2);
    TEST_ASSERT(edev[1].base.negotiated_caps == v1);
    WR(eb + VIRTIO_MMIO_QUEUE_NOTIFY, 0);
    TEST_ASSERT(write(kick_fd, &one, sizeof(one)) == (ssize_t)sizeof(one));
    kick_cb(kick_arg);
    TEST_ASSERT(take(kick_fd) == 0 && qnotifies == q0 + 4);

    /* A chain the ring code refuses (its head past the 4-entry ring) puts
     * the device in NEEDS_RESET (2.1.2): Status reads it, the
     * configuration change goes out once, and a good chain after it is
     * served neither by QueueNotify nor by a kick. After a reset and a new
     * handshake the good chain is served. */
    struct vring_desc *bd = (struct vring_desc *)(gmem + 0x1000);
    struct vring_avail *ba = (struct vring_avail *)(gmem + 0x1100);
    struct vring_used *bu = (struct vring_used *)(gmem + 0x1200);

    drain = 1;
    for (int pass = 0; pass < 2; pass++) {      /* a broken chain, then after the reset */
        memset(gmem + 0x1000, 0, 0x300);
        WR(eb + VIRTIO_MMIO_STATUS, 0);
        WR(eb + VIRTIO_MMIO_STATUS, ad);
        WR(eb + VIRTIO_MMIO_DRIVER_FEATURES_SEL, 0);
        WR(eb + VIRTIO_MMIO_DRIVER_FEATURES, 0);
        WR(eb + VIRTIO_MMIO_DRIVER_FEATURES_SEL, 1);
        WR(eb + VIRTIO_MMIO_DRIVER_FEATURES, 1);
        WR(eb + VIRTIO_MMIO_STATUS, ad | VIRTIO_CONFIG_S_FEATURES_OK);
        WR(eb + VIRTIO_MMIO_QUEUE_NUM, 4);
        WR(eb + VIRTIO_MMIO_QUEUE_DESC_LOW, 0x1000);
        WR(eb + VIRTIO_MMIO_QUEUE_AVAIL_LOW, 0x1100);
        WR(eb + VIRTIO_MMIO_QUEUE_USED_LOW, 0x1200);
        WR(eb + VIRTIO_MMIO_QUEUE_READY, 1);
        WR(eb + VIRTIO_MMIO_STATUS, live);
        (void)take(last_irqfd.fd);
        p0 = pulses;
        bd[0] = (struct vring_desc){ .addr = 0x2000, .len = 8 };
        ba->ring[0] = pass == 0 ? 4 : 0;
        ba->idx = 1;
        WR(eb + VIRTIO_MMIO_QUEUE_NOTIFY, 0);
        if (pass == 1) {
            TEST_ASSERT(RD(eb + VIRTIO_MMIO_STATUS) == live && bu->idx == 1 && bu->ring[0].id == 0);
            break;
        }
        TEST_ASSERT(RD(eb + VIRTIO_MMIO_STATUS) == (live | VIRTIO_CONFIG_S_NEEDS_RESET));
        TEST_ASSERT(RD(eb + VIRTIO_MMIO_INTERRUPT_STATUS) == VIRTIO_MMIO_INT_CONFIG);
        TEST_ASSERT(take(last_irqfd.fd) + (uint64_t)(pulses - p0) == 1);
        ba->ring[1] = 0;
        ba->idx = 2;
        WR(eb + VIRTIO_MMIO_QUEUE_NOTIFY, 0);
        TEST_ASSERT(write(kick_fd, &one, sizeof(one)) == (ssize_t)sizeof(one));
        kick_cb(kick_arg);
        TEST_ASSERT(bu->idx == 0 && take(last_irqfd.fd) == 0 && pulses == p0);
    }
    drain = 0;

    /* The registry holds 32 devices; the 33rd is refused. */
    static struct virtio_ops small = { .name = "small", .nvq = 1 };
    static struct { struct virtio_base base; struct virtio_vq_info vq[1]; } sdev;
    static struct virtio_mmio_dev more[32];
    virtio_linkup(&sdev.base, &small, NULL, NULL, sdev.vq);
    /* Three so far: dev and the two above. */
    for (unsigned int i = 0; i < 29; i++)
        TEST_ASSERT(virtio_mmio_init(&more[i], &sdev.base, 9,
                                     IPA + 0x10000 + i * 0x1000, IRQ) == 0);
    TEST_ASSERT(virtio_mmio_init(&more[31], &sdev.base, 9,
                                 IPA + 0x10000 + 31 * 0x1000, IRQ) == -EINVAL);

    printf("virtio_mmio %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
