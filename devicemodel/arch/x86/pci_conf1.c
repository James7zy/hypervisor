/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * DM-012/AMD: PCI configuration mechanism #1 (PCI Local Bus 3.0, 3.2.2.3.2)
 * for the x86 guest, in front of the PCI core. CF8 is a dword-only latch --
 * enable (bit 31), bus, device, function, register (bits 23:2), the
 * reserved bits read 0; a narrower access (Linux's outb to 0xCFB) is
 * ignored and reads all ones. CFC-CFF reach register (CF8 & 0xFC) + the
 * port's low bits; with the enable bit clear they are an empty bus.
 * Linux finds the mechanism by writing 0x80000000 to CF8 and reading it
 * back, then reads bus 0 for a host bridge (pci_sanity_check).
 */
#include "guest_layout.h"
#include "inout.h"
#include "pci_conf1.h"
#include "pci_core.h"

#define CONF1_ADDR_PORT 0x0CF8
#define CONF1_DATA_PORT 0x0CFC
#define CONF1_ENABLE    0x80000000U
#define CONF1_MASK      (CONF1_ENABLE | 0x00FFFFFCU)

static uint32_t conf1_addr;

static int conf1_addr_io(struct vmctx *ctx, int vcpu, int in, int port, int bytes,
                         uint32_t *eax, void *arg)
{
    (void)ctx; (void)vcpu; (void)port; (void)arg;
    if (bytes != 4) {
        if (in)
            *eax = 0xFFFFFFFFU;
    } else if (in) {
        *eax = conf1_addr;
    } else {
        conf1_addr = *eax & CONF1_MASK;
    }
    return 0;
}

static int conf1_data_io(struct vmctx *ctx, int vcpu, int in, int port, int bytes,
                         uint32_t *eax, void *arg)
{
    (void)arg;
    if ((conf1_addr & CONF1_ENABLE) == 0) {
        if (in)
            *eax = 0xFFFFFFFFU;
        return 0;
    }
    return emulate_pci_cfgrw(ctx, vcpu, in, (int)(conf1_addr >> 16 & 0xFF),
                             (int)(conf1_addr >> 11 & 0x1F), (int)(conf1_addr >> 8 & 0x7),
                             (int)(conf1_addr & 0xFC) + (port - CONF1_DATA_PORT), bytes, eax);
}

/* DM-006/AMD: the rotation PCI0's _PRT describes. A copy of
 * x86_boot_intx_gsi -- x86_boot.h's <types.h> and our <stdbool.h> cannot
 * share a file -- that x86_guest_layout_test compares for every slot and pin. */
uint32_t pci_intx_gsi(int slot, int pin)
{
    return slot == GUEST_WDT_SLOT ? GUEST_WDT_GSI :
           GUEST_PCI_GSI + (uint32_t)(slot + pin) % GUEST_PCI_GSIS;
}

/* HV-021: HC_VM_INJECT_MSI answers ENOSYS on x86 (no vMSI yet), so no
 * device offers MSI-X; true once the hypervisor delivers them. */
bool pci_msix_supported(void)
{
    return false;
}

int x86_pci_init(struct vmctx *ctx)
{
    static const struct inout_port addr = {
        "pci-conf1-addr", CONF1_ADDR_PORT, 4, IOPORT_F_INOUT, conf1_addr_io, NULL,
    };
    static const struct inout_port data = {
        "pci-conf1-data", CONF1_DATA_PORT, 4, IOPORT_F_INOUT, conf1_data_io, NULL,
    };
    int rc;

    conf1_addr = 0;
    init_pci(ctx, GUEST_PCI_MMIO, GUEST_PCI_MMIO_END);
    if ((rc = pci_emul_add(ctx, 0, &pci_ops_hostbridge, NULL, NULL)) != 0 ||
        (rc = register_inout(&addr)) != 0 || (rc = register_inout(&data)) != 0)
        return rc;
    return 0;
}
