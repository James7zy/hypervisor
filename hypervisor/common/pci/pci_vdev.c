/* SPDX-License-Identifier: BSD-3-Clause */
/* HV-027: a passed-through function's configuration space as its VM sees
 * it (see <pci.h>). Every arch: x86's 0xCFC window, arm64's ECAM trap. */
#include <pci.h>

#define CMD_PASS 0x0406U        /* Memory Space, Bus Master, INTx Disable */
#define CMD_MEM  0x0002U
#define CAP_PCIE 0x10U
/* Device Control bits that reach beyond the function (VFIO keeps them too):
 * Max_Payload_Size above the upstream port's makes malformed TLPs, which
 * may take the host down; Phantom Functions add requester ids. */
#define DEVCTL_KEEP  0x02E0U
#define DEVCTL2_KEEP 0x0020U    /* ARI Forwarding Enable */
#define BAR0     0x10U
#define BAR_END  0x28U
#define ROM      0x30U
#define CAPS     0x40U

/* What BAR i reads while being sized: the mask hardware answers. */
static u32 bar_mask(const struct pci_pdev *p, u32 i, u32 phys)
{
    const struct pci_bar *b = &p->bar[i];

    if (b->size != 0U)
        return (u32)~(b->size - 1U) | (phys & (b->io ? 3U : 0xFU));
    if (i > 0U && p->bar[i - 1U].is64)
        return (u32)(~(p->bar[i - 1U].size - 1U) >> 32);
    return 0;
}

/* The PCIe capability's offset, 0 if the function has none. */
static u32 pcie_cap(u16 bdf)
{
    u32 c = (pci_cfg_read(bdf, 0x06, 2) & 0x10U) != 0U ? pci_cfg_read(bdf, 0x34, 1) & 0xFCU : 0U;

    for (u32 n = 0; c >= CAPS && n < 48U; n++) {
        if (pci_cfg_read(bdf, c, 1) == CAP_PCIE)
            return c;
        c = pci_cfg_read(bdf, c + 1U, 1) & 0xFCU;
    }
    return 0;
}

/* `val`, written at `off`, with the bits `keep` marks in its dword taken
 * from the device instead. */
static u32 keep_hw(u16 bdf, u32 off, u32 size, u32 val, u32 keep)
{
    u32 sh = 8U * (off & 3U), k = (keep >> sh) & (size == 4U ? ~0U : (1U << (8U * size)) - 1U);

    return (val & ~k) | ((pci_cfg_read(bdf, off & 0xFCU, 4) >> sh) & k);
}

/* A function reset the guest started (FLR, D3hot to D0) clears the BARs:
 * put the checked addresses back before decoding starts (ACRN's vpci
 * does the same). The type bits are read-only. */
static void restore_bars(const struct pci_pdev *p)
{
    for (u32 i = 0; i < 6U; i++) {
        if (p->bar[i].size == 0U)
            continue;
        pci_cfg_write(p->bdf, BAR0 + 4U * i, 4, (u32)p->bar[i].base);
        if (p->bar[i].is64)
            pci_cfg_write(p->bdf, BAR0 + 4U * i + 4U, 4, (u32)(p->bar[i].base >> 32));
    }
}

static bool sizing(const struct pci_vdev *v, u32 dw)
{
    return dw >= BAR0 && dw < BAR_END && (v->sizing & (1U << ((dw - BAR0) / 4U))) != 0U;
}

u32 pci_vdev_read(const struct pci_vdev *v, u32 off, u32 size)
{
    u32 dw = off & 0xFCU, d = dw == ROM ? 0U : pci_cfg_read(v->p->bdf, dw, 4);

    if (sizing(v, dw))
        d = bar_mask(v->p, (dw - BAR0) / 4U, d);
    d >>= 8U * (off & 3U);
    return size == 4U ? d : d & ((1U << (8U * size)) - 1U);
}

void pci_vdev_write(struct pci_vdev *v, u32 off, u32 size, u32 val)
{
    u32 dw = off & 0xFCU, sh = 8U * (off & 3U);

    if (dw >= CAPS) {
        u32 c = pcie_cap(v->p->bdf);

        if (c != 0U && dw == c + 0x08U)
            val = keep_hw(v->p->bdf, off, size, val, DEVCTL_KEEP);
        else if (c != 0U && dw == c + 0x28U)
            val = keep_hw(v->p->bdf, off, size, val, DEVCTL2_KEEP);
        pci_cfg_write(v->p->bdf, off, size, val);
    } else if (dw == 0x04U && sh < 16U) {
        /* The command bytes written; the status half (RW1C) is dropped. */
        u32 m = ((size == 4U ? 0xFFFFU : (1U << (8U * size)) - 1U) << sh) & 0xFFFFU;
        u32 cmd = pci_cfg_read(v->p->bdf, 0x04, 2), want = (cmd & ~m) | ((val << sh) & m);
        u32 out = (cmd & ~CMD_PASS) | (want & CMD_PASS);

        if ((out & CMD_MEM) != 0U && (cmd & CMD_MEM) == 0U)
            restore_bars(v->p);
        pci_cfg_write(v->p->bdf, 0x04, 2, out);
    } else if (dw >= BAR0 && dw < BAR_END && size == 4U) {
        u8 bit = (u8)(1U << ((dw - BAR0) / 4U));

        v->sizing = val == 0xFFFFFFFFU ? (u8)(v->sizing | bit) : (u8)(v->sizing & ~bit);
    }
}
