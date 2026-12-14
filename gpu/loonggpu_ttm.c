// SPDX-License-Identifier: MIT
/*
 * LoongGPU TTM backend.
 *
 * LG200 is a UMA part: two pooled regions share DDR4.
 *   VRAM  - the firmware carveout (DEVICE_LOCAL), a TTM range manager
 *   GTT   - DMA-mapped system pages (TTM_PL_TT)
 * Only BOs needing a persistent VMID 0 address reserve GART aperture space.
 */
#include <linux/delay.h>
#include <linux/dma-buf.h>
#include <linux/dma-mapping.h>
#include <linux/preempt.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>

#include <drm/drm_gem.h>
#include <drm/drm_managed.h>
#include <drm/drm_print.h>
#include <drm/drm_prime.h>
#include <drm/ttm/ttm_bo.h>
#include <drm/ttm/ttm_range_manager.h>
#include <drm/ttm/ttm_tt.h>

#include "loonggpu_drv.h"
#include "loonggpu_vm.h"
#include "loonggpu_pte.h"
#include "loonggpu_ttm.h"
#include "loonggpu_dc_vbios.h"

#define tdev_to_adev(bdev) container_of(bdev, struct loonggpu_device, ttm.bdev)

static void loonggpu_bo_set_placement(struct loonggpu_bo *bo, u32 domains,
				     u32 extra_flags)
{
	unsigned int c = 0;
	u32 pflags = extra_flags;
	unsigned int i;

	if (bo->tbo.base.size <= PAGE_SIZE)
		pflags |= TTM_PL_FLAG_TOPDOWN;

	bo->placement.placement = bo->placements;

	if (domains & LOONGGPU_GEM_DOMAIN_VRAM) {
		bo->placements[c].mem_type = TTM_PL_VRAM;
		bo->placements[c++].flags = pflags;
	}
	if (domains & (LOONGGPU_GEM_DOMAIN_GTT | LOONGGPU_GEM_DOMAIN_GART)) {
		bo->placements[c].mem_type = domains & LOONGGPU_GEM_DOMAIN_GART ?
			LOONGGPU_PL_GART : TTM_PL_TT;
		bo->placements[c++].flags = pflags;
	}
	if (!c) {
		bo->placements[c].mem_type = TTM_PL_SYSTEM;
		bo->placements[c++].flags = 0;
	}

	bo->placement.num_placement = c;
	for (i = 0; i < c; i++) {
		struct ttm_place *place = &bo->placements[i];
		bool needs_gart = place->mem_type == LOONGGPU_PL_GART;

		place->fpfn = needs_gart ? LOONGGPU_GTT_START >> PAGE_SHIFT : 0;
		place->lpfn = needs_gart ? bo->adev->gart_bo_end >> PAGE_SHIFT : 0;
	}
}

static void loonggpu_bo_destroy(struct ttm_buffer_object *tbo);

/*
 * Create a BO backed by an external sg table (dma-buf import).  TTM marks such
 * objects external, so populate() takes the dma addresses straight from the sg
 * table and never tries to swap or migrate the pages.
 */
struct loonggpu_bo *loonggpu_bo_create_sg(struct loonggpu_device *adev,
					  struct dma_buf_attachment *attach,
					  struct sg_table *sgt)
{
	struct dma_resv *resv = attach->dmabuf->resv;
	struct ttm_buffer_object *tbo;
	struct loonggpu_bo *bo;
	u64 size = ALIGN(attach->dmabuf->size, PAGE_SIZE);
	int ret;

	/* Imported storage cannot grow to satisfy a GPU-page-sized mapping. */
	if (!size || size < attach->dmabuf->size)
		return ERR_PTR(-EINVAL);

	bo = kzalloc(sizeof(*bo), GFP_KERNEL);
	if (!bo)
		return ERR_PTR(-ENOMEM);

	bo->adev = adev;
	bo->size = size;
	tbo = &bo->tbo;

	ret = drm_gem_object_init(&adev->drm, &tbo->base, size);
	if (ret) {
		kfree(bo);
		return ERR_PTR(ret);
	}
	tbo->base.funcs = &loonggpu_gem_object_funcs;
	tbo->bdev = &adev->ttm.bdev;

	loonggpu_bo_set_placement(bo, LOONGGPU_GEM_DOMAIN_GTT, 0);

	/*
	 * PRIME owns the attachment until this callback succeeds. TTM can
	 * defer even a failed SG object's destruction, so retain the dma-buf
	 * separately to keep its reservation alive after PRIME unwinds.
	 */
	get_dma_buf(attach->dmabuf);
	bo->import_dmabuf = attach->dmabuf;
	dma_resv_lock(resv, NULL);
	ret = ttm_bo_init_validate(&adev->ttm.bdev, tbo, ttm_bo_type_sg,
				   &bo->placement, 1, false, sgt,
				   resv,
				   loonggpu_bo_destroy);
	dma_resv_unlock(resv);
	/* TTM owns destruction on failure too; do not access bo here. */
	if (ret)
		return ERR_PTR(ret);

	return bo;
}

static void loonggpu_ttm_tt_destroy(struct ttm_device *bdev, struct ttm_tt *tt)
{
	ttm_tt_fini(tt);
	kfree(tt);
}

static struct ttm_tt *loonggpu_ttm_tt_create(struct ttm_buffer_object *tbo,
					     u32 page_flags)
{
	struct ttm_tt *tt;
	int ret;

	tt = kzalloc(sizeof(*tt), GFP_KERNEL);
	if (!tt)
		return NULL;

	ret = ttm_sg_tt_init(tt, tbo, page_flags, ttm_cached);
	if (ret) {
		kfree(tt);
		return NULL;
	}

	return tt;
}

static int loonggpu_ttm_tt_populate(struct ttm_device *bdev,
				    struct ttm_tt *ttm,
				    struct ttm_operation_ctx *ctx)
{
	if (ttm->page_flags & TTM_TT_FLAG_EXTERNAL) {
		struct scatterlist *sg;
		unsigned long pages = 0;
		unsigned int i;

		if (!ttm->sg || !ttm->sg->sgl || !ttm->dma_address ||
		    !ttm->num_pages)
			return -EINVAL;

		/* Every CPU-page slot must describe a complete mapped DMA page. */
		for_each_sgtable_dma_sg(ttm->sg, sg, i) {
			unsigned long count = sg_dma_len(sg) >> PAGE_SHIFT;

			if (!count || !IS_ALIGNED(sg_dma_address(sg), PAGE_SIZE) ||
			    !IS_ALIGNED(sg_dma_len(sg), PAGE_SIZE) ||
			    count > ttm->num_pages - pages)
				return -EINVAL;
			pages += count;
		}
		if (pages != ttm->num_pages)
			return -EINVAL;

		return drm_prime_sg_to_dma_addr_array(ttm->sg, ttm->dma_address,
						    ttm->num_pages);
	}

	return ttm_pool_alloc(&bdev->pool, ttm, ctx);
}

static void loonggpu_ttm_tt_unpopulate(struct ttm_device *bdev,
				       struct ttm_tt *ttm)
{
	if (ttm->page_flags & TTM_TT_FLAG_EXTERNAL)
		return;

	ttm_pool_free(&bdev->pool, ttm);
}

static void loonggpu_bo_evict_flags(struct ttm_buffer_object *tbo,
				    struct ttm_placement *placement)
{
	struct loonggpu_bo *bo = to_loonggpu_bo(tbo);

	switch (tbo->resource->mem_type) {
	case TTM_PL_VRAM:
		loonggpu_bo_set_placement(bo, LOONGGPU_GEM_DOMAIN_GTT, 0);
		break;
	case TTM_PL_TT:
	default:
		loonggpu_bo_set_placement(bo, LOONGGPU_GEM_DOMAIN_SYSTEM, 0);
		break;
	}

	*placement = bo->placement;
}

/*
 * Every successful move advances adev->bo_move_seq: a committed mapping no
 * longer pins its BO, so the leaf PTEs may name the old address and the EXEC
 * path rebinds them before the next submission.  The wrapper keeps the many
 * early returns of the move body reporting success unchanged.
 */
static int loonggpu_bo_move_inner(struct ttm_buffer_object *tbo, bool evict,
			    struct ttm_operation_ctx *ctx,
			    struct ttm_resource *new_mem,
			    struct ttm_place *hop)
{
	struct ttm_resource *old_mem = tbo->resource;
	struct loonggpu_device *adev = to_loonggpu(tbo->base.dev);
	int ret;

	if (tbo->pin_count) {
		drm_dbg(tbo->base.dev, "cannot move a pinned BO\n");
		return -EINVAL;
	}

	ret = ttm_bo_wait_ctx(tbo, ctx);
	if (ret)
		return ret;

	if (!old_mem || (old_mem->mem_type == TTM_PL_SYSTEM &&
			 (!tbo->ttm || new_mem->mem_type != TTM_PL_VRAM))) {
		if (new_mem->mem_type == LOONGGPU_PL_GART && tbo->ttm) {
			ret = loonggpu_gart_bind(adev,
					(u64)new_mem->start << PAGE_SHIFT,
					tbo->ttm->num_pages,
					tbo->ttm->dma_address);
			if (ret)
				return ret;
		}
		ttm_bo_move_null(tbo, new_mem);
		return 0;
	}

	if (old_mem->mem_type != TTM_PL_VRAM &&
	    new_mem->mem_type == TTM_PL_SYSTEM) {
		if (old_mem->mem_type == LOONGGPU_PL_GART)
			loonggpu_gart_unbind(adev,
					     (u64)old_mem->start << PAGE_SHIFT,
					     old_mem->size >> PAGE_SHIFT);
		ttm_resource_free(tbo, &tbo->resource);
		ttm_bo_assign_mem(tbo, new_mem);
		return 0;
	}

	/*
	 * CPU copies do not manage GART mappings. Stage moves involving GART
	 * through SYSTEM so the null moves above bind/unbind before aperture
	 * resources can be reused. A failed second hop leaves valid SYSTEM
	 * backing, rather than a freed aperture still naming the old pages.
	 */
	if (old_mem->mem_type == LOONGGPU_PL_GART ||
	    new_mem->mem_type == LOONGGPU_PL_GART) {
		*hop = (struct ttm_place) {
			.mem_type = TTM_PL_SYSTEM,
			.flags = TTM_PL_FLAG_TEMPORARY,
		};
		return -EMULTIHOP;
	}

	return ttm_bo_move_memcpy(tbo, ctx, new_mem);
}

static int loonggpu_bo_move(struct ttm_buffer_object *tbo, bool evict,
			    struct ttm_operation_ctx *ctx,
			    struct ttm_resource *new_mem,
			    struct ttm_place *hop)
{
	struct loonggpu_device *adev = to_loonggpu(tbo->base.dev);
	int ret;

	ret = loonggpu_bo_move_inner(tbo, evict, ctx, new_mem, hop);
	if (!ret) {
		loonggpu_bo_from_obj(&tbo->base)->move_seq =
			atomic64_inc_return(&adev->bo_move_seq);
		/* SYSTEM has no GPU address. All VMs mapping this object
		 * must validate its backing before rebuilding their PTEs. */
		if (new_mem->mem_type == TTM_PL_SYSTEM) {
			mutex_lock(&tbo->base.gpuva.lock);
			drm_gpuvm_bo_gem_evict(&tbo->base, true);
			mutex_unlock(&tbo->base.gpuva.lock);
		}
	}
	return ret;
}

static int loonggpu_bo_io_mem_reserve(struct ttm_device *bdev,
				      struct ttm_resource *mem)
{
	struct loonggpu_device *adev = tdev_to_adev(bdev);

	switch (mem->mem_type) {
	case TTM_PL_SYSTEM:
	case TTM_PL_TT:
	case LOONGGPU_PL_GART:
		return 0;
	case TTM_PL_VRAM:
		mem->bus.offset = (mem->start << PAGE_SHIFT) + adev->ttm.vram_base;
		mem->bus.is_iomem = true;
		mem->bus.caching = ttm_write_combined;
		return 0;
	default:
		return -EINVAL;
	}
}

static void loonggpu_bo_delete_mem_notify(struct ttm_buffer_object *tbo);

static const struct ttm_device_funcs loonggpu_ttm_funcs = {
	.ttm_tt_create = loonggpu_ttm_tt_create,
	.ttm_tt_populate = loonggpu_ttm_tt_populate,
	.ttm_tt_unpopulate = loonggpu_ttm_tt_unpopulate,
	.ttm_tt_destroy = loonggpu_ttm_tt_destroy,
	.eviction_valuable = ttm_bo_eviction_valuable,
	.evict_flags = loonggpu_bo_evict_flags,
	.move = loonggpu_bo_move,
	.io_mem_reserve = loonggpu_bo_io_mem_reserve,
	.delete_mem_notify = loonggpu_bo_delete_mem_notify,
};

/*
 * Historical conservative delay before releasing backing storage.  Managed
 * jobs now retain BO references and publish reservation fences; the old claim
 * that this driver records no job fences is obsolete.  The texture corruption
 * investigation did not establish a measured native-pipeline lag behind CP
 * fences.  Preserve this delay pending an independent retirement contract,
 * without treating it as a DMA drain bound or failed-engine recovery.
 */
/*
 * Default 0: the delay is not a completion proof, so the default path relies
 * on the reservation fences TTM already waited for.  The parameter stays for
 * reproducing the historical 5 ms behaviour, and the native-engine retirement
 * contract (whether a CP fence covers the pipe's last write) is UNRESOLVED.
 */
static uint loonggpu_bo_destroy_wait_ms = 0;
module_param_named(bo_destroy_wait_ms, loonggpu_bo_destroy_wait_ms, uint, 0644);
MODULE_PARM_DESC(bo_destroy_wait_ms,
		 "extra grace before freeing a buffer (0 default); no completion proof, historical 5");

/*
 * TTM calls this before it releases the memory behind a buffer: the tt pages
 * are torn down and the resource freed right after, and only then is ->destroy
 * called.  This is therefore the last point at which a wait can still keep the
 * pages from being handed out again - the earlier version of this grace sat in
 * ->destroy, which runs after ttm_tt_destroy() and ttm_resource_free() have
 * already returned them, so it could not have prevented the reuse it described.
 */
static void loonggpu_bo_delete_mem_notify(struct ttm_buffer_object *tbo)
{
	struct loonggpu_device *adev = to_loonggpu(tbo->base.dev);
	struct ttm_resource *mem = tbo->resource;

	/* TTM has waited for users; revoke the aperture before freeing its pages. */
	if (mem && mem->mem_type == LOONGGPU_PL_GART)
		loonggpu_gart_unbind(adev, (u64)mem->start << PAGE_SHIFT,
				     mem->size >> PAGE_SHIFT);

	/*
	 * Only in process context: a release reached from a fence callback must
	 * not sleep.  Skipping this delay does not itself prove hardware retirement.
	 */
	if (loonggpu_bo_destroy_wait_ms && !in_atomic() && !irqs_disabled())
		msleep(loonggpu_bo_destroy_wait_ms);
}

static void loonggpu_bo_destroy(struct ttm_buffer_object *tbo)
{
	struct loonggpu_bo *bo = to_loonggpu_bo(tbo);

	/* TTM has finished waiting on fences and releasing backing storage. */
	if (tbo->base.import_attach)
		drm_prime_gem_destroy(&tbo->base, tbo->sg);
	if (bo->import_dmabuf)
		dma_buf_put(bo->import_dmabuf);
	drm_gem_object_release(&tbo->base);
	kfree(bo);
}

static struct loonggpu_bo *loonggpu_bo_create_reserved(struct loonggpu_device *adev,
					 u64 size, u64 alignment,
					 u32 domains, u32 extra_flags,
					 bool no_wait_gpu)
{
	struct ttm_operation_ctx ctx = { .no_wait_gpu = no_wait_gpu };
	struct ttm_buffer_object *tbo;
	struct loonggpu_bo *bo;
	int ret;

	bo = kzalloc(sizeof(*bo), GFP_KERNEL);
	if (!bo)
		return ERR_PTR(-ENOMEM);

	bo->adev = adev;
	bo->size = ALIGN(size, LOONGGPU_PAGE_SIZE);
	tbo = &bo->tbo;

	ret = drm_gem_object_init(&adev->drm, &tbo->base, bo->size);
	if (ret) {
		kfree(bo);
		return ERR_PTR(ret);
	}
	tbo->base.funcs = &loonggpu_gem_object_funcs;
	tbo->bdev = &adev->ttm.bdev;

	loonggpu_bo_set_placement(bo, domains, extra_flags);

	/*
	 * This kernel's TTM takes the alignment in *pages*, not bytes: passing
	 * bytes made a 16 KiB request a 16 Ki-page (256 MiB) alignment, and two
	 * ring buffers both landed at offset 0 because a 64 Ki-page alignment
	 * only fits once in a 1 GiB manager.  Convert explicitly.
	 */
	ret = ttm_bo_init_reserved(&adev->ttm.bdev, tbo, ttm_bo_type_device,
				   &bo->placement,
				   max_t(u64, alignment, LOONGGPU_PAGE_SIZE) >>
					PAGE_SHIFT,
				   &ctx, NULL, NULL, loonggpu_bo_destroy);
	/* TTM owns destruction on failure too; do not access bo here. */
	if (ret)
		return ERR_PTR(ret);

	return bo;
}

/*
 * Make a buffer resident in GTT again. A client buffer can be evicted to
 * SYSTEM memory between two binds (TTM is free to move it while nobody holds a
 * reference), and the bind path must validate it back instead of refusing the
 * mapping: refusing left a client unable to rebind after eviction.
 *
 * GPUVM callers also hold locks needed to dispatch existing BOOKKEEP jobs.
 * Propagate no_wait_gpu through validation and eviction so those jobs can
 * run after admission drops its locks. GEM pin callers may sleep.
 */
int loonggpu_bo_validate_gtt(struct loonggpu_bo *bo, bool no_wait_gpu)
{
	struct ttm_operation_ctx ctx = {
		.interruptible = true,
		.no_wait_gpu = no_wait_gpu,
	};

	loonggpu_bo_set_placement(bo, LOONGGPU_GEM_DOMAIN_GTT, 0);

	return ttm_bo_validate(&bo->tbo, &bo->placement, &ctx);
}

int loonggpu_bo_validate_vram(struct loonggpu_bo *bo)
{
	struct ttm_buffer_object *tbo = &bo->tbo;
	struct ttm_operation_ctx ctx = {
		.interruptible = true,
		.no_wait_gpu = false,
	};

	dma_resv_assert_held(tbo->base.resv);
	/* Moving an imported SG object would break its shared backing contract. */
	if (tbo->type == ttm_bo_type_sg)
		return -EINVAL;
	if (tbo->pin_count &&
	    (!tbo->resource || tbo->resource->mem_type != TTM_PL_VRAM))
		return -EBUSY;

	loonggpu_bo_set_placement(bo, LOONGGPU_GEM_DOMAIN_VRAM, 0);
	return ttm_bo_validate(tbo, &bo->placement, &ctx);
}

static struct loonggpu_bo *loonggpu_bo_create_placed(struct loonggpu_device *adev,
						    u64 size, u64 alignment,
						    u32 domains, u32 flags)
{
	struct loonggpu_bo *bo;

	bo = loonggpu_bo_create_reserved(adev, size, alignment, domains, flags, false);
	if (!IS_ERR(bo))
		ttm_bo_unreserve(&bo->tbo);
	return bo;
}

struct loonggpu_bo *loonggpu_bo_create(struct loonggpu_device *adev, u64 size,
			       u64 alignment, u32 domains)
{
	return loonggpu_bo_create_placed(adev, size, alignment, domains, 0);
}

struct loonggpu_bo *loonggpu_bo_create_topdown(struct loonggpu_device *adev,
					   u64 size, u64 alignment,
					   u32 domains)
{
	return loonggpu_bo_create_placed(adev, size, alignment, domains,
				    TTM_PL_FLAG_TOPDOWN);
}

void loonggpu_bo_free(struct loonggpu_bo *bo)
{
	if (!bo)
		return;

	drm_gem_object_put(&bo->tbo.base);
}

static int loonggpu_bo_kmap_locked(struct loonggpu_bo *bo)
{
	int ret;

	dma_resv_assert_held(bo->tbo.base.resv);
	if (bo->kptr)
		return 0;
	ret = ttm_bo_kmap(&bo->tbo, 0, PFN_UP(bo->size), &bo->kmap);
	if (!ret)
		bo->kptr = ttm_kmap_obj_virtual(&bo->kmap, &bo->is_iomem);
	return ret;
}

/* VM_BIND may already own user reservations and the VM writer. TTM creates
 * the private BO reserved. Hold that original reservation through pin and
 * kmap, and skip waits on other BOs' GPU work during initial placement. */
struct loonggpu_bo *loonggpu_bo_create_pt(struct loonggpu_device *adev)
{
	struct loonggpu_bo *bo;
	int ret;

	bo = loonggpu_bo_create_reserved(adev, LOONGGPU_PAGE_SIZE, LOONGGPU_PAGE_SIZE,
					 LOONGGPU_GEM_DOMAIN_VRAM, 0, true);
	if (IS_ERR(bo))
		return bo;

	ret = loonggpu_bo_kmap_locked(bo);
	if (!ret)
		ttm_bo_pin(&bo->tbo);
	ttm_bo_unreserve(&bo->tbo);
	if (ret) {
		loonggpu_bo_free(bo);
		return ERR_PTR(ret);
	}
	return bo;
}

static int loonggpu_bo_map_private(struct loonggpu_bo *bo, bool wait_kernel)
{
	struct ttm_buffer_object *tbo = &bo->tbo;
	int ret;

	ret = ttm_bo_reserve(tbo, false, false, NULL);
	if (ret)
		return ret;
	if (wait_kernel) {
		long waited = dma_resv_wait_timeout(tbo->base.resv, DMA_RESV_USAGE_KERNEL,
						    false, MAX_SCHEDULE_TIMEOUT);

		if (waited <= 0) {
			ret = waited < 0 ? waited : -ETIMEDOUT;
			goto out;
		}
	}
	ret = loonggpu_bo_kmap_locked(bo);
out:
	ttm_bo_unreserve(tbo);
	return ret;
}

int loonggpu_bo_kmap(struct loonggpu_bo *bo)
{
	return loonggpu_bo_map_private(bo, true);
}

int loonggpu_bo_kmap_noresv(struct loonggpu_bo *bo)
{
	return loonggpu_bo_map_private(bo, false);
}

/*
 * Page tables and the GART live in VRAM, which this platform maps through an
 * ioremap'd aperture: a plain store can sit in the CPU cache and the GPU never
 * sees the entry.  The prototype writes those entries with writeq() for the
 * same reason; keep the mapping kind explicit instead of casting it away.
 */
/*
 * Page tables and the GART live in the VRAM carveout, which the prototype
 * accesses through its kmap pointer with a plain 64-bit store and a barrier
 * (writeq on the raw pointer), regardless of the mapping kind: the carveout is
 * system memory on this platform.  Branching on is_iomem here made the entries
 * read back as zero and the probe stall, so keep the raw-pointer form.
 */
/*
 * CPU/device coherency for pool-backed GTT buffers.  The TT pages were bound
 * by physical address; without a DMA sync the command processor can read stale
 * zeros from the ring (it then advances CB_RPTR over NOPs and executes
 * nothing), and the CPU can miss the writeback word.
 */
void loonggpu_bo_dma_sync(struct loonggpu_bo *bo, enum dma_data_direction dir)
{
	struct ttm_buffer_object *tbo = &bo->tbo;
	struct device *dev = bo->adev->drm.dev;
	unsigned int i;

	if (!tbo->ttm)
		return;

	/*
	 * PRIME maps the attachment as DMA_BIDIRECTIONAL. Sync that original SG
	 * mapping, including its original entry count, rather than treating the
	 * per-page GPU address array as independent dma_map_page() mappings.
	 * The caller's direction selects the ownership handoff, not the mapping
	 * direction. Exporter CPU access and external exclusion remain the
	 * caller's responsibility; this only maintains this device's mapping.
	 */
	if (tbo->ttm->page_flags & TTM_TT_FLAG_EXTERNAL) {
		if (dir == DMA_FROM_DEVICE)
			dma_sync_sgtable_for_cpu(dev, tbo->ttm->sg,
						 DMA_BIDIRECTIONAL);
		else
			dma_sync_sgtable_for_device(dev, tbo->ttm->sg,
						    DMA_BIDIRECTIONAL);
		return;
	}

	if (!tbo->ttm->pages && !tbo->ttm->dma_address)
		return;

	/*
	 * dma_sync_* takes the DMA (bus) address, not the physical frame: on a
	 * platform whose PCIe root complex translates (this one does), the two
	 * differ and syncing by physical address orders the wrong range.  TTM
	 * publishes the addresses it mapped in dma_address; without them there is
	 * no bus address to sync, and guessing one is worse than not syncing.
	 */
	if (!tbo->ttm->dma_address) {
		static bool warned;

		if (!warned) {
			warned = true;
			dev_dbg(dev, "bo dma sync: no bus addresses, skipping cache maintenance");
		}
		return;
	}

	for (i = 0; i < tbo->ttm->num_pages; i++) {
		/*
		 * The direction picks the call: before the device reads what the CPU
		 * wrote, the CPU's lines have to be cleaned (for_device); before the
		 * CPU reads what the device wrote they have to be invalidated
		 * (for_cpu).  Calling for_device in both directions leaves the CPU
		 * looking at its own stale line - the kernel-side counterpart of the
		 * readback problem the write-combined user mapping exists to avoid.
		 */
		if (dir == DMA_FROM_DEVICE)
			dma_sync_single_for_cpu(dev, tbo->ttm->dma_address[i],
						PAGE_SIZE, dir);
		else
			dma_sync_single_for_device(dev, tbo->ttm->dma_address[i],
						   PAGE_SIZE, dir);
	}
}

void loonggpu_bo_zero_pt(struct loonggpu_bo *bo, size_t bytes)
{
	if (bo->is_iomem)
		memset_io(bo->kptr, 0, bytes);
	else
		memset(bo->kptr, 0, bytes);
	loonggpu_bo_flush_writes(bo, bytes / sizeof(u64) - 1);
}

u64 loonggpu_bo_read64(struct loonggpu_bo *bo, unsigned int index)
{
	if (bo->is_iomem)
		return readq(bo->kptr + index * sizeof(u64));
	return READ_ONCE(((u64 *)bo->kptr)[index]);
}

void loonggpu_bo_write64(struct loonggpu_bo *bo, unsigned int index, u64 value)
{
	if (bo->is_iomem)
		writeq(value, bo->kptr + index * sizeof(u64));
	else
		WRITE_ONCE(((u64 *)bo->kptr)[index], value);
	wmb();
}

/*
 * Force a posted write through the bus.
 *
 * A store into device memory (VRAM, page tables) is a posted write: wmb() only
 * orders it against later stores, it does not wait for the write to land.  The
 * command that makes the device read that memory is issued from a different
 * BAR (the ring's), and posted writes to different BARs are not ordered
 * against each other, so the device can start walking a page table whose entry
 * is still in flight.  A read of the written location cannot complete before
 * the write it follows, which is what makes the entry visible before the kick.
 */
void loonggpu_bo_flush_writes(struct loonggpu_bo *bo, unsigned int index)
{
	(void)loonggpu_bo_read64(bo, index);
	mb();
}

/*
 * Bind a buffer that TTM has already placed in the GTT to the GART.  The move
 * callback is not a reliable place for the initial placement: this kernel's
 * TTM can put a BO into TT without calling ttm_device_funcs.move, so the table
 * entry stayed zero and the pipe fetched NOPs from the USAFE safe page instead
 * of the ring (hardware: CB_RPTR advanced, nothing executed).
 */
int loonggpu_bo_pin(struct loonggpu_bo *bo)
{
	int ret;

	ret = ttm_bo_reserve(&bo->tbo, true, false, NULL);
	if (ret)
		return ret;
	ttm_bo_pin(&bo->tbo);
	ttm_bo_unreserve(&bo->tbo);

	return 0;
}

/*
 * Drop one pin this driver took.  TTM asserts in ttm_bo_release() that a BO
 * released with pin_count != 0 was a leak, and a kernel BO (IH ring, ring,
 * writeback) that is freed at teardown without unpinning is exactly that.
 * The count is read under the reservation because that is the lock TTM uses
 * for it; a BO that is not pinned is a no-op here, so the same helper is safe
 * for callers whose pin is conditional (loonggpu.pin_ring).
 */
int loonggpu_bo_unpin(struct loonggpu_bo *bo)
{
	int ret;

	if (!bo)
		return 0;

	/* Cleanup callers cannot retry after dropping their final GEM reference. */
	ret = ttm_bo_reserve(&bo->tbo, false, false, NULL);
	if (ret) {
		WARN_ON_ONCE(1);
		return ret;
	}
	if (bo->tbo.pin_count)
		ttm_bo_unpin(&bo->tbo);
	ttm_bo_unreserve(&bo->tbo);

	return 0;
}

int loonggpu_bo_bind_gart(struct loonggpu_bo *bo)
{
	struct loonggpu_device *adev = bo->adev;
	struct ttm_buffer_object *tbo = &bo->tbo;
	struct ttm_tt *tt;
	int ret;

	if (!rcu_access_pointer(adev->gart.active_bo))
		return -ENODEV;

	ret = ttm_bo_reserve(tbo, false, false, NULL);
	if (ret)
		return ret;

	tt = tbo->ttm;
	if (!tbo->resource || tbo->resource->mem_type != LOONGGPU_PL_GART ||
	    !tt || !ttm_tt_is_populated(tt) || !tt->dma_address ||
	    !tt->num_pages || tt->num_pages != PFN_UP(tbo->base.size)) {
		ret = -EINVAL;
		goto out;
	}

	/*
	 * The pool or PRIME attachment owns the DMA mapping. Physical pages
	 * are not device addresses, and an attachment's SG must not be mapped
	 * again. Populate supplies the same DMA array for both storage owners.
	 */
	ret = loonggpu_gart_bind(adev, loonggpu_bo_gpu_offset(bo),
				 tt->num_pages, tt->dma_address);
out:
	ttm_bo_unreserve(tbo);
	return ret;
}

void loonggpu_bo_kunmap(struct loonggpu_bo *bo)
{
	if (!bo->kptr)
		return;

	bo->kptr = NULL;
	ttm_bo_kunmap(&bo->kmap);
}

u64 loonggpu_bo_gpu_offset(struct loonggpu_bo *bo)
{
	struct loonggpu_device *adev = bo->adev;
	struct ttm_resource *res = bo->tbo.resource;
	u64 base;

	if (!res || (res->mem_type != TTM_PL_VRAM &&
		     res->mem_type != LOONGGPU_PL_GART))
		return 0;

	/*
	 * A resource offset is relative to its memory domain. TT without a
	 * persistent aperture allocation is addressed through its DMA pages.
	 */
	base = res->mem_type == TTM_PL_VRAM ? adev->vram_start : adev->gart_start;

	return base + (res->start << PAGE_SHIFT);
}

static void loonggpu_ttm_fini_action(struct drm_device *drm, void *data)
{
	loonggpu_ttm_fini(data);
}

int loonggpu_ttm_init(struct loonggpu_device *adev)
{
	struct ttm_device *bdev = &adev->ttm.bdev;
	int ret;

	/* Firmware only populates the display topology at boot. Keep its
	 * VRAM window intact across driver unbind and reprobe. */
	if (adev->vram_size <= LOONGGPU_VBIOS_OFFSET)
		return -ENOSPC;

	/*
	 * Use normal system pages for TT backing. The DMA API maps them
	 * through the device's 40-bit DMA mask.
	 */
	ret = ttm_device_init(bdev, &loonggpu_ttm_funcs, adev->drm.dev,
			      adev->drm.anon_inode->i_mapping,
			      adev->drm.vma_offset_manager,
			      0);
	if (ret)
		return ret;

	adev->ttm.vram_base = adev->vram_base;
	adev->ttm.vram_size = adev->vram_size - LOONGGPU_VBIOS_OFFSET;

	ret = ttm_range_man_init(bdev, TTM_PL_VRAM, false,
				 adev->ttm.vram_size >> PAGE_SHIFT);
	if (ret)
		goto err_device;

	/*
	 * The TT range accounts for backing pages. GPUVM assigns GPU
	 * addresses independently when clients bind them.
	 */
	ret = ttm_range_man_init(bdev, TTM_PL_TT, true, adev->gtt_size >> PAGE_SHIFT);
	if (ret)
		goto err_vram;

	ret = ttm_range_man_init(bdev, LOONGGPU_PL_GART, true,
				 adev->gart_bo_end >> PAGE_SHIFT);
	if (ret)
		goto err_gtt;

	ret = drmm_add_action_or_reset(&adev->drm, loonggpu_ttm_fini_action,
				       adev);
	if (ret)
		return ret;

	/*
	 * Keep the firmware's framebuffer out of the allocator without moving the
	 * window.
	 *
	 * That range sits at the bottom of VRAM, so the range manager's first
	 * allocation lands on it: pinning a buffer of exactly that size once, here,
	 * makes every later allocation start above it.  Shifting the window instead
	 * was tried on hardware and broke every 3D draw (copy engine and display
	 * kept working), so the base stays exactly where the firmware put it.
	 */
	if (adev->boot_fb_reserve) {
		struct loonggpu_bo *guard;

		guard = loonggpu_bo_create(adev, adev->boot_fb_reserve, 0,
					   LOONGGPU_GEM_DOMAIN_VRAM);
		if (IS_ERR(guard)) {
			dev_warn(adev->drm.dev,
				 "cannot reserve the boot framebuffer (%ld), allocations may overlap it\n",
				 PTR_ERR(guard));
		} else if (loonggpu_bo_pin(guard)) {
			loonggpu_bo_free(guard);
		} else {
			adev->boot_fb_guard = guard;
			dev_info(adev->drm.dev,
				 "boot framebuffer pinned at 0x%llx (%llu KiB)\n",
				 (unsigned long long)loonggpu_bo_gpu_offset(guard),
				 adev->boot_fb_reserve >> 10);
		}
	}

	return 0;

err_gtt:
	ttm_range_man_fini(bdev, TTM_PL_TT);
err_vram:
	ttm_range_man_fini(bdev, TTM_PL_VRAM);
err_device:
	/* No managed cleanup owns the device until all managers exist. */
	ttm_device_fini(bdev);
	return ret;
}

static void loonggpu_ttm_release_boot_fb(struct loonggpu_device *adev)
{
	struct loonggpu_bo *guard = adev->boot_fb_guard;

	if (!guard)
		return;

	/*
	 * This private BO owns one pin and has no external users. Final TTM
	 * cleanup holds no reservation: a non-interruptible lock without a ww
	 * context cannot fail, so the pin is always dropped before the BO ref.
	 * A pinned resource is absent from the manager's eviction LRU.
	 */
	dma_resv_lock(guard->tbo.base.resv, NULL);
	ttm_bo_unpin(&guard->tbo);
	dma_resv_unlock(guard->tbo.base.resv);
	adev->boot_fb_guard = NULL;
	loonggpu_bo_free(guard);
}

void loonggpu_ttm_fini(struct loonggpu_device *adev)
{
	struct ttm_device *bdev = &adev->ttm.bdev;

	loonggpu_ttm_release_boot_fb(adev);
	ttm_range_man_fini(bdev, LOONGGPU_PL_GART);
	ttm_range_man_fini(bdev, TTM_PL_TT);
	ttm_range_man_fini(bdev, TTM_PL_VRAM);
	ttm_device_fini(bdev);
}
