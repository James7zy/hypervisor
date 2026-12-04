/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * DM-012/ARM: ECAM (PCIe Base 6.0, 7.2.2) for the arm64 guest, in front of
 * the PCI core: an offset in the window is bus (27:20), device (19:15),
 * function (14:12) and register (11:0). The window holds bus 0 only (the
 * device tree's bus-range); past it is no range of ours. The access policy
 * is the core's -- 1, 2 or 4 bytes, aligned -- so anything else (an 8-byte
 * ldr) reads all ones and writes nothing, and is still handled.
 */
#include "guest_layout.h"
#include "mem.h"
#include "pci_core.h"
#include "pci_ecam.h"

static int ecam_access(struct vmctx *ctx, int vcpu, int dir, uint64_t addr, int size,
                       uint64_t *val, void *arg1, long arg2)
{
    uint64_t off = addr - GUEST_PCI_ECAM;
    uint32_t v = (uint32_t)*val;

    (void)arg1; (void)arg2;
    (void)emulate_pci_cfgrw(ctx, vcpu, dir == MEM_F_READ, (int)(off >> 20 & 0xFF),
                            (int)(off >> 15 & 0x1F), (int)(off >> 12 & 0x7),
                            (int)(off & 0xFFF), size, &v);
    if (dir == MEM_F_READ)
        *val = size == 8 ? ~0ULL : v;      /* the hypervisor cuts it to the width */
    return 0;
}

/* The interrupt-map's swizzle (guest_layout.h), as an HSM line: SPI + 32. */
uint32_t pci_intx_gsi(int slot, int pin)
{
    return 32U + GUEST_PCI_SPI + (uint32_t)(slot + pin) % GUEST_PCI_SPIS;
}

/* HV-021: the hypervisor's vITS translates them. */
bool pci_msix_supported(void)
{
    return true;
}

int arm64_pci_init(struct vmctx *ctx)
{
    static const struct mem_range ecam = {
        "pci-ecam", MEM_F_RW, ecam_access, NULL, 0, GUEST_PCI_ECAM, GUEST_PCI_ECAM_SIZE,
    };
    int rc;

    init_pci(ctx, GUEST_PCI_MMIO, GUEST_PCI_MMIO_END);
    if ((rc = pci_emul_add(ctx, 0, &pci_ops_hostbridge, NULL, NULL)) != 0)
        return rc;
    return register_mem(&ecam);
}
