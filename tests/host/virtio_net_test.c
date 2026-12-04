/* SPDX-License-Identifier: BSD-3-Clause */
/* DM-009: the virtio-net backend through the virtio-mmio registers, with a
 * SOCK_SEQPACKET socket pair standing in for the tap (frame boundaries
 * kept) and the DM's event-source calls recorded. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include <linux/virtio_mmio.h>
#include <linux/virtio_net.h>
#include "host_test.h"
#include "mem.h"
#include "virtio.h"
#include "virtio_net.h"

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

/* The DM's event-source table, as the backend sees it. */
static void (*tap_cb)(void *);
static int tap_fd = -1, tap_on = -1;
int dm_add_fd(int fd, void (*cb)(void *), void *arg)
{
    (void)arg;
    tap_fd = fd;
    tap_cb = cb;
    tap_on = 0;
    return 0;
}
void dm_enable_fd(int fd, int on)
{
    if (fd == tap_fd)
        tap_on = on;
}

#define IPA 0x0b000400ULL
#define QS  8U
static const uint64_t ring_base[2] = { 0x0000, 0x1000 };    /* RX, TX */
#define DESC(q, i) (((struct vring_desc *)(gmem + ring_base[q]))[i])
#define AVAIL(q)   ((struct vring_avail *)(gmem + ring_base[q] + 0x100))
#define USED(q)    ((struct vring_used *)(gmem + ring_base[q] + 0x200))
#define TXBUF 0x4000U
#define RXBUF 0x8000U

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

struct seg { uint32_t addr, len; uint16_t write; };

/* Post one chain on queue q (descriptors from slot `at`), notify. */
static void post(unsigned q, unsigned at, const struct seg *s, int n)
{
    for (int i = 0; i < n; i++)
        DESC(q, at + i) = (struct vring_desc){ .addr = s[i].addr, .len = s[i].len,
            .flags = (uint16_t)((s[i].write ? VRING_DESC_F_WRITE : 0) |
                                (i + 1 < n ? VRING_DESC_F_NEXT : 0)),
            .next = (uint16_t)(at + i + 1) };
    AVAIL(q)->ring[AVAIL(q)->idx % QS] = (uint16_t)at;
    AVAIL(q)->idx++;
    wr(VIRTIO_MMIO_QUEUE_NOTIFY, q);
}

int main(void)
{
    int sv[2];
    uint8_t frame[64], got[2048];
    unsigned long long tx, rx, drop;

    TEST_ASSERT(socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) == 0);
    TEST_ASSERT(fcntl(sv[0], F_SETFL, O_NONBLOCK) == 0 && fcntl(sv[1], F_SETFL, O_NONBLOCK) == 0);
    TEST_ASSERT(virtio_net_init(NULL, &(struct virtio_where){ .ipa = IPA, .irq = 99, .slot = -1 }, sv[0]) == 0);
    TEST_ASSERT(virtio_net_init(NULL, &(struct virtio_where){ .ipa = IPA + 0x200, .irq = 100, .slot = -1 }, sv[0]) == -EBUSY);   /* one NIC */
    TEST_ASSERT(tap_fd == sv[0] && tap_cb != NULL && tap_on == 0);         /* starts off */

    /* Identity, features, config: MAC and LINK_UP. */
    TEST_ASSERT(rd(VIRTIO_MMIO_DEVICE_ID) == 1);
    wr(VIRTIO_MMIO_DEVICE_FEATURES_SEL, 0);
    TEST_ASSERT(rd(VIRTIO_MMIO_DEVICE_FEATURES) ==
                ((1U << VIRTIO_NET_F_MAC) | (1U << VIRTIO_NET_F_STATUS)));
    wr(VIRTIO_MMIO_DEVICE_FEATURES_SEL, 1);
    TEST_ASSERT(rd(VIRTIO_MMIO_DEVICE_FEATURES) == 1);
    TEST_ASSERT(rd(VIRTIO_MMIO_CONFIG) == 0x12005452U && rd(VIRTIO_MMIO_CONFIG + 4) == 0x00010234U);

    /* Bring-up: both queues. */
    memset(gmem, 0, sizeof(gmem));
    wr(VIRTIO_MMIO_STATUS, 0);
    TEST_ASSERT(tap_on == 0);
    wr(VIRTIO_MMIO_STATUS, VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER);
    wr(VIRTIO_MMIO_DRIVER_FEATURES_SEL, 0);
    wr(VIRTIO_MMIO_DRIVER_FEATURES, (1U << VIRTIO_NET_F_MAC) | (1U << VIRTIO_NET_F_STATUS));
    wr(VIRTIO_MMIO_DRIVER_FEATURES_SEL, 1);
    wr(VIRTIO_MMIO_DRIVER_FEATURES, 1);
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

    for (unsigned i = 0; i < sizeof(frame); i++)
        frame[i] = (uint8_t)(0x30 + i);

    /* TX: header alone, then header and frame in one segment (Linux's
     * any_header_sg). The tap gets the frame without the header. */
    memcpy(gmem + TXBUF + 12, frame, 60);
    struct seg a[] = { { TXBUF, 12, 0 }, { TXBUF + 12, 60, 0 } };
    post(1, 0, a, 2);
    TEST_ASSERT(recv(sv[1], got, sizeof(got), 0) == 60 && memcmp(got, frame, 60) == 0);
    struct seg b[] = { { TXBUF, 72, 0 } };
    post(1, 2, b, 1);
    TEST_ASSERT(recv(sv[1], got, sizeof(got), 0) == 60 && memcmp(got, frame, 60) == 0);
    TEST_ASSERT(USED(1)->idx == 2 && USED(1)->ring[1].len == 0);
    /* Dropped, the chain still returned: a writable segment, a short
     * header, a frame below 14 bytes, a frame above 1518. */
    struct seg w[] = { { TXBUF, 72, 1 } };
    post(1, 3, w, 1);
    struct seg sh[] = { { TXBUF, 8, 0 } };
    post(1, 4, sh, 1);
    struct seg tiny[] = { { TXBUF, 12 + 10, 0 } };
    post(1, 5, tiny, 1);
    struct seg huge[] = { { TXBUF, 12 + 1519, 0 } };
    post(1, 6, huge, 1);
    TEST_ASSERT(USED(1)->idx == 6 && recv(sv[1], got, sizeof(got), 0) < 0 && errno == EAGAIN);
    virtio_net_counts(&tx, &rx, &drop);
    TEST_ASSERT(tx == 2 && drop == 4);

    /* RX with no buffers: the frame stays in the tap, the tap is left
     * alone; a buffer and its notify turn it back on. */
    TEST_ASSERT(send(sv[1], frame, 60, 0) == 60);
    tap_cb(NULL);
    TEST_ASSERT(tap_on == 0 && USED(0)->idx == 0);
    memset(gmem + RXBUF, 0xEE, 2048);
    struct seg r1[] = { { RXBUF, 1530, 1 } };
    post(0, 0, r1, 1);
    TEST_ASSERT(tap_on == 1);
    int p0 = pulses;
    tap_cb(NULL);
    TEST_ASSERT(USED(0)->idx == 1 && USED(0)->ring[0].len == 12 + 60);
    struct virtio_net_hdr_v1 h0 = { .num_buffers = 1 };
    TEST_ASSERT(memcmp(gmem + RXBUF, &h0, 12) == 0 && memcmp(gmem + RXBUF + 12, frame, 60) == 0);
    TEST_ASSERT(pulses > p0 && tap_on == 0);    /* ring empty again: off */

    /* A header split across segments still lands right. */
    struct seg r2[] = { { RXBUF, 8, 1 }, { RXBUF + 0x100, 200, 1 } };
    post(0, 1, r2, 2);
    TEST_ASSERT(send(sv[1], frame, 50, 0) == 50);
    tap_cb(NULL);
    TEST_ASSERT(USED(0)->idx == 2 && USED(0)->ring[1].len == 12 + 50);
    TEST_ASSERT(memcmp(gmem + RXBUF, &h0, 8) == 0 && memcmp(gmem + RXBUF + 0x100, (uint8_t *)&h0 + 8, 4) == 0 &&
                memcmp(gmem + RXBUF + 0x104, frame, 50) == 0);

    /* A buffer too small for the frame: the frame is dropped, the buffer
     * kept for the next one, which fits. */
    struct seg r3[] = { { RXBUF, 40, 1 } };
    post(0, 3, r3, 1);
    TEST_ASSERT(send(sv[1], frame, 60, 0) == 60 && send(sv[1], frame, 20, 0) == 20);
    tap_cb(NULL);
    TEST_ASSERT(USED(0)->idx == 3 && USED(0)->ring[2].len == 12 + 20);
    /* A read-only receive buffer: returned empty, the frame dropped. */
    struct seg r4[] = { { RXBUF, 1530, 0 } };
    post(0, 4, r4, 1);
    TEST_ASSERT(send(sv[1], frame, 60, 0) == 60);
    tap_cb(NULL);
    TEST_ASSERT(USED(0)->idx == 4 && USED(0)->ring[3].len == 0);
    virtio_net_counts(&tx, &rx, &drop);
    TEST_ASSERT(rx == 3 && drop == 6);

    /* The tap going away (a read error other than EAGAIN) stops watching
     * it -- ppoll would otherwise report it for ever. A closed fd stands in
     * (EBADF); the guest has a receive buffer waiting. */
    {
        int fd = dup(sv[0]);
        struct seg r5[] = { { RXBUF, 1530, 1 } };

        TEST_ASSERT(fd >= 0);
        post(0, 5, r5, 1);
        TEST_ASSERT(tap_on == 1);
        close(sv[0]);
        tap_cb(NULL);
        TEST_ASSERT(tap_on == 0);
        TEST_ASSERT(dup2(fd, sv[0]) == sv[0]);
        close(fd);
    }

    /* A reset stops watching the tap. */
    tap_on = 1;
    wr(VIRTIO_MMIO_STATUS, 0);
    TEST_ASSERT(tap_on == 0);

    close(sv[0]);
    close(sv[1]);
    printf("virtio_net %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
