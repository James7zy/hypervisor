/* SPDX-License-Identifier: BSD-3-Clause */
/* ADR-0039: the DM's guest device tree. Bounds and header here; the
 * tree itself is written to argv[1] for guest_fdt_compare.py to check
 * against guest/qemu_virt.dts with dtc. */
#include <stdio.h>
#include <string.h>
#include "host_test.h"
#include "guest_layout.h"

int tests_run;
int tests_failed;

static uint8_t buf[0x4000];

static uint32_t be32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

int main(int argc, char **argv)
{
    struct guest_dt dt = {
        .ram_size = GUEST_RAM_MAX, .nr_vcpus = GUEST_NR_VCPUS,
        .bootargs = "console=ttyAMA0 hv.vm=2",
        .initrd_start = GUEST_INITRD_IPA, .initrd_end = GUEST_INITRD_IPA + 0x100000,
    };
    size_t n = guest_fdt_build(buf, sizeof(buf), &dt);

    TEST_ASSERT(n > 56 && (n & 3U) == 0);
    TEST_ASSERT(be32(buf) == 0xD00DFEEDU && be32(buf + 4) == n);
    TEST_ASSERT(be32(buf + 20) == 17 && be32(buf + 24) == 16);
    /* The strings end the blob, padded to 4 bytes. */
    TEST_ASSERT(n - (be32(buf + 12) + be32(buf + 32)) < 4);
    TEST_ASSERT(be32(buf + 40) == 0 && be32(buf + 52) == 0); /* rsvmap terminator */

    /* Exactly enough room works; one byte less writes nothing usable. */
    static uint8_t tight[sizeof(buf)];
    TEST_ASSERT(guest_fdt_build(tight, n, &dt) == n && memcmp(tight, buf, n) == 0);
    TEST_ASSERT(guest_fdt_build(tight, n - 1, &dt) == 0);
    TEST_ASSERT(guest_fdt_build(tight, 8, &dt) == 0);

    /* RAM must cover the DTB and fit the hypervisor's window. */
    struct guest_dt bad = dt;
    bad.ram_size = GUEST_DTB_IPA - GUEST_RAM_BASE + GUEST_DTB_MAX - 1;
    TEST_ASSERT(guest_fdt_build(tight, sizeof(tight), &bad) == 0);
    bad.ram_size = GUEST_RAM_MAX + 0x1000;
    TEST_ASSERT(guest_fdt_build(tight, sizeof(tight), &bad) == 0);
    bad.ram_size = GUEST_DTB_IPA - GUEST_RAM_BASE + GUEST_DTB_MAX;     /* just enough */
    TEST_ASSERT(guest_fdt_build(tight, sizeof(tight), &bad) != 0);
    bad = dt;
    bad.nr_vcpus = 0;
    TEST_ASSERT(guest_fdt_build(tight, sizeof(tight), &bad) == 0);
    bad.nr_vcpus = 9;
    TEST_ASSERT(guest_fdt_build(tight, sizeof(tight), &bad) == 0);
    bad.nr_vcpus = 8;
    TEST_ASSERT(guest_fdt_build(tight, sizeof(tight), &bad) != 0);
    bad = dt;
    bad.initrd_end = bad.initrd_start - 1;
    TEST_ASSERT(guest_fdt_build(tight, sizeof(tight), &bad) == 0);

    if (argc > 1) {
        FILE *f = fopen(argv[1], "wb");

        TEST_ASSERT(f != NULL && fwrite(buf, 1, n, f) == n && fclose(f) == 0);
    }

    /* DM-005/ARM: slots 0 and 1 are VM1's two virtio-mmio nodes; every slot
     * fits; a bit past the last slot is refused. */
    bad = dt;
    bad.virtio_slots = (1ULL << GUEST_VIRTIO_SLOTS) - 1;
    TEST_ASSERT(guest_fdt_build(tight, sizeof(tight), &bad) > n);
    bad.virtio_slots = 1ULL << GUEST_VIRTIO_SLOTS;
    TEST_ASSERT(guest_fdt_build(tight, sizeof(tight), &bad) == 0);
    bad.virtio_slots = 3;
    size_t nv = guest_fdt_build(tight, sizeof(tight), &bad);
    TEST_ASSERT(nv > n);
    if (argc > 2) {
        FILE *f = fopen(argv[2], "wb");

        TEST_ASSERT(f != NULL && fwrite(tight, 1, nv, f) == nv && fclose(f) == 0);
    }
    printf("guest_fdt %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
