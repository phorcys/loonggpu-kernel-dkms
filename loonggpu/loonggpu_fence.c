#include <linux/seq_file.h>
#include <linux/delay.h>
#include <linux/atomic.h>
#include <linux/wait.h>
#include <linux/kref.h>
#include <linux/slab.h>
#include <linux/firmware.h>
#include <linux/delay.h>
#include <drm/drm_debugfs.h>
#include "loonggpu.h"
#include "loonggpu_trace.h"

/*
 * Fences
 * Fences mark an event in the GPUs pipeline and are used
 * for GPU/CPU synchronization.  When the fence is written,
 * it is expected that all buffers associated with that fence
 * are no longer in use by the associated ring on the GPU and
 * that the the relevant GPU caches have been flushed.
 */

struct loonggpu_fence {
	struct dma_fence base;

	/* RB, DMA, etc. */
	struct loonggpu_ring		*ring;
};

static struct kmem_cache *loonggpu_fence_slab;

int loonggpu_fence_slab_init(void)
{
	loonggpu_fence_slab = kmem_cache_create(
		"loonggpu_fence", sizeof(struct loonggpu_fence), 0,
		SLAB_HWCACHE_ALIGN, NULL);
	if (!loonggpu_fence_slab)
		return -ENOMEM;
	return 0;
}

void loonggpu_fence_slab_fini(void)
{
	rcu_barrier();
	kmem_cache_destroy(loonggpu_fence_slab);
}
/*
 * Cast helper
 */
static const struct dma_fence_ops loonggpu_fence_ops;
static inline struct loonggpu_fence *to_loonggpu_fence(struct dma_fence *f)
{
	struct loonggpu_fence *__f = container_of(f, struct loonggpu_fence, base);

	if (__f->base.ops == &loonggpu_fence_ops)
		return __f;

	return NULL;
}

/**
 * loonggpu_fence_write - write a fence value
 *
 * @ring: ring the fence is associated with
 * @seq: sequence number to write
 *
 * Writes a fence value to memory (all asics).
 */
static void loonggpu_fence_write(struct loonggpu_ring *ring, u32 seq)
{
	struct loonggpu_fence_driver *drv = &ring->fence_drv;

	if (drv->cpu_addr)
		*drv->cpu_addr = cpu_to_le32(seq);
}

/**
 * loonggpu_fence_read - read a fence value
 *
 * @ring: ring the fence is associated with
 *
 * Reads a fence value from memory (all asics).
 * Returns the value of the fence read from memory.
 */
static u32 loonggpu_fence_read(struct loonggpu_ring *ring)
{
	struct loonggpu_fence_driver *drv = &ring->fence_drv;
	u32 seq = 0;

	if (drv->cpu_addr)
		seq = le32_to_cpu(*drv->cpu_addr);
	else
		seq = atomic_read(&drv->last_seq);

	return seq;
}

static bool loonggpu_fence_seq_valid(u32 last, u32 observed, u32 emitted)
{
	/* A CPU force-completion can overtake an old DMA write. Never let a
	 * stale write move the completed prefix backwards or signal new slots.
	 * Outstanding depth is bounded well below 2^31, including u32 wrap. */
	return (s32)(observed - last) >= 0 &&
	       (s32)(emitted - observed) >= 0;
}

/**
 * loonggpu_fence_emit - emit a fence on the requested ring
 *
 * @ring: ring the fence is associated with
 * @f: resulting fence object
 *
 * Emits a fence command on the requested ring (all asics).
 * Returns 0 on success, -ENOMEM on failure.
 */
int loonggpu_fence_emit(struct loonggpu_ring *ring, struct dma_fence **f,
		      unsigned flags)
{
	struct loonggpu_device *adev = ring->adev;
	struct loonggpu_fence *fence;
	struct dma_fence __rcu **ptr;
	uint32_t seq;
	int r;
	if (!f)
		return -EINVAL;
	*f = NULL;

	fence = kmem_cache_alloc(loonggpu_fence_slab, GFP_KERNEL);
	if (fence == NULL)
		return -ENOMEM;

	if (WARN_ON(ring->pending_seq_valid)) {
		kmem_cache_free(loonggpu_fence_slab, fence);
		return -EBUSY;
	}
	seq = ring->fence_drv.sync_seq + 1;
	ptr = &ring->fence_drv.fences[seq & ring->fence_drv.num_fences_mask];
	if (unlikely(rcu_dereference_protected(*ptr, 1))) {
		struct dma_fence *old;

		rcu_read_lock();
		old = dma_fence_get_rcu_safe(ptr);
		rcu_read_unlock();
		if (old) {
			/* emit_lock/admission may be held. Waiting for GPU progress
			 * here can deadlock the recovery which must close admission
			 * and reset this ring. A live slot is backpressure. */
			r = dma_fence_is_signaled(old) ? 0 : -EBUSY;
			dma_fence_put(old);
			if (r) {
				kmem_cache_free(loonggpu_fence_slab, fence);
				return r;
			}
		}
	}
	fence->ring = ring;
	dma_fence_init(&fence->base, &loonggpu_fence_ops,
		       &ring->fence_drv.lock,
		       adev->fence_context + ring->idx,
		       seq);
	loonggpu_ring_emit_fence(ring, ring->fence_drv.gpu_addr,
			       seq, flags | LOONGGPU_FENCE_FLAG_INT);

	/* Do not expose this fence or advance sync_seq until the entire frame,
	 * including padding, has passed the checked commit. */
	ring->pending_fence = &fence->base;
	ring->pending_fence_out = f;
	ring->pending_seq = seq;
	ring->pending_seq_valid = true;
	*f = &fence->base;

	return 0;
}

/**
 * loonggpu_fence_emit_polling - emit a fence on the requeste ring
 *
 * @ring: ring the fence is associated with
 * @s: resulting sequence number
 *
 * Emits a fence command on the requested ring (all asics).
 * Used For polling fence.
 * Returns 0 on success, -ENOMEM on failure.
 */
int loonggpu_fence_emit_polling(struct loonggpu_ring *ring, uint32_t *s)
{
	uint32_t seq;

	if (!s)
		return -EINVAL;

	if (WARN_ON(ring->pending_seq_valid))
		return -EBUSY;
	seq = ring->fence_drv.sync_seq + 1;
	loonggpu_ring_emit_fence(ring, ring->fence_drv.gpu_addr,
			       seq, 0);
	ring->pending_seq = seq;
	ring->pending_seq_valid = true;

	*s = seq;

	return 0;
}

void loonggpu_fence_publish_pending(struct loonggpu_ring *ring)
{
	struct loonggpu_fence_driver *drv = &ring->fence_drv;
	struct dma_fence *old = NULL;
	unsigned long flags;

	if (!ring->pending_seq_valid)
		return;
	spin_lock_irqsave(&drv->lock, flags);
	if (ring->pending_fence) {
		struct dma_fence __rcu **ptr =
			&drv->fences[ring->pending_seq & drv->num_fences_mask];
		old = rcu_dereference_protected(*ptr, lockdep_is_held(&drv->lock));
		rcu_assign_pointer(*ptr, dma_fence_get(ring->pending_fence));
	}
	WRITE_ONCE(drv->sync_seq, ring->pending_seq);
	spin_unlock_irqrestore(&drv->lock, flags);
	/* The old slot was waited before encoding this frame.  A concurrent
	 * fence_process either detached it first or left its slot ref here. */
	dma_fence_put(old);
	ring->pending_fence = NULL;
	ring->pending_fence_out = NULL;
	ring->pending_seq_valid = false;
}

void loonggpu_fence_cancel_pending(struct loonggpu_ring *ring)
{
	if (ring->pending_fence_out) {
		struct dma_fence *fence = ring->pending_fence;
		*ring->pending_fence_out = NULL;
		dma_fence_put(fence);
	}
	ring->pending_fence = NULL;
	ring->pending_fence_out = NULL;
	ring->pending_seq_valid = false;
}

/*
 * Fallback completion interval, in milliseconds.
 *
 * 0 (the default) keeps LOONGGPU_FENCE_JIFFIES_TIMEOUT, i.e. HZ/2.  A non-zero
 * value is a test knob, not a policy: the end-of-pipe interrupt is rarely lost,
 * so the path that matters most - "the timer ended it, and a later completion
 * confirmed it drained" - cannot be observed at natural rates.  Shortening the
 * interval makes that path common, so it can be exercised on hardware.
 *
 * Writable at run time on purpose: every timer armed afterwards uses the new
 * value, and 0 restores the default behaviour without a reload.
 */
static unsigned int loonggpu_fence_timeout_ms;
module_param_named(fence_timeout_ms, loonggpu_fence_timeout_ms, uint, 0644);
MODULE_PARM_DESC(fence_timeout_ms,
		 "fallback fence completion interval in ms (0 = HZ/2)");

/**
 * loonggpu_fence_schedule_fallback - schedule fallback check
 *
 * @ring: pointer to struct loonggpu_ring
 *
 * Start a timer as fallback to the interrupts.
 */
static void loonggpu_fence_schedule_fallback(struct loonggpu_ring *ring)
{
	unsigned long timeout = LOONGGPU_FENCE_JIFFIES_TIMEOUT;
	unsigned int ms = READ_ONCE(loonggpu_fence_timeout_ms);

	if (ms)
		timeout = max_t(unsigned long, msecs_to_jiffies(ms), 1);
	mod_timer(&ring->fence_drv.fallback_timer, jiffies + timeout);
}

/**
 * loonggpu_fence_rearm_if_pending - keep observing while a fence is outstanding
 *
 * @ring: pointer to struct loonggpu_ring
 *
 * The paths that could not consume a sample (the writeback word was stale,
 * backward or ahead of what was emitted) still have to keep watching: a lost
 * end-of-pipe interrupt leaves exactly that state, and the fallback timer is
 * then the only observer left.  Dropping it there turns one missed interrupt
 * into a submission that waits forever.
 *
 * It must not do the opposite either - arm a timer for an idle ring (it would
 * spin for the life of the module) or resurrect one after the driver went down
 * (fini/suspend clear initialized).
 */
static void loonggpu_fence_rearm_if_pending(struct loonggpu_ring *ring)
{
	struct loonggpu_fence_driver *drv = &ring->fence_drv;

	if (!READ_ONCE(drv->initialized))
		return;
	if (READ_ONCE(drv->sync_seq) == atomic_read(&drv->last_seq))
		return;

	loonggpu_fence_schedule_fallback(ring);
}

/**
 * loonggpu_fence_process - check for fence activity
 *
 * @ring: pointer to struct loonggpu_ring
 *
 * Checks the current fence value and calculates the last
 * signalled fence value. Wakes the fence queue if the
 * sequence number has increased.
 */
void loonggpu_fence_process(struct loonggpu_ring *ring)
{
	struct loonggpu_fence_driver *drv = &ring->fence_drv;
	uint32_t seq, last_seq;

	do {
		last_seq = atomic_read(&ring->fence_drv.last_seq);
		seq = loonggpu_fence_read(ring);
		if (!loonggpu_fence_seq_valid(last_seq, seq, READ_ONCE(drv->sync_seq))) {
			/*
			 * The sample is stale, backward or ahead of the emitted
			 * sequence: it must not move the completed prefix, and it
			 * must not stop the observation either (see
			 * loonggpu_fence_rearm_if_pending()).
			 */
			loonggpu_fence_rearm_if_pending(ring);
			return;
		}

	} while (atomic_cmpxchg(&drv->last_seq, last_seq, seq) != last_seq);

	loonggpu_fence_rearm_if_pending(ring);

	if (unlikely(seq == last_seq))
		return;

	last_seq &= drv->num_fences_mask;
	seq &= drv->num_fences_mask;

	do {
		struct dma_fence *fence, **ptr;
		unsigned long flags;

		++last_seq;
		last_seq &= drv->num_fences_mask;
		ptr = &drv->fences[last_seq];

		/* There is always exactly one thread signaling this fence slot */
		spin_lock_irqsave(&drv->lock, flags);
		fence = rcu_dereference_protected(*ptr,
						 lockdep_is_held(&drv->lock));
		RCU_INIT_POINTER(*ptr, NULL);
		spin_unlock_irqrestore(&drv->lock, flags);

		if (!fence)
			continue;

		dma_fence_signal(fence);
		dma_fence_put(fence);
	} while (last_seq != seq);
}

/*
 * The interrupt entry point.
 *
 * This is the only path that observes the event the ISA calls "interrupt at
 * pipe completion", so it is where the writeback word is sampled against the
 * interrupt ordinal.  The sample is taken before loonggpu_fence_process()
 * consumes the word, so it belongs to this interrupt.
 */
void loonggpu_fence_irq(struct loonggpu_ring *ring)
{
	struct loonggpu_fence_driver *drv = &ring->fence_drv;
	s32 lag;
	u32 irq;

	irq = (u32)atomic_inc_return(&drv->qual_irq);
	lag = (s32)(loonggpu_fence_read(ring) - (drv->qual_base + irq));
	if (!drv->qual_samples || lag > drv->qual_lag_max)
		drv->qual_lag_max = lag;
	if (!drv->qual_samples || lag < drv->qual_lag_min)
		drv->qual_lag_min = lag;
	drv->qual_samples++;

	loonggpu_fence_process(ring);
}

/**
 * loonggpu_fence_fallback - fallback for hardware interrupts
 *
 * @t: the expired fallback timer
 *
 * Checks for fence activity.
 */
static void loonggpu_fence_fallback(struct timer_list *t)
{
	struct loonggpu_ring *ring = lg_from_timer(ring, t,
					      fence_drv.fallback_timer);

	/* Counted apart from the interrupt path: a rising timer count means
	 * interrupts are being lost, which is a fault to report and not a
	 * completion mechanism to lean on. */
	atomic_inc(&ring->fence_drv.qual_timer);
	loonggpu_fence_process(ring);
}

/**
 * loonggpu_fence_wait_empty - wait for all fences to signal
 *
 * @adev: loonggpu device pointer
 * @ring: ring index the fence is associated with
 *
 * Wait for all fences on the requested ring to signal (all asics).
 * Returns 0 if the fences have passed, error for all other cases.
 */
int loonggpu_fence_wait_empty(struct loonggpu_ring *ring)
{
	uint64_t seq = READ_ONCE(ring->fence_drv.sync_seq);
	struct dma_fence *fence, **ptr;
	int r;

	if (!seq)
		return 0;

	ptr = &ring->fence_drv.fences[seq & ring->fence_drv.num_fences_mask];
	rcu_read_lock();
	fence = rcu_dereference(*ptr);
	if (!fence || !dma_fence_get_rcu(fence)) {
		rcu_read_unlock();
		return 0;
	}
	rcu_read_unlock();

	r = dma_fence_wait(fence, false);
	dma_fence_put(fence);
	return r;
}

/**
 * loonggpu_fence_wait_empty_timeout - bounded wait for the last fence
 *
 * @ring: ring index the fence is associated with
 * @timeout_ms: how long to wait, in milliseconds
 *
 * Same target as loonggpu_fence_wait_empty(), but bounded so a submit path can
 * refuse instead of blocking forever.  It waits on the &dma_fence, which signals
 * when the pipe has finished the submission, not on the writeback word, which
 * the command processor writes as soon as it issues the packet.
 *
 * Returns 1 when the fence signalled or the ring has no fence to wait for, 0 on
 * timeout, <0 on error.
 */
signed long loonggpu_fence_wait_empty_timeout(struct loonggpu_ring *ring,
					     unsigned long timeout_ms)
{
	uint64_t seq = READ_ONCE(ring->fence_drv.sync_seq);
	struct dma_fence *fence, **ptr;
	signed long r;

	if (!seq)
		return 1;

	ptr = &ring->fence_drv.fences[seq & ring->fence_drv.num_fences_mask];
	rcu_read_lock();
	fence = rcu_dereference(*ptr);
	if (!fence || !dma_fence_get_rcu(fence)) {
		rcu_read_unlock();
		return 1;
	}
	rcu_read_unlock();

	r = dma_fence_wait_timeout(fence, false, msecs_to_jiffies(timeout_ms));
	dma_fence_put(fence);
	return r;
}

/**
 * loonggpu_fence_wait_polling - busy wait for givn sequence number
 *
 * @ring: ring index the fence is associated with
 * @wait_seq: sequence number to wait
 * @timeout: the timeout for waiting in usecs
 *
 * Wait for all fences on the requested ring to signal (all asics).
 * Returns left time if no timeout, 0 or minus if timeout.
 */
signed long loonggpu_fence_wait_polling(struct loonggpu_ring *ring,
				      uint32_t wait_seq,
				      signed long timeout)
{
	uint32_t seq;

	do {
		seq = loonggpu_fence_read(ring);
		udelay(5);
		timeout -= 5;
	} while ((int32_t)(wait_seq - seq) > 0 && timeout > 0);

	return timeout > 0 ? timeout : 0;
}
/**
 * loonggpu_fence_count_emitted - get the count of emitted fences
 *
 * @ring: ring the fence is associated with
 *
 * Get the number of fences emitted on the requested ring (all asics).
 * Returns the number of emitted fences on the ring.
 */
unsigned loonggpu_fence_count_emitted(struct loonggpu_ring *ring)
{
	uint64_t emitted;

	/* The last sequence is read without the ring lock, which is fine for
	 * a slightly wrong fence count here.
	 */
	loonggpu_fence_process(ring);
	emitted = 0x100000000ull;
	emitted -= atomic_read(&ring->fence_drv.last_seq);
	emitted += READ_ONCE(ring->fence_drv.sync_seq);
	return lower_32_bits(emitted);
}

/**
 * loonggpu_fence_driver_start_ring - make the fence driver
 * ready for use on the requested ring.
 *
 * @ring: ring to start the fence driver on
 * @irq_src: interrupt source to use for this ring
 * @irq_type: interrupt type to use for this ring
 *
 * Make the fence driver ready for processing (all asics).
 * Not all asics have all rings, so each asic will only
 * start the fence driver on the rings it has.
 * Returns 0 for success, errors for failure.
 */
int loonggpu_fence_driver_start_ring(struct loonggpu_ring *ring,
				   struct loonggpu_irq_src *irq_src,
				   unsigned irq_type)
{
	struct loonggpu_device *adev = ring->adev;

	ring->fence_drv.cpu_addr = &adev->wb.wb[ring->fence_offs];
	ring->fence_drv.gpu_addr = adev->wb.gpu_addr + (ring->fence_offs * 4);
	/*
	 * The fence writeback is the one address this driver hands the hardware
	 * that no audit looks at: it is emitted into the ring, not into a command
	 * stream the client builds.  A zero here would make every completed
	 * submission write to address 0.  Record the value and refuse a zero.
	 */
	if (!ring->fence_drv.gpu_addr) {
		dev_err(adev->dev,
			"ring %u: fence writeback address is 0; a completed submission would write to address 0\n",
			ring->idx);
		return -EINVAL;
	}
	dev_info(adev->dev, "fence ring=%s gpu_addr=0x%llx cpu=%p\n",
		 ring->name, (unsigned long long)ring->fence_drv.gpu_addr,
		 ring->fence_drv.cpu_addr);
	loonggpu_fence_write(ring, atomic_read(&ring->fence_drv.last_seq));

	/* A fresh qualification window starts here: the first interrupt after
	 * this point belongs to the first fence this ring emits. */
	ring->fence_drv.qual_base = READ_ONCE(ring->fence_drv.sync_seq);
	ring->fence_drv.qual_lag_max = 0;
	ring->fence_drv.qual_lag_min = 0;
	ring->fence_drv.qual_samples = 0;
	atomic_set(&ring->fence_drv.qual_irq, 0);
	atomic_set(&ring->fence_drv.qual_timer, 0);

	loonggpu_irq_get(adev, irq_src, irq_type);

	ring->fence_drv.irq_src = irq_src;
	ring->fence_drv.irq_type = irq_type;
	ring->fence_drv.initialized = true;

	dev_dbg(adev->dev, "fence driver on ring %d use gpu addr 0x%016llx, "
		"cpu addr 0x%p\n", ring->idx,
		ring->fence_drv.gpu_addr, ring->fence_drv.cpu_addr);
	return 0;
}

/**
 * loonggpu_fence_driver_init_ring - init the fence driver
 * for the requested ring.
 *
 * @ring: ring to init the fence driver on
 * @num_hw_submission: number of entries on the hardware queue
 *
 * Init the fence driver for the requested ring (all asics).
 * Helper function for loonggpu_fence_driver_init().
 */
int loonggpu_fence_driver_init_ring(struct loonggpu_ring *ring,
				  unsigned num_hw_submission)
{
	struct loonggpu_device *adev = ring->adev;
	long timeout;
	int r;

	/* Check that num_hw_submission is a power of two */
	if ((num_hw_submission & (num_hw_submission - 1)) != 0)
		return -EINVAL;

	ring->fence_drv.cpu_addr = NULL;
	ring->fence_drv.gpu_addr = 0;
	ring->fence_drv.sync_seq = 0;
	atomic_set(&ring->fence_drv.last_seq, 0);
	ring->fence_drv.initialized = false;

	timer_setup(&ring->fence_drv.fallback_timer, loonggpu_fence_fallback, 0);

	ring->fence_drv.num_fences_mask = num_hw_submission * 2 - 1;
	spin_lock_init(&ring->fence_drv.lock);
	ring->fence_drv.fences = kcalloc(num_hw_submission * 2, sizeof(void *),
					 GFP_KERNEL);
	if (!ring->fence_drv.fences)
		return -ENOMEM;
	if ((adev->family_type == CHIP_LG200) && (strcmp(ring->name, "gfx") == 0)) {
		timeout = msecs_to_jiffies(loonggpu_gfx_lockup_timeout);
	} else {
		timeout = msecs_to_jiffies(loonggpu_lockup_timeout);
	}

	r = lg_drm_sched_init(ring, &loonggpu_sched_ops,
			   num_hw_submission, loonggpu_job_hang_limit,
			   timeout,
			   adev);
	if (r) {
		DRM_ERROR("Failed to create scheduler on ring %s.\n",
			  ring->name);
		return r;
	}

	return 0;
}

/**
 * loonggpu_fence_driver_init - init the fence driver
 * for all possible rings.
 *
 * @adev: loonggpu device pointer
 *
 * Init the fence driver for all possible rings (all asics).
 * Not all asics have all rings, so each asic will only
 * start the fence driver on the rings it has using
 * loonggpu_fence_driver_start_ring().
 * Returns 0 for success.
 */
int loonggpu_fence_driver_init(struct loonggpu_device *adev)
{
	if (loonggpu_debugfs_fence_init(adev))
		dev_err(adev->dev, "fence debugfs file creation failed\n");

	return 0;
}

/**
 * loonggpu_fence_driver_fini - tear down the fence driver
 * for all possible rings.
 *
 * @adev: loonggpu device pointer
 *
 * Tear down the fence driver for all possible rings (all asics).
 */
void loonggpu_fence_driver_fini(struct loonggpu_device *adev)
{
	unsigned i, j;
	int r;

	for (i = 0; i < LOONGGPU_MAX_RINGS; i++) {
		struct loonggpu_ring *ring = adev->rings[i];

		if (!ring || !ring->fence_drv.initialized)
			continue;
		r = loonggpu_fence_wait_empty(ring);
		if (r) {
			/* no need to trigger a GPU reset while unloading */
			loonggpu_fence_driver_force_completion(ring, NULL);
		}
		loonggpu_irq_put(adev, ring->fence_drv.irq_src,
			       ring->fence_drv.irq_type);
		drm_sched_fini(&ring->sched);
		lg_del_timer_sync(&ring->fence_drv.fallback_timer);
		for (j = 0; j <= ring->fence_drv.num_fences_mask; ++j)
			dma_fence_put(ring->fence_drv.fences[j]);
		kfree(ring->fence_drv.fences);
		ring->fence_drv.fences = NULL;
		ring->fence_drv.initialized = false;
	}
}

/**
 * loonggpu_fence_driver_suspend - suspend the fence driver
 * for all possible rings.
 *
 * @adev: loonggpu device pointer
 *
 * Suspend the fence driver for all possible rings (all asics).
 */
void loonggpu_fence_driver_suspend(struct loonggpu_device *adev)
{
	int i, r;

	for (i = 0; i < LOONGGPU_MAX_RINGS; i++) {
		struct loonggpu_ring *ring = adev->rings[i];
		if (!ring || !ring->fence_drv.initialized)
			continue;

		/* wait for gpu to finish processing current batch */
		r = loonggpu_fence_wait_empty(ring);
		if (r) {
			/* delay GPU reset to resume */
			loonggpu_fence_driver_force_completion(ring, NULL);
		}

		/* disable the interrupt */
		loonggpu_irq_put(adev, ring->fence_drv.irq_src,
			       ring->fence_drv.irq_type);
	}
}

/**
 * loonggpu_fence_driver_resume - resume the fence driver
 * for all possible rings.
 *
 * @adev: loonggpu device pointer
 *
 * Resume the fence driver for all possible rings (all asics).
 * Not all asics have all rings, so each asic will only
 * start the fence driver on the rings it has using
 * loonggpu_fence_driver_start_ring().
 * Returns 0 for success.
 */
void loonggpu_fence_driver_resume(struct loonggpu_device *adev)
{
	int i;

	for (i = 0; i < LOONGGPU_MAX_RINGS; i++) {
		struct loonggpu_ring *ring = adev->rings[i];
		if (!ring || !ring->fence_drv.initialized)
			continue;

		/* enable the interrupt */
		loonggpu_irq_get(adev, ring->fence_drv.irq_src,
			       ring->fence_drv.irq_type);
	}
}

/**
 * loonggpu_fence_driver_force_completion - end every outstanding fence
 *
 * @ring: fence of the ring to signal
 * @timedout_fence: fence of the timed-out job, or NULL
 *
 * Preserve error identity: the timed-out fence is signalled with -ETIME and
 * every other pending fence with -ECANCELED, so a reset is never reported as
 * successful GPU work.
 *
 * It does not touch the writeback word: that word is the driver's only
 * observation of command-processor progress, and writing sync_seq into it
 * manufactures a drain that never happened.  The fences are detached from the
 * slot table and signalled directly instead, so every waiter wakes with an
 * error and the access fence of each job stays unsignalled: nothing can mistake
 * this for a clean completion or authorise reusing memory on it.
 */
void loonggpu_fence_driver_force_completion(struct loonggpu_ring *ring,
					    struct dma_fence *timedout_fence)
{
	struct loonggpu_fence_driver *drv = &ring->fence_drv;
	struct dma_fence *fence;
	unsigned long flags;
	unsigned int i;

	for (;;) {
		fence = NULL;
		spin_lock_irqsave(&drv->lock, flags);
		for (i = 0; i <= drv->num_fences_mask; ++i) {
			fence = rcu_dereference_protected(drv->fences[i],
							  lockdep_is_held(&drv->lock));
			if (!fence)
				continue;
			RCU_INIT_POINTER(drv->fences[i], NULL);
			if (!dma_fence_is_signaled_locked(fence)) {
				/* Keep the timed-out submission distinguishable
				 * from the collateral work that never ran. */
				if (fence == timedout_fence) {
					dma_fence_set_error(fence, -ETIME);
				} else {
					dma_fence_set_error(fence, -ECANCELED);
				}
				/* Signalled while detached: a later real
				 * completion cannot signal it a second time. */
				dma_fence_signal_locked(fence);
			}
			break;
		}
		spin_unlock_irqrestore(&drv->lock, flags);
		if (!fence)
			break;
		dma_fence_put(fence);
	}

	/* Nothing is outstanding any more, so the accounting has to say so -
	 * by moving the software watermark only.  A later, real writeback with a
	 * lower value is rejected by loonggpu_fence_seq_valid(), which is what
	 * keeps this from being undone by a stale DMA write. */
	spin_lock_irqsave(&drv->lock, flags);
	atomic_set(&drv->last_seq, READ_ONCE(drv->sync_seq));
	spin_unlock_irqrestore(&drv->lock, flags);
}

/*
 * Common fence implementation
 */

static const char *loonggpu_fence_get_driver_name(struct dma_fence *fence)
{
	return "loonggpu";
}

static const char *loonggpu_fence_get_timeline_name(struct dma_fence *f)
{
	struct loonggpu_fence *fence = to_loonggpu_fence(f);
	return (const char *)fence->ring->name;
}

/**
 * loonggpu_fence_enable_signaling - enable signalling on fence
 * @fence: fence
 *
 * This function is called with fence_queue lock held, and adds a callback
 * to fence_queue that checks if this fence is signaled, and if so it
 * signals the fence and removes itself.
 */
static bool loonggpu_fence_enable_signaling(struct dma_fence *f)
{
	struct loonggpu_fence *fence = to_loonggpu_fence(f);
	struct loonggpu_ring *ring = fence->ring;

	if (!timer_pending(&ring->fence_drv.fallback_timer))
		loonggpu_fence_schedule_fallback(ring);
#if defined(DMA_FENCE_TRACE)
	DMA_FENCE_TRACE(&fence->base, "armed on ring %i!\n", ring->idx);
#endif

	return true;
}

/**
 * loonggpu_fence_free - free up the fence memory
 *
 * @rcu: RCU callback head
 *
 * Free up the fence memory after the RCU grace period.
 */
static void loonggpu_fence_free(struct rcu_head *rcu)
{
	struct dma_fence *f = container_of(rcu, struct dma_fence, rcu);
	struct loonggpu_fence *fence = to_loonggpu_fence(f);
	kmem_cache_free(loonggpu_fence_slab, fence);
}

/**
 * loonggpu_fence_release - callback that fence can be freed
 *
 * @fence: fence
 *
 * This function is called when the reference count becomes zero.
 * It just RCU schedules freeing up the fence.
 */
static void loonggpu_fence_release(struct dma_fence *f)
{
	call_rcu(&f->rcu, loonggpu_fence_free);
}

static const struct dma_fence_ops loonggpu_fence_ops = {
	.get_driver_name = loonggpu_fence_get_driver_name,
	.get_timeline_name = loonggpu_fence_get_timeline_name,
	.enable_signaling = loonggpu_fence_enable_signaling,
	.release = loonggpu_fence_release,
};

/*
 * Fence debugfs
 */
#if defined(CONFIG_DEBUG_FS)
static int loonggpu_debugfs_fence_info(struct seq_file *m, void *data)
{
	struct drm_info_node *node = (struct drm_info_node *)m->private;
	struct drm_device *dev = node->minor->dev;
	struct loonggpu_device *adev = dev->dev_private;
	int i;

	for (i = 0; i < LOONGGPU_MAX_RINGS; ++i) {
		struct loonggpu_ring *ring = adev->rings[i];
		if (!ring || !ring->fence_drv.initialized)
			continue;

		loonggpu_fence_process(ring);

		seq_printf(m, "--- ring %d (%s) ---\n", i, ring->name);
		/*
		 * The writeback word against the documented pipe-completion
		 * event.  The lag stays 0 while the word is written only after
		 * the pipe drained; a lag that grows with submission depth means
		 * it is written at issue time, and then no reuse may be
		 * authorised from it.  A rising timer count means interrupts are
		 * being lost.
		 */
		seq_printf(m,
			   "Qual irq %d timer %d base %u lag[%d..%d] samples %u\n",
			   atomic_read(&ring->fence_drv.qual_irq),
			   atomic_read(&ring->fence_drv.qual_timer),
			   ring->fence_drv.qual_base,
			   ring->fence_drv.qual_lag_min,
			   ring->fence_drv.qual_lag_max,
			   ring->fence_drv.qual_samples);
		seq_printf(m, "Last signaled fence 0x%08x\n",
			   atomic_read(&ring->fence_drv.last_seq));
		seq_printf(m, "Last emitted        0x%08x\n",
			   ring->fence_drv.sync_seq);

		if (ring->funcs->type != LOONGGPU_RING_TYPE_GFX)
			continue;

		/* set in CP_VMID_PREEMPT and preemption occurred */
		seq_printf(m, "Last preempted      0x%08x\n",
			   le32_to_cpu(*(ring->fence_drv.cpu_addr + 2)));
		/* set in CP_VMID_RESET and reset occurred */
		seq_printf(m, "Last reset          0x%08x\n",
			   le32_to_cpu(*(ring->fence_drv.cpu_addr + 4)));
		/* Both preemption and reset occurred */
		seq_printf(m, "Last both           0x%08x\n",
			   le32_to_cpu(*(ring->fence_drv.cpu_addr + 6)));
	}
	return 0;
}

/**
 * loonggpu_debugfs_gpu_recover - manually trigger a gpu reset & recover
 *
 * Manually trigger a gpu reset at the next fence wait.
 */
static int loonggpu_debugfs_gpu_recover(struct seq_file *m, void *data)
{
	struct drm_info_node *node = (struct drm_info_node *) m->private;
	struct drm_device *dev = node->minor->dev;
	struct loonggpu_device *adev = dev->dev_private;

	seq_printf(m, "gpu recover\n");
	loonggpu_device_gpu_recover(adev, NULL, true);

	return 0;
}

static const struct drm_info_list loonggpu_debugfs_fence_list[] = {
	{"loonggpu_fence_info", &loonggpu_debugfs_fence_info, 0, NULL},
	{"loonggpu_gpu_recover", &loonggpu_debugfs_gpu_recover, 0, NULL}
};

#endif

int loonggpu_debugfs_fence_init(struct loonggpu_device *adev)
{
#if defined(CONFIG_DEBUG_FS)
	return loonggpu_debugfs_add_files(adev, loonggpu_debugfs_fence_list, 2);
#else
	return 0;
#endif
}

int loonggpu_soft_pipeline_sync(struct loonggpu_ring *ring)
{
	uint32_t seq_read;
	uint32_t seq = ring->fence_drv.sync_seq;
	uint32_t count = 0;

	while (1) {
		seq_read = loonggpu_fence_read(ring);
		if (seq_read >= seq)
			break;
		usleep_range(100,200);
		count++;
		if (count > 10000)
			return -ETIMEDOUT;
	}

	return 0;
}
