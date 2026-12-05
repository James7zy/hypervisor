// SPDX-License-Identifier: GPL-2.0-only
/*
 * edu_dma: the passthrough gate's driver for QEMU's edu (1234:11e8) given
 * to a DM-launched VM. Its probe, once, with every transfer raising the
 * device's interrupt (INTx: the gate runs edu without MSI):
 *
 *   1. copies a pattern from the VM's RAM into the device and back into a
 *      second buffer -- the IOMMU domain follows the VM's RAM;
 *   2. has the device read `outside`, an address the VM does not own (the
 *      Service VM's kernel), and copies that back: all zero, QEMU's answer
 *      to a DMA the IOMMU refused, is "blocked";
 *
 * and prints:
 *
 *   edu_dma: 0000:00:06.0 irq 18
 *   edu_dma: own RAM copy ok
 *   edu_dma: outside 0x41000000 blocked
 *   edu_dma: 4 interrupts
 *
 * HV-061/ARM: msi=1 takes the interrupt as an MSI instead of INTx, and
 * forge=<doorbell> then has the device write EventID 1 -- a vector it does
 * not have -- to that MSI doorbell by DMA, with no interrupt of its own.
 * Without outside= there is no outside read (two interrupts, no fault):
 *
 *   edu_dma: forged EventID 1 at 0x8090040: 2 interrupts
 */
#include <linux/atomic.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/pci.h>

#define EDU_IRQ_STATUS	0x24
#define EDU_IRQ_ACK	0x64
#define EDU_DMA_SRC	0x80
#define EDU_DMA_DST	0x88
#define EDU_DMA_CNT	0x90
#define EDU_DMA_CMD	0x98
#define EDU_CMD_START	1
#define EDU_CMD_TO_RAM	2
#define EDU_CMD_IRQ	4
#define EDU_BUF		0x40000		/* the device's own 4 KB */
#define LEN		4096

static unsigned long outside;
module_param(outside, ulong, 0444);
static bool msi;
module_param(msi, bool, 0444);
static unsigned long forge;
module_param(forge, ulong, 0444);

static void __iomem *regs;
static DECLARE_COMPLETION(done);
static atomic_t irqs = ATOMIC_INIT(0);

static irqreturn_t edu_irq(int irq, void *dev)
{
	u32 st = readl(regs + EDU_IRQ_STATUS);

	if (st == 0)
		return IRQ_NONE;
	writel(st, regs + EDU_IRQ_ACK);		/* drops the level */
	atomic_inc(&irqs);
	complete(&done);
	return IRQ_HANDLED;
}

/* One transfer; waits for its interrupt (if it asks for one), then
 * (whether or not it came) for the device to finish, so a lost interrupt
 * is counted, not a lost copy. */
static void xfer(u64 src, u64 dst, u32 len, u32 cmd)
{
	int i;

	reinit_completion(&done);
	writeq(src, regs + EDU_DMA_SRC);
	writeq(dst, regs + EDU_DMA_DST);
	writeq(len, regs + EDU_DMA_CNT);
	writeq(cmd | EDU_CMD_START, regs + EDU_DMA_CMD);
	if (cmd & EDU_CMD_IRQ)
		wait_for_completion_timeout(&done, HZ);
	for (i = 0; i < 100 && (readq(regs + EDU_DMA_CMD) & EDU_CMD_START); i++)
		msleep(10);
}

static int edu_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
	dma_addr_t da, db;
	u8 *a, *b;
	int rc, i, irq, zero = 0;

	rc = pcim_enable_device(pdev);
	if (rc == 0)
		rc = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
	regs = rc == 0 ? pcim_iomap(pdev, 0, 0) : NULL;
	a = regs ? dmam_alloc_coherent(&pdev->dev, LEN, &da, GFP_KERNEL) : NULL;
	b = a ? dmam_alloc_coherent(&pdev->dev, LEN, &db, GFP_KERNEL) : NULL;
	if (b == NULL) {
		pr_info("edu_dma: %s: setup failed\n", pci_name(pdev));
		return -ENODEV;
	}
	pci_set_master(pdev);
	irq = pdev->irq;
	if (msi) {
		rc = pci_alloc_irq_vectors(pdev, 1, 1, PCI_IRQ_MSI);
		irq = rc < 0 ? rc : pci_irq_vector(pdev, 0);
	}
	rc = irq < 0 ? irq : devm_request_irq(&pdev->dev, irq, edu_irq, IRQF_SHARED, "edu_dma", pdev);
	pr_info("edu_dma: %s irq %d%s\n", pci_name(pdev), irq, rc ? " not requested" : "");

	for (i = 0; i < LEN; i++)
		a[i] = (u8)(i * 7 + 1);		/* never zero */
	memset(b, 0xFF, LEN);
	xfer(da, EDU_BUF, LEN, EDU_CMD_IRQ);
	xfer(EDU_BUF, db, LEN, EDU_CMD_TO_RAM | EDU_CMD_IRQ);
	pr_info("edu_dma: own RAM copy %s\n", memcmp(a, b, LEN) ? "BAD" : "ok");

	if (outside) {
		memset(b, 0xFF, LEN);
		xfer(outside, EDU_BUF, LEN, EDU_CMD_IRQ);
		xfer(EDU_BUF, db, LEN, EDU_CMD_TO_RAM | EDU_CMD_IRQ);
		for (i = 0; i < LEN; i++)
			zero += b[i] == 0;
		if (zero == LEN)
			pr_info("edu_dma: outside 0x%lx blocked\n", outside);
		else
			pr_info("edu_dma: outside 0x%lx READ %16ph\n", outside, b);
	}
	pr_info("edu_dma: %d interrupts\n", atomic_read(&irqs));

	if (forge) {
		*(__le32 *)a = cpu_to_le32(1);		/* EventID 1: edu has vector 0 only */
		xfer(da, EDU_BUF, 4, 0);
		xfer(EDU_BUF, forge, 4, EDU_CMD_TO_RAM);
		msleep(100);
		pr_info("edu_dma: forged EventID 1 at 0x%lx: %d interrupts\n", forge,
			atomic_read(&irqs));
	}
	return 0;
}

static const struct pci_device_id edu_ids[] = {
	{ PCI_DEVICE(0x1234, 0x11e8) },
	{ }
};
MODULE_DEVICE_TABLE(pci, edu_ids);

static struct pci_driver edu_driver = {
	.name = "edu_dma",
	.id_table = edu_ids,
	.probe = edu_probe,
};
module_pci_driver(edu_driver);
MODULE_LICENSE("GPL");
