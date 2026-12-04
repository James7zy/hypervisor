/* SPDX-License-Identifier: BSD-3-Clause */
/* DM-008: the virtio-blk backend driven through the virtio-mmio registers
 * like a guest driver: fake guest memory, a temporary file as the disk. */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <linux/virtio_blk.h>
#include <linux/virtio_mmio.h>
#include "host_test.h"
#include "mem.h"
#include "virtio.h"
#include "virtio_block.h"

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
#define DESC(i) (((struct vring_desc *)gmem)[i])
#define AVAIL   ((struct vring_avail *)(gmem + 0x100))
#define USED    ((struct vring_used *)(gmem + 0x200))
#define HDR     0x1000U
#define DATA    0x2000U         /* 4 KB */
#define STATUS  0x3000U
#define SECTORS 128U            /* the 64 KB disk */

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

/* Post one chain, notify, return its used.len (and the status byte). */
static uint32_t request(const struct seg *s, int n, uint8_t *status)
{
    uint16_t u = USED->idx;

    for (int i = 0; i < n; i++)
        DESC(i) = (struct vring_desc){ .addr = s[i].addr, .len = s[i].len,
            .flags = (uint16_t)((s[i].write ? VRING_DESC_F_WRITE : 0) |
                                (i + 1 < n ? VRING_DESC_F_NEXT : 0)),
            .next = (uint16_t)(i + 1) };
    gmem[STATUS] = 0xEE;
    AVAIL->ring[AVAIL->idx % QS] = 0;
    AVAIL->idx++;
    wr(VIRTIO_MMIO_QUEUE_NOTIFY, 0);
    TEST_ASSERT((uint16_t)(USED->idx - u) == 1);
    *status = gmem[STATUS];
    return USED->ring[u % QS].len;
}

static void header(uint32_t type, uint64_t sector)
{
    struct virtio_blk_outhdr h = { .type = type, .sector = sector };
    memcpy(gmem + HDR, &h, sizeof(h));
}

int main(void)
{
    char path[] = "/tmp/vblk-test-XXXXXX";
    int fd = mkstemp(path);
    uint8_t disk[SECTORS * 512], st;
    struct stat sb;

    TEST_ASSERT(fd >= 0);
    for (size_t i = 0; i < sizeof(disk); i++)
        disk[i] = (uint8_t)(i * 7 + 3);
    TEST_ASSERT(write(fd, disk, 100) == 100);           /* not a multiple of 512 */
    TEST_ASSERT(virtio_block_init(NULL, &(struct virtio_where){ .ipa = IPA, .irq = 98, .slot = -1 }, path) == -EINVAL);
    TEST_ASSERT(virtio_block_init(NULL, &(struct virtio_where){ .ipa = IPA, .irq = 98, .slot = -1 }, "/nonexistent/disk") == -ENOENT);
    TEST_ASSERT(pwrite(fd, disk, sizeof(disk), 0) == (ssize_t)sizeof(disk));
    TEST_ASSERT(virtio_block_init(NULL, &(struct virtio_where){ .ipa = IPA, .irq = 98, .slot = -1 }, path) == 0);
    TEST_ASSERT(virtio_block_init(NULL, &(struct virtio_where){ .ipa = IPA + 0x200, .irq = 99, .slot = -1 }, path) == -EBUSY);   /* one disk */

    /* Identity, features and config: capacity in sectors, seg_max 32. */
    TEST_ASSERT(rd(VIRTIO_MMIO_DEVICE_ID) == 2);
    wr(VIRTIO_MMIO_DEVICE_FEATURES_SEL, 0);
    TEST_ASSERT(rd(VIRTIO_MMIO_DEVICE_FEATURES) ==
                ((1U << VIRTIO_BLK_F_FLUSH) | (1U << VIRTIO_BLK_F_SEG_MAX)));
    wr(VIRTIO_MMIO_DEVICE_FEATURES_SEL, 1);
    TEST_ASSERT(rd(VIRTIO_MMIO_DEVICE_FEATURES) == 1);
    TEST_ASSERT(rd(VIRTIO_MMIO_CONFIG) == SECTORS && rd(VIRTIO_MMIO_CONFIG + 4) == 0);
    TEST_ASSERT(rd(VIRTIO_MMIO_CONFIG + 8) == 0 && rd(VIRTIO_MMIO_CONFIG + 12) == 32);

    /* A driver's bring-up with FLUSH and SEG_MAX. */
    memset(gmem, 0, sizeof(gmem));
    wr(VIRTIO_MMIO_STATUS, VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER);
    wr(VIRTIO_MMIO_DRIVER_FEATURES_SEL, 0);
    wr(VIRTIO_MMIO_DRIVER_FEATURES, (1U << VIRTIO_BLK_F_FLUSH) | (1U << VIRTIO_BLK_F_SEG_MAX));
    wr(VIRTIO_MMIO_DRIVER_FEATURES_SEL, 1);
    wr(VIRTIO_MMIO_DRIVER_FEATURES, 1);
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

    /* Write two sectors from two segments, read them back as one. */
    for (unsigned i = 0; i < 1024; i++)
        gmem[DATA + i] = (uint8_t)(0xA0 ^ i);
    header(VIRTIO_BLK_T_OUT, 2);
    struct seg w[] = { { HDR, 16, 0 }, { DATA, 512, 0 }, { DATA + 512, 512, 0 }, { STATUS, 1, 1 } };
    TEST_ASSERT(request(w, 4, &st) == 1 && st == VIRTIO_BLK_S_OK);
    TEST_ASSERT(pread(fd, disk, 1024, 1024) == 1024 && memcmp(disk, gmem + DATA, 1024) == 0);
    memset(gmem + DATA, 0, 1024);
    header(VIRTIO_BLK_T_IN, 2);
    struct seg r[] = { { HDR, 16, 0 }, { DATA, 1024, 1 }, { STATUS, 1, 1 } };
    TEST_ASSERT(request(r, 3, &st) == 1025 && st == VIRTIO_BLK_S_OK);
    TEST_ASSERT(memcmp(disk, gmem + DATA, 1024) == 0);
    TEST_ASSERT(pulses >= 2);

    /* Flush; GET_ID whole and cut short; zero-length read. */
    header(VIRTIO_BLK_T_FLUSH, 999);                    /* sector ignored */
    struct seg f[] = { { HDR, 16, 0 }, { STATUS, 1, 1 } };
    TEST_ASSERT(request(f, 2, &st) == 1 && st == VIRTIO_BLK_S_OK);
    header(VIRTIO_BLK_T_GET_ID, 0);
    struct seg id[] = { { HDR, 16, 0 }, { DATA, 20, 1 }, { STATUS, 1, 1 } };
    TEST_ASSERT(request(id, 3, &st) == 21 && st == VIRTIO_BLK_S_OK);
    TEST_ASSERT(memcmp(gmem + DATA, "hyper-vblk\0\0\0\0\0\0\0\0\0\0", 20) == 0);
    struct seg id8[] = { { HDR, 16, 0 }, { DATA + 100, 8, 1 }, { STATUS, 1, 1 } };
    TEST_ASSERT(request(id8, 3, &st) == 9 && memcmp(gmem + DATA + 100, "hyper-vb", 8) == 0);
    header(VIRTIO_BLK_T_IN, 5);
    TEST_ASSERT(request(f, 2, &st) == 1 && st == VIRTIO_BLK_S_OK);
    /* The last two sectors exactly: the bound's other side. */
    struct seg end[] = { { HDR, 16, 0 }, { DATA, 1024, 1 }, { STATUS, 1, 1 } };
    header(VIRTIO_BLK_T_IN, SECTORS - 2);
    TEST_ASSERT(request(end, 3, &st) == 1025 && st == VIRTIO_BLK_S_OK);

    /* Refused with IOERR, the file untouched: past the end, a sector that
     * would overflow, a length not of whole sectors, wrong data direction,
     * a writable or short header. */
    struct seg big[] = { { HDR, 16, 0 }, { DATA, 1024, 1 }, { STATUS, 1, 1 } };
    header(VIRTIO_BLK_T_IN, SECTORS - 1);
    TEST_ASSERT(request(big, 3, &st) == 1 && st == VIRTIO_BLK_S_IOERR);
    header(VIRTIO_BLK_T_OUT, ~0ULL);
    TEST_ASSERT(request(w, 4, &st) == 1 && st == VIRTIO_BLK_S_IOERR);
    header(VIRTIO_BLK_T_IN, 0);
    struct seg odd[] = { { HDR, 16, 0 }, { DATA, 100, 1 }, { STATUS, 1, 1 } };
    TEST_ASSERT(request(odd, 3, &st) == 1 && st == VIRTIO_BLK_S_IOERR);
    header(VIRTIO_BLK_T_IN, 0);
    struct seg rdonly[] = { { HDR, 16, 0 }, { DATA, 512, 0 }, { STATUS, 1, 1 } };
    TEST_ASSERT(request(rdonly, 3, &st) == 1 && st == VIRTIO_BLK_S_IOERR);
    header(VIRTIO_BLK_T_OUT, 0);
    struct seg wronly[] = { { HDR, 16, 0 }, { DATA, 512, 1 }, { STATUS, 1, 1 } };
    TEST_ASSERT(request(wronly, 3, &st) == 1 && st == VIRTIO_BLK_S_IOERR);
    struct seg whdr[] = { { HDR, 16, 1 }, { DATA, 512, 1 }, { STATUS, 1, 1 } };
    TEST_ASSERT(request(whdr, 3, &st) == 1 && st == VIRTIO_BLK_S_IOERR);
    struct seg shdr[] = { { HDR, 8, 0 }, { STATUS, 1, 1 } };
    TEST_ASSERT(request(shdr, 2, &st) == 1 && st == VIRTIO_BLK_S_IOERR);
    header(99, 0);
    TEST_ASSERT(request(f, 2, &st) == 1 && st == VIRTIO_BLK_S_UNSUPP);
    header(VIRTIO_BLK_T_GET_ID, 0);                 /* nowhere to put the ID */
    TEST_ASSERT(request(f, 2, &st) == 1 && st == VIRTIO_BLK_S_IOERR);

    /* No usable status (two bytes, read-only, or a one-segment chain):
     * returned with nothing written. */
    header(VIRTIO_BLK_T_FLUSH, 0);
    struct seg s2[] = { { HDR, 16, 0 }, { STATUS, 2, 1 } };
    TEST_ASSERT(request(s2, 2, &st) == 0 && st == 0xEE);
    struct seg sro[] = { { HDR, 16, 0 }, { STATUS, 1, 0 } };
    TEST_ASSERT(request(sro, 2, &st) == 0 && st == 0xEE);
    struct seg one[] = { { STATUS, 1, 1 } };
    TEST_ASSERT(request(one, 1, &st) == 0 && st == 0xEE);

    /* A chain longer than 34 segments is refused by the ring code: taken
     * off the ring, never answered, counted; the next request still works. */
    {
        uint16_t u = USED->idx;

        for (int i = 0; i < 35; i++)
            DESC(i % QS) = (struct vring_desc){ .addr = DATA, .len = 512,
                                                .flags = VRING_DESC_F_NEXT,
                                                .next = (uint16_t)((i + 1) % QS) };
        AVAIL->ring[AVAIL->idx % QS] = 0;
        AVAIL->idx++;
        wr(VIRTIO_MMIO_QUEUE_NOTIFY, 0);
        TEST_ASSERT(USED->idx == u);
        header(VIRTIO_BLK_T_FLUSH, 0);
        TEST_ASSERT(request(f, 2, &st) == 1 && st == VIRTIO_BLK_S_OK);
    }

    /* The file never grew, whatever the guest asked. */
    TEST_ASSERT(fstat(fd, &sb) == 0 && sb.st_size == (off_t)sizeof(disk));
    unsigned long long rdn, wrn, fl, err;
    virtio_block_counts(&rdn, &wrn, &fl, &err);
    TEST_ASSERT(rdn == 2 && wrn == 1 && fl == 2 && err == 13);   /* the empty read is not counted */

    close(fd);
    unlink(path);
    printf("virtio_block %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
