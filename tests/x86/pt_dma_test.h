/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef X86_PT_DMA_TEST_H
#define X86_PT_DMA_TEST_H

/*
 * HV-028/AMD self-test, svm_x86_pt profile only (QEMU q35 + amd-iommu,pt=off
 * -- HV-028/Intel: or intel-iommu -- + edu at 00:04.0 for VM1 + a second
 * edu behind a root port): the
 * hypervisor drives the devices before any guest runs, with guest-physical
 * DMA addresses as a VM1 driver would.
 *   1. VM1's edu reads 8 bytes from VM1's last RAM page (GPA) into its
 *      buffer and 2. writes them back 8 bytes further on: both must go
 *      through VM1's domain to VM1's RAM -- untranslated, the GPA would be
 *      VM0's RAM;
 *   3. it writes them to GPA 32 MB, outside VM1's window: blocked, the host
 *      word there unchanged (QEMU's AMD-Vi logs no event for it, see the
 *      HV-028/AMD spec; its VT-d records a fault);
 *   4. VM1 gives the device back: a write to the GPA of step 2 is blocked
 *      even though steps 1-2 left translations in QEMU's IOTLB (detach
 *      flushes them), and so is the MSI its guest may have left programmed
 *      (pt_dma_msi); then VM1 gets the device again;
 *   5. the unassigned edu writes to 32 MB: blocked by its default entry;
 *   6. (VT-d) VM1's edu sends two remappable-format MSIs from its own
 *      requester id, which no guest can program any more (pt_dma_msi_sid);
 *      (AMD-Vi, HV-061) it sends one through an entry of its remapping
 *      table that nothing filled (pt_dma_msi_irt).
 * Every word touched is restored, each through this pCPU's RAM window
 * (HV-038/x86: guest RAM is not mapped otherwise). edu (QEMU hw/misc/edu.c): DMA source
 * 0x80, destination 0x88, count 0x90, command 0x98 (bit 0 run, bit 1 edu ->
 * memory); its buffer is at 0x40000; the unassigned edu masks addresses
 * to 28 bits (VM1's runs with 32, for pt1), so every address here is
 * below 256 MB.
 */
#include <cpu.h>
#include <printk.h>
#include <iommu.h>
#include <vm.h>
#include <vm_config.h>
#include <hv_timer.h>
#include <spinlock.h>

#define PT_DMA_BUF     0x40000ULL
#define PT_DMA_OUTSIDE 0x2000000ULL
#define PT_DMA_MARK    0x5A5A5A5A5A5A5A5AULL

static bool pt_dma(const struct pci_pdev *p, u64 src, u64 dst, bool to_mem)
{
    volatile u8 *bar = (volatile u8 *)(uintptr_t)p->bar[0].base;
    u64 end = cpu_arch_now() + cpu_arch_timer_freq();       /* 1 s */

    *(volatile u64 *)(bar + 0x80) = src;
    *(volatile u64 *)(bar + 0x88) = dst;
    *(volatile u64 *)(bar + 0x90) = 8;
    *(volatile u64 *)(bar + 0x98) = 1U | (to_mem ? 2U : 0U);
    while ((*(volatile u64 *)(bar + 0x98) & 1U) != 0U)
        if (cpu_arch_now() > end)
            return false;
    return true;
}

/* Whether edu's MSI (capability at 0x40, 64-bit, Bus Master on), as a
 * guest could program it, reaches this pCPU: vector X86_VEC_KICK to APIC
 * ID 0 with interrupts off, so a delivered one waits in the LAPIC's IRR
 * (edu raises it synchronously, under the BAR write). Remappable format,
 * handle 0x40, MSI slot 40's IRTE, empty (nothing is bound before the
 * guests run; HV-061): QEMU's VT-d delivers the compatibility
 * format whatever CFI says (HV-028/Intel-IR spec). AMD-Vi with IV = 0 would
 * pass it on as compatibility format: APIC ID 0. */
static bool pt_dma_msi(const struct pci_pdev *p)
{
    volatile u8 *bar = (volatile u8 *)(uintptr_t)p->bar[0].base;
    u16 ctl = (u16)pci_cfg_read(p->bdf, 0x42, 2);
    bool hit;

    pci_cfg_write(p->bdf, 0x44, 4, 0xFEE00010U | (0x40U << 5));
    pci_cfg_write(p->bdf, 0x48, 4, 0);
    pci_cfg_write(p->bdf, 0x4C, 2, X86_VEC_KICK);
    pci_cfg_write(p->bdf, 0x42, 2, ctl | 1U);                   /* MSI Enable */
    *(volatile u32 *)(bar + 0x60) = 1;                          /* raise */
    hit = (*(volatile u32 *)(uintptr_t)(0xFEE00200U + X86_VEC_KICK / 32U * 0x10U) &
           (1U << (X86_VEC_KICK % 32U))) != 0U;                 /* IRR */
    *(volatile u32 *)(bar + 0x64) = 1;                          /* ack while MSI: no INTx */
    pci_cfg_write(p->bdf, 0x42, 2, ctl);
    return hit;
}

/* The VT-d fault poll (vtd.c's fault_drain, 100 Hz on pCPU0) run by hand:
 * at boot interrupts are off, so its timer has not fired. QEMU's unit has
 * one fault record: a fault raised while it is full is lost. */
static void pt_dma_drain(void)
{
    u64 end = cpu_arch_now() + 2U * (cpu_arch_timer_freq() / 100U);

    while (cpu_arch_now() < end)
        cpu_arch_relax();
    hv_timer_expire(current_vcpu_id());
}

/* HV-061: the guest's writes to edu's MSI capability stop at the
 * hypervisor's shadow (pci_vdev), so only the hypervisor can still make edu
 * send a message of its choosing: remappable format, from edu's own
 * requester id. Handle 20 is the IRTE of edu's I/O APIC pin, whose source
 * check (SVT / SID) refuses edu: reason 0x26; handle 0x80 has no IRTE:
 * 0x22. Each fault is drained before the next. VT-d only: AMD-Vi aborts an
 * attached device's MSIs (IV = 1, IntCtl = 00b) and logs nothing. */
static void pt_dma_msi_sid(const struct pci_pdev *p)
{
    static const u32 handle[2] = { 20U, 0x80U };
    volatile u8 *bar = (volatile u8 *)(uintptr_t)p->bar[0].base;
    u16 ctl = (u16)pci_cfg_read(p->bdf, 0x42, 2);

    if (x86_virt_name[0] != 'V')
        return;
    pt_dma_drain();                             /* steps 3-5's faults */
    for (u32 i = 0; i < 2U; i++) {
        pci_cfg_write(p->bdf, 0x44, 4, 0xFEE00010U | (handle[i] << 5));
        pci_cfg_write(p->bdf, 0x48, 4, 0);
        pci_cfg_write(p->bdf, 0x4C, 2, 0);                      /* no subhandle */
        pci_cfg_write(p->bdf, 0x42, 2, ctl | 1U);               /* MSI Enable */
        *(volatile u32 *)(bar + 0x60) = 1;                      /* raise */
        *(volatile u32 *)(bar + 0x64) = 1;                      /* ack while MSI: no INTx */
        pci_cfg_write(p->bdf, 0x42, 2, ctl);                    /* off, as VM1 gets it */
        pt_dma_drain();
    }
}

/* HV-061: attached, VM1's edu remaps its MSIs through its own interrupt
 * table, whose entries only the hypervisor fills (none yet: VM1 has not
 * run). Its message as a guest-controlled device could send it -- data
 * 0xF0, index 0xF0 of that table -- is target-aborted; IV = 0 would
 * deliver it as vector X86_VEC_KICK to APIC ID 0 (so would IntCtl 01b on
 * hardware; QEMU 9.2's pass path sends vector 0 instead). A guest
 * cannot forge it by DMA on QEMU: 9.2's edu DMA carries no requester id,
 * so its interrupt write is the I/O APIC's (devid 0xa0, IV = 0) and is
 * passed -- a model limit, see docs/debug/2026-12-05-amdvi-msi-remap.md.
 * AMD-Vi only: VT-d's is pt_dma_msi_sid. */
static void pt_dma_msi_irt(const struct pci_pdev *p)
{
    if (x86_virt_name[0] != 'S')
        return;
    printk("[hv] pt-msi: attached, its MSI to an empty remapping entry %s\n",
           pt_dma_msi(p) ? "DELIVERED" : "blocked");
}

/* One word of host memory at pa through the window; ~0 if unmappable. */
static u64 pt_rd(u64 pa)
{
    const volatile u64 *p = cpu_arch_map_ram((uintptr_t)pa, 8U);
    u64 v = p != NULL ? *p : ~0ULL;

    if (p != NULL)
        cpu_arch_unmap_ram((void *)(uintptr_t)p, 8U);
    return v;
}

static void pt_wr(u64 pa, u64 v)
{
    volatile u64 *p = cpu_arch_map_ram((uintptr_t)pa, 8U);

    if (p != NULL) {
        *p = v;
        cpu_arch_unmap_ram((void *)(uintptr_t)p, 8U);
    }
}

/* Memory decoding and bus mastering on; the old command word back. */
static u16 pt_dma_master(u16 bdf)
{
    u16 cmd = (u16)pci_cfg_read(bdf, 0x04, 2);

    pci_cfg_write(bdf, 0x04, 2, cmd | 6U);
    return cmd;
}

/* The bridge on bus 0 whose secondary bus is `bus` (0 if none). */
static u16 pt_dma_bridge(u32 bus)
{
    for (u32 d = 0; d < 32U; d++) {
        u16 b = PCI_BDF(0, d, 0);

        if ((u16)pci_cfg_read(b, 0x00, 2) != 0xFFFFU &&
            (pci_cfg_read(b, 0x0E, 1) & 0x7FU) == 1U && pci_cfg_read(b, 0x19, 1) == bus)
            return b;
    }
    return 0;
}

static void x86_pt_dma_test(void)
{
    const struct vm_config *c = &vm_configs[1];
    const struct pci_pdev *p = NULL, *other = NULL;
    u64 gpa = c->mem_base + c->mem_size - 0x1000U;
    u64 mine = c->ram_pa + c->mem_size - 0x1000U;
    u64 alias = gpa;                                                /* VM0's RAM */
    u64 save[3] = { pt_rd(mine), pt_rd(mine + 8U), pt_rd(PT_DMA_OUTSIDE) };
    u64 alias1 = pt_rd(alias + 8U);
    bool ok, back, after, msi, rel_ok, again, other_ok = false, other_blocked = false;

    for (u32 i = 0; i < pci_n_pdevs; i++) {
        if (pci_pdevs[i].bdf == c->arch.pt[0].bdf)
            p = &pci_pdevs[i];
        else if (pci_pdevs[i].vendor == 0x1234U && pci_pdevs[i].device == 0x11E8U)
            other = &pci_pdevs[i];
    }
    if (p == NULL || vm[1].lc == VM_LC_EMPTY) {
        printk("[hv] pt-dma: VM1 has no device, skipped\n");
        return;
    }
    u16 cmd = pt_dma_master(p->bdf);

    pt_wr(mine, 0x316d642d7470ULL);                                 /* "pt-dm1" */
    pt_wr(mine + 8U, 0);
    pt_wr(PT_DMA_OUTSIDE, PT_DMA_MARK);
    ok = pt_dma(p, gpa, PT_DMA_BUF, false) && pt_dma(p, PT_DMA_BUF, gpa + 8U, true) &&
         pt_dma(p, PT_DMA_BUF, PT_DMA_OUTSIDE, true);
    printk("[hv] pt-dma: %s; VM1 RAM %s; VM0 RAM %s; outside %s\n",
           ok ? "3 DMAs done" : "a DMA timed out",
           pt_rd(mine + 8U) == pt_rd(mine) ? "written" : "NOT written",
           pt_rd(alias + 8U) == alias1 ? "untouched" : "WRITTEN",
           pt_rd(PT_DMA_OUTSIDE) == PT_DMA_MARK ? "blocked" : "WRITTEN");

    pt_wr(mine + 8U, 0);
    vm_lc_lock(&vm[1]);
    rel_ok = iommu_release(&vm[1], p->bdf) == 0;
    back = pt_dma(p, PT_DMA_BUF, gpa + 8U, true);
    after = pt_rd(mine + 8U) == 0U;
    msi = pt_dma_msi(p);
    again = iommu_assign(&vm[1], p->bdf) == 0;
    vm_lc_unlock(&vm[1]);
    printk("[hv] pt-dma: released %s, its write %s, its MSI %s; assigned again %s\n",
           rel_ok && back ? "ok" : "FAILED", after ? "blocked" : "WRITTEN",
           msi ? "DELIVERED" : "blocked", again ? "ok" : "FAILED");

    if (other != NULL) {
        u16 br = pt_dma_bridge((u32)(other->bdf >> 8));
        u16 brcmd = br != 0U ? pt_dma_master(br) : 0;
        u16 ocmd = pt_dma_master(other->bdf);

        other_ok = pt_dma(other, PT_DMA_BUF, PT_DMA_OUTSIDE, true);
        other_blocked = pt_rd(PT_DMA_OUTSIDE) == PT_DMA_MARK;
        pci_cfg_write(other->bdf, 0x04, 2, ocmd);
        if (br != 0U)
            pci_cfg_write(br, 0x04, 2, brcmd);
    }
    printk("[hv] pt-dma: unassigned device %s\n",
           other == NULL ? "absent" : !other_ok ? "timed out" :
           other_blocked ? "blocked" : "WRITTEN");

    pt_dma_msi_sid(p);
    pt_dma_msi_irt(p);
    pci_cfg_write(p->bdf, 0x04, 2, cmd);
    pt_wr(mine, save[0]);
    pt_wr(mine + 8U, save[1]);
    pt_wr(PT_DMA_OUTSIDE, save[2]);
}

/* HV-019/AMD: VM1's edu INTx (host GSI 20 -> its pin 16) is routed to
 * the host I/O APIC unmasked; released, the host pin is masked; then it is
 * bound again for the guest (pt1). Last, the arrival path itself (q35's
 * GSI base is 0) must leave the pin masked: the guest's line is then high
 * and active, and pt1 unmasking its RTE goes through virq_eoi, which
 * unmasks the pin again -- so pt1's two interrupts prove that path too.
 * ioapic.h, ptdev.h and x86.h come with vm_x86.c, as pci.h does. */
static void x86_pt_irq_test(void)
{
    const struct x86_pt_dev *d = &vm_configs[1].arch.pt[0];
    bool on, rel, again, arrival;

    if (vm[1].lc == VM_LC_EMPTY || d->host_gsi == 0U) {
        printk("[hv] pt-irq: VM1 has no INTx, skipped\n");
        return;
    }
    on = !x86_ioapic_masked(d->host_gsi);
    rel = ptdev_release(&vm[1], d->host_gsi) == 0 && x86_ioapic_masked(d->host_gsi);
    again = ptdev_assign(&vm[1], d->host_gsi, d->gsi, true) == 0 &&
            !x86_ioapic_masked(d->host_gsi);
    x86_irq(X86_VEC_GSI + d->host_gsi);         /* no LAPIC ISR bit: its EOI is ignored */
    arrival = x86_ioapic_masked(d->host_gsi);
    printk("[hv] pt-irq: GSI %u -> VM1 pin %u %s; released: %s; bound again: %s; arrival: %s\n",
           (unsigned)d->host_gsi, (unsigned)d->gsi, on ? "unmasked" : "MASKED",
           rel ? "masked" : "FAILED", again ? "ok" : "FAILED", arrival ? "masked" : "UNMASKED");
}

#endif /* X86_PT_DMA_TEST_H */
