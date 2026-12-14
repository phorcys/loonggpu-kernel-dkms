/* SPDX-License-Identifier: MIT */
/*
 * LG2XX command ring: one kernel-owned ring per engine type, bound into the
 * pipe with ICMD32 BGQ/BCQ and kicked by writing CB_WPTR.
 *
 * The ring is a queue of SCMD32 packets; the kernel builds them, the firmware
 * consumes them.  The kernel never parses a user IB payload.
 * Source: spec/hardware/lg200-cmd-port.yaml.
 */
#ifndef _LOONGGPU_RING_H_
#define _LOONGGPU_RING_H_

#include <linux/atomic.h>
#include <linux/mutex.h>
#include <linux/types.h>
#include <linux/wait.h>
#include <linux/workqueue.h>

#include "loonggpu_fence.h"

struct loonggpu_bo;
struct loonggpu_device;

#define LOONGGPU_RING_SIZE	(2 * 1024)
/* Upper bound for the ring_size_kb parameter (the multiply below must not wrap). */
#define LOONGGPU_RING_SIZE_MAX_KB	4096u
/* Bring-up switch: ring size override, in KiB (0 = the fixed default). */
extern unsigned int loonggpu_ring_size_kb;
/* Bring-up switch: copy a job's IB dwords into the ring instead of dispatching. */
extern bool loonggpu_ring_inline_ib;
/* Bring-up switch: run the per-VMID translation self test after hw_init. */
extern bool loonggpu_vmid_test;
/* Bring-up switch: dispatch an IB through VMID 1 and check what it wrote. */
extern bool loonggpu_ib_test;
#define LOONGGPU_RING_MIN_DW	64

enum loonggpu_ring_type {
	LOONGGPU_RING_GPIPE,
	LOONGGPU_RING_CPIPE,
	LOONGGPU_RING_BPIPE,
	LOONGGPU_RING_XDMA,
	LOONGGPU_RING_COUNT,
};

/* Firmware command-port and frame contracts, indexed by kernel ring ID.
 * vm_bind_type is the SCMD32 namespace. CPIPE maps through HIQ instead.
 */
struct loonggpu_ring_desc {
	const char *name;
	u32 wptr, rptr, mop;
	int vm_bind_type;
	u32 align_dw;
	bool mq_timeout;
};

extern const struct loonggpu_ring_desc lg200_rings[LOONGGPU_RING_COUNT];

/*
 * One submitted job's completion fallback.
 *
 * The IH is the normal completion path.  It is the *only* one today, so a lost
 * interrupt on a healthy engine used to end in the scheduler timeout and a full
 * engine reset.  The fence writeback word (WB32) is written before the INTR
 * packet, so a single bounded read of it after submission tells "the interrupt
 * was lost" (word advanced) apart from "the engine did not execute the
 * writeback" (word stale, leave it to the timeout + reset path).
 *
 * The structure is embedded in the job and its reference on @fence is dropped
 * by loonggpu_ring_fence_fallback_cancel() (job free) or _fini() (ring
 * teardown); both are serialised against the work by cancel_delayed_work_sync().
 */
struct loonggpu_fence_fallback {
	struct delayed_work work;
	struct loonggpu_ring *ring;
	struct dma_fence *fence;	/* the job's ring fence, reference held */
	struct list_head node;		/* in ring->fence_fallback_jobs */
	bool armed;
};

struct loonggpu_ring {
	struct loonggpu_device *adev;
	struct loonggpu_bo *bo;
	u32 *ring;
	u64 gpu_addr;
	u32 size_dw;
	u32 wptr;
	u32 rptr;

	/* Frames are staged here and committed in one piece: a submission that
	 * fails half-way must not publish a truncated command stream. */
	u32 *frame;
	u32 frame_dw;
	u32 frame_size_dw;

	/* Frames that did not fit: a non-zero count means the ring wrapped
	 * faster than the pipe consumed it. */
	u32 overflow_count;
	enum loonggpu_ring_type type;
	struct mutex emit_lock;
	bool ready;
	bool bound; /* Firmware may own the BO, even after a missing bind reply. */

	/* Fence writeback: one word the firmware writes, plus the fences. */
	struct loonggpu_bo *wb_bo;
	u32 *wb;
	u64 wb_gpu_addr;
	u32 probe_seq; /* XDMA reset/resume writeback sequence */
	struct loonggpu_fence_driver fence_drv;
	struct delayed_work fence_work;
	bool fence_stopped;
	struct wait_queue_head fence_wait;

	/* Armed per-job completion fallbacks; see struct loonggpu_fence_fallback. */
	struct list_head fence_fallback_jobs;
	spinlock_t fence_fallback_lock;
	/* Serialises the check-and-complete body of the fallback works. */
	struct mutex fence_fallback_mutex;
	/* Jobs the fallback had to complete because the IH did not arrive. */
	atomic_t fence_fallback_count;
};

const char *loonggpu_ring_name(const struct loonggpu_ring *ring);

int loonggpu_ring_init(struct loonggpu_device *adev, struct loonggpu_ring *ring,
		       enum loonggpu_ring_type type);
void loonggpu_ring_fini(struct loonggpu_ring *ring);
void loonggpu_ring_quiesce(struct loonggpu_ring *ring);
int loonggpu_ring_test(struct loonggpu_ring *ring, bool diagnostic);

/*
 * Does the engine still fetch from this ring?  Checks publication and consumption
 * of one frame, including a fresh writeback on XDMA; used after a reset, where a microcode reload
 * alone does not prove the front-end is alive.
 */
bool loonggpu_ring_probe_alive(struct loonggpu_ring *ring);

/* Bring-up: does VMID 1 translate a client VA?  Maps one page into a fresh
 * three-level table, installs it, and writes a word through the VA. */
int loonggpu_ring_test_vmid(struct loonggpu_ring *ring);
/* Bring-up: does an IB fetched through VMID 1 run?  Maps an IB and a result
 * page, dispatches the IB, and reads back the word it wrote. */
int loonggpu_ring_test_ib_vmid(struct loonggpu_ring *ring);

/* Bind the ring into the pipe (UBGQ/BGQ/BCQ + GQSZ) and reset both pointers. */
int loonggpu_ring_enable(struct loonggpu_ring *ring);
/* Failure keeps bound set; success is queue detach, not native DMA drain. */
int loonggpu_ring_disable(struct loonggpu_ring *ring);

/* Copy @count dwords of SCMD32 into the ring; caller holds emit_lock. */
int loonggpu_ring_emit(struct loonggpu_ring *ring, const u32 *dw, u32 count);
/* Check room for @count additional staged dwords, including final padding.
 * Caller holds emit_lock and reset access until emission/kick or undo. EAGAIN
 * permits dropping producer locks before a retry, which must recheck capacity.
 * No wait or staging; success is not execution completion or DMA retirement. */
int loonggpu_ring_check_space(struct loonggpu_ring *ring, u32 count);
void loonggpu_ring_undo(struct loonggpu_ring *ring);
void loonggpu_ring_kick(struct loonggpu_ring *ring);
bool loonggpu_ring_kick_checked(struct loonggpu_ring *ring);
u32 loonggpu_ring_get_rptr(struct loonggpu_ring *ring);

/* Emit one indirect buffer: VMID + IB (address + dword length). */
int loonggpu_ring_emit_ib(struct loonggpu_ring *ring, u64 ib_addr,
			  u32 length_dw, u32 vmid);
/* Emit the fence writeback: VMID + WB32(address, seq) + DBAR. */
int loonggpu_ring_emit_fence(struct loonggpu_ring *ring, u32 seq);
/* Emit a WREG packet (register, value): used for the MMU PGD base and flush. */
int loonggpu_ring_emit_wreg(struct loonggpu_ring *ring, u32 reg, u32 value);
/*
 * Associate a VMID with a PASID in the firmware's tables (SCMD32 VM_BIND,
 * vendor mmu_emit_pasid_mapping()).  The command processor needs the
 * association before it fetches an IB through that VMID's page directory.
 */
int loonggpu_ring_emit_vm_bind(struct loonggpu_ring *ring, u32 vmid, u32 pasid);
/* Sequence the engine wrote into the writeback word (its completion record). */
u32 loonggpu_ring_fence_seq(struct loonggpu_ring *ring);
/*
 * Wait for armed fence writebacks with emit_lock held and reset excluded.
 * This does not establish retirement of unfenced commands or native DMA.
 */
int loonggpu_ring_wait_idle(struct loonggpu_ring *ring, unsigned int timeout_ms);

/*
 * Completion fallback.  Arm after the job's frame was published; the check is
 * one-shot and bounded, and never replaces the timeout/reset path for a job
 * whose writeback word did not advance.
 */
void loonggpu_ring_fence_fallback_arm(struct loonggpu_ring *ring,
				      struct loonggpu_fence_fallback *fallback,
				      struct dma_fence *fence);
/* Cancel a job's fallback and drop its fence reference (job free path). */
void loonggpu_ring_fence_fallback_cancel(struct loonggpu_fence_fallback *fallback);
/* Cancel every armed fallback of the ring; called from loonggpu_ring_fini(). */
void loonggpu_ring_fence_fallback_fini(struct loonggpu_ring *ring);

#endif /* _LOONGGPU_RING_H_ */
