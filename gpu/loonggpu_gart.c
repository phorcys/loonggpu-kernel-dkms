// SPDX-License-Identifier: MIT
#include <linux/dma-fence.h>

#include "loonggpu_drv.h"
#include "loonggpu_gart.h"
#include "loonggpu_pte.h"

/*
 * TTM takes the buffer's reservation as the lock protecting pin_count and
 * asserts it is held, so a pin or unpin outside a reservation is a contract
 * violation.  The GART owns these buffers exclusively; it only has to take
 * the lock around the calls.
 */
static int loonggpu_gart_pin(struct loonggpu_bo *bo)
{
	int ret = ttm_bo_reserve(&bo->tbo, true, false, NULL);

	if (ret)
		return ret;

	ttm_bo_pin(&bo->tbo);
	ttm_bo_unreserve(&bo->tbo);

	return 0;
}

static_assert(LOONGGPU_GART_HW_PTES * LOONGGPU_PAGE_SIZE == (512ULL << 20));
static_assert(LOONGGPU_GART_HW_PTES * LOONGGPU_PTE_SIZE == (256ULL << 10));
static_assert(LOONGGPU_GART_WINDOW == (1ULL << 14) * LOONGGPU_PAGE_SIZE);
static_assert(LOONGGPU_GART_WINDOW <= LOONGGPU_GART_HW_PTES * LOONGGPU_PAGE_SIZE);

int loonggpu_gart_init(struct loonggpu_device *adev)
{
	struct loonggpu_gart *gart = &adev->gart;
	int ret;

	/*
	 * A lifecycle owner rebuilding existing software state must release the
	 * previous buffers before replacing their pointers. The common unpin
	 * helper uses a non-interruptible reservation: final cleanup cannot
	 * leave private pins behind merely because a signal is pending.
	 */
	if (gart->bo || gart->dummy) {
		loonggpu_gart_fini(adev);
		if (gart->bo || gart->dummy) {
			dev_err(adev->drm.dev,
				"GART restart: previous buffers are still pinned\n");
			return -EBUSY;
		}
	}

	mutex_init(&gart->update_lock);
	atomic64_set(&gart->table_gen, 1);
	gart->flushed_gen = 0;
	gart->programmed_gen = 0;
	gart->storage_bytes = LOONGGPU_GART_HW_PTES * LOONGGPU_PTE_SIZE;
	gart->usable_ptes = LOONGGPU_GART_WINDOW >> LOONGGPU_PAGE_SHIFT;

	gart->bo = loonggpu_bo_create_topdown(adev, gart->storage_bytes,
				      LOONGGPU_PAGE_SIZE,
				      LOONGGPU_GEM_DOMAIN_VRAM);
	if (IS_ERR(gart->bo)) {
		ret = PTR_ERR(gart->bo);
		gart->bo = NULL;
		return ret;
	}

	if (WARN_ON_ONCE(gart->bo->size < gart->storage_bytes)) {
		ret = -EINVAL;
		goto err_bo;
	}

	ret = loonggpu_bo_kmap_noresv(gart->bo);
	if (ret)
		goto err_bo;

	/* The MMU walks this table from now on: it must not move. */
	ret = loonggpu_gart_pin(gart->bo);
	if (ret)
		goto err_map_unpinned;

	gart->table = gart->bo->kptr;
	/*
	 * An offset of zero is a valid table address (it is where the first
	 * VRAM allocation lands), so success is "the BO exists", not
	 * "the offset is non-zero".
	 */
	gart->table_addr = loonggpu_bo_gpu_offset(gart->bo);
	pr_info("gart init: vram offset 0x%llx table_addr 0x%llx topdown flag %u\n",
		(unsigned long long)(gart->bo->tbo.resource ?
			gart->bo->tbo.resource->start << PAGE_SHIFT : 0),
		(unsigned long long)gart->table_addr,
		gart->bo->placements[0].flags);

	/*
	 * A fault that the MMU cannot
	 * resolve reads it instead of an arbitrary address, so it must be real
	 * mapped memory before the MMU is enabled.
	 */
	gart->dummy = loonggpu_bo_create(adev, LOONGGPU_PAGE_SIZE,
					 LOONGGPU_PAGE_SIZE,
					 LOONGGPU_GEM_DOMAIN_VRAM);
	if (IS_ERR(gart->dummy)) {
		ret = PTR_ERR(gart->dummy);
		gart->dummy = NULL;
		goto err_map;
	}

	ret = loonggpu_bo_kmap_noresv(gart->dummy);
	if (ret)
		goto err_dummy_unpinned;

	ret = loonggpu_gart_pin(gart->dummy);
	if (ret)
		goto err_dummy_unpinned;
	loonggpu_bo_zero_pt(gart->dummy, LOONGGPU_PAGE_SIZE);
	/* The safe-address register holds an address the MMU can resolve
	 * without going through the page tables. */
	gart->dummy_addr = loonggpu_bo_gpu_offset(gart->dummy);

	/*
	 * Start with an empty table: only the buffers the driver actually binds
	 * get a translation.  The prototype never identity-maps the GART (its
	 * entries appear only through loonggpu_gart_map()), and an identity
	 * table is actively dangerous: it points GPU addresses 0..gart_size at
	 * physical memory 0..gart_size, so a stray access from the pipe writes
	 * over kernel data instead of faulting.  Observed on hardware as
	 * corrupted workqueue function pointers after a failed submission.
	 * The safe page the MMU falls back to is the USAFE register, which
	 * loonggpu_mmu_enable() already programs with gart->dummy_addr.
	 */
	loonggpu_bo_zero_pt(gart->bo, gart->storage_bytes);

	wmb();
	/* Publish all table metadata and the initialized safe page together. */
	gart->ready = true;
	rcu_assign_pointer(gart->active_bo, gart->bo);
	/* First GPUVM preparation also covers kernel BOs bound after MMU init. */

	return 0;

err_dummy_unpinned:
	/* The pin never happened, so only the mapping and the BO go away. */
	loonggpu_bo_kunmap(gart->dummy);
	loonggpu_bo_free(gart->dummy);
	gart->dummy = NULL;
	goto err_map;

err_map_unpinned:
	/* Same here: unpinning a buffer that was never pinned underflows. */
	loonggpu_bo_kunmap(gart->bo);
	gart->table = NULL;
	loonggpu_bo_free(gart->bo);
	gart->bo = NULL;
	return ret;

err_map:
	loonggpu_bo_kunmap(gart->bo);
	gart->table = NULL;
	if (loonggpu_bo_unpin(gart->bo) == 0) {
		loonggpu_bo_free(gart->bo);
		gart->bo = NULL;
	}
	return ret;

err_bo:
	loonggpu_bo_free(gart->bo);
	gart->bo = NULL;
	return ret;
}

void loonggpu_gart_fini(struct loonggpu_device *adev)
{
	struct loonggpu_gart *gart = &adev->gart;

	/*
	 * TTM deletion can arrive outside the ioctl/unplug gate. Stop new PTE
	 * accessors and wait for captured pointers before unmapping the BO.
	 * No BO reservation or GPUVM update lock is held across this barrier.
	 */
	rcu_assign_pointer(gart->active_bo, NULL);
	gart->ready = false;
	synchronize_rcu();
	dma_fence_put(gart->update_fence);
	gart->update_fence = NULL;

	if (gart->bo) {
		loonggpu_bo_kunmap(gart->bo);
		gart->table = NULL;
		if (loonggpu_bo_unpin(gart->bo) == 0) {
			loonggpu_bo_free(gart->bo);
			gart->bo = NULL;
		}
	}
	if (gart->dummy) {
		loonggpu_bo_kunmap(gart->dummy);
		if (loonggpu_bo_unpin(gart->dummy) == 0) {
			loonggpu_bo_free(gart->dummy);
			gart->dummy = NULL;
		}
	}
	gart->dummy_addr = 0;
	gart->table_addr = 0;
	gart->storage_bytes = 0;
	gart->usable_ptes = 0;
}

/*
 * PTE programming for VMID 0 GART mappings.
 *
 * TTM placement alone does not install translations. Enter each buffer's
 * actual DMA addresses into the shared GPUVM-owned table before GPU use.
 * The active alias protects CPU backing access only; the caller still owns
 * mapping serialization and the separate GPU maintenance/retirement protocol.
 */
int loonggpu_gart_bind(struct loonggpu_device *adev, u64 offset,
		       unsigned int pages, dma_addr_t *dma_addr)
{
	struct loonggpu_gart *gart = &adev->gart;
	struct loonggpu_bo *bo;
	u64 t = offset >> LOONGGPU_PAGE_SHIFT;
	unsigned int i;
	int ret = -EINVAL;

	rcu_read_lock();
	bo = rcu_dereference(gart->active_bo);
	if (!bo || !pages || !dma_addr || (offset & (LOONGGPU_PAGE_SIZE - 1)) ||
	    t + pages > gart->usable_ptes)
		goto out;

	/* Validate the complete pinned DMA array before changing any PTE. */
	for (i = 0; i < pages; i++)
		if (!loonggpu_tt_dma_valid(dma_addr[i]))
			goto out;

	for (i = 0; i < pages; i++) {
		u64 addr = dma_addr[i];

		loonggpu_bo_write64(bo, t + i,
			loonggpu_pte_encode(addr, LOONGGPU_PTE_VALID |
					  LOONGGPU_PTE_WRITEABLE));
	}
	loonggpu_bo_flush_writes(bo, t + pages - 1);
	wmb();
	atomic64_inc(&gart->table_gen);
	ret = 0;
out:
	rcu_read_unlock();
	return ret;
}

/* A non-sleeping table read, including the legacy VMID0 client-view path. */
u64 loonggpu_gart_read_pte(struct loonggpu_device *adev, u64 offset)
{
	struct loonggpu_gart *gart = &adev->gart;
	struct loonggpu_bo *bo;
	u64 index = offset >> LOONGGPU_PAGE_SHIFT;
	u64 value = 0;

	rcu_read_lock();
	bo = rcu_dereference(gart->active_bo);
	if (bo && index < gart->usable_ptes)
		value = loonggpu_bo_read64(bo, index);
	rcu_read_unlock();
	return value;
}

bool loonggpu_gart_mapped(struct loonggpu_device *adev, u64 offset,
			  unsigned int pages)
{
	struct loonggpu_gart *gart = &adev->gart;
	struct loonggpu_bo *bo;
	u64 t = offset >> LOONGGPU_PAGE_SHIFT;
	unsigned int i;
	bool mapped = false;

	rcu_read_lock();
	bo = rcu_dereference(gart->active_bo);
	if (!bo || offset & (LOONGGPU_PAGE_SIZE - 1) ||
	    t + pages > gart->usable_ptes)
		goto out;
	for (i = 0; i < pages; i++)
		if (!(loonggpu_bo_read64(bo, t + i) & LOONGGPU_PTE_VALID))
			goto out;
	mapped = true;
out:
	rcu_read_unlock();
	return mapped;
}

void loonggpu_gart_unbind(struct loonggpu_device *adev, u64 offset,
			  unsigned int pages)
{
	struct loonggpu_gart *gart = &adev->gart;
	struct loonggpu_bo *bo;
	u64 t = offset >> LOONGGPU_PAGE_SHIFT;
	unsigned int i;

	rcu_read_lock();
	bo = rcu_dereference(gart->active_bo);
	if (!bo || offset & (LOONGGPU_PAGE_SIZE - 1) ||
	    t + pages > gart->usable_ptes)
		goto out;

	/* Replace the entries with the safe page, as the prototype does. */
	for (i = 0; i < pages; i++)
		loonggpu_bo_write64(bo, t + i,
			loonggpu_pte_encode(gart->dummy_addr,
				LOONGGPU_PTE_VALID | LOONGGPU_PTE_WRITEABLE));
	if (pages)
		loonggpu_bo_flush_writes(bo, t + pages - 1);
	wmb();
	atomic64_inc(&gart->table_gen);
out:
	rcu_read_unlock();
}
