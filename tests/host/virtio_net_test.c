/* SPDX-License-Identifier: BSD-3-Clause */
/* the virtio-net backend through the virtio-mmio registers, with a
 * SOCK_SEQPACKET socket pair standing in for the tap (frame boundaries
 * kept, each a 12-byte virtio-net header and the frame, as an
 * IFF_VNET_HDR tap) and the DM's event-source calls and the tap's
 * offload setting recorded. */
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>
#include <linux/if_tun.h>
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

/* the transport's eventfd path, which this backend does not take. */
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
#define QS  32U
static const uint64_t ring_base[2] = { 0x0000, 0x1000 };    /* RX, TX */
#define DESC(q, i) (((struct vring_desc *)(gmem + ring_base[q]))[i])
#define AVAIL(q)   ((struct vring_avail *)(gmem + ring_base[q] + 0x200))
#define USED(q)    ((struct vring_used *)(gmem + ring_base[q] + 0x400))
#define TXBUF 0x4000U
#define RXBUF 0x8000U
#define TABLE 0xC000U                       /* indirect tables */
#define RING  ((1U << VIRTIO_RING_F_INDIRECT_DESC) | (1U << VIRTIO_RING_F_EVENT_IDX))
#define USED_EVENT(q)  (AVAIL(q)->ring[QS])
#define AVAIL_EVENT(q) (*(volatile uint16_t *)(gmem + ring_base[q] + 0x400 + 4 + 8 * QS))

static int sv1;

/* tun's read: a frame longer than the buffer is cut, yet its whole length
 * returned -- what MSG_TRUNC makes a socket pair do. */
ssize_t readv(int fd, const struct iovec *v, int n)
{
    struct msghdr m = { .msg_iov = (struct iovec *)v, .msg_iovlen = (size_t)n };

    return recvmsg(fd, &m, MSG_TRUNC);
}

/* The tap's offloads, as the DM last set them; -1: never. */
static long tap_offload = -1;
int ioctl(int fd, unsigned long req, ...)
{
    va_list ap;
    unsigned long arg;

    va_start(ap, req);
    arg = va_arg(ap, unsigned long);
    va_end(ap);
    if (req == TUNSETOFFLOAD) {
        tap_offload = (long)arg;
        return 0;
    }
    return (int)syscall(SYS_ioctl, fd, req, arg);
}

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

/* Post one chain on queue q as an indirect table at `tbl`, notify. */
static void post_indirect(unsigned q, unsigned at, uint32_t tbl, const struct seg *s, int n)
{
    for (int i = 0; i < n; i++)
        ((struct vring_desc *)(gmem + tbl))[i] = (struct vring_desc){ .addr = s[i].addr, .len = s[i].len,
            .flags = (uint16_t)((s[i].write ? VRING_DESC_F_WRITE : 0) |
                                (i + 1 < n ? VRING_DESC_F_NEXT : 0)),
            .next = (uint16_t)(i + 1) };
    DESC(q, at) = (struct vring_desc){ .addr = tbl, .len = (uint32_t)n * 16, .flags = VRING_DESC_F_INDIRECT };
    AVAIL(q)->ring[AVAIL(q)->idx % QS] = (uint16_t)at;
    AVAIL(q)->idx++;
    wr(VIRTIO_MMIO_QUEUE_NOTIFY, q);
}

/* Reset, then negotiate `feat` (low word) and bring both queues up. */
static void bring_up(uint32_t feat)
{
    wr(VIRTIO_MMIO_STATUS, 0);
    memset(gmem, 0, 0x2000);            /* both rings: the reset forgot them */
    wr(VIRTIO_MMIO_STATUS, VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER);
    wr(VIRTIO_MMIO_DRIVER_FEATURES_SEL, 0);
    wr(VIRTIO_MMIO_DRIVER_FEATURES, feat);
    wr(VIRTIO_MMIO_DRIVER_FEATURES_SEL, 1);
    wr(VIRTIO_MMIO_DRIVER_FEATURES, 1);
    wr(VIRTIO_MMIO_STATUS, VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER |
                           VIRTIO_CONFIG_S_FEATURES_OK);
    for (unsigned q = 0; q < 2; q++) {
        wr(VIRTIO_MMIO_QUEUE_SEL, q);
        wr(VIRTIO_MMIO_QUEUE_NUM, QS);
        wr(VIRTIO_MMIO_QUEUE_DESC_LOW, ring_base[q]);
        wr(VIRTIO_MMIO_QUEUE_AVAIL_LOW, ring_base[q] + 0x200);
        wr(VIRTIO_MMIO_QUEUE_USED_LOW, ring_base[q] + 0x400);
        wr(VIRTIO_MMIO_QUEUE_READY, 1);
    }
    wr(VIRTIO_MMIO_STATUS, VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER |
                           VIRTIO_CONFIG_S_FEATURES_OK | VIRTIO_CONFIG_S_DRIVER_OK);
}

/* The tap side: one header and frame sent to the guest. */
static void tap_send(const struct virtio_net_hdr_v1 *h, const uint8_t *f, size_t n)
{
    struct iovec v[2] = { { (void *)h, 12 }, { (void *)f, n } };
    struct msghdr m = { .msg_iov = v, .msg_iovlen = 2 };

    TEST_ASSERT(sendmsg(sv1, &m, 0) == (ssize_t)(12 + n));
}

static uint8_t got[70000], blob[70000];

int main(void)
{
    int sv[2];
    uint8_t frame[64];
    unsigned long long tx, rx, drop;
    const uint32_t base = (1U << VIRTIO_NET_F_MAC) | (1U << VIRTIO_NET_F_STATUS);
    const uint32_t offl = (1U << VIRTIO_NET_F_CSUM) | (1U << VIRTIO_NET_F_HOST_TSO4) |
                          (1U << VIRTIO_NET_F_HOST_TSO6);
    const uint32_t rxo = (1U << VIRTIO_NET_F_GUEST_CSUM) | (1U << VIRTIO_NET_F_GUEST_TSO4) |
                         (1U << VIRTIO_NET_F_GUEST_TSO6);

    TEST_ASSERT(socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) == 0);
    TEST_ASSERT(fcntl(sv[0], F_SETFL, O_NONBLOCK) == 0 && fcntl(sv[1], F_SETFL, O_NONBLOCK) == 0);
    sv1 = sv[1];
    TEST_ASSERT(virtio_net_init(&(struct vmctx){ .vmid = 3 }, &(struct virtio_where){ .ipa = IPA, .irq = 99, .slot = -1 }, sv[0], -1) == 0);
    TEST_ASSERT(virtio_net_init(&(struct vmctx){ .vmid = 3 }, &(struct virtio_where){ .ipa = IPA + 0x200, .irq = 100, .slot = -1 }, sv[0], -1) == -EBUSY);   /* one NIC */
    TEST_ASSERT(tap_fd == sv[0] && tap_cb != NULL && tap_on == 0);         /* starts off */

    /* Identity, features (the offloads both ways, indirect descriptors
     * and event indices), config: MAC and LINK_UP. */
    TEST_ASSERT(rd(VIRTIO_MMIO_DEVICE_ID) == 1);
    wr(VIRTIO_MMIO_DEVICE_FEATURES_SEL, 0);
    TEST_ASSERT(rd(VIRTIO_MMIO_DEVICE_FEATURES) == (base | offl | rxo | RING));
    wr(VIRTIO_MMIO_DEVICE_FEATURES_SEL, 1);
    TEST_ASSERT(rd(VIRTIO_MMIO_DEVICE_FEATURES) == 1);
    wr(VIRTIO_MMIO_QUEUE_SEL, 0);
    TEST_ASSERT(rd(VIRTIO_MMIO_QUEUE_NUM_MAX) == 256);    /* room for big-packets chains */
    TEST_ASSERT(rd(VIRTIO_MMIO_CONFIG) == 0x12005452U && rd(VIRTIO_MMIO_CONFIG + 4) == 0x00010334U);

    memset(gmem, 0, sizeof(gmem));
    wr(VIRTIO_MMIO_STATUS, 0);
    TEST_ASSERT(tap_on == 0);
    bring_up(base | offl);
    TEST_ASSERT(tap_offload == 0);              /* no receive offloads asked */

    for (unsigned i = 0; i < sizeof(frame); i++)
        frame[i] = (uint8_t)(0x30 + i);

    /* TX: header alone, then header and frame in one segment (Linux's
     * any_header_sg). The tap gets the header and the frame. */
    struct virtio_net_hdr_v1 zh = { 0 };
    memcpy(gmem + TXBUF, &zh, 12);
    memcpy(gmem + TXBUF + 12, frame, 60);
    struct seg a[] = { { TXBUF, 12, 0 }, { TXBUF + 12, 60, 0 } };
    post(1, 0, a, 2);
    TEST_ASSERT(recv(sv[1], got, sizeof(got), 0) == 72 && memcmp(got, &zh, 12) == 0 &&
                memcmp(got + 12, frame, 60) == 0);
    struct seg b[] = { { TXBUF, 72, 0 } };
    post(1, 2, b, 1);
    TEST_ASSERT(recv(sv[1], got, sizeof(got), 0) == 72 && memcmp(got + 12, frame, 60) == 0);
    TEST_ASSERT(USED(1)->idx == 2 && USED(1)->ring[1].len == 0);
    /* Dropped, the chain still returned: a writable segment, a short
     * header, a frame below 14 bytes, a frame above 1518 without GSO. */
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

    /* A TSO frame with a partial checksum, in 19 segments (a full skb:
     * MAX_SKB_FRAGS + 2): the header goes to the tap as the guest wrote it. */
    struct virtio_net_hdr_v1 th = { .flags = VIRTIO_NET_HDR_F_NEEDS_CSUM,
                                    .gso_type = VIRTIO_NET_HDR_GSO_TCPV4,
                                    .hdr_len = 54, .gso_size = 1448,
                                    .csum_start = 34, .csum_offset = 16 };
    struct seg big[19];
    memcpy(gmem + TXBUF, &th, 12);
    big[0] = (struct seg){ TXBUF, 12 + 54, 0 };
    for (unsigned i = 1; i < 19; i++)
        big[i] = (struct seg){ TXBUF + 0x100 + (i - 1) * 0x200, 0x200, 0 };
    post(1, 7, big, 19);
    TEST_ASSERT(recv(sv[1], got, sizeof(got), 0) == 12 + 54 + 18 * 0x200 &&
                memcmp(got, &th, 12) == 0);
    /* One over GSO_LEGACY_MAX_SIZE: dropped. Five segments of 13200 bytes. */
    struct seg over[5];
    for (unsigned i = 0; i < 5; i++)
        over[i] = (struct seg){ TXBUF, i == 0 ? 12 + 13200 : 13200, 0 };
    post(1, 26, over, 5);
    /* ECN without HOST_ECN, an unknown GSO type: dropped. */
    th.gso_type = VIRTIO_NET_HDR_GSO_TCPV4 | VIRTIO_NET_HDR_GSO_ECN;
    memcpy(gmem + TXBUF, &th, 12);
    struct seg one[] = { { TXBUF, 12 + 3000, 0 } };
    post(1, 31, one, 1);
    th.gso_type = 5;    /* VIRTIO_NET_HDR_GSO_UDP_L4 */
    memcpy(gmem + TXBUF, &th, 12);
    post(1, 0, one, 1);
    /* A TSO frame without a partial checksum, with a 1-byte segment size,
     * or of the type the guest did not negotiate: dropped. */
    th.gso_type = VIRTIO_NET_HDR_GSO_TCPV4;
    th.flags = 0;
    memcpy(gmem + TXBUF, &th, 12);
    post(1, 1, one, 1);
    th.flags = VIRTIO_NET_HDR_F_NEEDS_CSUM;
    th.gso_size = 1;
    memcpy(gmem + TXBUF, &th, 12);
    post(1, 2, one, 1);
    th.gso_size = 1448;
    TEST_ASSERT(recv(sv[1], got, sizeof(got), 0) < 0 && errno == EAGAIN);
    virtio_net_counts(&tx, &rx, &drop);
    TEST_ASSERT(tx == 3 && drop == 9);
    bring_up(base | (1U << VIRTIO_NET_F_CSUM) | (1U << VIRTIO_NET_F_HOST_TSO6));
    memcpy(gmem + TXBUF, &th, 12);      /* TCPV4 */
    post(1, 0, one, 1);
    th.gso_type = VIRTIO_NET_HDR_GSO_TCPV6;
    memcpy(gmem + TXBUF, &th, 12);
    post(1, 1, one, 1);
    TEST_ASSERT(recv(sv[1], got, sizeof(got), 0) == 12 + 3000 && memcmp(got, &th, 12) == 0);
    TEST_ASSERT(recv(sv[1], got, sizeof(got), 0) < 0 && errno == EAGAIN);
    virtio_net_counts(&tx, &rx, &drop);
    TEST_ASSERT(tx == 4 && drop == 10);

    /* A guest that negotiated no offloads may ask for none: a partial
     * checksum and a TSO frame are dropped, a plain frame still goes. */
    bring_up(base);
    th.gso_type = VIRTIO_NET_HDR_GSO_NONE;
    th.flags = VIRTIO_NET_HDR_F_NEEDS_CSUM;
    memcpy(gmem + TXBUF, &th, 12);
    struct seg c1[] = { { TXBUF, 72, 0 } };
    post(1, 0, c1, 1);
    th.flags = 0;
    th.gso_type = VIRTIO_NET_HDR_GSO_TCPV4;
    memcpy(gmem + TXBUF, &th, 12);
    post(1, 1, one, 1);
    TEST_ASSERT(recv(sv[1], got, sizeof(got), 0) < 0 && errno == EAGAIN);
    memcpy(gmem + TXBUF, &zh, 12);
    post(1, 2, c1, 1);
    TEST_ASSERT(recv(sv[1], got, sizeof(got), 0) == 72);
    virtio_net_counts(&tx, &rx, &drop);
    TEST_ASSERT(tx == 5 && drop == 12);

    /* RX with no buffers: the frame stays in the tap, the tap is left
     * alone; a buffer and its notify turn it back on. The tap's header
     * (here DATA_VALID) never reaches the guest: GUEST_CSUM is not offered. */
    struct virtio_net_hdr_v1 dv = { .flags = VIRTIO_NET_HDR_F_DATA_VALID };
    tap_send(&dv, frame, 60);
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
    tap_send(&zh, frame, 50);
    tap_cb(NULL);
    TEST_ASSERT(USED(0)->idx == 2 && USED(0)->ring[1].len == 12 + 50);
    TEST_ASSERT(memcmp(gmem + RXBUF, &h0, 8) == 0 && memcmp(gmem + RXBUF + 0x100, (uint8_t *)&h0 + 8, 4) == 0 &&
                memcmp(gmem + RXBUF + 0x104, frame, 50) == 0);

    /* A buffer too small for the frame: the frame is dropped, the buffer
     * kept for the next one, which fits. */
    struct seg r3[] = { { RXBUF, 40, 1 } };
    post(0, 3, r3, 1);
    tap_send(&zh, frame, 60);
    tap_send(&zh, frame, 20);
    tap_cb(NULL);
    TEST_ASSERT(USED(0)->idx == 3 && USED(0)->ring[2].len == 12 + 20);
    /* A read-only receive buffer: returned empty, the tap not read -- the
     * frame waits for the next buffer. */
    struct seg r4[] = { { RXBUF, 1530, 0 } };
    post(0, 4, r4, 1);
    tap_send(&zh, frame, 60);
    tap_cb(NULL);
    TEST_ASSERT(USED(0)->idx == 4 && USED(0)->ring[3].len == 0);
    struct seg r5[] = { { RXBUF, 4096, 1 } };
    post(0, 5, r5, 1);
    tap_cb(NULL);
    TEST_ASSERT(USED(0)->idx == 5 && USED(0)->ring[4].len == 12 + 60);
    /* A read shorter than the tap's header: dropped, the buffer kept. */
    struct seg r6[] = { { RXBUF, 4096, 1 } };
    post(0, 6, r6, 1);
    TEST_ASSERT(send(sv[1], frame, 6, 0) == 6);
    tap_cb(NULL);
    TEST_ASSERT(USED(0)->idx == 5);
    /* One tun cut short (its length past the buffer): dropped, not
     * reported as a frame longer than the buffer; the buffer kept. */
    tap_send(&zh, blob, 5000);
    tap_cb(NULL);
    TEST_ASSERT(USED(0)->idx == 5);
    TEST_ASSERT(recv(sv[0], got, sizeof(got), MSG_DONTWAIT) < 0 && errno == EAGAIN);
    virtio_net_counts(&tx, &rx, &drop);
    TEST_ASSERT(rx == 4 && drop == 16);

    /* The tap going away (a read error other than EAGAIN) stops watching
     * it -- ppoll would otherwise report it for ever. A closed fd stands in
     * (EBADF); the guest's receive buffer from above is still waiting. */
    {
        int fd = dup(sv[0]);

        TEST_ASSERT(fd >= 0);
        tap_on = 1;
        close(sv[0]);
        tap_cb(NULL);
        TEST_ASSERT(tap_on == 0);
        TEST_ASSERT(dup2(fd, sv[0]) == sv[0]);
        close(fd);
    }

    /* Receive offloads: the tap offloads what the guest negotiated, its
     * header reaches the guest (num_buffers set), straight into a
     * big-packets buffer of 19 segments. */
    for (unsigned i = 0; i < sizeof(blob); i++)
        blob[i] = (uint8_t)(i * 7);
    bring_up(base | offl | rxo);
    TEST_ASSERT(tap_offload == (TUN_F_CSUM | TUN_F_TSO4 | TUN_F_TSO6));
    struct virtio_net_hdr_v1 gh = { .flags = VIRTIO_NET_HDR_F_NEEDS_CSUM,
                                    .gso_type = VIRTIO_NET_HDR_GSO_TCPV4,
                                    .hdr_len = 54, .gso_size = 1448,
                                    .csum_start = 34, .csum_offset = 16, .num_buffers = 7 };
    struct seg bp[19];

    bp[0] = (struct seg){ RXBUF, 12, 1 };
    for (unsigned i = 1; i < 19; i++)
        bp[i] = (struct seg){ RXBUF + 0x100 + (i - 1) * 0x200, 0x200, 1 };
    post(0, 0, bp, 19);
    tap_send(&gh, blob, 3000);
    tap_cb(NULL);
    gh.num_buffers = 1;
    TEST_ASSERT(USED(0)->idx == 1 && USED(0)->ring[0].len == 12 + 3000 &&
                memcmp(gmem + RXBUF, &gh, 12) == 0);
    {
        int same = 1;

        for (unsigned i = 0; i < 3000; i++)
            same = same && gmem[RXBUF + 0x100 + i] == blob[i];
        TEST_ASSERT(same);
    }
    /* A checked checksum is passed on; an ECN or UDP segmentation the
     * guest cannot have negotiated is dropped, the buffer kept. */
    struct virtio_net_hdr_v1 dh = { .flags = VIRTIO_NET_HDR_F_DATA_VALID };
    post(0, 0, bp, 19);
    tap_send(&dh, frame, 60);
    tap_cb(NULL);
    dh.num_buffers = 1;
    TEST_ASSERT(USED(0)->idx == 2 && memcmp(gmem + RXBUF, &dh, 12) == 0);
    post(0, 0, bp, 19);
    gh.gso_type = VIRTIO_NET_HDR_GSO_TCPV4 | VIRTIO_NET_HDR_GSO_ECN;
    tap_send(&gh, blob, 3000);
    gh.gso_type = 5;    /* VIRTIO_NET_HDR_GSO_UDP_L4 */
    tap_send(&gh, blob, 3000);
    tap_send(&zh, blob, 10);                    /* shorter than a MAC header */
    tap_cb(NULL);
    TEST_ASSERT(USED(0)->idx == 2);
    virtio_net_counts(&tx, &rx, &drop);
    TEST_ASSERT(rx == 6 && drop == 19);
    /* GUEST_CSUM alone: the tap checksums only; a TSO frame still in it
     * from before is dropped, a partial checksum passed on. */
    bring_up(base | (1U << VIRTIO_NET_F_GUEST_CSUM));
    TEST_ASSERT(tap_offload == TUN_F_CSUM);
    post(0, 0, bp, 19);
    gh.gso_type = VIRTIO_NET_HDR_GSO_TCPV4;
    tap_send(&gh, blob, 3000);
    gh.gso_type = VIRTIO_NET_HDR_GSO_TCPV6;
    tap_send(&gh, blob, 3000);
    gh.gso_type = VIRTIO_NET_HDR_GSO_NONE;
    tap_send(&gh, blob, 1000);
    tap_cb(NULL);
    TEST_ASSERT(USED(0)->idx == 1 && USED(0)->ring[0].len == 12 + 1000 &&
                memcmp(gmem + RXBUF, &gh, 12) == 0);
    /* GUEST_TSO4 without TSO6: the tap segments IPv4 only, a TCPV6 frame
     * is dropped, a TCPV4 one passed. */
    bring_up(base | (1U << VIRTIO_NET_F_GUEST_CSUM) | (1U << VIRTIO_NET_F_GUEST_TSO4));
    TEST_ASSERT(tap_offload == (TUN_F_CSUM | TUN_F_TSO4));
    post(0, 0, bp, 19);
    gh.flags = VIRTIO_NET_HDR_F_NEEDS_CSUM;
    gh.gso_type = VIRTIO_NET_HDR_GSO_TCPV6;
    tap_send(&gh, blob, 3000);
    gh.gso_type = VIRTIO_NET_HDR_GSO_TCPV4;
    tap_send(&gh, blob, 3000);
    tap_cb(NULL);
    TEST_ASSERT(USED(0)->idx == 1 && USED(0)->ring[0].len == 12 + 3000 &&
                memcmp(gmem + RXBUF, &gh, 12) == 0);
    gh.gso_type = VIRTIO_NET_HDR_GSO_NONE;

    /* No receive offloads: a partial checksum or a TSO frame still in the
     * tap is dropped, a finished frame gets a zero header. */
    bring_up(base | offl);
    TEST_ASSERT(tap_offload == 0);
    post(0, 0, bp, 19);
    tap_send(&gh, blob, 1000);
    struct virtio_net_hdr_v1 sh4 = { .gso_type = VIRTIO_NET_HDR_GSO_TCPV4, .gso_size = 1448 };
    tap_send(&sh4, blob, 3000);
    tap_send(&dh, frame, 60);
    tap_cb(NULL);
    TEST_ASSERT(USED(0)->idx == 1 && memcmp(gmem + RXBUF, &h0, 12) == 0);
    virtio_net_counts(&tx, &rx, &drop);
    TEST_ASSERT(rx == 9 && drop == 24);

    /* A reset stops watching the tap and turns its offloads off. */
    tap_on = 1;
    tap_offload = -1;
    wr(VIRTIO_MMIO_STATUS, 0);
    TEST_ASSERT(tap_on == 0 && tap_offload == 0);

    /* Neither ring feature negotiated: a frame each way as before, the
     * used ring's avail_event never written. */
    bring_up(base);
    AVAIL_EVENT(0) = AVAIL_EVENT(1) = 0xA5A5;
    memcpy(gmem + TXBUF, &zh, 12);
    post(1, 0, c1, 1);
    TEST_ASSERT(recv(sv[1], got, sizeof(got), 0) == 72);
    post(0, 0, r5, 1);
    tap_send(&zh, frame, 60);
    tap_cb(NULL);
    TEST_ASSERT(USED(1)->idx == 1 && USED(0)->idx == 1 && tap_on == 0);
    TEST_ASSERT(AVAIL_EVENT(0) == 0xA5A5 && AVAIL_EVENT(1) == 0xA5A5);

    /* Both negotiated. TX: a header and frame through an indirect table
     * reach the tap; used_event past the completion holds the interrupt
     * back, one it crosses lets it out; drained, avail_event names the
     * next avail index. */
    virtio_net_counts(&tx, &rx, &drop);
    bring_up(base | RING);
    int p1 = pulses;

    USED_EVENT(1) = 5;
    struct seg it[] = { { TXBUF, 12, 0 }, { TXBUF + 12, 60, 0 } };
    post_indirect(1, 0, TABLE, it, 2);
    TEST_ASSERT(recv(sv[1], got, sizeof(got), 0) == 72 && memcmp(got + 12, frame, 60) == 0);
    TEST_ASSERT(USED(1)->idx == 1 && pulses == p1 && AVAIL_EVENT(1) == 1);
    USED_EVENT(1) = 1;
    post_indirect(1, 1, TABLE + 0x40, it, 2);
    TEST_ASSERT(recv(sv[1], got, sizeof(got), 0) == 72);
    TEST_ASSERT(USED(1)->idx == 2 && pulses == p1 + 1 && AVAIL_EVENT(1) == 2);

    /* RX: a big-packets buffer as one indirect descriptor (19 segments,
     * one ring slot); the frame lands, the ring is empty again, the tap
     * unwatched and avail_event at the next index. */
    post_indirect(0, 0, TABLE + 0x100, bp, 19);
    TEST_ASSERT(tap_on == 1);
    tap_send(&zh, blob, 3000);
    tap_cb(NULL);
    TEST_ASSERT(USED(0)->idx == 1 && USED(0)->ring[0].len == 12 + 3000 &&
                memcmp(gmem + RXBUF, &h0, 12) == 0);
    {
        int same = 1;

        for (unsigned i = 0; i < 3000; i++)
            same = same && gmem[RXBUF + 0x100 + i] == blob[i];
        TEST_ASSERT(same);
    }
    TEST_ASSERT(tap_on == 0 && AVAIL_EVENT(0) == 1);
    {
        unsigned long long tx2, rx2, drop2;

        virtio_net_counts(&tx2, &rx2, &drop2);
        TEST_ASSERT(tx2 == tx + 2 && rx2 == rx + 1 && drop2 == drop);
    }

    /* A chain the ring code refuses (its head past the ring) on either
     * queue -- RX once a frame comes for it, TX at its notify -- puts the
     * device in NEEDS_RESET and raises the configuration change. After a
     * reset a frame goes each way again: the RX one is the frame the
     * refused chain left in the tap. */
    for (unsigned q = 0; q < 2; q++) {
        bring_up(base);
        AVAIL(q)->ring[0] = QS;
        AVAIL(q)->idx = 1;
        wr(VIRTIO_MMIO_QUEUE_NOTIFY, q);
        if (q == 0) {
            tap_send(&zh, frame, 60);
            tap_cb(NULL);
        }
        TEST_ASSERT(USED(q)->idx == 0 && (rd(VIRTIO_MMIO_STATUS) & VIRTIO_CONFIG_S_NEEDS_RESET));
        TEST_ASSERT(rd(VIRTIO_MMIO_INTERRUPT_STATUS) & VIRTIO_MMIO_INT_CONFIG);
    }
    bring_up(base);
    TEST_ASSERT(!(rd(VIRTIO_MMIO_STATUS) & VIRTIO_CONFIG_S_NEEDS_RESET));
    memcpy(gmem + TXBUF, &zh, 12);
    post(1, 0, c1, 1);
    TEST_ASSERT(recv(sv[1], got, sizeof(got), 0) == 72);
    post(0, 0, r5, 1);
    tap_cb(NULL);
    TEST_ASSERT(USED(1)->idx == 1 && USED(0)->idx == 1 && USED(0)->ring[0].len == 12 + 60);

    close(sv[0]);
    close(sv[1]);
    printf("virtio_net %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
