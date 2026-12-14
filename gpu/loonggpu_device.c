// SPDX-License-Identifier: MIT
/*
 * LoongGPU DRM driver object and the UAPI entry points that exist in
 * phase A1.
 */
#include <linux/uaccess.h>
#include <linux/module.h>
#include <linux/workqueue.h>

#include <drm/drm_drv.h>

#include "loonggpu_fbdev.h"
#include <drm/drm_file.h>
#include <drm/drm_gem.h>
#include <drm/drm_gem_ttm_helper.h>
#include <drm/drm_ioctl.h>
#include <drm/drm_managed.h>

#include <drm/loonggpu_drm.h>

#include "loonggpu_drv.h"
#include "loonggpu_reset.h"
#include "loonggpu_ttm.h"
#include "loonggpu_vm.h"

static_assert(LOONGGPU_FAMILY_LG200 == DRM_LOONGGPU_FAMILY_LG200);

static DEFINE_MUTEX(loonggpu_retained_lock);
static LIST_HEAD(loonggpu_retained_devices);

#define LG200_TIME_COUNT_LO 0x90
#define LG200_TIME_COUNT_HI 0x94

static int loonggpu_device_timestamp(struct loonggpu_device *adev, u64 *value)
{
	u32 high, low, high_after;
	int ret, attempts;

	if (adev->family != LOONGGPU_FAMILY_LG200)
		return -EINVAL;

	ret = loonggpu_reset_read_lock(adev);
	if (ret)
		return ret;

	/* Retry if the low half wrapped between the two reads. */
	for (attempts = 0; attempts < 3; attempts++) {
		high = readl(adev->mmio + LG200_TIME_COUNT_HI);
		low = readl(adev->mmio + LG200_TIME_COUNT_LO);
		high_after = readl(adev->mmio + LG200_TIME_COUNT_HI);
		if (high == high_after) {
			*value = ((u64)high << 32) | low;
			loonggpu_reset_read_unlock(adev);
			return 0;
		}
	}

	loonggpu_reset_read_unlock(adev);
	return -EIO;
}

/*
 * Called only by file VM cleanup, while that file still pins the module and
 * its VM still owns a live drm_gpuvm reference. Never call from a final drmm
 * action or module exit: neither a zero DRM ref nor a GOING module can be
 * resurrected. This allocation-free transfer cannot fail under memory pressure.
 * Ownership can be released only after every retained VM passes normal
 * retirement. The reaper is drained before PCI binding ownership is released.
 */
void loonggpu_device_retain_dma(struct loonggpu_device *adev)
{
	mutex_lock(&loonggpu_retained_lock);
	if (!adev->dma_retained) {
		__module_get(THIS_MODULE);
		drm_dev_get(&adev->drm);
		adev->retained_domain = pci_domain_nr(adev->pdev->bus);
		adev->retained_bus = adev->pdev->bus->number;
		adev->retained_devfn = adev->pdev->devfn;
		list_add_tail(&adev->retained_link, &loonggpu_retained_devices);
		WRITE_ONCE(adev->dma_retained, true);
		dev_err(adev->drm.dev,
			"retaining DMA backing and module until normal VM retirement succeeds\n");
	}
	mutex_unlock(&loonggpu_retained_lock);
	/* Work is permanently disabled before removal cleans up the remaining
	 * files. A late retain must preserve ownership without restarting work. */
	queue_delayed_work(adev->retained_wq, &adev->retained_work,
			   msecs_to_jiffies(1000));
}

/* A guarded VM_CREATE or the bound-device worker calls this. The live file or
 * PCI binding owns the device independently; unplug waits for the SRCU reader.
 * Removal also drains the worker before returning to devres/module teardown.
 * file_lock serializes orphan publication and final pin accounting, not the
 * potentially slow withdrawal of each VM. */
void loonggpu_device_reap_retained(struct loonggpu_device *adev)
{
	bool release = false;

	if (!READ_ONCE(adev->dma_retained))
		return;
	loonggpu_vm_reap_retained(adev);
	mutex_lock(&adev->file_lock);
	mutex_lock(&loonggpu_retained_lock);
	if (adev->dma_retained && !atomic_read(&adev->vmid_mgr.leaked)) {
		list_del_init(&adev->retained_link);
		WRITE_ONCE(adev->dma_retained, false);
		release = true;
	}
	mutex_unlock(&loonggpu_retained_lock);
	mutex_unlock(&adev->file_lock);
	if (release) {
		/* Live VMs share the bind queues until scheduler teardown. */
		drm_dev_put(&adev->drm);
		module_put(THIS_MODULE);
	}
}

static void loonggpu_retained_work(struct work_struct *work)
{
	struct loonggpu_device *adev = container_of(to_delayed_work(work),
					struct loonggpu_device, retained_work);
	int idx;

	if (!drm_dev_enter(&adev->drm, &idx))
		return;
	loonggpu_device_reap_retained(adev);
	/* A pending owner may complete without any further userspace request.
	 * Errors remain retained; this does not clear fences or recover hardware.
	 * Concurrent close also queues work, so a new owner cannot lose its retry. */
	if (READ_ONCE(adev->dma_retained))
		queue_delayed_work(adev->retained_wq, &adev->retained_work,
				   msecs_to_jiffies(1000));
	drm_dev_exit(idx);
}

void loonggpu_device_stop_reaper(struct loonggpu_device *adev)
{
	/* No file/reset/VM lock: a running reaper may need each to finish. */
	disable_delayed_work_sync(&adev->retained_work);
}

static void loonggpu_retained_fini(struct drm_device *drm, void *data)
{
	struct loonggpu_device *adev = data;

	loonggpu_device_stop_reaper(adev);
	destroy_workqueue(adev->retained_wq);
	adev->retained_wq = NULL;
}

/* Refuse before enabling PCI or allocating a new set of hardware addresses. */
int loonggpu_device_check_reprobe(struct pci_dev *pdev)
{
	struct loonggpu_device *adev;
	int ret = 0;

	mutex_lock(&loonggpu_retained_lock);
	list_for_each_entry(adev, &loonggpu_retained_devices, retained_link) {
		if (adev->retained_domain == pci_domain_nr(pdev->bus) &&
		    adev->retained_bus == pdev->bus->number &&
		    adev->retained_devfn == pdev->devfn) {
			ret = -EBUSY;
			break;
		}
	}
	mutex_unlock(&loonggpu_retained_lock);
	return ret;
}

static int loonggpu_device_query(struct drm_device *dev, void *data,
				 struct drm_file *file)
{
	struct loonggpu_device *adev = to_loonggpu(dev);
	struct drm_loonggpu_device_query *args = data;
	u64 value;

	if (args->extensions)
		return -EINVAL;

	switch (args->param) {
	case DRM_LOONGGPU_PARAM_FAMILY:
		value = adev->family;
		break;
	case DRM_LOONGGPU_PARAM_CHIP_ID:
		value = adev->chip->chip_id;
		break;
	case DRM_LOONGGPU_PARAM_CORE_GEN:
		value = adev->chip->core_gen;
		break;
	case DRM_LOONGGPU_PARAM_COMMAND_ABI:
		value = adev->chip->command_abi;
		break;
	case DRM_LOONGGPU_PARAM_SHADER_ABI:
		value = adev->chip->shader_abi;
		break;
	case DRM_LOONGGPU_PARAM_NUM_CU:
		value = adev->num_cu;
		break;
	case DRM_LOONGGPU_PARAM_VA_BITS:
		value = adev->va_bits;
		break;
	case DRM_LOONGGPU_PARAM_GPU_PAGE_SIZE:
		value = adev->gpu_page_size;
		break;
	case DRM_LOONGGPU_PARAM_VRAM_SIZE:
		value = adev->ttm.vram_size;
		break;
	case DRM_LOONGGPU_PARAM_GTT_SIZE:
		value = adev->gtt_size;
		break;
	case DRM_LOONGGPU_PARAM_VRAM_USAGE:
		value = ttm_resource_manager_usage(ttm_manager_type(&adev->ttm.bdev,
								    TTM_PL_VRAM));
		break;
	case DRM_LOONGGPU_PARAM_GTT_USAGE:
		value = ttm_resource_manager_usage(ttm_manager_type(&adev->ttm.bdev,
								    TTM_PL_TT));
		break;
	case DRM_LOONGGPU_PARAM_MAX_QUEUES:
		value = adev->max_queues;
		break;
	case DRM_LOONGGPU_PARAM_FEATURES:
		value = adev->features;
		if (adev->family == LOONGGPU_FAMILY_LG200)
			value |= DRM_LOONGGPU_FEATURE_GPU_TIMESTAMP;
		break;
	case DRM_LOONGGPU_PARAM_VM_VA_SIZE:
		value = loonggpu_vm_va_size(adev);
		break;
	case DRM_LOONGGPU_PARAM_MAX_VMS:
		value = loonggpu_vm_capacity(adev);
		break;
	case DRM_LOONGGPU_PARAM_COMPUTE_MAX_QUEUES_PER_VM:
		value = adev->features & DRM_LOONGGPU_FEATURE_COMPUTE_QUEUE ?
			adev->max_queues : 0;
		break;
	case DRM_LOONGGPU_PARAM_COMPUTE_MAX_PROCESSES:
		value = !!(adev->features & DRM_LOONGGPU_FEATURE_COMPUTE_QUEUE);
		break;
	case DRM_LOONGGPU_PARAM_GPU_TIMESTAMP:
		return loonggpu_device_timestamp(adev, &args->value);
	default:
		return -EINVAL;
	}

	args->value = value;

	return 0;
}

int loonggpu_file_init(struct loonggpu_device *adev)
{
	int ret;

	INIT_LIST_HEAD(&adev->files);
	ret = drmm_mutex_init(&adev->drm, &adev->file_lock);
	if (ret)
		return ret;
	INIT_DELAYED_WORK(&adev->retained_work, loonggpu_retained_work);
	/* Separate from bind workers: retirement drains their embedded work. */
	adev->retained_wq = alloc_workqueue("loonggpu-vm-reap",
					 WQ_UNBOUND | WQ_MEM_RECLAIM, 1);
	if (!adev->retained_wq)
		return -ENOMEM;
	return drmm_add_action_or_reset(&adev->drm, loonggpu_retained_fini, adev);
}

/* Cleanup callers hold a file or registry lookup reference. Destruction is
 * after cleanup_lock has been released, including a late postclose at unplug. */
static void loonggpu_file_release(struct kref *ref)
{
	struct loonggpu_fpriv *fpriv = container_of(ref, struct loonggpu_fpriv, refcount);

	mutex_destroy(&fpriv->cleanup_lock);
	mutex_destroy(&fpriv->vm_lock);
	mutex_destroy(&fpriv->queue_lock);
	kfree(fpriv);
}

static int loonggpu_open(struct drm_device *dev, struct drm_file *file)
{
	struct loonggpu_device *adev = to_loonggpu(dev);
	struct loonggpu_fpriv *fpriv;
	int idx;

	/* Minor lookup can race unplug before reaching the driver's open. */
	if (!drm_dev_enter(dev, &idx))
		return -ENODEV;
	fpriv = kzalloc(sizeof(*fpriv), GFP_KERNEL);
	if (!fpriv) {
		drm_dev_exit(idx);
		return -ENOMEM;
	}

	fpriv->adev = adev;
	kref_init(&fpriv->refcount);
	mutex_init(&fpriv->cleanup_lock);
	idr_init(&fpriv->vm_ids);
	mutex_init(&fpriv->vm_lock);
	idr_init(&fpriv->queue_ids);
	mutex_init(&fpriv->queue_lock);
	mutex_lock(&adev->file_lock);
	list_add_tail(&fpriv->link, &adev->files);
	file->driver_priv = fpriv;
	mutex_unlock(&adev->file_lock);
	drm_dev_exit(idx);

	return 0;
}

static void loonggpu_file_cleanup(struct loonggpu_fpriv *fpriv)
{
	struct loonggpu_device *adev = fpriv->adev;

	/* Keep the registry entry visible until all waits finish: unplug must
	 * find and join an in-progress postclose before releasing hardware. */
	mutex_lock(&fpriv->cleanup_lock);
	mutex_lock(&adev->file_lock);
	if (list_empty(&fpriv->link)) {
		mutex_unlock(&adev->file_lock);
		goto out;
	}
	mutex_unlock(&adev->file_lock);

	/* Detach entities before retiring their VMs; pending jobs keep references.
	 * No device-wide collection lock is held across either operation. */
	loonggpu_queue_close_all(fpriv);
	loonggpu_vm_close_all(fpriv);
	mutex_lock(&adev->file_lock);
	list_del_init(&fpriv->link);
	mutex_unlock(&adev->file_lock);
out:
	mutex_unlock(&fpriv->cleanup_lock);
}

void loonggpu_file_close_all(struct loonggpu_device *adev)
{
	struct loonggpu_fpriv *fpriv;

	/* Unplug has drained open/ioctl SRCU readers. Postclose can still run;
	 * VM admission serializes its drain against this all-VM stop pass. */
	loonggpu_vm_bind_stop_all(adev);
	for (;;) {
		mutex_lock(&adev->file_lock);
		fpriv = list_first_entry_or_null(&adev->files, struct loonggpu_fpriv, link);
		if (fpriv)
			kref_get(&fpriv->refcount);
		mutex_unlock(&adev->file_lock);
		if (!fpriv)
			break;
		loonggpu_file_cleanup(fpriv);
		kref_put(&fpriv->refcount, loonggpu_file_release);
	}
}

static void loonggpu_postclose(struct drm_device *dev, struct drm_file *file)
{
	struct loonggpu_fpriv *fpriv = file->driver_priv;

	if (!fpriv)
		return;

	/* Removal either joins this cleanup or has already emptied these IDRs.
	 * The file's reference keeps the per-file lock alive across that race. */
	loonggpu_file_cleanup(fpriv);
	file->driver_priv = NULL;
	kref_put(&fpriv->refcount, loonggpu_file_release);
}

/*
 * Every entry point runs between drm_dev_enter() and drm_dev_exit().  Without
 * that gate an ioctl already in flight on an open file descriptor can walk
 * device state that the remove path is freeing: drm_dev_unplug() only stops
 * new calls once something tests for it.
 */
#define LOONGGPU_IOCTL_GUARDED(fn)						static int fn##_guarded(struct drm_device *dev, void *data,					struct drm_file *file)				{										int idx, ret;																	if (!drm_dev_enter(dev, &idx))							return -ENODEV;							ret = fn(dev, data, file);						drm_dev_exit(idx);							return ret;							}

LOONGGPU_IOCTL_GUARDED(loonggpu_device_query)
LOONGGPU_IOCTL_GUARDED(loonggpu_gem_create_ioctl)
LOONGGPU_IOCTL_GUARDED(loonggpu_gem_mmap_ioctl)
LOONGGPU_IOCTL_GUARDED(loonggpu_vm_create_ioctl)
LOONGGPU_IOCTL_GUARDED(loonggpu_vm_destroy_ioctl)
LOONGGPU_IOCTL_GUARDED(loonggpu_vm_query_ioctl)
LOONGGPU_IOCTL_GUARDED(loonggpu_vm_bind_ioctl)
LOONGGPU_IOCTL_GUARDED(loonggpu_vm_bind_cancel_ioctl)
LOONGGPU_IOCTL_GUARDED(loonggpu_vm_bind2_ioctl)
LOONGGPU_IOCTL_GUARDED(loonggpu_queue_create_ioctl)
LOONGGPU_IOCTL_GUARDED(loonggpu_queue_destroy_ioctl)
LOONGGPU_IOCTL_GUARDED(loonggpu_exec_ioctl)

static const struct drm_ioctl_desc loonggpu_ioctls[] = {
	DRM_IOCTL_DEF_DRV(LOONGGPU_DEVICE_QUERY,
			  loonggpu_device_query_guarded, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(LOONGGPU_GEM_CREATE,
			  loonggpu_gem_create_ioctl_guarded, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(LOONGGPU_GEM_MMAP,
			  loonggpu_gem_mmap_ioctl_guarded, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(LOONGGPU_VM_CREATE,
			  loonggpu_vm_create_ioctl_guarded, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(LOONGGPU_VM_DESTROY,
			  loonggpu_vm_destroy_ioctl_guarded, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(LOONGGPU_VM_QUERY,
			  loonggpu_vm_query_ioctl_guarded, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(LOONGGPU_VM_BIND,
			  loonggpu_vm_bind_ioctl_guarded, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(LOONGGPU_VM_BIND_CANCEL,
			  loonggpu_vm_bind_cancel_ioctl_guarded, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(LOONGGPU_VM_BIND2,
			  loonggpu_vm_bind2_ioctl_guarded, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(LOONGGPU_QUEUE_CREATE,
			  loonggpu_queue_create_ioctl_guarded, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(LOONGGPU_QUEUE_DESTROY,
			  loonggpu_queue_destroy_ioctl_guarded, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(LOONGGPU_EXEC,
			  loonggpu_exec_ioctl_guarded, DRM_RENDER_ALLOW),
};

DEFINE_DRM_GEM_FOPS(loonggpu_fops);

const struct drm_driver loonggpu_drm_driver = {
	/*
	 * Syncobj is part of the UAPI contract (VM_BIND and EXEC take syncobj
	 * handles), so the driver must advertise it; the DRM core gates the
	 * syncobj ioctls on these bits.  Modeset/atomic are advertised because
	 * the display half implements the atomic interface.
	 * GPUVA enables GEM's mapping-list initialization, including PRIME and
	 * GPUVM reservation objects, before VM_BIND obtains their vm_bo links.
	 */
	.driver_features = DRIVER_GEM | DRIVER_RENDER | DRIVER_MODESET |
			   DRIVER_ATOMIC | DRIVER_SYNCOBJ |
			   DRIVER_SYNCOBJ_TIMELINE | DRIVER_GEM_GPUVA,
	.name = "loonggpu",
	.desc = "LoongGPU ",
	.major = 1,
	.minor = 0,

	/*
	 * Framebuffer console: this kernel registers fbdev through drm_client_setup()
	 * and this callback, which builds the console's surface out of a pinned dumb
	 * buffer (gpu/loonggpu_fbdev.c).  Without it a driver has no /dev/fb at all,
	 * so taking the boot framebuffer over would leave the console with nowhere
	 * to draw.
	 */
#ifdef CONFIG_DRM_FBDEV_EMULATION
	.fbdev_probe = loonggpu_fbdev_probe,
#endif

	.ioctls = loonggpu_ioctls,
	.num_ioctls = ARRAY_SIZE(loonggpu_ioctls),
	.open = loonggpu_open,
	.postclose = loonggpu_postclose,
	.fops = &loonggpu_fops,
	.gem_prime_import_sg_table = loonggpu_gem_prime_import_sg_table,
	.dumb_create = loonggpu_dumb_create,
	.dumb_map_offset = drm_gem_ttm_dumb_map_offset,
};
