// SPDX-License-Identifier: MIT
/*
 * VRAM carveout discovery.
 *
 * On LG200 the VRAM aperture is PCI BAR 2 of the GPU function: the prototype's
 * MMU init takes exactly pci_resource_start()/len(pdev, 2) for this generation
 * ("aper_base 0x4000000000 SIZE 0x40000000" on the 2K3000).  Firmware can also
 * publish the window through ACPI _DSD (a "vram_info" package of {base, size}
 * behind the PRP GUID below); that is the fallback for platforms whose BAR does
 * not describe it.  Without either the driver programs physical address 0 into
 * the page tables and never touches the real carveout, so probe refuses.
 */
#include <linux/acpi.h>
#include <linux/device.h>
#include <linux/kernel.h>
#include <linux/pci.h>
#include <linux/sysfb.h>

#include "loonggpu_drv.h"
#include "loonggpu_vram.h"

static const guid_t loonggpu_prp_guid =
	GUID_INIT(0xdaffd814, 0x6eba, 0x4d8c,
		  0x8a, 0x91, 0xbc, 0x9b, 0xbf, 0x4a, 0xa3, 0x01);

static int loonggpu_vram_from_acpi(struct loonggpu_device *adev, u64 *base,
				   u64 *size)
{
	const union acpi_object *desc, *uuid, *dcvram = NULL;
	struct acpi_buffer buf = { ACPI_ALLOCATE_BUFFER };
	const union acpi_object *el0, *el1, *el2;
	struct device *dev = adev->drm.dev;
	acpi_status status;
	int i, ret = -ENODEV;

	if (!ACPI_HANDLE(dev))
		return -ENODEV;

	status = acpi_evaluate_object_typed(ACPI_HANDLE(dev), "_DSD", NULL,
					   &buf, ACPI_TYPE_PACKAGE);
	if (ACPI_FAILURE(status)) {
		dev_dbg(dev, "ACPI _DSD not found (%s)\n",
			acpi_format_exception(status));
		return -ENODEV;
	}

	desc = buf.pointer;
	for (i = 0; i + 1 < desc->package.count; i++) {
		uuid = &desc->package.elements[i];

		if (uuid->type != ACPI_TYPE_BUFFER || uuid->buffer.length != 16)
			continue;
		if (memcmp(uuid->buffer.pointer, &loonggpu_prp_guid, 16) == 0) {
			dcvram = &desc->package.elements[i + 1];
			break;
		}
	}
	if (!dcvram || dcvram->type != ACPI_TYPE_PACKAGE ||
	    dcvram->package.count < 3) {
		dev_dbg(dev, "ACPI dc-vram descriptors not found\n");
		goto out;
	}

	el0 = &dcvram->package.elements[0];
	el1 = &dcvram->package.elements[1];
	el2 = &dcvram->package.elements[2];
	if (el0->type != ACPI_TYPE_STRING || el1->type != ACPI_TYPE_INTEGER ||
	    el2->type != ACPI_TYPE_INTEGER ||
	    memcmp(el0->string.pointer, "vram_info", 9) != 0) {
		dev_dbg(dev, "ACPI vram_info package malformed\n");
		goto out;
	}

	*base = el1->integer.value;
	*size = el2->integer.value;
	ret = 0;

out:
	ACPI_FREE(buf.pointer);
	return ret;
}

/*
 * Whether the boot framebuffer's memory is kept out of the allocator.
 *
 * Default off, which goes with the other half of the same policy in
 * loonggpu_main.c: probe evicts the conflicting firmware framebuffer and the
 * allocator owns VRAM from offset 0. Earlier bring-up displayed at offset 0
 * but not +3 MiB; a later two-BO test displayed at +0x8cc000 as well. Placement
 * at zero is therefore not a hardware requirement established by those tests.
 * reserve_boot_fb=1 retains the alternative allocation policy for diagnosis.
 */
static bool loonggpu_reserve_boot_fb;
module_param_named(reserve_boot_fb, loonggpu_reserve_boot_fb, bool, 0644);
MODULE_PARM_DESC(reserve_boot_fb,
		 "Keep the firmware's framebuffer out of the VRAM allocator (default off: probe evicts it instead)");

int loonggpu_vram_discover(struct loonggpu_device *adev)
{
	struct pci_dev *pdev = adev->pdev;
	struct device *dev = adev->drm.dev;
	const char *source = "BAR2";
	u64 base = 0, size = 0, si_base = 0, si_size = 0;

	if (pdev && pci_resource_len(pdev, 2)) {
		base = pci_resource_start(pdev, 2);
		size = pci_resource_len(pdev, 2);
	}

	if (!base || !size) {
		source = "ACPI _DSD";
		if (loonggpu_vram_from_acpi(adev, &base, &size))
			return -ENODEV;
	}

	/*
	 * The boot framebuffer lives at the start of VRAM and the firmware keeps
	 * displaying it (simpledrm writes it every time the console updates) until
	 * a driver takes the console over.  An allocation handed that memory would
	 * be written on top of: on hardware the panel showed the old console in the
	 * top third of a freshly painted scanout buffer, because the boot
	 * framebuffer's 3 MiB sat exactly where the allocator had placed it.
	 *
	 * With reserve_boot_fb enabled, the allocator starts after it. The
	 * reservation is taken from
	 * screen_info, which is the same description simpledrm was built from.
	 */
	{
		const struct screen_info *si = &sysfb_primary_display.screen;

		if ((si->orig_video_isVGA == VIDEO_TYPE_EFI ||
		     si->orig_video_isVGA == VIDEO_TYPE_VLFB) && si->lfb_size) {
			si_base = (u64)__screen_info_lfb_base(si);
			si_size = si->lfb_size;
		}
	}

	adev->boot_fb_reserve = 0;
	if (loonggpu_reserve_boot_fb && si_size) {
		u64 fb_start = si_base;
		u64 fb_end = fb_start + si_size;

		if (fb_start < base + size && fb_end > base) {
			u64 reserved = ALIGN(fb_end, PAGE_SIZE) - base;

			if (reserved < size) {
				adev->boot_fb_reserve = reserved;
				dev_info(dev,
					 "boot framebuffer 0x%llx..0x%llx stays reserved (%llu KiB)\n",
					 fb_start, fb_end - 1, reserved >> 10);
			}
		}
	}

	/*
	 * The page tables carry 40-bit physical addresses: a base that does not
	 * fit would be truncated into a silently wrong address, so reject it
	 * instead of masking it.  Also keep the window off the top of that range
	 * and require a sane minimum size.
	 */
	if (!base || !size || (base & 0xfffff) || (base >= (1ull << 40)) ||
	    size < SZ_1M || size > (8ull << 30) ||
	    base + size > (1ull << 40) || base + size < base) {
		dev_warn(dev, "VRAM window out of range (%s): base 0x%llx size 0x%llx\n",
			 source, base, size);
		return -ENODEV;
	}

	adev->vram_base = base & 0xffffffffffull;
	adev->vram_start = adev->vram_base;
	adev->vram_size = size;
	dev_info(dev, "VRAM carveout 0x%llx..0x%llx (%llu MiB, from %s)\n",
		 adev->vram_base, adev->vram_base + size - 1, size >> 20,
		 source);

	return 0;
}
