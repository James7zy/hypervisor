/* SPDX-License-Identifier: BSD-3-Clause */
/* HV-027: a passed-through function's configuration space as its VM sees
 * it -- BAR sizing and immobility, the command register mask, the
 * dropped header writes and the capabilities passed through -- against a
 * fake device. */
#include <string.h>
#include "host_test.h"
#include "../../hypervisor/arch/x86/common/pci.h"

int tests_run;
int tests_failed;

static u8 cs[256];              /* the device's configuration space */
static u32 writes;

u32 pci_cfg_read(u16 bdf, u32 off, u32 size)
{
    u32 v = 0;

    (void)bdf;
    memcpy(&v, cs + off, size);
    return v;
}

void pci_cfg_write(u16 bdf, u32 off, u32 size, u32 val)
{
    (void)bdf;
    memcpy(cs + off, &val, size);
    writes++;
}

static void put32(u32 off, u32 v) { memcpy(cs + off, &v, 4); }

/* edu-like: BAR0 32-bit 1 MB, BAR1 io 32 B, BAR2/3 a 64-bit prefetchable
 * 8 GB, a ROM BAR the firmware left set, a capability at 0x40. */
static const struct pci_pdev dev = {
    .bdf = 0x20,
    .bar = { { 0xFE800000U, 0x100000U, false, false }, { 0xC000U, 0x20U, true, false },
             { 0x800000000ULL, 0x200000000ULL, false, true } },
};

static void reset(void)
{
    memset(cs, 0, sizeof(cs));
    put32(0x00, 0x11E81234U);
    put32(0x04, 0x02100003U);           /* status: caps, a pending error; I/O | Memory */
    put32(0x10, 0xFE800000U);
    put32(0x14, 0xC001U);
    put32(0x18, 0x0000000CU);           /* 64-bit prefetchable, low half */
    put32(0x1C, 0x8U);
    put32(0x30, 0xFEB00001U);
    put32(0x40, 0x00005005U);
    writes = 0;
}

static void test_bars(void)
{
    struct pci_vdev v = { &dev, 0 };

    reset();
    TEST_ASSERT(pci_vdev_read(&v, 0x00, 4) == 0x11E81234U);
    TEST_ASSERT(pci_vdev_read(&v, 0x02, 2) == 0x11E8U && pci_vdev_read(&v, 0x01, 1) == 0x12U);
    /* Sizing: all ones, read the mask, restore, read the base. */
    pci_vdev_write(&v, 0x10, 4, 0xFFFFFFFFU);
    TEST_ASSERT(pci_vdev_read(&v, 0x10, 4) == 0xFFF00000U);
    pci_vdev_write(&v, 0x10, 4, 0xFE800000U);
    TEST_ASSERT(pci_vdev_read(&v, 0x10, 4) == 0xFE800000U);
    pci_vdev_write(&v, 0x14, 4, 0xFFFFFFFFU);
    TEST_ASSERT(pci_vdev_read(&v, 0x14, 4) == 0xFFFFFFE1U);              /* io, flag kept */
    pci_vdev_write(&v, 0x18, 4, 0xFFFFFFFFU);
    pci_vdev_write(&v, 0x1C, 4, 0xFFFFFFFFU);
    TEST_ASSERT(pci_vdev_read(&v, 0x18, 4) == 0x0000000CU);              /* 8 GB: low half 0 */
    TEST_ASSERT(pci_vdev_read(&v, 0x1C, 4) == 0xFFFFFFFEU);
    pci_vdev_write(&v, 0x20, 4, 0xFFFFFFFFU);
    TEST_ASSERT(pci_vdev_read(&v, 0x20, 4) == 0U);                       /* not implemented */
    /* Moving, or a partial write: the base stays, nothing reaches the device. */
    pci_vdev_write(&v, 0x10, 4, 0x10000000U);
    pci_vdev_write(&v, 0x12, 2, 0xFFFFU);
    TEST_ASSERT(pci_vdev_read(&v, 0x10, 4) == 0xFE800000U);
    TEST_ASSERT(writes == 0U);
    /* The ROM BAR reads 0 and cannot be set. */
    TEST_ASSERT(pci_vdev_read(&v, 0x30, 4) == 0U);
    pci_vdev_write(&v, 0x30, 4, 0xFFFFFFFFU);
    TEST_ASSERT(pci_vdev_read(&v, 0x30, 4) == 0U && writes == 0U);
}

static void test_cmd(void)
{
    struct pci_vdev v = { &dev, 0 };

    reset();
    /* Every command bit and every status bit: only Memory, Bus Master and
     * INTx Disable change; the status half is never written (RW1C). */
    pci_vdev_write(&v, 0x04, 4, 0xFFFF0000U | 0x0546U);
    TEST_ASSERT(pci_vdev_read(&v, 0x04, 4) == 0x02100407U);
    pci_vdev_write(&v, 0x04, 2, 0x0000U);
    TEST_ASSERT(pci_vdev_read(&v, 0x04, 4) == 0x02100001U);
    /* Byte writes: the high command byte alone (INTx Disable) leaves the
     * low byte; a status-only write does nothing. */
    pci_vdev_write(&v, 0x05, 1, 0x04U);
    TEST_ASSERT(pci_vdev_read(&v, 0x04, 2) == 0x0401U);
    writes = 0;
    pci_vdev_write(&v, 0x06, 2, 0xFFFFU);
    TEST_ASSERT(writes == 0U && pci_vdev_read(&v, 0x06, 2) == 0x0210U);
}

/* A reset the guest started cleared the BARs: Memory Space on puts them
 * back before decoding starts; already on, nothing is rewritten. */
static void test_restore(void)
{
    struct pci_vdev v = { &dev, 0 };

    reset();
    put32(0x04, 0x00100000U);
    put32(0x10, 0);
    put32(0x18, 0x0000000CU);
    put32(0x1C, 0);
    pci_vdev_write(&v, 0x04, 2, 0x0006U);
    TEST_ASSERT(pci_vdev_read(&v, 0x10, 4) == 0xFE800000U);
    /* The fake has no read-only type bits: compare the address only. */
    TEST_ASSERT((pci_vdev_read(&v, 0x18, 4) & ~0xFU) == 0U && pci_vdev_read(&v, 0x1C, 4) == 0x8U);
    TEST_ASSERT(pci_vdev_read(&v, 0x14, 4) == 0xC000U);                  /* io: base */
    TEST_ASSERT(pci_vdev_read(&v, 0x04, 2) == 0x0006U);
    put32(0x10, 0);
    writes = 0;
    pci_vdev_write(&v, 0x04, 2, 0x0002U);
    TEST_ASSERT(writes == 1U && pci_vdev_read(&v, 0x10, 4) == 0U);
}

/* PCIe capability at 0x50 (chained from 0x40): Max_Payload_Size, Phantom
 * Functions and ARI Forwarding keep the device's values; the rest of
 * Device Control (Initiate FLR here) goes through. */
static void test_pcie(void)
{
    struct pci_vdev v = { &dev, 0 };

    reset();
    put32(0x34, 0x40U);
    put32(0x40, 0x00005005U);           /* MSI, next 0x50 */
    put32(0x50, 0x00020010U);           /* PCIe */
    put32(0x58, 0x00000020U);           /* DevCtl: MPS 256 B */
    put32(0x78, 0x00000020U);           /* DevCtl2: ARI on */
    pci_vdev_write(&v, 0x58, 2, 0x82A0U);               /* FLR, MPS 512 B, phantom */
    TEST_ASSERT(pci_vdev_read(&v, 0x58, 2) == 0x8020U);
    pci_vdev_write(&v, 0x58, 4, 0xFFFF0000U);           /* MPS 128 B, status written */
    TEST_ASSERT(pci_vdev_read(&v, 0x58, 4) == 0xFFFF0020U);
    pci_vdev_write(&v, 0x59, 1, 0x02U);                 /* phantom alone */
    TEST_ASSERT(pci_vdev_read(&v, 0x58, 2) == 0x0020U);
    pci_vdev_write(&v, 0x78, 1, 0x00U);
    TEST_ASSERT(pci_vdev_read(&v, 0x78, 1) == 0x20U);
    /* MSI's control at 0x42 is not Device Control: written as is. */
    pci_vdev_write(&v, 0x42, 2, 0x0081U);
    TEST_ASSERT(pci_vdev_read(&v, 0x40, 4) == 0x00815005U);
}

static void test_rest(void)
{
    struct pci_vdev v = { &dev, 0 };

    reset();
    /* The rest of the header is dropped: interrupt line, latency, BIST. */
    pci_vdev_write(&v, 0x3C, 1, 0x0BU);
    pci_vdev_write(&v, 0x0C, 4, 0xFFFFFFFFU);
    TEST_ASSERT(writes == 0U && pci_vdev_read(&v, 0x3C, 1) == 0U);
    /* Capabilities pass through at the size written. */
    pci_vdev_write(&v, 0x42, 2, 0x0081U);
    TEST_ASSERT(writes == 1U && pci_vdev_read(&v, 0x40, 4) == 0x00815005U);
}

int main(void)
{
    test_bars();
    test_cmd();
    test_restore();
    test_pcie();
    test_rest();
    printf("x86_pci_vdev %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
