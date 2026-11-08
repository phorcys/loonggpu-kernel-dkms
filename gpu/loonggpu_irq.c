// SPDX-License-Identifier: MIT
#include <linux/interrupt.h>
#include <linux/pci.h>

#include "loonggpu_drv.h"
#include "loonggpu_ih.h"
#include "loonggpu_irq.h"

static irqreturn_t loonggpu_irq_handler(int irq, void *arg)
{
	struct loonggpu_device *adev = arg;

	/*
	 * The IH is the only interrupt source, but an MSI vector can still be
	 * raised with nothing to drain (a stale write, or a shared INTx line
	 * taken by another device).  Reporting IRQ_NONE in that case is what
	 * lets the kernel notice a stuck interrupt instead of hiding it.
	 */
	int handled = loonggpu_ih_process(adev);

	if (handled > 0)
		return IRQ_HANDLED;

	/*
	 * An MSI vector belongs to this function: reporting IRQ_NONE for an
	 * interrupt we did receive counts toward the kernel's spurious limit
	 * and can get the vector disabled.  Only a shared INTx line can
	 * legitimately belong to somebody else.
	 */
	if (adev->pdev->msi_enabled)
		return IRQ_HANDLED;

	return IRQ_NONE;
}

int loonggpu_irq_install(struct loonggpu_device *adev)
{
	unsigned long flags = 0;
	int ret;

	ret = pci_alloc_irq_vectors(adev->pdev, 1, 1,
				    PCI_IRQ_MSI | PCI_IRQ_INTX);
	if (ret < 0)
		return ret;

	adev->irq = pci_irq_vector(adev->pdev, 0);

	/*
	 * An MSI vector is private to this function and must not be requested
	 * as shareable; only an INTx line can be shared with another device.
	 */
	if (!adev->pdev->msi_enabled)
		flags = IRQF_SHARED;

	ret = request_irq(adev->irq, loonggpu_irq_handler, flags,
			  "loonggpu", adev);
	if (ret) {
		pci_free_irq_vectors(adev->pdev);
		adev->irq = 0;
		return ret;
	}

	adev->irq_installed = true;

	return 0;
}

void loonggpu_irq_uninstall(struct loonggpu_device *adev)
{
	if (!adev->irq_installed)
		return;

	free_irq(adev->irq, adev);
	adev->irq_installed = false;
	pci_free_irq_vectors(adev->pdev);
	adev->irq = 0;
}
