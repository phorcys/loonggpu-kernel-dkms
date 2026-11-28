// SPDX-License-Identifier: MIT
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>

#define EPROBE_DEFER 517
#define LOONGGPU_DC_PCI_DEV 0x7a46
#define DL_FLAG_AUTOREMOVE_CONSUMER 16
#define DL_DEV_NO_DRIVER 0
#define DL_DEV_PROBING 1
#define DL_DEV_DRIVER_BOUND 2
#define DL_DEV_UNBINDING 3
#define READ_ONCE(value) (value)
#define PCI_SLOT(devfn) ((devfn) >> 3)
#define PCI_DEVFN(slot, function) (((slot) << 3) | (function))

struct pci_driver { int unused; };
struct device { struct { int status; } links; };
struct pci_dev {
	struct device dev;
	void *bus;
	unsigned int vendor, device, devfn;
	struct pci_driver *driver;
};
struct device_link { int unused; };
static struct pci_driver loonggpu_dc_pci_driver, foreign_driver;
static struct pci_dev gpu, dc;
static struct device_link dependency;
static bool present, allocation_fails;
static int references, additions, ready_after_add;

static struct pci_dev *pci_get_slot(void *bus, unsigned int devfn)
{
	assert(bus == gpu.bus && devfn == PCI_DEVFN(6, 1));
	if (!present)
		return NULL;
	references++;
	return &dc;
}
static void pci_dev_put(struct pci_dev *dev)
{
	assert(dev == &dc && references == 1);
	references--;
}
static struct device_link *device_link_add(struct device *consumer,
					   struct device *supplier,
					   unsigned int flags)
{
	assert(consumer == &gpu.dev && supplier == &dc.dev);
	assert(flags == DL_FLAG_AUTOREMOVE_CONSUMER);
	assert(references == 1);
	additions++;
	if (ready_after_add >= 0)
		dc.dev.links.status = ready_after_add;
	return allocation_fails ? NULL : &dependency;
}

#include "dc-supplier.inc"

static void reset(void)
{
	assert(!references);
	gpu = (struct pci_dev){ .vendor = 0x14, .devfn = PCI_DEVFN(6, 0) };
	gpu.bus = &gpu;
	dc = (struct pci_dev){ .vendor = 0x14, .device = LOONGGPU_DC_PCI_DEV,
		.driver = &loonggpu_dc_pci_driver,
		.dev.links.status = DL_DEV_DRIVER_BOUND };
	present = true;
	allocation_fails = false;
	ready_after_add = -1;
	additions = 0;
}

int main(void)
{
	reset();
	present = false;
	assert(!loonggpu_dc_link_supplier(&gpu) && !additions);
	for (int mismatch = 0; mismatch < 2; mismatch++) {
		reset();
		if (mismatch)
			dc.device++;
		else
			dc.vendor++;
		assert(!loonggpu_dc_link_supplier(&gpu) && !additions);
	}
	reset();
	allocation_fails = true;
	assert(loonggpu_dc_link_supplier(&gpu) == -ENOMEM && additions == 1);
	for (int status = 0; status <= DL_DEV_UNBINDING; status++) {
		reset();
		dc.dev.links.status = status;
		assert(loonggpu_dc_link_supplier(&gpu) ==
		       (status == DL_DEV_DRIVER_BOUND ? 0 : -EPROBE_DEFER));
		assert(additions == 1);
	}
	reset();
	dc.driver = &foreign_driver;
	assert(loonggpu_dc_link_supplier(&gpu) == -EBUSY);
	reset();
	ready_after_add = DL_DEV_UNBINDING;
	assert(loonggpu_dc_link_supplier(&gpu) == -EPROBE_DEFER);
	reset();
	dc.dev.links.status = DL_DEV_PROBING;
	ready_after_add = DL_DEV_DRIVER_BOUND;
	assert(!loonggpu_dc_link_supplier(&gpu));
	assert(!references);
	puts("DC supplier: identity, link direction, readiness, failure and PCI refs PASS");
	/* Driver-core ordering and automatic link cleanup need kernel evidence. */
	return 0;
}
