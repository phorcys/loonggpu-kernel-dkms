/* SPDX-License-Identifier: MIT */
/*
 * LoongGPU ring fences.
 *
 * A fence is a seqno written by the firmware into a writeback word in a BO
 * (WB32 packet).  The driver keeps one WB word per ring: the value is a
 * monotonic sequence, so every fence with seqno <= the word is complete.
 *
 * Completion is observed by reading the WB word from the IH or a bounded
 * synchronous/per-job fallback.
 */
#ifndef _LOONGGPU_FENCE_H_
#define _LOONGGPU_FENCE_H_

#include <linux/dma-fence.h>
#include <linux/spinlock.h>

struct loonggpu_device;
struct loonggpu_ring;

#ifdef __KERNEL__
enum loonggpu_fence_error_source {
	LOONGGPU_FENCE_ERROR_NONE = 0,
	LOONGGPU_FENCE_ERROR_JOB,	/* Confirmed failure local to the VM. */
	LOONGGPU_FENCE_ERROR_CANCEL,
	LOONGGPU_FENCE_ERROR_DEVICE_RESET,
	LOONGGPU_FENCE_ERROR_TEARDOWN,
};
#endif

struct loonggpu_fence {
	struct dma_fence base;
	struct list_head link;		/* in fence_drv.fences, seqno ordered */
	struct loonggpu_ring *ring;
	u32 seqno;
#ifdef __KERNEL__
	enum loonggpu_fence_error_source error_source;
#endif
};

struct loonggpu_fence_driver {
	u64 context;
	atomic_t last_seq;
	u32 sync_seq;
	u32 *cpu_addr;		/* WB word the firmware writes */
	u64 gpu_addr;
	/* Serialize writeback and forced completion of the ordered ring list. */
	spinlock_t process_lock;
	struct list_head fences;	/* pending, seqno ordered */
};

int loonggpu_fence_driver_init(struct loonggpu_ring *ring);
void loonggpu_fence_driver_fini(struct loonggpu_ring *ring);

/*
 * Raw storage has no sequence or completion-list reference. Cancel with kfree
 * until arm consumes it. Arm requires emit_lock, cannot fail, and transfers
 * the initial dma_fence reference to the completion list.
 */
struct loonggpu_fence *loonggpu_fence_alloc(void);
struct dma_fence *loonggpu_fence_arm(struct loonggpu_ring *ring,
				    struct loonggpu_fence *fence);

/* WB32 already staged; return a caller reference for the DRM scheduler. */
struct dma_fence *loonggpu_fence_emit(struct loonggpu_ring *ring);
/* The completion list owns the returned reference; waiters must take one. */
struct dma_fence *loonggpu_fence_create(struct loonggpu_ring *ring);

/* Signal every fence whose seqno the WB word has reached. */
void loonggpu_fence_process(struct loonggpu_ring *ring);

/* Force-complete all pending fences (reset/teardown path). */
#ifdef __KERNEL__
void loonggpu_fence_force_complete_source(
	struct loonggpu_ring *ring, int err,
	enum loonggpu_fence_error_source source);
enum loonggpu_fence_error_source
loonggpu_fence_error_source(struct loonggpu_device *adev, struct dma_fence *fence);
#else
void loonggpu_fence_force_complete(struct loonggpu_ring *ring, int err);
#endif

/*
 * Caller holds emit_lock and excludes reset/teardown for the entire wait.
 * Wait for software callbacks and the last armed WB sequence; an empty list
 * after forced completion without WB progress returns -EIO. No new work is
 * emitted. Unfenced commands and native-engine DMA are NOT covered by this
 * command-processor completion check, nor is queued CPU cache maintenance.
 */
int loonggpu_fence_wait_empty(struct loonggpu_ring *ring,
			     unsigned int timeout_ms);

static inline struct loonggpu_fence *to_loonggpu_fence(struct dma_fence *f)
{
	return container_of(f, struct loonggpu_fence, base);
}

#endif /* _LOONGGPU_FENCE_H_ */
