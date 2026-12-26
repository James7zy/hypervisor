/* SPDX-License-Identifier: BSD-3-Clause */
/* The port of ACRN's virtio-rnd backend driven through the virtio-mmio
 * registers like a guest driver, its entropy source a pipe the test
 * fills: what reaches the guest, and how much, is known exactly. */
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>
#include <linux/virtio_mmio.h>
#include "host_test.h"
#include "mem.h"
#include "virtio.h"
#include "virtio_rnd.h"

int tests_run;
int tests_failed;

#define GMEM 0x10000U
static _Alignas(4096) uint8_t gmem[GMEM];

/* Mappings made, and a cap past which they are refused (0: none) so a
 * device that would loop for ever stops at a refused chain instead. */
static unsigned maps, map_cap;

void *paddr_guest2host(struct vmctx *ctx, uint64_t gpa, size_t len)
{
    (void)ctx;
    if (map_cap != 0 && ++maps > map_cap)
        return NULL;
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

int dm_add_fd(int fd, void (*cb)(void *), void *arg)
{
    (void)fd; (void)cb; (void)arg;
    return -ENOSPC;
}

void dm_enable_fd(int fd, int on)
{
    (void)fd; (void)on;
}

#define IPA 0x0b000600ULL
#define QS  8U
#define DESC(i) (((struct vring_desc *)gmem)[i])
#define AVAIL   ((struct vring_avail *)(gmem + 0x100))
#define USED    ((struct vring_used *)(gmem + 0x200))
#define BUF     0x4000U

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

static void bring_up(void)
{
    wr(VIRTIO_MMIO_STATUS, 0);
    wr(VIRTIO_MMIO_STATUS, VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER);
    wr(VIRTIO_MMIO_DRIVER_FEATURES_SEL, 1);
    wr(VIRTIO_MMIO_DRIVER_FEATURES, 1);                 /* VERSION_1 */
    wr(VIRTIO_MMIO_STATUS, VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER |
                           VIRTIO_CONFIG_S_FEATURES_OK);
    wr(VIRTIO_MMIO_QUEUE_SEL, 0);
    wr(VIRTIO_MMIO_QUEUE_NUM, QS);
    wr(VIRTIO_MMIO_QUEUE_DESC_LOW, 0);
    wr(VIRTIO_MMIO_QUEUE_AVAIL_LOW, 0x100);
    wr(VIRTIO_MMIO_QUEUE_USED_LOW, 0x200);
    wr(VIRTIO_MMIO_QUEUE_READY, 1);
    wr(VIRTIO_MMIO_STATUS, VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER |
                           VIRTIO_CONFIG_S_FEATURES_OK | VIRTIO_CONFIG_S_DRIVER_OK);
}

/* One request: a chain of `n` buffers at BUF + 0x100 * i, of len[i] bytes
 * and flags fl[i]; the guest notifies. Returns the used entry's length. */
static unsigned next_desc;
static uint32_t request(unsigned n, const uint32_t *len, const uint16_t *fl)
{
    uint16_t head = (uint16_t)(next_desc % QS), used0 = USED->idx;

    for (unsigned i = 0; i < n; i++) {
        unsigned d = next_desc++ % QS;
        DESC(d) = (struct vring_desc){ .addr = BUF + 0x100 * i, .len = len[i],
            .flags = (uint16_t)(fl[i] | (i + 1 < n ? VRING_DESC_F_NEXT : 0)),
            .next = (uint16_t)(next_desc % QS) };
    }
    AVAIL->ring[AVAIL->idx % QS] = head;
    AVAIL->idx++;
    wr(VIRTIO_MMIO_QUEUE_NOTIFY, 0);
    TEST_ASSERT(USED->idx == (uint16_t)(used0 + 1));
    TEST_ASSERT(USED->ring[used0 % QS].id == head);
    return USED->ring[used0 % QS].len;
}

int main(void)
{
    static const uint16_t W = VRING_DESC_F_WRITE;
    uint8_t src[128], left[128];
    unsigned long long bytes, refused;
    int p[2];

    for (unsigned i = 0; i < sizeof(src); i++)
        src[i] = (uint8_t)(i * 7 + 1);
    TEST_ASSERT(pipe(p) == 0 && fcntl(p[0], F_SETFL, O_NONBLOCK) == 0);
    TEST_ASSERT(virtio_rnd_init(NULL, &(struct virtio_where){ .ipa = IPA, .irq = 100, .slot = -1 }, p[0]) == 0);
    TEST_ASSERT(virtio_rnd_init(NULL, &(struct virtio_where){ .ipa = IPA + 0x200, .irq = 101, .slot = -1 }, p[0]) == -EBUSY);
    TEST_ASSERT(rd(VIRTIO_MMIO_DEVICE_ID) == 4);       /* entropy source */
    wr(VIRTIO_MMIO_DEVICE_FEATURES_SEL, 0);
    TEST_ASSERT(rd(VIRTIO_MMIO_DEVICE_FEATURES) == 0);
    wr(VIRTIO_MMIO_DEVICE_FEATURES_SEL, 1);
    TEST_ASSERT(rd(VIRTIO_MMIO_DEVICE_FEATURES) == 1); /* VERSION_1 only */
    TEST_ASSERT(rd(VIRTIO_MMIO_CONFIG) == 0);           /* no config space */
    bring_up();
    memset(gmem + BUF, 0xEE, 0x400);

    /* A chain of two writable buffers is filled in order, from the source;
     * the used length is what was written, and the guest is told. */
    TEST_ASSERT(write(p[1], src, 64) == 64);
    TEST_ASSERT(request(2, (uint32_t[]){ 16, 32 }, (uint16_t[]){ W, W }) == 48);
    TEST_ASSERT(memcmp(gmem + BUF, src, 16) == 0 && memcmp(gmem + BUF + 0x100, src + 16, 32) == 0);
    TEST_ASSERT(gmem[BUF + 16] == 0xEE && gmem[BUF + 0x100 + 32] == 0xEE);
    TEST_ASSERT(pulses == 1 && (rd(VIRTIO_MMIO_INTERRUPT_STATUS) & 1));

    /* A short read: 16 bytes left for a 64-byte buffer. The used length is
     * 16, nothing past it is touched. */
    TEST_ASSERT(request(1, (uint32_t[]){ 64 }, (uint16_t[]){ W }) == 16);
    TEST_ASSERT(memcmp(gmem + BUF, src + 48, 16) == 0 && gmem[BUF + 16] == 0xEE);

    /* An empty source (EAGAIN) still returns the buffer, with 0 bytes: the
     * driver waits on it and would never notify again. */
    TEST_ASSERT(request(1, (uint32_t[]){ 8 }, (uint16_t[]){ W }) == 0);

    /* The guest is untrusted: a device-readable buffer anywhere in the chain
     * refuses the whole request -- nothing written, nothing drawn from the
     * source, used length 0. */
    memset(gmem + BUF, 0xEE, 0x400);
    TEST_ASSERT(write(p[1], src, 32) == 32);
    TEST_ASSERT(request(2, (uint32_t[]){ 8, 8 }, (uint16_t[]){ W, 0 }) == 0);
    TEST_ASSERT(request(1, (uint32_t[]){ 8 }, (uint16_t[]){ 0 }) == 0);
    TEST_ASSERT(gmem[BUF] == 0xEE && gmem[BUF + 0x100] == 0xEE);
    TEST_ASSERT(read(p[0], left, sizeof(left)) == 32);
    virtio_rnd_counts(&bytes, &refused);
    TEST_ASSERT(bytes == 64 && refused == 2);
    TEST_ASSERT(pulses == 5);

    /* The DM's real source fills a buffer without blocking. */
    int fd = open("/dev/urandom", O_RDONLY);
    TEST_ASSERT(fd >= 0 && dup2(fd, p[0]) == p[0]);
    TEST_ASSERT(request(1, (uint32_t[]){ 128 }, (uint16_t[]){ W }) == 128);

    /* One chain gets at most 4 KiB however long it is (Linux asks 32 to
     * 128 bytes; the device may fill less): the rest is left alone. */
    memset(gmem + BUF, 0xEE, 0x3100);
    TEST_ASSERT(request(2, (uint32_t[]){ 0x3000, 0x3000 }, (uint16_t[]){ W, W }) == 4096);
    {
        int left_alone = 1;

        for (unsigned i = 0x1000; i < 0x3100; i++)
            left_alone &= gmem[BUF + i] == 0xEE;
        TEST_ASSERT(left_alone);
    }

    /* A chain the ring code refuses (its head past the ring) puts the
     * device in NEEDS_RESET and raises the configuration change; after a
     * reset a request is served again. */
    memset(gmem, 0, 0x300);
    bring_up();
    AVAIL->ring[0] = QS;
    AVAIL->idx = 1;
    wr(VIRTIO_MMIO_QUEUE_NOTIFY, 0);
    TEST_ASSERT(USED->idx == 0 && (rd(VIRTIO_MMIO_STATUS) & VIRTIO_CONFIG_S_NEEDS_RESET));
    TEST_ASSERT(rd(VIRTIO_MMIO_INTERRUPT_STATUS) & VIRTIO_MMIO_INT_CONFIG);
    memset(gmem, 0, 0x300);
    bring_up();
    TEST_ASSERT(!(rd(VIRTIO_MMIO_STATUS) & VIRTIO_CONFIG_S_NEEDS_RESET));
    TEST_ASSERT(request(1, (uint32_t[]){ 16 }, (uint16_t[]){ W }) == 16);

    /* The avail ring on the used ring, the source empty: every chain the
     * device returns (head 0, length 0) publishes the next, so the guest
     * needs no second vCPU to keep one notification going. It serves at
     * most a ring's worth of chains, then returns to the DM's loop. */
    int e[2];
    TEST_ASSERT(pipe(e) == 0 && fcntl(e[0], F_SETFL, O_NONBLOCK) == 0 && dup2(e[0], p[0]) == p[0]);
    memset(gmem, 0, 0x300);
    bring_up();
    wr(VIRTIO_MMIO_QUEUE_READY, 0);
    wr(VIRTIO_MMIO_QUEUE_AVAIL_LOW, 0x200);
    wr(VIRTIO_MMIO_QUEUE_READY, 1);
    DESC(0) = (struct vring_desc){ .addr = BUF, .len = 16, .flags = W };
    ((struct vring_avail *)USED)->ring[0] = 0;
    ((struct vring_avail *)USED)->idx = 1;
    maps = 0;
    map_cap = 64 * QS;
    wr(VIRTIO_MMIO_QUEUE_NOTIFY, 0);
    TEST_ASSERT(maps <= QS);
    map_cap = 0;

    printf("virtio_rnd %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
