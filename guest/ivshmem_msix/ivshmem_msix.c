// SPDX-License-Identifier: GPL-2.0-only
/*
 * ivshmem_msix: the Linux gate's driver for the DM's ivshmem-doorbell.
 * It takes the device's one MSI-X vector -- through the vITS, an LPI, on
 * arm64; through the vLAPICs on x86 -- as "ivshmem-msix" in /proc/interrupts
 * and only counts it. The gate rings the doorbell (BAR0 0x0C, peer 0
 * vector 0) with mmio_peek.ko (arm64) or /resource_peek (x86).
 */
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/pci.h>

static irqreturn_t ivshmem_msix_irq(int irq, void *dev)
{
	return IRQ_HANDLED;
}

static int ivshmem_msix_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
	int rc = pcim_enable_device(pdev);

	if (rc)
		return rc;
	rc = pci_alloc_irq_vectors(pdev, 1, 1, PCI_IRQ_MSIX);
	if (rc < 0)
		return rc;
	rc = request_irq(pci_irq_vector(pdev, 0), ivshmem_msix_irq, 0, "ivshmem-msix", pdev);
	if (rc)
		pci_free_irq_vectors(pdev);
	return rc;
}

static void ivshmem_msix_remove(struct pci_dev *pdev)
{
	free_irq(pci_irq_vector(pdev, 0), pdev);
	pci_free_irq_vectors(pdev);
}

static const struct pci_device_id ivshmem_msix_ids[] = {
	{ PCI_DEVICE(0x1af4, 0x1110) },
	{ }
};
MODULE_DEVICE_TABLE(pci, ivshmem_msix_ids);

static struct pci_driver ivshmem_msix_driver = {
	.name     = "ivshmem_msix",
	.id_table = ivshmem_msix_ids,
	.probe    = ivshmem_msix_probe,
	.remove   = ivshmem_msix_remove,
};
module_pci_driver(ivshmem_msix_driver);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Linux gate: count the ivshmem doorbell's MSI-X vector");
