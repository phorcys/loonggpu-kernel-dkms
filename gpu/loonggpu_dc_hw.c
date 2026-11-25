// SPDX-License-Identifier: MIT
/*
 * The DC PCI function: resource acquisition, and the entry points the KMS
 * objects call. LG200 supplies the register backend; LG210 is not implemented.
 */
#include <drm/drm_managed.h>
#include <drm/drm_modes.h>
#include <linux/pci.h>

#include "loonggpu_dc_hw.h"
#include "loonggpu_dc_i2c.h"
#include "loonggpu_drv.h"

extern const struct loonggpu_dc_backend_ops loonggpu_dc_lg200_ops;
extern const struct loonggpu_dc_backend_ops loonggpu_dc_lg210_ops;

/* Function 1 of the GPU slot.  Vendor/device ids come from the same card. */
#define LOONGGPU_DC_PCI_DEV		0x7a46
#define LOONGGPU_DC_BAR			0

static struct pci_driver loonggpu_dc_pci_driver;

/* Called from the consumer's probe, before acquiring any GPU/DC resources. */
int loonggpu_dc_link_supplier(struct pci_dev *gpu)
{
	struct device_link *link;
	struct pci_dev *dc;
	int ret = 0;

	dc = pci_get_slot(gpu->bus, PCI_DEVFN(PCI_SLOT(gpu->devfn), 1));
	if (!dc)
		return 0;
	if (dc->vendor != gpu->vendor || dc->device != LOONGGPU_DC_PCI_DEV)
		goto put;

	/*
	 * GPU/KMS uses the sibling's BAR and IRQ mapping. Module registration
	 * order alone does not protect these across supplier unbind or order
	 * system suspend/resume. The core removes this link on probe failure
	 * or consumer unbind, after the consumer has released its resources.
	 */
	link = device_link_add(&gpu->dev, &dc->dev, DL_FLAG_AUTOREMOVE_CONSUMER);
	if (!link) {
		ret = -ENOMEM;
		goto put;
	}

	/*
	 * A link added during probe cannot retroactively defer this probe.
	 * Check readiness after adding it, so supplier unbind must now wait
	 * for this consumer. Do not acquire resources from another DC driver.
	 */
	if (READ_ONCE(dc->dev.links.status) != DL_DEV_DRIVER_BOUND)
		ret = -EPROBE_DEFER;
	else if (READ_ONCE(dc->driver) != &loonggpu_dc_pci_driver)
		ret = -EBUSY;
put:
	pci_dev_put(dc);
	return ret;
}

/* Mask device sources independently of Linux IRQ ownership. */
void loonggpu_dc_irq_quiesce(struct loonggpu_dc_hw *hw)
{
	unsigned long flags;
	u32 intr, enable;

	if (!hw || !hw->regs || !hw->mmio)
		return;

	spin_lock_irqsave(&hw->irq_lock, flags);
	intr = loonggpu_dc_read32(hw, hw->regs->global.intr);
	enable = loonggpu_dc_read32(hw, hw->regs->global.intr_en);
	/* AUX uses upper bits of 0xe0; only the four HPD enables belong here. */
	loonggpu_dc_write32(hw, hw->regs->global.intr_en,
			    enable & ~LOONGGPU_DC_IRQ1_MASK);
	loonggpu_dc_write32(hw, hw->regs->global.intr, 0);
	loonggpu_dc_write32(hw, hw->regs->global.intr_1, LOONGGPU_DC_IRQ1_MASK);
	loonggpu_dc_write32(hw, hw->regs->global.intr,
			    intr & LOONGGPU_DC_IRQ_STATUS_MASK);
	/* Flush masking and acknowledgment before request_irq()/free_irq(). */
	loonggpu_dc_read32(hw, hw->regs->global.intr);
	spin_unlock_irqrestore(&hw->irq_lock, flags);
}

int loonggpu_dc_hw_init(struct loonggpu_device *adev)
{
	struct pci_dev *pdev = adev->pdev;
	struct loonggpu_dc_hw *hw;
	struct pci_dev *dc_pdev;
	int ret;

	/*
	 * The sibling has its own PCI supplier driver for enable/IRQ mapping.
	 * The GPU consumer owns the single DRM device and, under the managed
	 * device link, takes its own DC enable reference, regions, BAR mapping
	 * and KMS IRQ handler. dc_hw_fini releases only that consumer ownership.
	 */
	dc_pdev = pci_get_slot(pdev->bus, PCI_DEVFN(PCI_SLOT(pdev->devfn), 1));
	if (!dc_pdev)
		return -ENODEV;

	if (dc_pdev->vendor != pdev->vendor ||
	    dc_pdev->device != LOONGGPU_DC_PCI_DEV) {
		pci_dev_put(dc_pdev);
		return -ENODEV;
	}

	/*
	 * drmm, not devm: this object is used by the drmm teardown actions
	 * (display_fini/dc_hw_fini) and drm_dev_put is itself a devres callback, so
	 * a devm allocation here is freed BEFORE those actions run - on a failed
	 * probe, which never reaches ->remove(), that is a use-after-free
	 * (kms-audit-2 P0-1).  drmm memory is released after the drmm actions.
	 */
	hw = drmm_kzalloc(&adev->drm, sizeof(*hw), GFP_KERNEL);
	if (!hw) {
		pci_dev_put(dc_pdev);
		return -ENOMEM;
	}

	ret = pci_enable_device_mem(dc_pdev);
	if (ret) {
		pci_dev_put(dc_pdev);
		return ret;
	}

	ret = pci_request_mem_regions(dc_pdev, "loonggpu-dc");
	if (ret) {
		pci_disable_device(dc_pdev);
		pci_dev_put(dc_pdev);
		return ret;
	}

	hw->pdev = dc_pdev;
	hw->mmio = pci_iomap(dc_pdev, LOONGGPU_DC_BAR, 0);
	if (!hw->mmio) {
		pci_release_mem_regions(dc_pdev);
		pci_disable_device(dc_pdev);
		pci_dev_put(dc_pdev);
		return -ENOMEM;
	}
	hw->mmio_len = pci_resource_len(dc_pdev, LOONGGPU_DC_BAR);

	/*
	 * The display function has its own INTx line (pin B); the vendor driver
	 * requests exactly this one with flags 0.
	 *
	 * The one bring-up experiment (dc_irq=1, 2026-11-11) enabled an MSI
	 * vector with pci_alloc_irq_vectors() and then requested that vector with
	 * IRQF_SHARED, which failed with -EINVAL.  That mixes two variables: the
	 * working path requests the INTx line with flags 0.  It therefore does
	 * not establish that MSI is unusable here, and it is not evidence for the
	 * separate pci_driver.  Re-testing MSI needs hardware:
	 * pci_alloc_irq_vectors(dc_pdev, 1, 1, PCI_IRQ_MSI) followed by a flags-0
	 * request, with the outcome logged.  The handler is installed by the KMS
	 * layer by default; only a diagnostic build can override IRQ use.
	 */
	hw->irq = dc_pdev->irq;
	hw->irq_vectors = hw->irq > 0;
	if (hw->irq > 0)
		dev_info(&pdev->dev, "DC irq %d\n", hw->irq);
	else
		dev_warn(&pdev->dev, "DC has no interrupt line\n");
	hw->vram_base = adev->vram_base;
	hw->vram_size = adev->vram_size;

	/*
	 * One selection point for the register layer: the GPU's device id
	 * decides which display generation this card carries.  A device that is
	 * not in the table gets no backend at all rather than the wrong one -
	 * the entry points then refuse, and the GPU half stays usable.
	 */
	switch (pdev->device) {
	case 0x7a35:	/* LG200 */
		hw->generation = LOONGGPU_DC_LG200;
		hw->ops = &loonggpu_dc_lg200_ops;
		break;
	default:
		hw->generation = 0;
		hw->ops = NULL;
		dev_warn(&pdev->dev,
			 "no display backend for device %04x:%04x\n",
			 pdev->vendor, pdev->device);
		break;
	}

	/*
	 * A generation whose register layer is not implemented is reported, not
	 * fatal: the GPU half of the driver is still usable, and the KMS objects
	 * turn the refusal into "no outputs".
	 */
	loonggpu_dc_dp_aux_init(hw, &adev->drm);
	if (hw->ops && hw->ops->init) {
		ret = hw->ops->init(hw);
		if (ret) {
			loonggpu_dc_irq_quiesce(hw);
			if (hw->ops->fini)
				hw->ops->fini(hw);
			pci_iounmap(dc_pdev, hw->mmio);
			pci_release_mem_regions(dc_pdev);
			pci_disable_device(dc_pdev);
			pci_dev_put(dc_pdev);
			return ret;
		}
	}

	adev->dc_hw = hw;

	dev_info(&pdev->dev, "DC function %s, BAR%d %llu bytes\n",
		 pci_name(dc_pdev), LOONGGPU_DC_BAR,
		 (unsigned long long)hw->mmio_len);

	return 0;
}

void loonggpu_dc_hw_fini(struct loonggpu_device *adev)
{
	struct loonggpu_dc_hw *hw = adev->dc_hw;

	if (!hw)
		return;

	/* Also covers failure before KMS/IRQ ownership was established. */
	loonggpu_dc_irq_quiesce(hw);
	if (hw->ops && hw->ops->fini)
		hw->ops->fini(hw);

	/* No vectors were allocated: hw->irq is the INTx line of the function. */
	pci_iounmap(hw->pdev, hw->mmio);
	pci_release_mem_regions(hw->pdev);
	pci_disable_device(hw->pdev);
	pci_dev_put(hw->pdev);
	adev->dc_hw = NULL;
}

/* PM has already stopped polling, HPD work and modesetting at this point. */
void loonggpu_dc_ddc_suspend(struct loonggpu_dc_hw *hw)
{
	u32 link;

	if (!hw)
		return;
	for (link = 0; link < hw->links; link++)
		loonggpu_dc_i2c_suspend(hw->ddc[link]);
}

int loonggpu_dc_ddc_resume(struct loonggpu_dc_hw *hw)
{
	u32 link;
	int ret;

	if (!hw)
		return 0;
	loonggpu_dc_ddc_suspend(hw);
	for (link = 0; link < hw->links; link++) {
		if (!hw->ddc[link])
			continue;
		ret = hw->ops && hw->ops->ddc_resume ?
			hw->ops->ddc_resume(hw, link) : -EOPNOTSUPP;
		if (ret) {
			/* A failed restore must not expose partially restored buses. */
			loonggpu_dc_ddc_suspend(hw);
			return ret;
		}
	}
	return 0;
}

int loonggpu_dc_crtc_enable(struct loonggpu_dc_hw *hw, u32 link, bool enable)
{
	if (!hw->ops)
		return -EOPNOTSUPP;

	return hw->ops->crtc_enable(hw, link, enable);
}

int loonggpu_dc_crtc_mode_set(struct loonggpu_dc_hw *hw, u32 link,
			      const struct drm_display_mode *mode, u32 format)
{
	if (!hw->ops)
		return -EOPNOTSUPP;

	return hw->ops->crtc_mode_set(hw, link, mode, format);
}

int loonggpu_dc_plane_update(struct loonggpu_dc_hw *hw, u32 link,
			     u64 fb_addr, u32 pitch, u32 format)
{
	if (!hw->ops)
		return -EOPNOTSUPP;

	return hw->ops->plane_update(hw, link, fb_addr, pitch, format, NULL);
}

int loonggpu_dc_cursor_update(struct loonggpu_dc_hw *hw, u32 link, u64 fb_addr,
			      int x, int y, bool enable)
{
	if (!hw || !hw->ops || !hw->ops->cursor_update)
		return -EOPNOTSUPP;

	return hw->ops->cursor_update(hw, link, fb_addr, x, y, enable);
}

/* ---------------------------------------------------------------- */
/* PCI driver for the display function                              */
/* ---------------------------------------------------------------- */

/*
 * The DC is a separate PCI function (00:06.1) and the KMS layer needs its
 * interrupt.  request_irq() on hw->irq failed with -EINVAL on hardware because
 * no driver had ever bound to that function: the PCI core maps the interrupt
 * line in pci_device_probe() (pci_assign_irq + pcibios_alloc_irq), so
 * /proc/irq/<n> did not exist and request_irq() rejected an unregistered IRQ
 * (kms-audit-2 P1-4).  This driver exists for exactly that: it claims the
 * function so the core maps the IRQ.  It does no register work of its own - the
 * GPU driver's DC layer owns the BAR, the regions and the IRQ handler.
 */
static int loonggpu_dc_pci_probe(struct pci_dev *pdev,
				 const struct pci_device_id *id)
{
	int ret = pci_enable_device_mem(pdev);

	if (ret)
		return ret;

	pci_set_master(pdev);
	dev_info(&pdev->dev, "DC function claimed, irq %d mapped (request_irq now possible)\n",
		 pdev->irq);

	return 0;
}

static void loonggpu_dc_pci_remove(struct pci_dev *pdev)
{
	/*
	 * The DC layer holds its own enable/region references and releases them
	 * in loonggpu_dc_hw_fini(); dropping the one taken here keeps the counts
	 * balanced.  The IRQ mapping is released by the PCI core on unbind.
	 */
	pci_disable_device(pdev);
}

static const struct pci_device_id loonggpu_dc_pci_ids[] = {
	{ PCI_DEVICE(0x0014, LOONGGPU_DC_PCI_DEV) },
	{ }
};
MODULE_DEVICE_TABLE(pci, loonggpu_dc_pci_ids);

static struct pci_driver loonggpu_dc_pci_driver = {
	.name = "loonggpu-dc",
	.id_table = loonggpu_dc_pci_ids,
	.probe = loonggpu_dc_pci_probe,
	.remove = loonggpu_dc_pci_remove,
};

int loonggpu_dc_pci_driver_register(void)
{
	return pci_register_driver(&loonggpu_dc_pci_driver);
}

void loonggpu_dc_pci_driver_unregister(void)
{
	pci_unregister_driver(&loonggpu_dc_pci_driver);
}
