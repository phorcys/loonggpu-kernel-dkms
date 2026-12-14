/* SPDX-License-Identifier: MIT */
/*
 * Kernel GART (VMID 0).
 *
 * VMID 0 is the kernel address space used by driver commands. Its flat
 * 256 MiB aperture maps TT buffers using their actual DMA addresses. The
 * table starts empty; it is not an identity map of physical memory.
 * GPUVM owns the shared table and update generations, independently of rings.
 */
#ifndef _LOONGGPU_GART_H_
#define _LOONGGPU_GART_H_

#include <linux/atomic.h>
#include <linux/mutex.h>
#include <linux/rcupdate.h>
#include <linux/types.h>

struct dma_fence;

struct loonggpu_device;

/* The walker sees 512 MiB. Keep the upper half invalid and unavailable
 * to both TTM and legacy VM clients.
 */
#define LOONGGPU_GART_INDEX_BITS 15
#define LOONGGPU_GART_HW_PTES (1ULL << LOONGGPU_GART_INDEX_BITS)
#define LOONGGPU_GART_WINDOW	(256ULL * 1024 * 1024)

#define LOONGGPU_GTT_START	(16ULL * 1024 * 1024)

struct loonggpu_gart {
	struct loonggpu_bo *bo;
	/* Published only after full initialization; fini drains PTE accessors. */
	struct loonggpu_bo __rcu *active_bo;
	void *table;
	u64 storage_bytes;
	u64 usable_ptes;
	u64 table_addr;
	/* The safe page is programmed separately into the MMU safe address. */
	struct loonggpu_bo *dummy;
	bool ready;
	u64 dummy_addr;
	/* PTE writers publish after stores; GPUVM serialises update completion. */
	atomic64_t table_gen;
	struct mutex update_lock;
	u64 flushed_gen;
	u32 programmed_gen;
	struct dma_fence *update_fence;
	/* Snapshot paired with update_fence, published before kick. */
	u64 update_table_gen;
	u32 update_reset_gen;
	bool update_pending;

};

int loonggpu_gart_init(struct loonggpu_device *adev);
int loonggpu_gart_bind(struct loonggpu_device *adev, u64 offset,
		       unsigned int pages, dma_addr_t *dma_addr);
u64 loonggpu_gart_read_pte(struct loonggpu_device *adev, u64 offset);
bool loonggpu_gart_mapped(struct loonggpu_device *adev, u64 offset,
			  unsigned int pages);
void loonggpu_gart_unbind(struct loonggpu_device *adev, u64 offset,
			  unsigned int pages);
void loonggpu_gart_fini(struct loonggpu_device *adev);

#endif /* _LOONGGPU_GART_H_ */
