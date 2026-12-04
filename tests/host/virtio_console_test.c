/* SPDX-License-Identifier: BSD-3-Clause */
/* DM-007: the virtio-console backend (single port, echo) driven through the
 * virtio-mmio registers like a guest driver: fake guest memory, fake line. */
#include <errno.h>
#include <string.h>
#include <linux/virtio_mmio.h>
#include "host_test.h"
#include "mem.h"
#include "virtio.h"
#include "virtio_console.h"

int tests_run;
int tests_failed;

#define GMEM 0x10000U
static _Alignas(4096) uint8_t gmem[GMEM];

void *paddr_guest2host(struct vmctx *ctx, uint64_t gpa, size_t len)
{
    (void)ctx;
    if (gpa >= GMEM || len > GMEM - gpa)
        return NULL;
    return gmem + gpa;
}

static int pulses;
int vm_set_gsi_irq(struct vmctx *ctx, uint32_t gsi, uint32_t op)
{
    (void)ctx; (void)gsi; (void)op;
    pulses++;
    return 0;
}

/* HSM-010: the transport's eventfd path, which this backend does not take. */
int vm_ioeventfd(struct vmctx *ctx, struct hv_hsm_ioeventfd *a)
{
    (void)ctx; (void)a;
    return -ENOSYS;
}

int vm_irqfd(struct vmctx *ctx, struct hv_hsm_irqfd *a)
{
    (void)ctx; (void)a;
    return -ENOSYS;
}

int dm_add_fd(int fd, void (*cb)(void *), void *arg)
{
    (void)fd; (void)cb; (void)arg;
    return -ENOSPC;
}

void dm_enable_fd(int fd, int on)
{
    (void)fd; (void)on;
}

#define IPA 0x0b000200ULL
#define QS  8U
/* receiveq (0) and transmitq (1) rings, then data. */
static const uint64_t ring_base[2] = { 0x0000, 0x1000 };
#define DESC(q, i) (((struct vring_desc *)(gmem + ring_base[q]))[i])
#define AVAIL(q)   ((struct vring_avail *)(gmem + ring_base[q] + 0x100))
#define USED(q)    ((struct vring_used *)(gmem + ring_base[q] + 0x200))
#define TXBUF 0x4000U
#define RXBUF 0x8000U

static uint64_t rd(uint64_t off, uint64_t size)
{
    struct hv_hsm_io_req r = { .dir = HV_HSM_IO_DIR_READ, .addr = IPA + off, .size = size };
    TEST_ASSERT(emulate_mem(NULL, &r) == 0);
    return r.value;
}
static void wr(uint64_t off, uint64_t v)
{
    struct hv_hsm_io_req r = { .dir = HV_HSM_IO_DIR_WRITE, .addr = IPA + off, .size = 4, .value = v };
    TEST_ASSERT(emulate_mem(NULL, &r) == 0);
}

/* What a driver does to bring the device up with both queues ready. */
static void bring_up(void)
{
    memset(gmem, 0, sizeof(gmem));
    wr(VIRTIO_MMIO_STATUS, 0);
    wr(VIRTIO_MMIO_STATUS, VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER);
    wr(VIRTIO_MMIO_DRIVER_FEATURES_SEL, 1);
    wr(VIRTIO_MMIO_DRIVER_FEATURES, 1);                 /* VERSION_1 */
    wr(VIRTIO_MMIO_STATUS, VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER |
                           VIRTIO_CONFIG_S_FEATURES_OK);
    for (unsigned q = 0; q < 2; q++) {
        wr(VIRTIO_MMIO_QUEUE_SEL, q);
        wr(VIRTIO_MMIO_QUEUE_NUM, QS);
        wr(VIRTIO_MMIO_QUEUE_DESC_LOW, ring_base[q]);
        wr(VIRTIO_MMIO_QUEUE_AVAIL_LOW, ring_base[q] + 0x100);
        wr(VIRTIO_MMIO_QUEUE_USED_LOW, ring_base[q] + 0x200);
        wr(VIRTIO_MMIO_QUEUE_READY, 1);
    }
    wr(VIRTIO_MMIO_STATUS, VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER |
                           VIRTIO_CONFIG_S_FEATURES_OK | VIRTIO_CONFIG_S_DRIVER_OK);
    pulses = 0;
}

static unsigned next_desc[2];
static void post(unsigned q, uint64_t addr, uint32_t len, uint16_t flags)
{
    unsigned i = next_desc[q]++ % QS;
    DESC(q, i) = (struct vring_desc){ .addr = addr, .len = len, .flags = flags };
    AVAIL(q)->ring[AVAIL(q)->idx % QS] = (uint16_t)i;
    AVAIL(q)->idx++;
}

static void send(const char *s)
{
    memcpy(gmem + TXBUF, s, strlen(s));
    post(1, TXBUF, (uint32_t)strlen(s), 0);
    wr(VIRTIO_MMIO_QUEUE_NOTIFY, 1);
}

static void counts(unsigned long long *tx, unsigned long long *rx, unsigned long long *drop)
{
    virtio_console_counts(tx, rx, drop);
}

int main(void)
{
    unsigned long long tx, rx, drop;

    TEST_ASSERT(virtio_console_init(NULL, &(struct virtio_where){ .ipa = IPA, .irq = 98, .slot = -1 }) == 0);
    TEST_ASSERT(rd(VIRTIO_MMIO_DEVICE_ID, 4) == 3);
    /* Only VERSION_1 offered; 12 bytes of zero config, nothing beyond. */
    wr(VIRTIO_MMIO_DEVICE_FEATURES_SEL, 0);
    TEST_ASSERT(rd(VIRTIO_MMIO_DEVICE_FEATURES, 4) == 0);
    wr(VIRTIO_MMIO_DEVICE_FEATURES_SEL, 1);
    TEST_ASSERT(rd(VIRTIO_MMIO_DEVICE_FEATURES, 4) == 1);
    TEST_ASSERT(rd(VIRTIO_MMIO_CONFIG, 4) == 0 && rd(VIRTIO_MMIO_CONFIG + 8, 4) == 0);

    /* Send first, receive later: the bytes wait, then fill the receive
     * buffers in order, split across two of them. */
    bring_up();
    send("hello\n");
    TEST_ASSERT(USED(1)->idx == 1 && USED(1)->ring[0].len == 0);
    TEST_ASSERT(pulses == 1);                   /* transmit completion */
    post(0, RXBUF, 4, VRING_DESC_F_WRITE);
    post(0, RXBUF + 0x100, 16, VRING_DESC_F_WRITE);
    wr(VIRTIO_MMIO_QUEUE_NOTIFY, 0);
    TEST_ASSERT(USED(0)->idx == 2);
    TEST_ASSERT(USED(0)->ring[0].len == 4 && USED(0)->ring[1].len == 2);
    TEST_ASSERT(memcmp(gmem + RXBUF, "hell", 4) == 0 &&
                memcmp(gmem + RXBUF + 0x100, "o\n", 2) == 0);
    TEST_ASSERT(pulses == 2 && (rd(VIRTIO_MMIO_INTERRUPT_STATUS, 4) & 1));
    counts(&tx, &rx, &drop);
    TEST_ASSERT(tx == 6 && rx == 6 && drop == 0);

    /* Receive buffer first: a send is echoed at once. */
    post(0, RXBUF + 0x200, 64, VRING_DESC_F_WRITE);
    wr(VIRTIO_MMIO_QUEUE_NOTIFY, 0);            /* nothing to deliver yet */
    TEST_ASSERT(USED(0)->idx == 2);
    send("ok\n");
    TEST_ASSERT(USED(0)->idx == 3 && USED(0)->ring[2].len == 3);
    TEST_ASSERT(memcmp(gmem + RXBUF + 0x200, "ok\n", 3) == 0);

    /* Wrong direction: a writable transmit buffer is returned untouched,
     * a read-only receive buffer gets nothing. */
    counts(&tx, &rx, &drop);
    unsigned long long tx0 = tx, rx0 = rx;
    post(1, TXBUF, 4, VRING_DESC_F_WRITE);
    wr(VIRTIO_MMIO_QUEUE_NOTIFY, 1);
    counts(&tx, &rx, &drop);
    TEST_ASSERT(tx == tx0 && USED(1)->ring[(USED(1)->idx - 1) % QS].len == 0);
    send("x");
    post(0, RXBUF + 0x300, 8, 0);
    wr(VIRTIO_MMIO_QUEUE_NOTIFY, 0);
    counts(&tx, &rx, &drop);
    TEST_ASSERT(rx == rx0 && USED(0)->ring[(USED(0)->idx - 1) % QS].len == 0);

    /* Reset drops what was waiting. */
    bring_up();
    next_desc[0] = next_desc[1] = 0;
    post(0, RXBUF, 16, VRING_DESC_F_WRITE);
    wr(VIRTIO_MMIO_QUEUE_NOTIFY, 0);
    TEST_ASSERT(USED(0)->idx == 0);             /* the "x" did not survive */

    /* More than the device holds without receive buffers: the excess is
     * dropped and counted, never written past the buffer. */
    bring_up();
    next_desc[0] = next_desc[1] = 0;
    counts(&tx, &rx, &drop);
    unsigned long long d0 = drop;
    memset(gmem + TXBUF, 'a', 5000);
    post(1, TXBUF, 5000, 0);
    wr(VIRTIO_MMIO_QUEUE_NOTIFY, 1);
    counts(&tx, &rx, &drop);
    TEST_ASSERT(drop - d0 == 5000 - VTCON_PENDING);

    printf("virtio_console %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
