/* SPDX-License-Identifier: BSD-3-Clause */
/* DM-012/common: the host bridge at bus 0 slot 0, as ACRN's hostbridge.c
 * describes it (NetApp's IDs, from bhyve), without its PCIe root-port
 * capability: the core has no capability chain, and a root-port capability
 * would only make Linux take the host bridge for a root port. */
#include "pci_core.h"

static int pci_hostbridge_init(struct vmctx *ctx, struct pci_vdev *pi, char *opts)
{
    (void)ctx;
    (void)opts;
    pci_set_cfgdata16(pi, PCIR_VENDOR, 0x1275);
    pci_set_cfgdata16(pi, PCIR_DEVICE, 0x1275);
    pci_set_cfgdata8(pi, PCIR_HDRTYPE, PCIM_HDRTYPE_NORMAL);
    pci_set_cfgdata8(pi, PCIR_CLASS, PCIC_BRIDGE);
    pci_set_cfgdata8(pi, PCIR_SUBCLASS, PCIS_BRIDGE_HOST);
    return 0;
}

struct pci_vdev_ops pci_ops_hostbridge = {
    .class_name = "hostbridge",
    .vdev_init  = pci_hostbridge_init,
};
