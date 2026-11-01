#include "loonggpu.h"
#include "loonggpu_drm.h"
#include "loonggpu_sched.h"

#include <linux/vga_switcheroo.h>
#include <linux/slab.h>
#include <linux/pm_runtime.h>
#include <linux/pci.h>
#include <linux/version.h>
#include <drm/drm_debugfs.h>
#include "loonggpu_gtt_mgr_helper.h"
#include "loonggpu_pm.h"

/**
 * loonggpu_driver_unload_kms - Main unload function for KMS.
 *
 * @dev: drm dev pointer
 *
 * This is the main unload function for KMS (all asics).
 * Returns 0 on success.
 */
void loonggpu_driver_unload_kms(struct drm_device *dev)
{
	struct loonggpu_device *adev = dev->dev_private;

	/* clear pwm_loongson_lookup table */
	lg_pwm_remove_table();

	if (adev == NULL)
		return;

	if (adev->rmmio == NULL)
		goto done_free;

	loonggpu_device_fini(adev);

done_free:
	kfree(adev);
	dev->dev_private = NULL;
}

extern struct pci_dev *loongson_gpu_pdev;
extern struct pci_dev *loongson_dc_pdev;

/**
 * loonggpu_driver_load_kms - Main load function for KMS.
 *
 * @dev: drm dev pointer
 * @flags: device flags
 *
 * This is the main load function for KMS (all asics).
 * Returns 0 on success, error on failure.
 */
int loonggpu_driver_load_kms(struct drm_device *dev, unsigned long flags)
{
	struct loonggpu_device *adev;
	struct pci_dev *pdev = loongson_gpu_pdev;
	int r;

	if (!loongson_gpu_pdev)
		pdev = loongson_dc_pdev;

	adev = kzalloc(sizeof(struct loonggpu_device), GFP_KERNEL);
	if (adev == NULL) {
		return -ENOMEM;
	}
	dev->dev_private = (void *)adev;

	if ((loonggpu_runtime_pm != 0) &&
	    ((flags & LOONGGPU_IS_APU) == 0))
		flags |= LOONGGPU_IS_PX;

	/*
	 * loonggpu_device_init() reports only fatal errors - allocation,
	 * iomapping or memory-manager initialisation failure - and on success
	 * has initialised the GPU MC controller and enabled VRAM allocation.
	 */
	r = loonggpu_device_init(adev, dev, pdev, flags);
	if (r) {
		dev_err(&pdev->dev, "Fatal error during GPU init\n");
		goto out;
	}

out:
	if (r)
		loonggpu_driver_unload_kms(dev);

	return r;
}

static int loonggpu_firmware_info(struct drm_loonggpu_info_firmware *fw_info,
				struct drm_loonggpu_query_fw *query_fw,
				struct loonggpu_device *adev)
{
	switch (query_fw->fw_type) {
	case LOONGGPU_INFO_FW_VCE:
		fw_info->ver = 0;
		fw_info->feature = 0;
		break;
	case LOONGGPU_INFO_FW_UVD:
		fw_info->ver = 0;
		fw_info->feature = 0;
		break;
	case LOONGGPU_INFO_FW_VCN:
		fw_info->ver = 0;
		fw_info->feature = 0;
		break;
	case LOONGGPU_INFO_FW_GMC:
		fw_info->ver = 0;
		fw_info->feature = 0;
		break;
	case LOONGGPU_INFO_FW_GFX_ME:
		fw_info->ver = 0;
		fw_info->feature = 0;
		break;
	case LOONGGPU_INFO_FW_GFX_PFP:
		fw_info->ver = 0;
		fw_info->feature = 0;
		break;
	case LOONGGPU_INFO_FW_GFX_CE:
		fw_info->ver = adev->gfx.cp_fw_version;
		fw_info->feature = adev->gfx.cp_feature_version;
		break;
	case LOONGGPU_INFO_FW_GFX_RLC:
		fw_info->ver = 0;
		fw_info->feature = 0;
		break;
	case LOONGGPU_INFO_FW_GFX_RLC_RESTORE_LIST_CNTL:
		fw_info->ver = 0;
		fw_info->feature = 0;
		break;
	case LOONGGPU_INFO_FW_GFX_RLC_RESTORE_LIST_GPM_MEM:
		fw_info->ver = 0;
		fw_info->feature = 0;
		break;
	case LOONGGPU_INFO_FW_GFX_RLC_RESTORE_LIST_SRM_MEM:
		fw_info->ver = 0;
		fw_info->feature = 0;
		break;
	case LOONGGPU_INFO_FW_GFX_MEC:
		fw_info->ver = 0;
		fw_info->feature = 0;
		break;
	case LOONGGPU_INFO_FW_SMC:
		fw_info->ver = 0;
		fw_info->feature = 0;
		break;
	case LOONGGPU_INFO_FW_XDMA:
		if (query_fw->index >= adev->xdma.num_instances)
			return -EINVAL;
		fw_info->ver = adev->xdma.instance[query_fw->index].fw_version;
		fw_info->feature = adev->xdma.instance[query_fw->index].feature_version;
		break;
	case LOONGGPU_INFO_FW_SOS:
		fw_info->ver = 0;
		fw_info->feature = 0;
		break;
	case LOONGGPU_INFO_FW_ASD:
		fw_info->ver = 0;
		fw_info->feature = 0;
		break;
	default:
		return -EINVAL;
	}
	return 0;
}

/**
 * loonggpu_ring_max_ibs - Return max IBs that fit in a single submission.
 *
 * @type: ring type for which to return the limit.
 */
static unsigned int loonggpu_ring_max_ibs(struct loonggpu_device *adev, enum loonggpu_ring_type type)
{
	struct loonggpu_ring	*ring;

	switch (type) {
	case LOONGGPU_RING_TYPE_GFX:
		ring = &adev->gfx.gfx_ring[0];
		break;
	case LOONGGPU_RING_TYPE_XDMA:
		ring = &adev->xdma.instance[0].ring;
		break;
	default:
		return 50;
	}

	return (ring->max_dw - ring->funcs->emit_frame_size) / ring->funcs->emit_ib_size;
}

/*
 * Userspace register reads.
 *
 * Three inputs from the ioctl reach the allocator and the register path, and
 * none of them is trusted:
 *
 *  - count sizes a kernel allocation and a loop, so it is bounded by
 *    LOONGGPU_INFO_MMR_MAX_READS, this driver's query budget and not a
 *    hardware constant;
 *  - dword_offset is added to the loop index, so it is checked for wrap before
 *    anything is allocated;
 *  - instance selects an engine, but loonggpu_asic_read_register() ignores
 *    (se, sh) and answers every selector the same way.  Only the broadcast
 *    encoding is therefore a supported instance: a specific engine index would
 *    return whatever that function read and present it as that engine's value.
 *
 * Every rejection below happens before the allocation and before the first
 * register is touched.
 */
#define LOONGGPU_INFO_MMR_MAX_READS	128

static int loonggpu_kms_read_mmr_regs(struct loonggpu_device *adev,
				      const struct drm_loonggpu_info *info,
				      void __user *out, uint32_t size)
{
	const uint32_t selector = LOONGGPU_INFO_MMR_SE_INDEX_MASK |
				  (LOONGGPU_INFO_MMR_SH_INDEX_MASK <<
				   LOONGGPU_INFO_MMR_SH_INDEX_SHIFT);
	const uint32_t instance = info->read_mmr_reg.instance;
	const uint32_t count = info->read_mmr_reg.count;
	size_t alloc_size, copy_size;
	uint32_t *regs;
	unsigned int i;
	int r = 0;

	/* The UAPI defines no flags yet, so a set flag is a request this
	 * driver cannot honour. */
	if (info->read_mmr_reg.flags)
		return -EINVAL;
	if (!count || count > LOONGGPU_INFO_MMR_MAX_READS)
		return -EINVAL;
	if (info->read_mmr_reg.dword_offset > UINT_MAX - (count - 1))
		return -EINVAL;
	if (instance & ~selector)
		return -EINVAL;
	if (instance != selector)
		return -EINVAL;

	alloc_size = (size_t)count * sizeof(*regs);
	regs = kmalloc_array(count, sizeof(*regs), GFP_KERNEL);
	if (!regs)
		return -ENOMEM;

	for (i = 0; i < count; i++) {
		uint32_t reg_offset = info->read_mmr_reg.dword_offset + i;

		if (loonggpu_asic_read_register(adev, 0xffffffff, 0xffffffff,
						reg_offset, &regs[i])) {
			DRM_DEBUG_KMS("unallowed offset %#x\n", reg_offset);
			r = -EFAULT;
			break;
		}
	}

	if (!r) {
		copy_size = min((size_t)size, alloc_size);
		if (copy_to_user(out, regs, copy_size))
			r = -EFAULT;
	}

	kfree(regs);

	return r;
}

/*
 * Userspace get information ioctl
 */
/**
 * loonggpu_info_ioctl - answer a device specific request.
 *
 * @adev: loonggpu device pointer
 * @data: request object
 * @filp: drm filp
 *
 * This function is used to pass device specific parameters to the userspace
 * drivers.  Examples include: pci device id, pipeline parms, tiling params,
 * etc. (all asics).
 * Returns 0 on success, -EINVAL on failure.
 */
static int loonggpu_info_ioctl(struct drm_device *dev, void *data, struct drm_file *filp)
{
	struct loonggpu_device *adev = dev->dev_private;
	struct drm_loonggpu_info *info = data;
	struct loonggpu_mode_info *minfo = &adev->mode_info;
	void __user *out = (void __user *)(uintptr_t)info->return_pointer;
	uint32_t size = info->return_size;
	struct drm_crtc *crtc;
	uint32_t ui32 = 0;
	uint64_t ui64 = 0;
	int i, found;
	int ui32_size = sizeof(ui32);

	if (!info->return_size || !info->return_pointer)
		return -EINVAL;

	switch (info->query) {
	case LOONGGPU_INFO_ACCEL_WORKING:
		ui32 = adev->accel_working;
		return copy_to_user(out, &ui32, min(size, 4u)) ? -EFAULT : 0;
	case LOONGGPU_INFO_CRTC_FROM_ID:
		for (i = 0, found = 0; i < adev->mode_info.num_crtc; i++) {
			crtc = (struct drm_crtc *)minfo->crtcs[i];
			if (crtc && crtc->base.id == info->mode_crtc.id) {
				struct loonggpu_crtc *loonggpu_crtc = to_loonggpu_crtc(crtc);
				ui32 = loonggpu_crtc->crtc_id;
				found = 1;
				break;
			}
		}
		if (!found) {
			DRM_DEBUG_KMS("unknown crtc id %d\n", info->mode_crtc.id);
			return -EINVAL;
		}
		return copy_to_user(out, &ui32, min(size, 4u)) ? -EFAULT : 0;
	case LOONGGPU_INFO_HW_IP_INFO: {
		struct drm_loonggpu_info_hw_ip ip = {};
		enum loonggpu_ip_block_type type;
		uint32_t ring_mask = 0;
		uint32_t ib_start_alignment = 0;
		uint32_t ib_size_alignment = 0;

		if (info->query_hw_ip.ip_instance >= LOONGGPU_HW_IP_INSTANCE_MAX_COUNT)
			return -EINVAL;

		switch (info->query_hw_ip.type) {
		case LOONGGPU_HW_IP_GFX:
			type = LOONGGPU_IP_BLOCK_TYPE_GFX;
			for (i = 0; i < adev->gfx.num_gfx_rings; i++)
				ring_mask |= adev->gfx.gfx_ring[i].ready << i;
			ib_start_alignment = 32;
			ib_size_alignment = 8;
			break;
		case LOONGGPU_HW_IP_COMPUTE:
			/*
			 * CPIPE compute is a user-queue engine, not a
			 * kernel-managed ring: the rings reported here are the
			 * queue slots sealed for the DRM frontend.  The MQD
			 * packet carrying the queue is byte-aligned and the
			 * AQL packet is 64 bytes, so that is the IB granularity
			 * userspace sees when it sizes its queue BO from this
			 * query.  The version comes from the GFX block: there
			 * is no separately probed compute IP block.
			 */
			type = LOONGGPU_IP_BLOCK_TYPE_GFX;
			if (adev->kcd.dev &&
			    (adev->family_type == CHIP_LG200 ||
			     adev->family_type == CHIP_LG210)) {
				unsigned long q;

				for_each_set_bit(q, adev->gfx.mec.cpipe.drm_queue_bitmap,
						 LOONGGPU_MAX_COMPUTE_QUEUES)
					ring_mask |= BIT(q);
			}
			ib_start_alignment = 64;
			ib_size_alignment = 64;
			break;
		case LOONGGPU_HW_IP_BPIPE:
			type = LOONGGPU_IP_BLOCK_TYPE_BPIPE;
			ring_mask |= adev->bpipe.ring.ready;
			ib_start_alignment = 32;
			ib_size_alignment = 8;
			break;
		case LOONGGPU_HW_IP_EPIPE:
			type = LOONGGPU_IP_BLOCK_TYPE_EPIPE;
			ring_mask |= adev->epipe.ring.ready;
			ib_start_alignment = 32;
			ib_size_alignment = 8;
			break;
		case LOONGGPU_HW_IP_DPIPE:
			type = LOONGGPU_IP_BLOCK_TYPE_DPIPE;
			ring_mask |= adev->dpipe.ring.ready;
			ib_start_alignment = 32;
			ib_size_alignment = 8;
			break;
		case LOONGGPU_HW_IP_DMA:
			type = LOONGGPU_IP_BLOCK_TYPE_XDMA;
			for (i = 0; i < adev->xdma.num_instances; i++)
				ring_mask |= adev->xdma.instance[i].ring.ready << i;
			ib_start_alignment = 256;
			ib_size_alignment = 8;
			break;
		default:
			return -EINVAL;
		}

		for (i = 0; i < adev->num_ip_blocks; i++) {
			if (adev->ip_blocks[i].version->type == type &&
			    adev->ip_blocks[i].status.valid) {
				ip.hw_ip_version_major = adev->ip_blocks[i].version->major;
				ip.hw_ip_version_minor = adev->ip_blocks[i].version->minor;
				ip.capabilities_flags = 0;
				ip.available_rings = ring_mask;
				ip.ib_start_alignment = ib_start_alignment;
				ip.ib_size_alignment = ib_size_alignment;
				break;
			}
		}
		return copy_to_user(out, &ip,
				    min((size_t)size, sizeof(ip))) ? -EFAULT : 0;
	}
	case LOONGGPU_INFO_HW_IP_COUNT: {
		enum loonggpu_ip_block_type type;
		uint32_t count = 0;

		switch (info->query_hw_ip.type) {
		case LOONGGPU_HW_IP_GFX:
			type = LOONGGPU_IP_BLOCK_TYPE_GFX;
			break;
		case LOONGGPU_HW_IP_COMPUTE:
			/*
			 * One compute IP instance exists whenever the CPIPE
			 * partition was sealed successfully, however many
			 * queues are free; the graphics path reports its IP the
			 * same way, once the block is valid.
			 *
			 * Being sealed is not the same as being usable:
			 * loonggpu_cpipe_enter_shared() refuses once the state
			 * has left KCD_ONLY/SHARED (LOONGGPU_CPIPE_FAILED after
			 * a failed recovery), and queue creation returns
			 * -EBUSY while the resources are quarantined.
			 * Reporting the IP in either state would advertise a
			 * compute queue family whose every queue creation
			 * fails, so both are part of the answer.
			 */
			count = (adev->kcd.dev &&
				 (adev->family_type == CHIP_LG200 ||
				  adev->family_type == CHIP_LG210) &&
				 loonggpu_cpipe_topology_valid(adev) &&
				 loonggpu_cpipe_drm_ready(adev) &&
				 !loonggpu_cpipe_resources_quarantined(adev)) ? 1 : 0;
			return copy_to_user(out, &count,
					    min(size, 4u)) ? -EFAULT : 0;
		case LOONGGPU_HW_IP_BPIPE:
			type = LOONGGPU_IP_BLOCK_TYPE_BPIPE;
			break;
		case LOONGGPU_HW_IP_EPIPE:
			type = LOONGGPU_IP_BLOCK_TYPE_EPIPE;
			break;
		case LOONGGPU_HW_IP_DPIPE:
			type = LOONGGPU_IP_BLOCK_TYPE_DPIPE;
			break;
		case LOONGGPU_HW_IP_DMA:
			type = LOONGGPU_IP_BLOCK_TYPE_XDMA;
			break;
		default:
			return -EINVAL;
		}

		for (i = 0; i < adev->num_ip_blocks; i++)
			if (adev->ip_blocks[i].version->type == type &&
			    adev->ip_blocks[i].status.valid &&
			    count < LOONGGPU_HW_IP_INSTANCE_MAX_COUNT)
				count++;

		return copy_to_user(out, &count, min(size, 4u)) ? -EFAULT : 0;
	}
	case LOONGGPU_INFO_TIMESTAMP:
		ui64 = loonggpu_gfx_get_gpu_clock_counter(adev);
		return copy_to_user(out, &ui64, min(size, 8u)) ? -EFAULT : 0;
	case LOONGGPU_INFO_FW_VERSION: {
		struct drm_loonggpu_info_firmware fw_info;
		int ret;

		/* One instance of each IP block is supported. */
		if (info->query_fw.ip_instance != 0)
			return -EINVAL;

		ret = loonggpu_firmware_info(&fw_info, &info->query_fw, adev);
		if (ret)
			return ret;

		return copy_to_user(out, &fw_info,
				    min((size_t)size, sizeof(fw_info))) ? -EFAULT : 0;
	}
	case LOONGGPU_INFO_NUM_BYTES_MOVED:
		ui64 = atomic64_read(&adev->num_bytes_moved);
		return copy_to_user(out, &ui64, min(size, 8u)) ? -EFAULT : 0;
	case LOONGGPU_INFO_NUM_EVICTIONS:
		ui64 = atomic64_read(&adev->num_evictions);
		return copy_to_user(out, &ui64, min(size, 8u)) ? -EFAULT : 0;
	case LOONGGPU_INFO_NUM_VRAM_CPU_PAGE_FAULTS:
		ui64 = atomic64_read(&adev->num_vram_cpu_page_faults);
		return copy_to_user(out, &ui64, min(size, 8u)) ? -EFAULT : 0;
	case LOONGGPU_INFO_VRAM_USAGE:
		ui64 = loonggpu_vram_mgr_usage(lg_bdev_to_ttm_man(&adev->mman.bdev, TTM_PL_VRAM));
		return copy_to_user(out, &ui64, min(size, 8u)) ? -EFAULT : 0;
	case LOONGGPU_INFO_VIS_VRAM_USAGE:
		ui64 = loonggpu_vram_mgr_vis_usage(lg_bdev_to_ttm_man(&adev->mman.bdev, TTM_PL_VRAM));
		return copy_to_user(out, &ui64, min(size, 8u)) ? -EFAULT : 0;
	case LOONGGPU_INFO_GTT_USAGE:
		ui64 = loonggpu_gtt_mgr_usage(lg_bdev_to_ttm_man(&adev->mman.bdev, TTM_PL_TT));
		return copy_to_user(out, &ui64, min(size, 8u)) ? -EFAULT : 0;
	case LOONGGPU_INFO_GDS_CONFIG:
		return -ENODATA;
	case LOONGGPU_INFO_VRAM_GTT: {
		struct drm_loonggpu_info_vram_gtt vram_gtt;

		vram_gtt.vram_size = adev->gmc.real_vram_size -
			atomic64_read(&adev->vram_pin_size);
		vram_gtt.vram_cpu_accessible_size = adev->gmc.visible_vram_size -
			atomic64_read(&adev->visible_pin_size);
		vram_gtt.gtt_size = lg_bdev_to_ttm_man(&adev->mman.bdev, TTM_PL_TT)->size;
#if !defined(LG_DRM_DRM_BUDDY_H_PRESENT)
		vram_gtt.gtt_size *= PAGE_SIZE;
#endif
		vram_gtt.gtt_size -= atomic64_read(&adev->gart_pin_size);
		return copy_to_user(out, &vram_gtt,
				    min((size_t)size, sizeof(vram_gtt))) ? -EFAULT : 0;
	}
	case LOONGGPU_INFO_MEMORY: {
		struct drm_loonggpu_memory_info mem;

		memset(&mem, 0, sizeof(mem));
		mem.vram.total_heap_size = adev->gmc.real_vram_size;
		mem.vram.usable_heap_size = adev->gmc.real_vram_size -
			atomic64_read(&adev->vram_pin_size);
		mem.vram.heap_usage =
			loonggpu_vram_mgr_usage(lg_bdev_to_ttm_man(&adev->mman.bdev, TTM_PL_VRAM));
		mem.vram.max_allocation = mem.vram.usable_heap_size * 3 / 4;

		mem.cpu_accessible_vram.total_heap_size =
			adev->gmc.visible_vram_size;
		mem.cpu_accessible_vram.usable_heap_size = adev->gmc.visible_vram_size -
			atomic64_read(&adev->visible_pin_size);
		mem.cpu_accessible_vram.heap_usage =
			loonggpu_vram_mgr_vis_usage(lg_bdev_to_ttm_man(&adev->mman.bdev, TTM_PL_VRAM));
		mem.cpu_accessible_vram.max_allocation =
			mem.cpu_accessible_vram.usable_heap_size * 3 / 4;

		mem.gtt.total_heap_size = lg_bdev_to_ttm_man(&adev->mman.bdev, TTM_PL_TT)->size;
#if !defined(LG_DRM_DRM_BUDDY_H_PRESENT)
		mem.gtt.total_heap_size *= PAGE_SIZE;
#endif
		mem.gtt.usable_heap_size = mem.gtt.total_heap_size -
			atomic64_read(&adev->gart_pin_size);
		mem.gtt.heap_usage =
			loonggpu_gtt_mgr_usage(lg_bdev_to_ttm_man(&adev->mman.bdev, TTM_PL_TT));
		mem.gtt.max_allocation = mem.gtt.usable_heap_size * 3 / 4;

		return copy_to_user(out, &mem,
				    min((size_t)size, sizeof(mem)))
				    ? -EFAULT : 0;
	}
	case LOONGGPU_INFO_READ_MMR_REG:
		return loonggpu_kms_read_mmr_regs(adev, info, out, size);
	case LOONGGPU_INFO_DEV_INFO: {
		struct drm_loonggpu_info_device dev_info = {};
		uint64_t vm_size;

		dev_info.device_id = adev->pdev->device;
		dev_info.pci_rev = adev->pdev->revision;
		dev_info.family = adev->family;
		dev_info.num_shader_engines = adev->gfx.config.max_shader_engines;
		dev_info.num_shader_arrays_per_engine = adev->gfx.config.max_sh_per_se;
		/* return all clocks in KHz */
		dev_info.gpu_counter_freq = loonggpu_asic_get_clk(adev) * 10;

		dev_info.max_engine_clock = adev->clock.default_sclk * 10;
		dev_info.max_memory_clock = adev->clock.default_mclk * 10;

		dev_info.enabled_rb_pipes_mask = adev->gfx.config.backend_enable_mask;
		dev_info.num_rb_pipes = adev->gfx.config.max_backends_per_se *
			adev->gfx.config.max_shader_engines;
		dev_info.num_hw_gfx_contexts = adev->gfx.config.max_hw_contexts;
		dev_info._pad = 0;
		dev_info.ids_flags = 0;
		if (adev->flags & LOONGGPU_IS_APU)
			dev_info.ids_flags |= LOONGGPU_IDS_FLAGS_FUSION;

		/*
		 * Not loonggpu_va_floor(): the userspace range manager takes
		 * its base from here and treats a zero hint as "put it
		 * anywhere", so a base of 0 puts the first ordinary allocation
		 * at VA 0, where the winsys' own below-base check refuses it
		 * and the desktop never comes up.  Mapping at VA 0 is done from
		 * the kernel instead; the GEM_VA floor stays a separate knob.
		 */
		vm_size = adev->vm_manager.max_pfn * LOONGGPU_GPU_PAGE_SIZE;
		vm_size -= LOONGGPU_VA_RESERVED_SIZE;

		dev_info.virtual_address_offset = LOONGGPU_VA_RESERVED_SIZE;
		dev_info.virtual_address_max =
			min(vm_size, LOONGGPU_VA_HOLE_START);

		if (vm_size > LOONGGPU_VA_HOLE_START) {
			dev_info.high_va_offset = LOONGGPU_VA_HOLE_END;
			dev_info.high_va_max = LOONGGPU_VA_HOLE_END | vm_size;
		}
		dev_info.virtual_address_alignment = max((int)PAGE_SIZE, LOONGGPU_GPU_PAGE_SIZE);
		dev_info.pte_fragment_size = (1 << adev->vm_manager.fragment_size) * LOONGGPU_GPU_PAGE_SIZE;
		dev_info.gart_page_size = max((int)PAGE_SIZE, LOONGGPU_GPU_PAGE_SIZE);
		dev_info.cu_active_number = adev->gfx.cu_info.number;
		dev_info.cu_ao_mask = adev->gfx.cu_info.ao_cu_mask;
		dev_info.ce_ram_size = adev->gfx.ce_ram_size;
		memcpy(&dev_info.cu_ao_bitmap[0], &adev->gfx.cu_info.ao_cu_bitmap[0],
		       sizeof(adev->gfx.cu_info.ao_cu_bitmap));
		memcpy(&dev_info.cu_bitmap[0], &adev->gfx.cu_info.bitmap[0],
		       sizeof(adev->gfx.cu_info.bitmap));
		dev_info.vram_type = adev->gmc.vram_type;
		dev_info.vram_bit_width = adev->gmc.vram_width;
		dev_info.gc_double_offchip_lds_buf =
			adev->gfx.config.double_offchip_lds_buf;

		dev_info.wave_front_size = adev->gfx.cu_info.wave_front_size;
		dev_info.num_shader_visible_vgprs = adev->gfx.config.max_gprs;
		dev_info.num_cu_per_sh = adev->gfx.config.max_cu_per_sh;
		dev_info.num_tcc_blocks = adev->gfx.config.max_texture_channel_caches;
		dev_info.gs_vgt_table_depth = adev->gfx.config.gs_vgt_table_depth;
		dev_info.gs_prim_buffer_depth = adev->gfx.config.gs_prim_buffer_depth;
		dev_info.max_gs_waves_per_vgt = adev->gfx.config.max_gs_threads;

		return copy_to_user(out, &dev_info,
				    min((size_t)size, sizeof(dev_info))) ? -EFAULT : 0;
	}
	case LOONGGPU_INFO_VCE_CLOCK_TABLE: {
		return -ENODATA;
	}
	case LOONGGPU_INFO_VBIOS: {
		uint32_t bios_size = adev->bios_size;

		switch (info->vbios_info.type) {
		case LOONGGPU_INFO_VBIOS_SIZE:
			return copy_to_user(out, &bios_size,
					min((size_t)size, sizeof(bios_size)))
					? -EFAULT : 0;
		case LOONGGPU_INFO_VBIOS_IMAGE: {
			uint8_t *bios;
			uint32_t bios_offset = info->vbios_info.offset;

			if (bios_offset >= bios_size)
				return -EINVAL;

			bios = adev->bios + bios_offset;
			return copy_to_user(out, bios,
					    min((size_t)size, (size_t)(bios_size - bios_offset)))
					? -EFAULT : 0;
		}
		default:
			DRM_DEBUG_KMS("Invalid request %d\n",
					info->vbios_info.type);
			return -EINVAL;
		}
	}
	case LOONGGPU_INFO_NUM_HANDLES:
			return -EINVAL;
	case LOONGGPU_INFO_SENSOR: {
		if (!adev->pm.dpm_enabled)
			return -ENOENT;

		switch (info->sensor_info.type) {
		case LOONGGPU_INFO_SENSOR_GFX_SCLK:
			/* get sclk in Mhz */
			if (loonggpu_dpm_read_sensor(adev,
						   LOONGGPU_DPM_SENSOR_GFX_SCLK,
						   (void *)&ui32, &ui32_size)) {
				return -EINVAL;
			}
			break;
		case LOONGGPU_INFO_SENSOR_GFX_MCLK:
			/* get mclk in Mhz */
			if (loonggpu_dpm_read_sensor(adev,
						   LOONGGPU_DPM_SENSOR_GFX_MCLK,
						   (void *)&ui32, &ui32_size)) {
				return -EINVAL;
			}
			break;
		case LOONGGPU_INFO_SENSOR_GPU_LOAD:
			/* get GPU load */
			if (loonggpu_dpm_read_sensor(adev,
						   LOONGGPU_DPM_SENSOR_GPU_LOAD,
						   (void *)&ui32, &ui32_size)) {
				return -EINVAL;
			}
			break;
		case LOONGGPU_INFO_SENSOR_GPU_AVG_POWER:
			/* get GPU avg power */
			if (loonggpu_dpm_read_sensor(adev,
						   LOONGGPU_DPM_SENSOR_GPU_POWER_LEVEL,
						   (void *)&ui32, &ui32_size)) {
				return -EINVAL;
			}
			break;
		default:
			DRM_DEBUG_KMS("Invalid request %d\n",
				      info->sensor_info.type);
			return -EINVAL;
		}
		return copy_to_user(out, &ui32, min(size, 4u)) ? -EFAULT : 0;
	}
	case LOONGGPU_INFO_VRAM_LOST_COUNTER:
		ui32 = atomic_read(&adev->vram_lost_counter);
		return copy_to_user(out, &ui32, min(size, 4u)) ? -EFAULT : 0;
	case LOONGGPU_INFO_MAX_IBS: {
		uint32_t max_ibs[LOONGGPU_HW_IP_NUM];

		for (i = 0; i < LOONGGPU_HW_IP_NUM; ++i)
			max_ibs[i] = loonggpu_ring_max_ibs(adev, i);
		max_ibs[LOONGGPU_HW_IP_COMPUTE] = 0;

		return copy_to_user(out, max_ibs,
				    min((size_t)size, sizeof(max_ibs))) ? -EFAULT : 0;
	}
	default:
		DRM_DEBUG_KMS("Invalid request %d\n", info->query);
		return -EINVAL;
	}
	return 0;
}


#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 12, 0)
/*
 * Kernels before 6.12 have no core lastclose: the driver runs the fbdev helper
 * and the delayed vga_switcheroo switch itself, from a void callback.
 */
/**
 * loonggpu_driver_lastclose_kms - drm callback for last close
 *
 * @dev: drm dev pointer
 *
 * Switch vga_switcheroo state after last close (all asics).
 */
void loonggpu_driver_lastclose_kms(struct drm_device *dev)
{
	drm_fb_helper_lastclose(dev);
	vga_switcheroo_process_delayed_switch();
}
#endif

/**
 * loonggpu_driver_open_kms - drm callback for open
 *
 * @dev: drm dev pointer
 * @file_priv: drm file
 *
 * On device open, init vm on cayman+ (all asics).
 * Returns 0 on success, error on failure.
 */
static atomic64_t loonggpu_owner_cookie = ATOMIC64_INIT(2);

static void loonggpu_fpriv_release_work(struct work_struct *work)
{
	struct loonggpu_fpriv *fpriv =
		container_of(work, struct loonggpu_fpriv, release_work);
	struct loonggpu_device *adev = fpriv->adev;
	struct drm_device *dev = adev->ddev;
	struct loonggpu_bo *pd;
	unsigned int pasid;

	pm_runtime_get_sync(dev->dev);
	/*
	 * No async job or retained published bundle can still name this VM, and
	 * a teardown-generated page-table job must not resurrect a zero kref.
	 */
	fpriv->vm.fpriv = NULL;
	/*
	 * Removing a mapping from a VM belongs under the reservation of the
	 * VM's root BO, which is what serialises page-table updates, and
	 * loonggpu_vm_bo_rmv() warns when it is not held.  The file is gone
	 * here and no submission can name this VM, so the reservation is taken
	 * only to keep that invariant honest, not to order against anything.
	 */
	if (fpriv->prt_va) {
		struct loonggpu_bo *va_root = fpriv->vm.root.base.bo;
		int rr = va_root ? loonggpu_bo_reserve(va_root, true) : -EINVAL;

		if (rr)
			dev_warn(adev->dev,
				 "PRT VA: page directory reservation failed (%d)\n",
				 rr);
		loonggpu_vm_bo_rmv(adev, fpriv->prt_va);
		if (!rr)
			loonggpu_bo_unreserve(va_root);
	}
	pasid = fpriv->vm.pasid;
	pd = loonggpu_bo_ref(fpriv->vm.root.base.bo);
	loonggpu_vm_fini(adev, &fpriv->vm);
	if (pasid)
		loonggpu_pasid_free_delayed(to_dma_resv(pd), pasid);
	loonggpu_bo_unref(&pd);
	kfree(fpriv);
	pm_runtime_mark_last_busy(dev->dev);
	pm_runtime_put_autosuspend(dev->dev);
	drm_dev_put(dev);
}

static void loonggpu_fpriv_release(struct kref *ref)
{
	struct loonggpu_fpriv *fpriv =
		container_of(ref, struct loonggpu_fpriv, lifetime);
	schedule_work(&fpriv->release_work);
}

void loonggpu_fpriv_get(struct loonggpu_fpriv *fpriv)
{
	kref_get(&fpriv->lifetime);
}

void loonggpu_fpriv_put(struct loonggpu_fpriv *fpriv)
{
	kref_put(&fpriv->lifetime, loonggpu_fpriv_release);
}

int loonggpu_driver_open_kms(struct drm_device *dev, struct drm_file *file_priv)
{
	struct loonggpu_device *adev = dev->dev_private;
	struct loonggpu_fpriv *fpriv;
	int r, pasid;

	/*
	 * A failed reset leaves the device wedged and its VRAM contents lost,
	 * and the VM manager state loonggpu_vm_init() walks goes with them.
	 * Refuse new contexts with a clean error, matching the CS and display
	 * guards.
	 */
	if (!adev->accel_working)
		return -ENODEV;

	/* Ensure IB tests are run on ring */
	flush_delayed_work(&adev->late_init_work);

	file_priv->driver_priv = NULL;

	r = pm_runtime_get_sync(dev->dev);
	if (r < 0) {
		pm_runtime_put_autosuspend(dev->dev);
		return r;
	}

	fpriv = kzalloc(sizeof(*fpriv), GFP_KERNEL);
	if (unlikely(!fpriv)) {
		r = -ENOMEM;
		goto out_suspend;
	}

	pasid = loonggpu_pasid_alloc(16);
	if (pasid < 0) {
		dev_warn(adev->dev, "No more PASIDs available!");
		pasid = 0;
	}
	r = loonggpu_vm_init(adev, &fpriv->vm, LOONGGPU_VM_CONTEXT_GFX, pasid);
	if (r)
		goto error_pasid;

	fpriv->prt_va = loonggpu_vm_bo_add(adev, &fpriv->vm, NULL);
	if (!fpriv->prt_va) {
		r = -ENOMEM;
		goto error_vm;
	}

	mutex_init(&fpriv->bo_list_lock);
	idr_init(&fpriv->bo_list_handles);

	loonggpu_ctx_mgr_init(&fpriv->ctx_mgr);
	loonggpu_drm_userq_early_init(fpriv);

	kref_init(&fpriv->lifetime);
	INIT_WORK(&fpriv->release_work, loonggpu_fpriv_release_work);
	fpriv->adev = adev;
	fpriv->owner_cookie = (void *)(unsigned long)
		atomic64_inc_return(&loonggpu_owner_cookie);
	fpriv->vm.fpriv = fpriv;
	drm_dev_get(dev); /* async VM lifetime may outlive struct drm_file */
	file_priv->driver_priv = fpriv;
	goto out_suspend;

error_vm:
	loonggpu_vm_fini(adev, &fpriv->vm);

error_pasid:
	if (pasid)
		loonggpu_pasid_free(pasid);

	kfree(fpriv);

out_suspend:
	pm_runtime_mark_last_busy(dev->dev);
	pm_runtime_put_autosuspend(dev->dev);

	return r;
}

/**
 * loonggpu_driver_postclose_kms - drm callback for post close
 *
 * @dev: drm dev pointer
 * @file_priv: drm file
 *
 * On device post close, tear down vm on cayman+ (all asics).
 */
void loonggpu_driver_postclose_kms(struct drm_device *dev,
				 struct drm_file *file_priv)
{
	struct loonggpu_device *adev = dev->dev_private;
	struct loonggpu_fpriv *fpriv = file_priv->driver_priv;
	struct loonggpu_bo_list *list;
	int handle;

	if (!fpriv)
		return;

	pm_runtime_get_sync(dev->dev);

	/*
	 * Retract CPIPE user queues while the VM's PASID is still valid: the
	 * firmware is told to drop queues by PASID, so this must precede the
	 * VM teardown below.
	 */
	if (loonggpu_drm_userq_fini(adev, file_priv, fpriv)) {
		/* The unmap fence did not complete.  Keep the file VM and its
		 * pinned queue BO alive until reset or power-off; the CPIPE is
		 * already quarantined by userq_fini(). */
		DRM_ERROR("retaining DRM VM after compute queue unmap failure\n");
		loonggpu_cpipe_retire_resource(adev, fpriv->vm.pasid,
					       LOONGGPU_RETIRE_USERQ_UNMAP_FAILED);
		file_priv->driver_priv = NULL;
		pm_runtime_mark_last_busy(dev->dev);
		pm_runtime_put_autosuspend(dev->dev);
		return;
	}
	/* The VM can only be closed after firmware no longer owns any queue
	 * address in it.  Closing it first would remove the PASID lookup and
	 * page-table mappings while an UNMAP_QUEUE was still pending. */
	loonggpu_vm_close(adev, &fpriv->vm);

	/*
	 * Public contexts stop accepting jobs.  Their result completion may
	 * free scheduler jobs before DMA stops; the resource bundles retain
	 * fpriv and the VM.
	 */
	loonggpu_ctx_mgr_fini(&fpriv->ctx_mgr);

	idr_for_each_entry(&fpriv->bo_list_handles, list, handle)
		loonggpu_bo_list_put(list);

	idr_destroy(&fpriv->bo_list_handles);
	mutex_destroy(&fpriv->bo_list_lock);

	loonggpu_fpriv_put(fpriv); /* final teardown runs after async owners */
	file_priv->driver_priv = NULL;

	pm_runtime_mark_last_busy(dev->dev);
	pm_runtime_put_autosuspend(dev->dev);
}

/*
 * VBlank related functions.
 */
/**
 * loonggpu_get_vblank_counter_kms - get frame count
 *
 * @dev: drm dev pointer
 * @pipe: crtc to get the frame count from
 *
 * Gets the frame count on the requested crtc (all asics).
 * Returns frame count on success, -EINVAL on failure.
 */
u32 loonggpu_get_vblank_counter_kms(struct drm_device *dev, unsigned int pipe)
{
	struct loonggpu_device *adev = dev->dev_private;
	int vpos, hpos, stat;
	u32 count;

	if (pipe >= adev->mode_info.num_crtc) {
		DRM_ERROR("Invalid crtc %u\n", pipe);
		return -EINVAL;
	}

	/* The hw increments its frame counter at start of vsync, not at start
	 * of vblank, as is required by DRM core vblank counter handling.
	 * Cook the hw count here to make it appear to the caller as if it
	 * incremented at start of vblank.  vpos holds the distance to the
	 * start of vblank, so vpos >= 0 between start of vblank and start of
	 * vsync means the hw frame counter result is bumped by one, which is
	 * the appearance the caller needs.
	 */
	if (adev->mode_info.crtcs[pipe]) {
		/* Repeat readout if needed to provide stable result if
		 * the queries cross start of vsync.
		 */
		do {
			count = loonggpu_display_vblank_get_counter(adev, pipe);
			/* Ask loonggpu_display_get_crtc_scanoutpos to return
			 * vpos as distance to start of vblank, instead of
			 * regular vertical scanout pos.
			 */
			stat = loonggpu_display_get_crtc_scanoutpos(
				dev, pipe, GET_DISTANCE_TO_VBLANKSTART,
				&vpos, &hpos, NULL, NULL,
				&adev->mode_info.crtcs[pipe]->base.hwmode);
		} while (count != loonggpu_display_vblank_get_counter(adev, pipe));

		if (((stat & (DRM_SCANOUTPOS_VALID | DRM_SCANOUTPOS_ACCURATE)) !=
		    (DRM_SCANOUTPOS_VALID | DRM_SCANOUTPOS_ACCURATE))) {
			DRM_DEBUG_VBL("Query failed! stat %d\n", stat);
		} else {
			DRM_DEBUG_VBL("crtc %d: dist from vblank start %d\n",
				      pipe, vpos);

			/* Bump counter if the scanout is at or past the
			 * leading edge of vblank, but before vsync where vpos
			 * would turn negative and the hw counter really
			 * increments.
			 */
			if (vpos >= 0)
				count++;
		}
	} else {
		/* Fallback to use value as is. */
		count = loonggpu_display_vblank_get_counter(adev, pipe);
		DRM_DEBUG_VBL("NULL mode info! Returned count may be wrong.\n");
	}

	return count;
}

const struct drm_ioctl_desc loonggpu_ioctls_kms[] = {
	DRM_IOCTL_DEF_DRV(LOONGGPU_GEM_CREATE, loonggpu_gem_create_ioctl, DRM_AUTH|DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(LOONGGPU_CTX, loonggpu_ctx_ioctl, DRM_AUTH|DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(LOONGGPU_CTX_STATE3, loonggpu_ctx_state3_ioctl, DRM_AUTH|DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(LOONGGPU_VM, loonggpu_vm_ioctl, DRM_AUTH|DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(LOONGGPU_SCHED, loonggpu_sched_ioctl, DRM_MASTER),
	DRM_IOCTL_DEF_DRV(LOONGGPU_BO_LIST, loonggpu_bo_list_ioctl, DRM_AUTH|DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(LOONGGPU_FENCE_TO_HANDLE, loonggpu_cs_fence_to_handle_ioctl, DRM_AUTH|DRM_RENDER_ALLOW),
	/* KMS */
	DRM_IOCTL_DEF_DRV(LOONGGPU_GEM_MMAP, loonggpu_gem_mmap_ioctl, DRM_AUTH|DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(LOONGGPU_GEM_WAIT_IDLE, loonggpu_gem_wait_idle_ioctl, DRM_AUTH|DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(LOONGGPU_CS, loonggpu_cs_ioctl, DRM_AUTH|DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(LOONGGPU_INFO, loonggpu_info_ioctl, DRM_AUTH|DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(LOONGGPU_WAIT_CS, loonggpu_cs_wait_ioctl, DRM_AUTH|DRM_RENDER_ALLOW),
	/* Retirement query: non-blocking, and the only fact that authorises
	 * reusing the memory a submission named. */
	DRM_IOCTL_DEF_DRV(LOONGGPU_FENCE_STATUS, loonggpu_fence_status_ioctl, DRM_AUTH|DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(LOONGGPU_WAIT_FENCES, loonggpu_cs_wait_fences_ioctl, DRM_AUTH|DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(LOONGGPU_GEM_METADATA, loonggpu_gem_metadata_ioctl, DRM_AUTH|DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(LOONGGPU_GEM_VA, loonggpu_gem_va_ioctl, DRM_AUTH|DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(LOONGGPU_GEM_OP, loonggpu_gem_op_ioctl, DRM_AUTH|DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(LOONGGPU_GEM_USERPTR, loonggpu_gem_userptr_ioctl, DRM_AUTH|DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(LOONGGPU_HWSEMA_OP, loonggpu_hw_sema_op_ioctl, DRM_AUTH|DRM_RENDER_ALLOW),
	/* CPIPE user-mode compute queues (LG200/LG210). */
	DRM_IOCTL_DEF_DRV(LOONGGPU_USERQ, loonggpu_drm_userq_ioctl, DRM_AUTH|DRM_RENDER_ALLOW),

	/* DC layer ioctls */
	DRM_IOCTL_DEF_DRV(LOONGGPU_LAYER_DISPLAY, layer_display_ioctl, DRM_MASTER),
	DRM_IOCTL_DEF_DRV(LOONGGPU_LAYER_ZOOM, layer_zoom_ioctl, DRM_MASTER),
	DRM_IOCTL_DEF_DRV(LOONGGPU_LAYER_TILE, layer_tile_ioctl, DRM_MASTER),
	DRM_IOCTL_DEF_DRV(LOONGGPU_LAYER_ROTATE, layer_rotate_ioctl, DRM_MASTER),
	DRM_IOCTL_DEF_DRV(LOONGGPU_VIDEO_GAMMA, video_gamma_ioctl, DRM_MASTER),
	DRM_IOCTL_DEF_DRV(LOONGGPU_GET_META, dc_get_meta_ioctl, DRM_MASTER),
	DRM_IOCTL_DEF_DRV(LOONGGPU_SET_META, dc_set_meta_ioctl, DRM_MASTER),
};
const int loonggpu_max_kms_ioctl = ARRAY_SIZE(loonggpu_ioctls_kms);

/*
 * Debugfs info
 */
#if defined(CONFIG_DEBUG_FS)

static int loonggpu_debugfs_firmware_info(struct seq_file *m, void *data)
{
	struct drm_info_node *node = (struct drm_info_node *) m->private;
	struct drm_device *dev = node->minor->dev;
	struct loonggpu_device *adev = dev->dev_private;
	struct drm_loonggpu_info_firmware fw_info;
	struct drm_loonggpu_query_fw query_fw;
	int ret, i;

	/* GMC */
	query_fw.fw_type = LOONGGPU_INFO_FW_GMC;
	ret = loonggpu_firmware_info(&fw_info, &query_fw, adev);
	if (ret)
		return ret;
	seq_printf(m, "MC feature version: %u, firmware version: 0x%08x\n",
		   fw_info.feature, fw_info.ver);

	/* ME */
	query_fw.fw_type = LOONGGPU_INFO_FW_GFX_ME;
	ret = loonggpu_firmware_info(&fw_info, &query_fw, adev);
	if (ret)
		return ret;
	seq_printf(m, "ME feature version: %u, firmware version: 0x%08x\n",
		   fw_info.feature, fw_info.ver);

	/* PFP */
	query_fw.fw_type = LOONGGPU_INFO_FW_GFX_PFP;
	ret = loonggpu_firmware_info(&fw_info, &query_fw, adev);
	if (ret)
		return ret;
	seq_printf(m, "PFP feature version: %u, firmware version: 0x%08x\n",
		   fw_info.feature, fw_info.ver);

	/* CE */
	query_fw.fw_type = LOONGGPU_INFO_FW_GFX_CE;
	ret = loonggpu_firmware_info(&fw_info, &query_fw, adev);
	if (ret)
		return ret;
	seq_printf(m, "CE feature version: %u, firmware version: 0x%08x\n",
		   fw_info.feature, fw_info.ver);

	/* RLC */
	query_fw.fw_type = LOONGGPU_INFO_FW_GFX_RLC;
	ret = loonggpu_firmware_info(&fw_info, &query_fw, adev);
	if (ret)
		return ret;
	seq_printf(m, "RLC feature version: %u, firmware version: 0x%08x\n",
		   fw_info.feature, fw_info.ver);

	/* RLC SAVE RESTORE LIST CNTL */
	query_fw.fw_type = LOONGGPU_INFO_FW_GFX_RLC_RESTORE_LIST_CNTL;
	ret = loonggpu_firmware_info(&fw_info, &query_fw, adev);
	if (ret)
		return ret;
	seq_printf(m, "RLC SRLC feature version: %u, firmware version: 0x%08x\n",
		   fw_info.feature, fw_info.ver);

	/* RLC SAVE RESTORE LIST GPM MEM */
	query_fw.fw_type = LOONGGPU_INFO_FW_GFX_RLC_RESTORE_LIST_GPM_MEM;
	ret = loonggpu_firmware_info(&fw_info, &query_fw, adev);
	if (ret)
		return ret;
	seq_printf(m, "RLC SRLG feature version: %u, firmware version: 0x%08x\n",
		   fw_info.feature, fw_info.ver);

	/* RLC SAVE RESTORE LIST SRM MEM */
	query_fw.fw_type = LOONGGPU_INFO_FW_GFX_RLC_RESTORE_LIST_SRM_MEM;
	ret = loonggpu_firmware_info(&fw_info, &query_fw, adev);
	if (ret)
		return ret;
	seq_printf(m, "RLC SRLS feature version: %u, firmware version: 0x%08x\n",
		   fw_info.feature, fw_info.ver);

	/* MEC */
	query_fw.fw_type = LOONGGPU_INFO_FW_GFX_MEC;
	query_fw.index = 0;
	ret = loonggpu_firmware_info(&fw_info, &query_fw, adev);
	if (ret)
		return ret;
	seq_printf(m, "MEC feature version: %u, firmware version: 0x%08x\n",
		   fw_info.feature, fw_info.ver);

	/* PSP SOS */
	query_fw.fw_type = LOONGGPU_INFO_FW_SOS;
	ret = loonggpu_firmware_info(&fw_info, &query_fw, adev);
	if (ret)
		return ret;
	seq_printf(m, "SOS feature version: %u, firmware version: 0x%08x\n",
		   fw_info.feature, fw_info.ver);


	/* PSP ASD */
	query_fw.fw_type = LOONGGPU_INFO_FW_ASD;
	ret = loonggpu_firmware_info(&fw_info, &query_fw, adev);
	if (ret)
		return ret;
	seq_printf(m, "ASD feature version: %u, firmware version: 0x%08x\n",
		   fw_info.feature, fw_info.ver);

	/* SMC */
	query_fw.fw_type = LOONGGPU_INFO_FW_SMC;
	ret = loonggpu_firmware_info(&fw_info, &query_fw, adev);
	if (ret)
		return ret;
	seq_printf(m, "SMC feature version: %u, firmware version: 0x%08x\n",
		   fw_info.feature, fw_info.ver);

	/* XDMA */
	query_fw.fw_type = LOONGGPU_INFO_FW_XDMA;
	for (i = 0; i < adev->xdma.num_instances; i++) {
		query_fw.index = i;
		ret = loonggpu_firmware_info(&fw_info, &query_fw, adev);
		if (ret)
			return ret;
		seq_printf(m, "XDMA%d feature version: %u, firmware version: 0x%08x\n",
			   i, fw_info.feature, fw_info.ver);
	}

	/* VCN */
	query_fw.fw_type = LOONGGPU_INFO_FW_VCN;
	ret = loonggpu_firmware_info(&fw_info, &query_fw, adev);
	if (ret)
		return ret;
	seq_printf(m, "VCN feature version: %u, firmware version: 0x%08x\n",
		   fw_info.feature, fw_info.ver);

	return 0;
}

static const struct drm_info_list loonggpu_firmware_info_list[] = {
	{"loonggpu_firmware_info", loonggpu_debugfs_firmware_info, 0, NULL},
};
#endif

int loonggpu_debugfs_firmware_init(struct loonggpu_device *adev)
{
#if defined(CONFIG_DEBUG_FS)
	return loonggpu_debugfs_add_files(adev, loonggpu_firmware_info_list,
					ARRAY_SIZE(loonggpu_firmware_info_list));
#else
	return 0;
#endif
}
