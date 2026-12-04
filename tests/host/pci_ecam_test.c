/* SPDX-License-Identifier: BSD-3-Clause */
/* DM-012/ARM: the ECAM window in front of the PCI core, as forwarded
 * accesses arrive through the DM's MMIO range table -- the offset's
 * device / function / register decode, the window's end, the core's access
 * policy for odd sizes and misalignment, and the INTx swizzle the device
 * tree's interrupt-map describes. */
#include <errno.h>
#include "guest_layout.h"
#include "host_test.h"
#include "mem.h"
#include "pci_core.h"
#include "pci_ecam.h"

int tests_run;
int tests_failed;

int vm_inject_msi(struct vmctx *ctx, uint64_t addr, uint32_t data, uint32_t devid)
{
    (void)ctx; (void)addr; (void)data; (void)devid;
    return -ENOSYS;
}
int vm_set_gsi_irq(struct vmctx *ctx, uint32_t gsi, uint32_t op)
{
    (void)ctx; (void)gsi; (void)op;
    return 0;
}
/* H-284: pci_vm_created's window call (vmmapi.c, not linked). */
int vm_set_mmio_window(struct vmctx *ctx, uint64_t base, uint64_t size)
{
    (void)ctx; (void)base; (void)size;
    return 0;
}

#define CFG(dev, fn, reg) (GUEST_PCI_ECAM + ((uint64_t)(dev) << 15) + ((fn) << 12) + (reg))

static int mmio(int write, uint64_t addr, uint64_t size, uint64_t *val)
{
    struct hv_hsm_io_req r = { .type = HV_HSM_IO_TYPE_MMIO, .addr = addr, .size = size,
                               .dir = write ? HV_HSM_IO_DIR_WRITE : HV_HSM_IO_DIR_READ,
                               .value = *val };
    int rc = emulate_mem(NULL, &r);

    if (!write)
        *val = r.value;
    return rc;
}

/* A read that the window handles; its value as the hypervisor would cut it. */
static uint64_t rd(uint64_t addr, int size)
{
    uint64_t v = 0x5A5A5A5A5A5A5A5AULL;

    TEST_ASSERT(mmio(0, addr, (uint64_t)size, &v) == 0);
    return size == 8 ? v : v & ((1ULL << (8 * size)) - 1);
}

static void wr(uint64_t addr, int size, uint64_t v)
{
    TEST_ASSERT(mmio(1, addr, (uint64_t)size, &v) == 0);
}

/* A device at slot 5 that records the register the core was asked for. */
static int seen_off, seen_bytes;

static int probe_init(struct vmctx *ctx, struct pci_vdev *pi, char *opts)
{
    (void)ctx; (void)opts;
    pci_set_cfgdata16(pi, PCIR_VENDOR, 0xABCD);
    pci_set_cfgdata16(pi, PCIR_DEVICE, 0x0005);
    return 0;
}

static int probe_read(struct vmctx *ctx, int vcpu, struct pci_vdev *pi, int offset, int bytes,
                      uint32_t *retval)
{
    (void)ctx; (void)vcpu; (void)pi; (void)retval;
    seen_off = offset;
    seen_bytes = bytes;
    return 1;           /* the core's default read */
}

static struct pci_vdev_ops probe_ops = {
    .class_name = "probe", .vdev_init = probe_init, .vdev_cfgread = probe_read,
};

int main(void)
{
    struct pci_vdev *probe = NULL;
    uint64_t v;

    TEST_ASSERT(arm64_pci_init(NULL) == 0);
    TEST_ASSERT(pci_emul_add(NULL, 5, &probe_ops, NULL, &probe) == 0);

    /* 00:00.0 is the host bridge: 1275:1275, class 0600, a normal header. */
    TEST_ASSERT(rd(CFG(0, 0, 0x00), 4) == 0x12751275U);
    TEST_ASSERT(rd(CFG(0, 0, 0x08), 4) >> 16 == 0x0600U);
    TEST_ASSERT(rd(CFG(0, 0, 0x0a), 2) == 0x0600U && rd(CFG(0, 0, 0x0b), 1) == 0x06U);
    TEST_ASSERT(rd(CFG(0, 0, 0x0e), 1) == 0x00U);
    /* Writes reach the core: INTLINE holds a byte, the IDs are read-only. */
    wr(CFG(0, 0, 0x3c), 1, 0x5A);
    TEST_ASSERT(rd(CFG(0, 0, 0x3c), 1) == 0x5AU);
    wr(CFG(0, 0, 0x00), 4, 0);
    TEST_ASSERT(rd(CFG(0, 0, 0x00), 4) == 0x12751275U);

    /* Device and register decode: slot 5, register 0x2c, 2 bytes. */
    TEST_ASSERT(rd(CFG(5, 0, 0x00), 4) == 0x0005ABCDU);
    TEST_ASSERT(rd(CFG(5, 0, 0x2c), 2) == 0 && seen_off == 0x2c && seen_bytes == 2);
    TEST_ASSERT(rd(CFG(5, 0, 0x3e), 1) == 0 && seen_off == 0x3e && seen_bytes == 1);
    /* Function bits: 05.1 and 05.7 are empty; so is slot 4, and slot 31. */
    TEST_ASSERT(rd(CFG(5, 1, 0x00), 4) == 0xFFFFFFFFU && rd(CFG(5, 7, 0x00), 4) == 0xFFFFFFFFU);
    TEST_ASSERT(rd(CFG(4, 0, 0x00), 4) == 0xFFFFFFFFU && rd(CFG(31, 0, 0x00), 4) == 0xFFFFFFFFU);
    /* Extended space: 0x100 says "no capability"; past it all ones. */
    TEST_ASSERT(rd(CFG(0, 0, 0x100), 4) == 0 && rd(CFG(0, 0, 0xFFC), 4) == 0xFFFFFFFFU);

    /* The last word of the window is 1f.7's 0xFFC; one past is not ours,
     * nor is a word straddling the end: bus 1 does not exist here. */
    TEST_ASSERT(rd(GUEST_PCI_ECAM + GUEST_PCI_ECAM_SIZE - 4, 4) == 0xFFFFFFFFU);
    v = 0;
    TEST_ASSERT(mmio(0, GUEST_PCI_ECAM + GUEST_PCI_ECAM_SIZE, 4, &v) == -ESRCH);
    TEST_ASSERT(mmio(0, GUEST_PCI_ECAM + GUEST_PCI_ECAM_SIZE - 2, 4, &v) == -ESRCH);
    TEST_ASSERT(mmio(0, GUEST_PCI_ECAM - 4, 4, &v) == -ESRCH);

    /* Odd sizes and misalignment are handled, never a miss: reads all ones,
     * writes nothing. An 8-byte ldr reads all 64 bits as ones. */
    TEST_ASSERT(rd(CFG(0, 0, 0x00), 8) == ~0ULL);
    TEST_ASSERT(rd(CFG(0, 0, 0x01), 2) == 0xFFFFU && rd(CFG(0, 0, 0x02), 4) == 0xFFFFFFFFU);
    TEST_ASSERT(rd(CFG(0, 0, 0x00), 3) == 0xFFFFFFU);
    wr(CFG(0, 0, 0x38), 8, 0x1111111111111111ULL);
    wr(CFG(0, 0, 0x3a), 4, 0x22222222U);
    wr(CFG(0, 0, 0x3b), 2, 0x3333U);
    TEST_ASSERT(rd(CFG(0, 0, 0x3c), 1) == 0x5AU);

    /* INTx: the interrupt-map's swizzle as HSM lines (SPI + 32). */
    TEST_ASSERT(pci_intx_gsi(0, 0) == 32U + GUEST_PCI_SPI);
    TEST_ASSERT(pci_intx_gsi(1, 3) == 32U + GUEST_PCI_SPI);
    TEST_ASSERT(pci_intx_gsi(2, 1) == 32U + GUEST_PCI_SPI + 3U);
    TEST_ASSERT(pci_intx_gsi(7, 0) == pci_intx_gsi(3, 0));
    TEST_ASSERT(pci_lintr_request(probe) == 0 &&
                rd(CFG(5, 0, PCIR_INTLINE), 1) == 32U + GUEST_PCI_SPI + 1U &&
                rd(CFG(5, 0, PCIR_INTPIN), 1) == 1U);

    printf("pci_ecam %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
