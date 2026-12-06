// SPDX-License-Identifier: GPL-2.0-only
/*
 * e1000e_msix: the passthrough gates' MSI-X check on QEMU's e1000e
 * (8086:10d3) given to a DM-launched VM (ADR-0044's MSI-X row). No
 * network: the device's five MSI-X vectors are raised by register writes.
 * IVAR sends each of the five interrupt causes (RXQ0, RXQ1, TXQ0, TXQ1,
 * Other) to its own vector, EIAC clears a cause once it is sent, and each
 * cause is raised by enabling it in IMS and setting it in ICS. QEMU's
 * e1000e sends a raised vector again when its throttling timer (EITR, at
 * least 128 us) expires, so a raise is one or two messages; two that meet
 * in the guest may count as one. Its probe:
 *
 *   1. raises causes 0..4 in turn: each arrives on its own vector only;
 *   2. masks vector 2 through the kernel (disable_irq, not lazy: the MSI-X
 *      table's Vector Control), raises it: nothing arrives, its PBA bit
 *      is set (both messages held as one pending bit);
 *   3. unmasks it (enable_irq): the pending message arrives once, the PBA
 *      bit clears;
 *
 * and prints:
 *
 *   e1000e_msix: 0000:00:04.0 5 vectors
 *   e1000e_msix: each of 5 vectors delivered, on its own
 *   e1000e_msix: vector 2 masked: not delivered, PBA 0x4
 *   e1000e_msix: vector 2 unmasked: delivered once, PBA 0x0
 *
 * A step whose counts are off prints all five ("e1000e_msix: counts 2 1
 * 0 0 1") and its line says so (no "each ..." line, "DELIVERED", "NOT
 * delivered once").
 */
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/irq.h>
#include <linux/module.h>
#include <linux/pci.h>

#define ICR	0x00C0
#define ICS	0x00C8
#define IMS	0x00D0
#define IMC	0x00D8
#define EIAC	0x00DC
#define IVAR	0x00E4
#define CAUSE(i)	(0x00100000U << (i))	/* RXQ0, RXQ1, TXQ0, TXQ1, Other */
#define NVEC	5
#define MASKED	2

static void __iomem *regs;
static void __iomem *pba;
static atomic_t cnt[NVEC];
static DECLARE_COMPLETION(done);

static irqreturn_t vec_irq(int irq, void *dev)
{
	atomic_inc(&cnt[(long)dev]);
	complete(&done);
	return IRQ_HANDLED;
}

static void raise(int i)
{
	reinit_completion(&done);
	writel(CAUSE(i), regs + IMS);	/* EIAC took it out of IMS last time */
	writel(CAUSE(i), regs + ICS);
}

/* Since `was`, only vector i (-1: none) moved, by min..max; `was` takes
 * the new counts. Off, all five are printed. */
static bool moved(int *was, int i, int min, int max)
{
	int c[NVEC], k, d;
	bool ok = true;

	msleep(50);	/* the timer's second message, or a stray one, shows */
	for (k = 0; k < NVEC; k++) {
		c[k] = atomic_read(&cnt[k]);
		d = c[k] - was[k];
		ok &= k == i ? d >= min && d <= max : d == 0;
		was[k] = c[k];
	}
	if (!ok)
		pr_info("e1000e_msix: counts %d %d %d %d %d\n", c[0], c[1], c[2], c[3], c[4]);
	return ok;
}

static int e1000e_msix_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
	int was[NVEC] = { 0 };
	int rc, i, n;
	bool ok = true;
	u32 ob;

	rc = pcim_enable_device(pdev);
	regs = rc == 0 ? pcim_iomap(pdev, 0, 0) : NULL;
	if (regs == NULL)
		return -ENODEV;
	pci_set_master(pdev);			/* an MSI-X message is a DMA write */
	n = pci_alloc_irq_vectors(pdev, NVEC, NVEC, PCI_IRQ_MSIX);
	pr_info("e1000e_msix: %s %d vectors\n", pci_name(pdev), n);
	if (n != NVEC)
		return n < 0 ? n : -ENOSPC;
	pci_read_config_dword(pdev, pdev->msix_cap + PCI_MSIX_PBA, &ob);
	pba = pcim_iomap(pdev, ob & PCI_MSIX_PBA_BIR, 0);
	if (pba == NULL)
		return -ENODEV;
	pba += ob & PCI_MSIX_PBA_OFFSET;
	for (i = 0; i < NVEC; i++) {
		rc = devm_request_irq(&pdev->dev, pci_irq_vector(pdev, i), vec_irq, 0,
				      "e1000e_msix", (void *)(long)i);
		if (rc)
			return rc;
	}
	writel(~0U, regs + IMC);
	writel(~0U, regs + ICR);
	writel(0x8 | 0x9 << 4 | 0xA << 8 | 0xB << 12 | 0xC << 16, regs + IVAR);	/* cause i -> vector i */
	writel(CAUSE(0) | CAUSE(1) | CAUSE(2) | CAUSE(3) | CAUSE(4), regs + EIAC);

	for (i = 0; i < NVEC; i++) {
		raise(i);
		wait_for_completion_timeout(&done, HZ);
		ok &= moved(was, i, 1, 2);
	}
	if (ok)
		pr_info("e1000e_msix: each of %d vectors delivered, on its own\n", NVEC);

	irq_set_status_flags(pci_irq_vector(pdev, MASKED), IRQ_DISABLE_UNLAZY);
	disable_irq(pci_irq_vector(pdev, MASKED));
	raise(MASKED);
	msleep(200);
	pr_info("e1000e_msix: vector %d masked: %s, PBA 0x%x\n", MASKED,
		moved(was, -1, 0, 0) ? "not delivered" : "DELIVERED", readl(pba));
	enable_irq(pci_irq_vector(pdev, MASKED));
	wait_for_completion_timeout(&done, HZ);
	pr_info("e1000e_msix: vector %d unmasked: %s, PBA 0x%x\n", MASKED,
		moved(was, MASKED, 1, 1) ? "delivered once" : "NOT delivered once", readl(pba));
	return 0;
}

static const struct pci_device_id e1000e_msix_ids[] = {
	{ PCI_DEVICE(0x8086, 0x10d3) },
	{ }
};
MODULE_DEVICE_TABLE(pci, e1000e_msix_ids);

static struct pci_driver e1000e_msix_driver = {
	.name     = "e1000e_msix",
	.id_table = e1000e_msix_ids,
	.probe    = e1000e_msix_probe,
};
module_pci_driver(e1000e_msix_driver);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Passthrough gate: e1000e's MSI-X vectors, mask and pending bit");
