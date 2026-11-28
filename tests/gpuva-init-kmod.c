// SPDX-License-Identifier: MIT
/* Software-only test of the running DRM core; no device registration or GPU I/O. */
#include <linux/module.h>
#include <linux/slab.h>
#include <drm/drm_device.h>
#include <drm/drm_drv.h>
#include <drm/drm_gem.h>

#include "production-features.h"

static const struct drm_driver test_driver = {
	.driver_features = PRODUCTION_FEATURES,
};

static int check_init(struct drm_device *dev, bool external, bool enabled)
{
	struct dma_resv resv;
	struct drm_gem_object *obj;
	bool valid;

	obj = kzalloc(sizeof(*obj), GFP_KERNEL);
	if (!obj)
		return -ENOMEM;
	dma_resv_init(&resv);
	if (external)
		obj->resv = &resv;

	/* The common initializer used by ordinary, imported and VM root GEMs. */
	drm_gem_private_object_init(dev, obj, PAGE_SIZE);
	if (enabled)
		valid = obj->gpuva.list.next == &obj->gpuva.list &&
			obj->gpuva.list.prev == &obj->gpuva.list;
	else
		valid = !obj->gpuva.list.next && !obj->gpuva.list.prev;
	valid &= obj->resv == (external ? &resv : &obj->_resv);
	/* Never walk a failed list: the regression must reject without an oops. */
	drm_gem_private_object_fini(obj);
	dma_resv_fini(&resv);
	kfree(obj);
	return valid ? 0 : -EINVAL;
}

static int __init gpuva_init_test(void)
{
	struct drm_device *dev;
	int ret = 0;
	unsigned int enabled, external;

	dev = kzalloc(sizeof(*dev), GFP_KERNEL);
	if (!dev)
		return -ENOMEM;
	dev->driver = &test_driver;
	for (enabled = 0; enabled < 2 && !ret; enabled++) {
		dev->driver_features = enabled ? ~0U : ~DRIVER_GEM_GPUVA;
		for (external = 0; external < 2 && !ret; external++)
			ret = check_init(dev, external, enabled);
	}
	kfree(dev);
	if (ret)
		pr_err("gpuva-init-test: mapping list initialization failed: %d\n", ret);
	else
		pr_info("gpuva-init-test: PASS local/external reservation and disabled control\n");
	return ret;
}

static void __exit gpuva_init_test_exit(void)
{
}

module_init(gpuva_init_test);
module_exit(gpuva_init_test_exit);
MODULE_LICENSE("Dual MIT/GPL");
MODULE_DESCRIPTION("LoongGPU DRM feature initialization regression, no GPU I/O");
