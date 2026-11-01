#ifndef __LOONGGPU_RING_H__
#define __LOONGGPU_RING_H__

#include "loonggpu_drm.h"
#include "loonggpu_scheduler_helper.h"
#include <linux/workqueue.h>
#include <drm/gpu_scheduler.h>
#include <drm/drm_print.h>

/* max number of rings */
#define LOONGGPU_MAX_RINGS		21
#define LOONGGPU_MAX_GFX_RINGS		1

/* some special values for the owner field */
#define LOONGGPU_FENCE_OWNER_UNDEFINED	((void *)0ul)
#define LOONGGPU_FENCE_OWNER_VM		((void *)1ul)
#define LOONGGPU_FENCE_OWNER_KCD		((void *)2ul)

#define LOONGGPU_FENCE_FLAG_64BIT         (1 << 0)
#define LOONGGPU_FENCE_FLAG_INT           (1 << 1)
#define LOONGGPU_FENCE_FLAG_TC_WB_ONLY    (1 << 2)

#define to_loonggpu_ring(s) container_of((s), struct loonggpu_ring, sched)

enum loonggpu_ring_type {
	LOONGGPU_RING_TYPE_GFX,
	LOONGGPU_RING_TYPE_BPIPE,
	LOONGGPU_RING_TYPE_DPIPE,
	LOONGGPU_RING_TYPE_EPIPE,
	LOONGGPU_RING_TYPE_XDMA,
	LOONGGPU_RING_TYPE_COMPUTE,
};

struct loonggpu_device;
struct loonggpu_ring;
struct loonggpu_ib;
struct loonggpu_cs_parser;
struct loonggpu_job;

/*
 * Fences.
 */
struct loonggpu_fence_driver {
	uint64_t			gpu_addr;
	volatile uint32_t		*cpu_addr;
	/* sync_seq is protected by ring emission lock */
	uint32_t			sync_seq;
	atomic_t			last_seq;
	bool				initialized;
	struct loonggpu_irq_src		*irq_src;
	unsigned			irq_type;
	struct timer_list		fallback_timer;
	unsigned			num_fences_mask;
	spinlock_t			lock;
	struct dma_fence		**fences;
	/*
	 * Completion-source qualification.
	 *
	 * The driver derives the completed prefix from a writeback word, which is
	 * only sound if the word is written after the pipe drained the frame, and
	 * nothing in the driver proves that.  The ISA documents INTR (0x14) as the
	 * pipe-completion event, so these fields count those interrupts and record
	 * how far the word runs ahead of the interrupt ordinal.  A lag that grows
	 * with submission depth means the word is an issue marker, and then no
	 * retirement may be authorised from it.
	 *
	 * Diagnostic only: racy samples can skew the extremes, and no decision
	 * path reads these fields.
	 */
	atomic_t			qual_irq;
	atomic_t			qual_timer;
	u32				qual_base;
	s32				qual_lag_max;
	s32				qual_lag_min;
	u32				qual_samples;
};

int loonggpu_fence_driver_init(struct loonggpu_device *adev);
void loonggpu_fence_driver_fini(struct loonggpu_device *adev);
void loonggpu_fence_driver_force_completion(struct loonggpu_ring *ring,
					   struct dma_fence *timedout_fence);

int loonggpu_fence_driver_init_ring(struct loonggpu_ring *ring,
				  unsigned num_hw_submission);
int loonggpu_fence_driver_start_ring(struct loonggpu_ring *ring,
				   struct loonggpu_irq_src *irq_src,
				   unsigned irq_type);
void loonggpu_fence_driver_suspend(struct loonggpu_device *adev);
void loonggpu_fence_driver_resume(struct loonggpu_device *adev);
int loonggpu_fence_emit(struct loonggpu_ring *ring, struct dma_fence **fence,
		      unsigned flags);
int loonggpu_fence_emit_polling(struct loonggpu_ring *ring, uint32_t *s);
void loonggpu_fence_publish_pending(struct loonggpu_ring *ring);
void loonggpu_fence_cancel_pending(struct loonggpu_ring *ring);
void loonggpu_fence_process(struct loonggpu_ring *ring);
/* Enter from the end-of-pipe interrupt only: it also samples the lag. */
void loonggpu_fence_irq(struct loonggpu_ring *ring);
int loonggpu_fence_wait_empty(struct loonggpu_ring *ring);
signed long loonggpu_fence_wait_polling(struct loonggpu_ring *ring,
				      uint32_t wait_seq,
				      signed long timeout);
unsigned loonggpu_fence_count_emitted(struct loonggpu_ring *ring);

/*
 * Rings.
 */

/* provided by hw blocks that expose a ring buffer for commands */
struct loonggpu_ring_funcs {
	enum loonggpu_ring_type	type;
	uint32_t		align_mask;
	u32			nop;
	bool			support_64bit_ptrs;
	unsigned		vmhub;
	unsigned		extra_dw;

	/* ring read/write ptr handling */
	u64 (*get_rptr)(struct loonggpu_ring *ring);
	u64 (*get_wptr)(struct loonggpu_ring *ring);
	void (*set_wptr)(struct loonggpu_ring *ring);
	/* validating and patching of IBs */
	int (*parse_cs)(struct loonggpu_cs_parser *p, uint32_t ib_idx);
	int (*patch_cs_in_place)(struct loonggpu_cs_parser *p, uint32_t ib_idx);
	/* constants to calculate how many DW are needed for an emit */
	unsigned emit_frame_size;
	unsigned emit_ib_size;
	/* command emit functions */
	void (*emit_ib)(struct loonggpu_ring *ring,
			struct loonggpu_ib *ib,
			unsigned vmid, bool ctx_switch);
	void (*emit_fence)(struct loonggpu_ring *ring, uint64_t addr,
			   uint64_t seq, unsigned flags);
	void (*emit_pipeline_sync)(struct loonggpu_ring *ring);
	void (*emit_vm_flush)(struct loonggpu_ring *ring, unsigned vmid,
			      uint64_t pd_addr);
	/* testing functions */
	int (*test_ring)(struct loonggpu_ring *ring);
	int (*test_cs)(struct loonggpu_ring *ring, long timeout);
	int (*test_ib)(struct loonggpu_ring *ring, long timeout);
	int (*test_tl_ib)(struct loonggpu_ring *ring, long timeout);
	int (*test_xdma)(struct loonggpu_ring *ring, long timeout);
	int (*test_bpipe)(struct loonggpu_ring *ring, long timeout);
	/* insert NOP packets */
	void (*insert_nop)(struct loonggpu_ring *ring, uint32_t count);
	void (*insert_start)(struct loonggpu_ring *ring);
	void (*insert_end)(struct loonggpu_ring *ring);
	/* pad the indirect buffer to the necessary number of dw */
	void (*pad_ib)(struct loonggpu_ring *ring, struct loonggpu_ib *ib);
	unsigned (*init_cond_exec)(struct loonggpu_ring *ring);
	void (*patch_cond_exec)(struct loonggpu_ring *ring, unsigned offset);
	/* note usage for clock and power gating */
	void (*begin_use)(struct loonggpu_ring *ring);
	void (*end_use)(struct loonggpu_ring *ring);
	void (*emit_cntxcntl) (struct loonggpu_ring *ring, uint32_t flags);
	void (*emit_rreg)(struct loonggpu_ring *ring, uint32_t reg);
	void (*emit_wreg)(struct loonggpu_ring *ring, uint32_t reg, uint32_t val);
	void (*emit_reg_wait)(struct loonggpu_ring *ring, uint32_t reg,
			      uint32_t val, uint32_t mask);
	void (*emit_reg_write_reg_wait)(struct loonggpu_ring *ring,
					uint32_t reg0, uint32_t reg1,
					uint32_t ref, uint32_t mask);
	void (*emit_tmz)(struct loonggpu_ring *ring, bool start);
	/* priority functions */
	void (*set_priority) (struct loonggpu_ring *ring,
			      enum drm_sched_priority priority);
};

/*
 * Who owns the frame, published at alloc time.
 *
 * ring->frame_owner is a bare pointer that is only cleared by commit or undo,
 * so a client killed mid-emission leaves it dangling.  Diagnostics must not
 * read an object whose lifetime they do not hold, so the identity is copied
 * while the owner is by definition alive (it is running the alloc), and the
 * state is looked up later by pid under RCU.
 */
struct loonggpu_ring_owner {
	pid_t				pid;
	char				comm[TASK_COMM_LEN];
	bool				valid;
};

/* Publish and read the frame owner's identity.  The publisher runs in the
 * owning task; the reader is the stuck-frame watchdog, which holds no
 * emit_lock. */
void loonggpu_ring_publish_owner(struct loonggpu_ring *ring,
				 struct task_struct *task);
bool loonggpu_ring_owner_snapshot(struct loonggpu_ring *ring,
				  struct loonggpu_ring_owner *out);

struct loonggpu_ring {
	struct loonggpu_device		*adev;
	/* Held from alloc through commit/undo, including VMID bind and test
	 * writers which bypass the scheduler.  Protects wptr, frame bytes and
	 * fence sequence publication as one transaction. */
	struct mutex			emit_lock;
	struct task_struct		*frame_owner;
	/* Odd while the snapshot below is being rewritten; readers retry. */
	unsigned int			frame_owner_seq;
	struct loonggpu_ring_owner	frame_owner_snapshot;
	/* Only the task holding the exclusive test/recovery lease may bypass
	 * drm_sched. Protected by emit_lock; lock_reset serializes leases. */
	struct task_struct		*direct_owner;
	bool				direct_scheduler_parked;
	unsigned			submission_limit;
	/* Published bundles survive scheduler/error completion until genuine
	 * hardware retirement or an explicit domain quiescence boundary. */
	spinlock_t			access_lock;
	struct list_head		access_resources;
	const struct loonggpu_ring_funcs	*funcs;
	struct loonggpu_fence_driver	fence_drv;
	struct drm_gpu_scheduler	sched;
	bool				scheduler_frozen;
	struct list_head		lru_list;

	struct loonggpu_bo	*ring_obj;
	volatile uint32_t	*ring;
	/* Host-only staging for one complete frame.  No emitter writes the live
	 * ring buffer until checked commit has validated the full frame. */
	u32			*frame_dw;
	unsigned		frame_used;
	unsigned		frame_capacity;
	unsigned		rptr_offs;
	u64			wptr;
	u64			wptr_old;
	/* Prepared for this frame under emit_lock; only commit publishes it. */
	struct dma_fence	*pending_fence;
	struct dma_fence	**pending_fence_out;
	u32			pending_seq;
	bool			pending_seq_valid;
	unsigned		ring_size;
	unsigned		max_dw;
	int			count_dw;
	/*
	 * Dwords an emitter tried to write after the budget handed out by
	 * loonggpu_ring_alloc() was exhausted.  Non-zero means the frame did
	 * not fit: loonggpu_ring_write() drops the dwords (they were never
	 * reserved, so writing them can clobber another submission) and
	 * loonggpu_ring_commit() rolls the frame back instead of publishing
	 * it.  Reset per frame by loonggpu_ring_alloc().
	 */
	unsigned		overflow_dw;
	/* Monotonic count of frames refused because they over-ran their
	 * budget.  Never reset: a health check asserts it stays 0. */
	unsigned		overflow_frames;
	uint64_t		gpu_addr;
	uint64_t		ptr_mask;
	uint32_t		buf_mask;
	bool			ready;
	/* Set only when recovery called drm_sched_stop; unpark alone is not
	 * sufficient to make the scheduler accept jobs again. */
	bool			scheduler_stopped;
	u32			idx;
	u32			me;
	u32			pipe;
	u32			queue;
	bool			use_pollmem;
	unsigned		wptr_offs;
	unsigned		fence_offs;
	uint64_t		current_ctx;
	uint64_t		ctx_old;
	char			name[16];
	unsigned		cond_exe_offs;
	u64			cond_exe_gpu_addr;
	volatile u32		*cond_exe_cpu_addr;
	unsigned		vm_inv_eng;
	struct dma_fence	*vmid_wait;

	/*
	 * Diagnostic: the recent submissions this ring handed to the hardware, so
	 * an MMU protection fault can be attributed to the work that is actually
	 * in flight instead of guessed from timestamps, which carry a per-boot
	 * offset.  Written from loonggpu_ib_schedule(), read from
	 * mmu_process_interrupt(); lockless because the entries are diagnostic
	 * only.  A slot is in flight while (s32)(seq - fence_drv.last_seq) > 0.
	 *
	 * 128 entries, not a handful: the fault report filters this log by "still
	 * in flight", and an entry a busy ring overwrites within a millisecond
	 * disappears from the evidence exactly when it matters.
	 */
#define LOONGGPU_RING_SUBMIT_LOG 128
	struct {
		u32		pasid;
		u32		vmid;
		int		pid;
		u32		seq;
		u64		ts_ns;
		/*
		 * The GPU address of the job's first indirect buffer.  The CP
		 * fetches that buffer through the vmid's page tables, so an IB
		 * whose address is 0 makes the front end read from VA 0 - the one
		 * address a client VM never maps - and the fault is reported at
		 * address 0, indistinguishable in the log from a bad descriptor.
		 * Recording it here is what separates the two.
		 */
		u64		ib_addr;
		u32		ib_len;
		/* Immutable bounded snapshot: a fence may signal and recycle SA
		 * storage before a concurrent watchdog reads this ledger entry. */
		u32		ib_head[32];
		u32		ib_tail[16];
		u8		ib_head_len;
		u8		ib_tail_len;
		char		comm[16];
		bool		from_client;	/* job->vm != NULL */
	} submit_log[LOONGGPU_RING_SUBMIT_LOG];
	spinlock_t		submit_log_lock;
	atomic_t		submit_log_next;

	/*
	 * Stall supervisor: the ring holds 16 frames and the driver publishes
	 * them far faster than the 15 s scheduler timeout can observe, so by the
	 * time a timeout fires the frame that stalled is long gone.  Armed by a
	 * submission, this work re-reads the fence writeback once a second while
	 * a fence is outstanding and dumps the ring when it has not moved; see
	 * loonggpu_ring_dump_stuck().
	 */
	struct delayed_work	stuck_watch;
	u32			stuck_watch_wb;
	bool			stuck_watch_active;
	/* Consecutive checks that could not take emit_lock; see
	 * loonggpu_ring_stuck_watch(): a frame written but never published leaves
	 * that mutex held with no fence to time out. */
	u32			stuck_emit_strikes;
	atomic_long_t		stuck_dump_last;

	atomic_t		num_jobs[LG_DRM_SCHED_PRIORITY_MAX];
	struct mutex		priority_mutex;
	/* protected by priority_mutex */
	int			priority;

#if defined(CONFIG_DEBUG_FS)
	struct dentry *ent;
#endif
};

enum loonggpu_emit_owner {
	LOONGGPU_EMIT_SCHEDULER,
	LOONGGPU_EMIT_DIRECT,
};

/*
 * "Does this engine exist on this device" and "may new work go there now" are
 * two questions.  The queue mapper answers only the first one; the submission
 * path asks the second.  See the definitions in loonggpu_ring.c.
 */
bool loonggpu_ring_is_registered(const struct loonggpu_ring *ring);
int loonggpu_ring_check_submit(struct loonggpu_ring *ring);

int loonggpu_ring_alloc(struct loonggpu_ring *ring, unsigned ndw,
			enum loonggpu_emit_owner owner);
struct dma_fence *loonggpu_ring_credit_fence(struct loonggpu_ring *ring);
/* Test wrappers acquire a drained scheduler and keep lock_reset held until
 * completion. Recovery may lend its already parked ring to its own task. */
int loonggpu_ring_test_begin(struct loonggpu_ring *ring);
void loonggpu_ring_test_end(struct loonggpu_ring *ring, int lease);
int loonggpu_ring_direct_enter(struct loonggpu_ring *ring);
void loonggpu_ring_direct_exit(struct loonggpu_ring *ring);
int loonggpu_ring_test_ring(struct loonggpu_ring *ring);
int loonggpu_ring_test_ib(struct loonggpu_ring *ring, long timeout);
int loonggpu_ring_test_xdma(struct loonggpu_ring *ring, long timeout);
int loonggpu_ring_test_bpipe(struct loonggpu_ring *ring, long timeout);
int loonggpu_ring_test_cs(struct loonggpu_ring *ring, long timeout);
int loonggpu_ring_test_tl_ib(struct loonggpu_ring *ring, long timeout);
void loonggpu_ring_insert_nop(struct loonggpu_ring *ring, uint32_t count);
void loonggpu_ring_generic_pad_ib(struct loonggpu_ring *ring, struct loonggpu_ib *ib);
int loonggpu_ring_commit(struct loonggpu_ring *ring);
void loonggpu_ring_undo(struct loonggpu_ring *ring);
void loonggpu_ring_priority_get(struct loonggpu_ring *ring,
			      enum drm_sched_priority priority);
void loonggpu_ring_priority_put(struct loonggpu_ring *ring,
			      enum drm_sched_priority priority);
int loonggpu_ring_init(struct loonggpu_device *adev, struct loonggpu_ring *ring,
		     unsigned ring_size, struct loonggpu_irq_src *irq_src,
		     unsigned irq_type);
void loonggpu_ring_fini(struct loonggpu_ring *ring);
int loonggpu_ring_lru_get(struct loonggpu_device *adev, int type,
			int *blacklist, int num_blacklist,
			bool lru_pipe_order, struct loonggpu_ring **ring);
void loonggpu_ring_lru_touch(struct loonggpu_device *adev, struct loonggpu_ring *ring);
void loonggpu_ring_emit_reg_write_reg_wait_helper(struct loonggpu_ring *ring,
						uint32_t reg0, uint32_t val0,
						uint32_t reg1, uint32_t val1);
void loonggpu_ring_dump_stuck(struct loonggpu_ring *ring, u32 seq);
void loonggpu_ring_stuck_watch(struct work_struct *work);

static inline void loonggpu_ring_clear_ring(struct loonggpu_ring *ring)
{
	int i = 0;
	while (i <= ring->buf_mask)
		ring->ring[i++] = ring->funcs->nop;

}

static inline void loonggpu_ring_write(struct loonggpu_ring *ring, uint32_t v)
{
	if (WARN_ON_ONCE(READ_ONCE(ring->frame_owner) != current))
		return;
	/*
	 * Fail closed.  The dwords past the budget loonggpu_ring_alloc() handed
	 * out were never reserved, and the ring is ordered by wptr alone, so a
	 * dword written there could corrupt another frame.  Drop the dword and
	 * let checked commit return an immediate error; no staged bytes or fence
	 * become visible to the GPU on overflow.
	 */
	if (unlikely(ring->count_dw <= 0)) {
		ring->overflow_dw++;
		return;
	}
	ring->frame_dw[ring->frame_used++] = v;
	ring->wptr++;
	ring->wptr &= ring->ptr_mask;
	ring->count_dw--;
}

static inline void loonggpu_ring_write_multiple(struct loonggpu_ring *ring,
					      void *src, int count_dw)
{
	if (WARN_ON_ONCE(READ_ONCE(ring->frame_owner) != current))
		return;
	/* Same rule as loonggpu_ring_write(): a multiple either fits as a whole
	 * or is dropped, so no half-written packet can reach the ring. */
	if (unlikely(count_dw < 0 || ring->count_dw < count_dw)) {
		ring->overflow_dw += count_dw > 0 ? count_dw : 1;
		return;
	}
	if (!count_dw)
		return;
	memcpy(ring->frame_dw + ring->frame_used, src,
	       (size_t)count_dw * sizeof(u32));
	ring->frame_used += count_dw;

	ring->wptr += count_dw;
	ring->wptr &= ring->ptr_mask;
	ring->count_dw -= count_dw;
}

#endif /* __LOONGGPU_RING_H__ */
