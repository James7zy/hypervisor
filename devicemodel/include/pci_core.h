/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef DM_PCI_CORE_H
#define DM_PCI_CORE_H

/*
 * the device model's PCI core -- configuration space, BARs
 * and their MMIO registration, on bus 0. A source-compatible subset of
 * ACRN devicemodel pci_core.h (bhyve's interface): the same names, member
 * names and callback signatures, so ACRN device code written with
 * designated initializers registers unchanged once the members it uses
 * exist (ADR-0024); see the PCI core spec for what virtio-pci adds. How the guest reaches
 * configuration space (CF8/CFC, ECAM) is the arch's: it calls
 * emulate_pci_cfgrw.
 * Capabilities and INTx were added (ACRN pci_emul_add_capability,
 * pci_lintr_*), for virtio-pci.
 * MSI-X was added (ACRN pci_emul_add_msixcap, pci_generate_msix), for
 * ivshmem's doorbell on arm64.
 * ponytail: bus 0, function 0, no MSI, no INTx sharing, no I/O
 * BARs (PCI0 has no I/O window) -- each comes with the first
 * device that needs it.
 */
#include <stdbool.h>
#include <stdint.h>
#include "vmmapi.h"

#define PCI_REGMAX   255
#define PCI_BARMAX   5
#define PCI_SLOTMAX  31
#define PI_NAMESZ    40

#define PCIR_VENDOR    0x00
#define PCIR_DEVICE    0x02
#define PCIR_COMMAND   0x04
#define PCIR_STATUS    0x06
#define PCIR_REVID     0x08
#define PCIR_PROGIF    0x09
#define PCIR_SUBCLASS  0x0a
#define PCIR_CLASS     0x0b
#define PCIR_HDRTYPE   0x0e
#define PCIR_BAR(x)    (0x10 + (x) * 4)
#define PCIR_SUBVEND_0 0x2c
#define PCIR_SUBDEV_0  0x2e
#define PCIR_CAP_PTR   0x34
#define PCIR_INTLINE   0x3c
#define PCIR_INTPIN    0x3d
#define PCI_CAP_START  0x40     /* where the first capability goes */

#define PCIM_CMD_PORTEN       0x0001
#define PCIM_CMD_MEMEN        0x0002
#define PCIM_CMD_INTxDIS      0x0400
#define PCIM_STATUS_INTxSTATE 0x0008
#define PCIM_STATUS_CAPPRESENT 0x0010
#define PCIY_VENDOR           0x09     /* vendor-specific capability */
#define PCIY_MSIX             0x11
#define PCIM_MSIXCTRL_MSIX_ENABLE    0x8000
#define PCIM_MSIXCTRL_FUNCTION_MASK  0x4000
#define PCIM_MSIX_VCTRL_MASK         0x1
/* vectors a device's MSI-X table may have here.
 * ponytail: a fixed table; size it from msgnum with the first device that
 * wants more than 8 vectors. */
#define PCI_MSIX_MAX          8
#define PCI_MSIX_PBA_OFFSET   0x800    /* in the table's BAR, after 8 x 16 B */
#define PCIM_HDRTYPE_NORMAL   0x00
#define PCIM_BAR_MEM_64       0x04
#define PCIC_BRIDGE           0x06
#define PCIS_BRIDGE_HOST      0x00

enum pcibar_type {
    PCIBAR_NONE,
    PCIBAR_IO,
    PCIBAR_MEM32,
    PCIBAR_MEM64,
    PCIBAR_MEMHI64          /* the upper half of the BAR before it */
};

struct pcibar {
    enum pcibar_type type;
    uint64_t size;
    uint64_t addr;
    bool     sizing;        /* reads back the size mask; informational, as in ACRN */
    bool     decoded;       /* in the MMIO table (not in ACRN's struct) */
};

struct pci_vdev;

struct pci_vdev_ops {
    char *class_name;
    int  (*vdev_init)(struct vmctx *, struct pci_vdev *, char *opts);
    /* 0: handled here; otherwise the core's default runs. */
    int  (*vdev_cfgwrite)(struct vmctx *ctx, int vcpu, struct pci_vdev *pi,
                          int offset, int bytes, uint32_t val);
    int  (*vdev_cfgread)(struct vmctx *ctx, int vcpu, struct pci_vdev *pi,
                         int offset, int bytes, uint32_t *retval);
    void (*vdev_barwrite)(struct vmctx *ctx, int vcpu, struct pci_vdev *pi,
                          int baridx, uint64_t offset, int size, uint64_t value);
    uint64_t (*vdev_barread)(struct vmctx *ctx, int vcpu, struct pci_vdev *pi,
                             int baridx, uint64_t offset, int size);
    /* bhyve's pe_baraddr (ACRN has none): memory BAR baridx went
     * into the MMIO table at `address` (enabled 1) or out of it (0) --
     * decoding turned on or off, or the guest moved it (out at the old
     * address, then in at the new one). After the core's own change; not
     * called for a move the table refused. Optional. */
    void (*vdev_baraddr)(struct vmctx *ctx, struct pci_vdev *pi, int baridx,
                         int enabled, uint64_t address);
    /* the VM now exists, CREATED with its RAM and the bus's window
     * declared (pci_vm_created): what needs it -- a BAR mapping -- can
     * happen now. Again after pci_reset_all, the VM CREATED once more.
     * Optional. */
    void (*vdev_vm_created)(struct vmctx *ctx, struct pci_vdev *pi);
    /* The guest's reset (pci_reset_all), the VM paused and CREATED: the
     * device's own state back to what vdev_init made, nothing more of
     * the old guest's done. Before the core puts the configuration space
     * back. Optional. */
    void (*vdev_reset)(struct vmctx *ctx, struct pci_vdev *pi);
};

struct pci_vdev {
    struct pci_vdev_ops *dev_ops;
    struct vmctx *vmctx;
    uint8_t bus, slot, func;
    char    name[PI_NAMESZ];
    void   *arg;            /* the device's own data */
    struct pcibar bar[PCI_BARMAX + 1];
    int prevcap, capend;    /* the last capability; the end of the chain (0: none) */
    struct {
        int8_t   pin;       /* 1 (INTA): pci_lintr_request was called; 0: none */
        bool     asserted;  /* the device's line, before Interrupt Disable */
        bool     driven;    /* the guest's line (HIGH sent, no LOW since), alike on a shared one */
        uint32_t ioapic_irq;    /* the guest line (GSI) */
        /* -1, or an irqfd the HSM registered LEVEL for the
         * line: HIGH goes out as a write to it (counted), LOW as before. */
        int      irqfd;
        unsigned long long irqfds;
    } lintr;
    /* ACRN struct msix, reduced: the table at offset 0 of BAR
     * table_bar, the PBA at PCI_MSIX_PBA_OFFSET; capoff 0: no MSI-X. */
    struct {
        int      capoff;
        int      table_bar;
        int      table_count;
        bool     enabled, function_mask;
        struct {
            uint64_t addr;
            uint32_t msg_data;
            uint32_t vector_control;
        } table[PCI_MSIX_MAX];
        uint32_t pba;
        unsigned long long sent, refused;   /* the hypervisor took / dropped */
    } msix;
    uint8_t cfgdata[PCI_REGMAX + 1];
};

/* Start an empty bus 0 whose memory BARs come from [membase, memlimit). */
void init_pci(struct vmctx *ctx, uint64_t membase, uint64_t memlimit);
/* launch_create, after the VM's RAM: declare the bus's window as
 * the VM's PCI MMIO window (ABI 1.9) and tell each device
 * (vdev_vm_created). Without a bus, nothing. */
void pci_vm_created(struct vmctx *ctx);
/* The guest's reset (launch.c, after vm_reset): each device's vdev_reset,
 * then configuration space, BARs, MSI-X and INTx as pci_vm_created found
 * them, then each vdev_vm_created. As ACRN's vm_reset_vdevs, without its
 * deinit and init: a lent USB device stays lent. */
void pci_reset_all(void);
/* Put a device made by ops at bus 0 `slot` and run its vdev_init: 0,
 * -EINVAL (bad slot), -EEXIST (slot taken), -ENOMEM, or vdev_init's
 * error. *out (may be NULL) gets the device. */
int pci_emul_add(struct vmctx *ctx, int slot, struct pci_vdev_ops *ops, char *opts,
                 struct pci_vdev **out);
/* Give BAR idx `size` bytes (rounded up to a power of two, 16 bytes to
 * 2 GB) from the window, naturally aligned (a 32-bit BAR below 4 GB),
 * write it to configuration space and turn memory decoding on, as firmware
 * would: 0, -EINVAL (bad idx, type or size; a 64-bit BAR needs
 * idx < PCI_BARMAX), -ENOSPC (window full) or -EEXIST (its range is
 * taken in the MMIO table, or the table is full: a DM configuration bug). */
int pci_emul_alloc_bar(struct pci_vdev *pdi, int idx, enum pcibar_type type, uint64_t size);
/* A configuration access to bus/slot/func, register coff, 1, 2 or 4
 * bytes: in = read into *value. No device, a misaligned access or one
 * past offset 255 reads all ones (offsets 256-259: 0, no extended
 * capabilities) and writes nothing. Always 0. */
int emulate_pci_cfgrw(struct vmctx *ctx, int vcpu, int in, int bus, int slot, int func,
                      int coff, int bytes, uint32_t *value);

/* append a capability of caplen bytes (capdata[0] its ID; the
 * next pointer is filled in) at the next dword from 0x40, linking it from
 * PCIR_CAP_PTR or the previous one and setting CAPPRESENT. The chain is
 * read-only to the guest. 0, or -ENOSPC past offset 255. */
int pci_emul_add_capability(struct pci_vdev *dev, uint8_t *capdata, int caplen);

/* INTx. request: the device uses INTA; its line is the arch's
 * pci_intx_gsi for the slot, written to INTLINE; 0. Devices on one line
 * share it: its level is the OR of theirs. assert / deassert set the
 * device's level and track the status register's Interrupt Status bit;
 * with the command register's Interrupt Disable set the device does not
 * count (it follows that bit). */
int pci_lintr_request(struct pci_vdev *dev);
void pci_lintr_assert(struct pci_vdev *dev);
void pci_lintr_deassert(struct pci_vdev *dev);
/* The arch's INTx routing: the guest line of `pin` (0 = INTA) of `slot`,
 * as its firmware tables describe it (x86: PCI0's _PRT). */
uint32_t pci_intx_gsi(int slot, int pin);

/* MSI-X, as ACRN's. add_msixcap: msgnum vectors (1..PCI_MSIX_MAX,
 * all masked, MSI-X off) in a 4 KB memory BAR barnum the device routes
 * its BAR accesses to pci_emul_msix_tread / twrite for; 0, -EINVAL, or
 * pci_emul_alloc_bar's / pci_emul_add_capability's error. generate:
 * send vector `index` if MSI-X is on and it is unmasked, else note it
 * pending in the PBA (sent when unmasked). The message goes to the
 * hypervisor with the device's BDF (vm_inject_msi); counted in msix.sent,
 * or msix.refused when the hypervisor drops it. */
int  pci_emul_add_msixcap(struct pci_vdev *dev, int msgnum, int barnum);
uint64_t pci_emul_msix_tread(struct pci_vdev *dev, uint64_t offset, int size);
void pci_emul_msix_twrite(struct pci_vdev *dev, uint64_t offset, int size, uint64_t value);
void pci_generate_msix(struct pci_vdev *dev, int index);
/* The arch's: whether the hypervisor delivers this VM's MSIs (arm64: the
 * vITS; x86: the vLAPICs). */
bool pci_msix_supported(void);

/* the host bridge (ACRN hostbridge.c), for slot 0. */
extern struct pci_vdev_ops pci_ops_hostbridge;

static inline void pci_set_cfgdata8(struct pci_vdev *d, int off, uint8_t v)
{
    d->cfgdata[off] = v;
}

static inline void pci_set_cfgdata16(struct pci_vdev *d, int off, uint16_t v)
{
    d->cfgdata[off] = (uint8_t)v;
    d->cfgdata[off + 1] = (uint8_t)(v >> 8);
}

static inline void pci_set_cfgdata32(struct pci_vdev *d, int off, uint32_t v)
{
    pci_set_cfgdata16(d, off, (uint16_t)v);
    pci_set_cfgdata16(d, off + 2, (uint16_t)(v >> 16));
}

static inline uint8_t pci_get_cfgdata8(const struct pci_vdev *d, int off)
{
    return d->cfgdata[off];
}

static inline uint16_t pci_get_cfgdata16(const struct pci_vdev *d, int off)
{
    return (uint16_t)(d->cfgdata[off] | d->cfgdata[off + 1] << 8);
}

static inline uint32_t pci_get_cfgdata32(const struct pci_vdev *d, int off)
{
    return pci_get_cfgdata16(d, off) | (uint32_t)pci_get_cfgdata16(d, off + 2) << 16;
}

#endif /* DM_PCI_CORE_H */
