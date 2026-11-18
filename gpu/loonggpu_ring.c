// SPDX-License-Identifier: MIT
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/log2.h>
#include <linux/string.h>

#include "loonggpu_cmd.h"
#include <linux/timer.h>
#include <drm/ttm/ttm_tt.h>

#include "loonggpu_drv.h"
#include "loonggpu_pte.h"
#include "loonggpu_mmu.h"
#include "loonggpu_fence.h"
#include "loonggpu_fwq.h"
#include "loonggpu_reset.h"
#include "loonggpu_ring.h"
#include "loonggpu_scmd.h"
#include "loonggpu_ttm.h"

/* Bring-up: check per-VMID translation with a writeback through a client VA. */
bool loonggpu_vmid_test;
module_param_named(vmid_test, loonggpu_vmid_test, bool, 0444);
MODULE_PARM_DESC(vmid_test,
		 "bring-up: map a page into VMID 1's tables and write one word through it");

/* Bring-up: check that an indirect buffer fetched through a client VMID runs. */
bool loonggpu_ib_test;
module_param_named(ib_test, loonggpu_ib_test, bool, 0444);
MODULE_PARM_DESC(ib_test,
		 "bring-up: dispatch an IB through VMID 1 and read back what it wrote");

/* A/B: zero the ring pointers before the bind instead of after it. */
static bool loonggpu_ring_zero_before_bind;
module_param_named(zero_before_bind, loonggpu_ring_zero_before_bind, bool, 0444);
MODULE_PARM_DESC(zero_before_bind,
		 "zero CB_WPTR/CB_RPTR before the queue bind instead of after");

static bool loonggpu_bgq_phys;
module_param_named(bgq_phys, loonggpu_bgq_phys, bool, 0444);
MODULE_PARM_DESC(bgq_phys, "program BGQ and WB32 with physical page addresses");

static bool loonggpu_pin_ring_enable = true;
module_param_named(pin_ring, loonggpu_pin_ring_enable, bool, 0444);
MODULE_PARM_DESC(pin_ring, "pin the ring and writeback BOs");

static bool loonggpu_iova_probe;
module_param_named(iova_probe, loonggpu_iova_probe, bool, 0444);
MODULE_PARM_DESC(iova_probe, "map one ring page, print IOVA vs phys, unmap again");

static bool loonggpu_dma_sync_enable = true;
module_param_named(dma_sync, loonggpu_dma_sync_enable, bool, 0444);
MODULE_PARM_DESC(dma_sync, "sync ring/writeback pages around device access");

/*
 * The SCMD32 NOP/INTR probes are bring-up diagnostics, not part of the
 * production ring gate.  On LG200 firmware a direct INTR packet can assert
 * the PCI INTx line without depositing an IH vector.  Running that sequence
 * during probe therefore creates a level IRQ which the shared handler cannot
 * attribute and the kernel eventually disables as spurious.  Keep the
 * probes available for an explicitly requested hardware campaign, but make
 * the safe WB32 execution check the default.
 */
static bool loonggpu_ring_test_interrupts;
module_param_named(ring_test_interrupts, loonggpu_ring_test_interrupts, bool,
			   0444);
MODULE_PARM_DESC(ring_test_interrupts,
			 "run the optional NOP/INTR/IB ring interrupt probes");

/*
 * Delay of the per-job completion fallback (see struct loonggpu_fence_fallback
 * in loonggpu_ring.h).  The IH completes a healthy job within microseconds; a
 * value well below the job timeout (loonggpu.job_timeout_ms, 5 s by default)
 * separates "the interrupt was lost" from "the engine is not executing the
 * writeback at all".
 */
static unsigned int loonggpu_fence_fallback_ms;
module_param_named(fence_fallback_ms, loonggpu_fence_fallback_ms, uint, 0444);
MODULE_PARM_DESC(fence_fallback_ms,
		 "one-shot writeback completion fallback delay in ms (0 = off, clamped 0..1000)");

/*
 * CPIPE/BCQ bring-up experiment, off by default.
 *
 * The vendor CPIPE kernel ring is the KCD HIQ, and that ring carries the KCD
 * packet set (MAP_PROCESS 0xE0, MAP_QUEUE 0xE2, UNMAP_QUEUE 0xE3, WB64 0x11,
 * DOORBELL 0xE4), never the GPIPE-style VMID/IB/WB32/INTR frames this driver
 * emits.  ring_test_wb64 replaces the legacy self test with a single HIQ-shaped
 * frame so the result separates "the pipe does not consume the ring" from "the
 * pipe consumes the ring but only executes the KCD packet set".
 * ring_test_map_process prepends MAP_PROCESS(pasid 0, pgd = kernel GART table
 * address), the packet the vendor sends before a queue may be consumed.
 */
/*
 * Bring-up switches for the indirect-buffer path.  The client's draw state is
 * submitted as an IB; ring_inline_ib copies those dwords inline into the ring
 * instead, which separates "the pipe executes the state record" from "the pipe
 * dispatches an indirect buffer".  A draw record is 528 dwords, so inlining
 * needs a ring larger than the 2 KiB default.
 */
bool loonggpu_ring_inline_ib;
module_param_named(ring_inline_ib, loonggpu_ring_inline_ib, bool, 0644);
MODULE_PARM_DESC(ring_inline_ib,
		 "copy a job's IB dwords into the ring instead of dispatching it");

unsigned int loonggpu_ring_size_kb;
module_param_named(ring_size_kb, loonggpu_ring_size_kb, uint, 0644);
MODULE_PARM_DESC(ring_size_kb, "ring size in KiB (0 = the 2 KiB default)");

static bool loonggpu_ring_test_wb64;
module_param_named(ring_test_wb64, loonggpu_ring_test_wb64, bool, 0444);
MODULE_PARM_DESC(ring_test_wb64,
		 "ring self test: send a WB64 HIQ frame instead of the legacy WB32 sequence");

static bool loonggpu_ring_test_map_process;
module_param_named(ring_test_map_process, loonggpu_ring_test_map_process, bool, 0444);
MODULE_PARM_DESC(ring_test_map_process,
		 "ring self test: precede the WB64 frame with MAP_PROCESS (pasid 0, kernel GART pgd)");

/* ICMD32: the index command word the command port executes. */
#define LOONGGPU_ICMD32(mop, sop)	(((mop) & 0xFFu) | (((sop) & 0xFFu) << 8))

/* The prototype's gfx resume sends CSYNC before touching the ring. */
#define LOONGGPU_MOP_SYNC		5
#define LOONGGPU_SOP_SYNC_CSYNC	3

/* LG200 ICMD queue ports; MMIO offsets are in bytes. */
struct loonggpu_ring_desc {
	const char *name;
	u32 wptr, rptr, mop;
};

static const struct loonggpu_ring_desc loonggpu_ring_descs[] = {
	[LOONGGPU_RING_GPIPE] = { "gpipe", 0x18, 0x1c, 1 },
	[LOONGGPU_RING_CPIPE] = { "cpipe", 0x38, 0x3c, 3 },
	[LOONGGPU_RING_BPIPE] = { "bpipe", 0x30, 0x34, 2 },
	[LOONGGPU_RING_XDMA] = { "xdma", 0x20, 0x24, 4 },
};

const char *loonggpu_ring_name(const struct loonggpu_ring *ring)
{
	return loonggpu_ring_descs[ring->type].name;
}

/*
 * Bring-up experiment: occupy low GTT addresses before the ring is created so
 * the ring's GPU address is not 0.  Vendor allocates kernel BOs through its own
 * GTT manager and they never land on 0; if the pipe rejects a queue bound at
 * address 0 this switch isolates that.
 */
static uint loonggpu_ring_gtt_pad_kb;
module_param_named(ring_gtt_pad_kb, loonggpu_ring_gtt_pad_kb, uint, 0444);
MODULE_PARM_DESC(ring_gtt_pad_kb, "occupy this many KiB of GTT before the ring");

static u32 loonggpu_ring_wptr_reg(const struct loonggpu_ring *ring)
{
	return loonggpu_ring_descs[ring->type].wptr;
}

static u32 loonggpu_ring_rptr_reg(const struct loonggpu_ring *ring)
{
	return loonggpu_ring_descs[ring->type].rptr;
}

static u32 loonggpu_ring_bind_cmd(const struct loonggpu_ring *ring)
{
	return LOONGGPU_ICMD32(loonggpu_ring_descs[ring->type].mop, 1);
}

static u32 loonggpu_ring_unbind_cmd(const struct loonggpu_ring *ring)
{
	return LOONGGPU_ICMD32(loonggpu_ring_descs[ring->type].mop, 3);
}

static u32 loonggpu_ring_size_cmd(const struct loonggpu_ring *ring)
{
	return LOONGGPU_ICMD32(loonggpu_ring_descs[ring->type].mop, 2);
}

/*
 * SCMD32 VM_BIND uses the vendor loonggpu_ring_type namespace, not our local
 * ring indexes. The vendor enum has GFX=0, BPIPE=1, XDMA=4. No CPIPE entry:
 * CPIPE uses the KCD/HIQ process mapping protocol, which is a separate path.
 */
static int loonggpu_ring_vm_bind_type(const struct loonggpu_ring *ring)
{
	switch (ring->type) {
	case LOONGGPU_RING_GPIPE:
		return 0;
	case LOONGGPU_RING_BPIPE:
		return 1;
	case LOONGGPU_RING_XDMA:
		return 4;
	default:
		return -EOPNOTSUPP;
	}
}

static void loonggpu_ring_fence_work(struct work_struct *work);

int loonggpu_ring_init(struct loonggpu_device *adev, struct loonggpu_ring *ring,
		       enum loonggpu_ring_type type)
{
	struct loonggpu_bo *bo;
	int ret;

	if ((unsigned int)type >= ARRAY_SIZE(loonggpu_ring_descs))
		return -EINVAL;

	memset(ring, 0, sizeof(*ring));
	ring->adev = adev;
	ring->type = type;
	/*
	 * Cap the parameter before the multiply: ring_size_kb * 1024 overflows a
	 * u32 above 4 MiB, and a wrapped size is exactly the kind of value the
	 * mask check below cannot reason about.
	 */
	if (loonggpu_ring_size_kb > LOONGGPU_RING_SIZE_MAX_KB) {
		dev_warn(adev->drm.dev,
			 "ring_size_kb=%u is above the supported %u KiB, using the default\n",
			 loonggpu_ring_size_kb, LOONGGPU_RING_SIZE_MAX_KB);
		loonggpu_ring_size_kb = 0;
	}
	ring->size_dw = (loonggpu_ring_size_kb ?
			 loonggpu_ring_size_kb * 1024 : LOONGGPU_RING_SIZE) /
			sizeof(u32);
	/*
	 * The ring is circular and its occupancy is computed with a mask over
	 * the dword count, so a size that is not a power of two silently drops
	 * the wrap and lets the driver overwrite commands the pipe has not
	 * executed yet.  Refuse the parameter instead of running with it.
	 */
	if (!ring->size_dw || (ring->size_dw & (ring->size_dw - 1))) {
		dev_warn(adev->drm.dev,
			 "ring_size_kb=%u is not a power of two in dwords, using the default\n",
			 loonggpu_ring_size_kb);
		ring->size_dw = LOONGGPU_RING_SIZE / sizeof(u32);
	}
	mutex_init(&ring->emit_lock);
	INIT_LIST_HEAD(&ring->fence_fallback_jobs);
	spin_lock_init(&ring->fence_fallback_lock);
	mutex_init(&ring->fence_fallback_mutex);
	atomic_set(&ring->fence_fallback_count, 0);

	ring->frame = kvcalloc(ring->size_dw, sizeof(u32), GFP_KERNEL);
	if (!ring->frame)
		return -ENOMEM;
	ring->frame_size_dw = ring->size_dw;

	/*
	 * The prototype puts the ring in GTT, not VRAM: the pipe fetches the
	 * queue from the GART aperture (GPU address 0 for this part), and a ring
	 * left in the VRAM carveout is never consumed.  Writeback lives there
	 * for the same reason.
	 */
	/*
	 * Two pages even though the ring itself is 2 KiB: a BO no larger than
	 * one page is placed TOPDOWN and lands at the top of the GART window.
	 * Keep both kernel buffers in the low part of the aperture.
	 */
	bo = loonggpu_bo_create(adev, max_t(u64, 2 * LOONGGPU_PAGE_SIZE,
					   ring->size_dw * sizeof(u32)),
				LOONGGPU_PAGE_SIZE,
				LOONGGPU_GEM_DOMAIN_GART);
	if (IS_ERR(bo)) {
		ret = PTR_ERR(bo);
		goto err_frame;
	}

	/*
	 * Pin before mapping.  ttm_bo_pin() may validate (and therefore move)
	 * the BO; a kmap taken before it would then keep pointing at the old
	 * pages while the GART entries name the new ones - the pipe reads NOPs
	 * from the new pages and never executes the frame the CPU wrote.
	 */
	if (loonggpu_pin_ring_enable && loonggpu_bo_pin(bo))
		dev_warn(adev->drm.dev, "ring: pinning the ring buffer failed\n");

	ret = loonggpu_bo_kmap_noresv(bo);
	if (ret) {
		loonggpu_bo_free(bo);
		goto err_frame;
	}
	/*
	 * The ring's CPU pointer stays valid for the ring's whole life: every
	 * emit writes through it, so unmapping here would leave ring->ring
	 * dangling (loonggpu_bo_kunmap() clears bo->kptr).
	 */
	memset(bo->kptr, 0, bo->size);

	ring->bo = bo;
	ring->ring = bo->kptr;
	ring->gpu_addr = loonggpu_bo_gpu_offset(bo);
	/*
	 * 0 is a legal GPU offset once the carveout starts at a discovered base.
	 * What must hold is that the BO actually got backing memory: without a
	 * resource the address below is meaningless even if it looks non-zero.
	 */
	if (!ring->bo->tbo.resource) {
		loonggpu_bo_free(bo);
		ring->bo = NULL;
		ring->ring = NULL;
		ret = -ENOMEM;
		goto err_frame;
	}

	/*
	 * Two pages: a single-page BO is placed TOPDOWN and lands at the top of
	 * the GART window, which is the last entry the DIR_CTRL geometry covers.
	 * Keep the writeback word low instead.
	 */
	bo = loonggpu_bo_create(adev, 2 * LOONGGPU_PAGE_SIZE, LOONGGPU_PAGE_SIZE,
				LOONGGPU_GEM_DOMAIN_GART);
	if (IS_ERR(bo)) {
		loonggpu_bo_free(ring->bo);
		ring->bo = NULL;
		return PTR_ERR(bo);
	}
	if (loonggpu_pin_ring_enable && loonggpu_bo_pin(bo))
		dev_warn(adev->drm.dev, "ring: pinning the wb buffer failed\n");

	ret = loonggpu_bo_kmap_noresv(bo);
	if (ret) {
		loonggpu_bo_free(bo);
		loonggpu_bo_free(ring->bo);
		ring->bo = NULL;
		return ret;
	}
	memset(bo->kptr, 0, 2 * LOONGGPU_PAGE_SIZE);

	ring->wb_bo = bo;
	ring->wb = bo->kptr;
	ring->wb_gpu_addr = loonggpu_bo_gpu_offset(bo);
	if (!ring->wb_bo->tbo.resource) {
		loonggpu_bo_free(bo);
		loonggpu_bo_free(ring->bo);
		ring->wb_bo = NULL;
		ring->wb = NULL;
		ring->bo = NULL;
		ring->ring = NULL;
		return -ENOMEM;
	}

	/*
	 * Bind both GTT buffers into the GART here: TTM placed them in the GTT
	 * without calling the driver's move callback, so relying on that path
	 * leaves the table entries zero and the pipe fetches NOPs from the USAFE
	 * safe page (hardware: CB_RPTR advanced, WB32 never executed).
	 */
	ret = loonggpu_bo_bind_gart(ring->bo);
	if (ret) {
		dev_err(adev->drm.dev,
			"ring: GART bind of the ring buffer failed: %d\n", ret);
		loonggpu_bo_free(ring->wb_bo);
		loonggpu_bo_free(ring->bo);
		ring->bo = NULL;
		ring->ring = NULL;
		ring->wb_bo = NULL;
		ring->wb = NULL;
		return ret;
	}
	ret = loonggpu_bo_bind_gart(ring->wb_bo);
	if (ret) {
		dev_err(adev->drm.dev,
			"ring: GART bind of the writeback buffer failed: %d\n", ret);
		loonggpu_bo_free(ring->wb_bo);
		loonggpu_bo_free(ring->bo);
		ring->bo = NULL;
		ring->ring = NULL;
		ring->wb_bo = NULL;
		ring->wb = NULL;
		return ret;
	}

	/*
	 * The walker may have cached the previous (zero/USAFE) translation for
	 * these addresses; the prototype invalidates tlb after changing gart
	 * entries, and without it the pipe keeps reading the safe page.
	 */
	loonggpu_mmu_flush_all(adev);

	ret = loonggpu_fence_driver_init(ring);
	if (ret) {
		loonggpu_bo_free(ring->wb_bo);
		loonggpu_bo_free(ring->bo);
		ring->bo = NULL;
		return ret;
	}

	ring->fence_stopped = false;
	INIT_DELAYED_WORK(&ring->fence_work, loonggpu_ring_fence_work);
	init_waitqueue_head(&ring->fence_wait);

	return 0;

err_frame:
	mutex_destroy(&ring->emit_lock);
	kvfree(ring->frame);
	ring->frame = NULL;
	return ret;
}

/*
 * Fence completion used to be polled by this work every 5 ms.  On a
 * submission whose fence never completed, the work re-armed from under
 * cancel_delayed_work_sync() and kept running after the module was unloaded
 * (ftrace: a timer queued it with a func that was already a data address),
 * which oopsed and could hang the machine.  Until completion is driven by the
 * end-of-pipe interrupt, the work is not scheduled at all: callers that wait
 * process the writeback synchronously.
 */
static void loonggpu_ring_fence_work(struct work_struct *work)
{
	struct delayed_work *dwork = to_delayed_work(work);
	struct loonggpu_ring *ring =
		container_of(dwork, struct loonggpu_ring, fence_work);

	{
		u32 target = READ_ONCE(ring->fence_drv.sync_seq);
		unsigned int i;

		for (i = 0; i < 2000; i++) {
			loonggpu_fence_process(ring);
			if (!target ||
			    (s32)(atomic_read(&ring->fence_drv.last_seq) -
				  target) >= 0)
				break;
			usleep_range(100, 200);
		}
	}

	if (READ_ONCE(ring->fence_stopped))
		return;

	wake_up_all(&ring->fence_wait);
}

/* ---------------------------------------------------------------- */
/* Per-job completion fallback (lost IH interrupt, healthy engine)  */
/* ---------------------------------------------------------------- */

/*
 * One-shot completion check for one submitted job.
 *
 * The ring frame writes the fence sequence with WB32 *before* the INTR packet,
 * so a healthy engine has already advanced the writeback word when the
 * interrupt is lost.  That word is the same authority the IH uses: if it reached
 * the job's sequence, the fences are signalled exactly as the interrupt path
 * would signal them.  If the word did not advance, the engine itself is not
 * making progress, so this does nothing and the scheduler timeout + engine reset
 * remains the last resort.
 */
static void loonggpu_ring_fence_fallback_work(struct work_struct *work)
{
	struct loonggpu_fence_fallback *fallback =
		container_of(to_delayed_work(work),
			     struct loonggpu_fence_fallback, work);
	struct loonggpu_ring *ring = fallback->ring;
	struct loonggpu_fence *fence;
	u32 target, wb;

	if (!READ_ONCE(fallback->armed) || !fallback->fence)
		return;
	/* Teardown started: the writeback buffer is about to go away. */
	if (READ_ONCE(ring->fence_stopped))
		return;
	/* The IH won: this is the normal case. */
	if (dma_fence_is_signaled(fallback->fence))
		return;
	/*
	 * During a reset the timeout path force-completes this ring's fence list
	 * (force_complete() now takes the same process_lock, so the race itself is
	 * gone); skipping here is only an optimisation that avoids a pointless
	 * process() call on a ring that is being recovered.
	 */
	if (loonggpu_reset_in_progress(ring->adev))
		return;

	/*
	 * Works of several jobs can expire together; the first one to see the
	 * advanced writeback word completes every fence it covers.  Serialise the
	 * check and the completion so the second one observes the fences already
	 * signalled: one lost interrupt then produces one warning and one count.
	 */
	mutex_lock(&ring->fence_fallback_mutex);

	if (!READ_ONCE(fallback->armed) || !fallback->fence ||
	    READ_ONCE(ring->fence_stopped) ||
	    dma_fence_is_signaled(fallback->fence)) {
		mutex_unlock(&ring->fence_fallback_mutex);
		return;
	}

	fence = to_loonggpu_fence(fallback->fence);
	target = fence->seqno;
	if (!ring->fence_drv.cpu_addr) {
		mutex_unlock(&ring->fence_fallback_mutex);
		return;
	}

	wb = le32_to_cpu(READ_ONCE(*ring->fence_drv.cpu_addr));
	if ((s32)(wb - target) < 0) {
		mutex_unlock(&ring->fence_fallback_mutex);
		return;
	}

	atomic_inc(&ring->fence_fallback_count);
	dev_warn_ratelimited(ring->adev->drm.dev,
			     "%s: job seq %u completed by fence-poll fallback (IH missed)\n",
			     loonggpu_ring_name(ring),
			     target);

	/*
	 * fence_process() takes the fence driver's own irq-safe process_lock, so
	 * it is safe from this workqueue context and serialises against the IH
	 * and the timeout/reset path (fence-fallback-review P1-1).
	 */
	loonggpu_fence_process(ring);

	mutex_unlock(&ring->fence_fallback_mutex);
}

void loonggpu_ring_fence_fallback_arm(struct loonggpu_ring *ring,
				      struct loonggpu_fence_fallback *fallback,
				      struct dma_fence *fence)
{
	unsigned long flags;
	unsigned int ms;

	fallback->ring = ring;
	fallback->fence = dma_fence_get(fence);
	INIT_LIST_HEAD(&fallback->node);
	INIT_DELAYED_WORK(&fallback->work, loonggpu_ring_fence_fallback_work);
	fallback->armed = true;

	spin_lock_irqsave(&ring->fence_fallback_lock, flags);
	list_add_tail(&fallback->node, &ring->fence_fallback_jobs);
	spin_unlock_irqrestore(&ring->fence_fallback_lock, flags);

	/*
	 * 0 disables the fallback (the default until fence-fallback-review's
	 * P2 items are addressed): the job then relies on the IH and the
	 * existing timeout/reset path.  A stopped ring never schedules work.
	 */
	ms = clamp_val(loonggpu_fence_fallback_ms, 0, 1000);
	if (ms && !READ_ONCE(ring->fence_stopped))
		schedule_delayed_work(&fallback->work, msecs_to_jiffies(ms));
}

void loonggpu_ring_fence_fallback_cancel(struct loonggpu_fence_fallback *fallback)
{
	struct loonggpu_ring *ring = fallback->ring;
	unsigned long flags;

	if (!READ_ONCE(fallback->armed))
		return;

	/*
	 * The work must not run after the job (and this structure) is freed.
	 * cancel_delayed_work_sync() also waits for a work that is already
	 * running, so the fence reference can be dropped only afterwards.
	 */
	fallback->armed = false;
	cancel_delayed_work_sync(&fallback->work);

	spin_lock_irqsave(&ring->fence_fallback_lock, flags);
	list_del_init(&fallback->node);
	spin_unlock_irqrestore(&ring->fence_fallback_lock, flags);

	dma_fence_put(fallback->fence);
	fallback->fence = NULL;
}

void loonggpu_ring_fence_fallback_fini(struct loonggpu_ring *ring)
{
	struct loonggpu_fence_fallback *fallback, *tmp;
	unsigned long flags;
	LIST_HEAD(drain);

	/*
	 * loonggpu_ring_fini() runs after loonggpu_sched_fini() (drmm action
	 * order in loonggpu_main.c), which cancels the scheduler's
	 * run_job/free_job work items, so no job can be freed underneath this
	 * drain.  Cancel every armed work before ring_fini frees the writeback
	 * buffer that the work reads.
	 */
	spin_lock_irqsave(&ring->fence_fallback_lock, flags);
	list_splice_init(&ring->fence_fallback_jobs, &drain);
	spin_unlock_irqrestore(&ring->fence_fallback_lock, flags);

	list_for_each_entry_safe(fallback, tmp, &drain, node) {
		cancel_delayed_work_sync(&fallback->work);
		list_del_init(&fallback->node);
		fallback->armed = false;
		/*
		 * The reference is owned by this structure from arm time, and the
		 * work never drops it: either cancel path drops it exactly once.
		 */
		dma_fence_put(fallback->fence);
		fallback->fence = NULL;
	}
}

/*
 * HIQ-packet-set self test (bring-up experiment, see ring_test_wb64).
 *
 * Frames exactly one KCD HIQ packet sequence into the ring and polls the
 * driver's own writeback page for a WB64 result:
 *
 *   [MAP_PROCESS(pasid 0, pgd = kernel GART table)]   (optional)
 *   WB64(addr = wb, value = 0x12345678c0ffee11)
 *
 * Safety: one frame in our own ring, one 64-bit write into our own writeback
 * page, no fence, no job, no IB; the caller returns immediately afterwards.
 * It cannot wedge a submission path because no submission path is involved.
 */
static int loonggpu_ring_test_hiq(struct loonggpu_ring *ring)
{
	u64 wb_addr = ring->wb_gpu_addr;
	u64 pgd = ring->adev->gart.table_addr;
	u32 frame[15];
	u32 count = 0;
	u32 val_lo = 0, val_hi = 0;
	u32 ih_before, ih_after;
	u32 wptr_reg = loonggpu_ring_wptr_reg(ring);
	u32 rptr_reg = loonggpu_ring_rptr_reg(ring);
	int i, ret;

	if (loonggpu_bgq_phys && ring->wb_bo->tbo.ttm &&
	    ring->wb_bo->tbo.ttm->pages)
		wb_addr = page_to_phys(ring->wb_bo->tbo.ttm->pages[0]);

	if (loonggpu_ring_test_map_process) {
		ret = loonggpu_fwq_emit_map_process(frame, ARRAY_SIZE(frame),
						    0, pgd, 0, 0, 0);
		if (ret < 0)
			return ret;
		count = ret;
	}
	ret = loonggpu_fwq_emit_wb64(frame + count, ARRAY_SIZE(frame) - count,
				     wb_addr, 0x12345678c0ffee11ULL);
	if (ret < 0)
		return ret;
	count += ret;

	ring->wb[0] = 0xCAFEDEAD;
	ring->wb[1] = 0;
	wmb();

	dev_info(ring->adev->drm.dev,
		 "ring_test hiq: %s frame %u dw wb 0x%llx pgd 0x%llx\n",
		 loonggpu_ring_test_map_process ? "MAP_PROCESS+WB64" : "WB64",
		 count, (unsigned long long)wb_addr, (unsigned long long)pgd);

	ih_before = readl(ring->adev->mmio + 0x88);
	mutex_lock(&ring->emit_lock);
	ret = loonggpu_ring_emit(ring, frame, count);
	if (!ret)
		loonggpu_ring_kick(ring);
	mutex_unlock(&ring->emit_lock);
	if (ret)
		return ret;

	for (i = 0; i < 100000; i++) {
		if (ring->wb_bo->tbo.ttm && ring->wb_bo->tbo.ttm->pages) {
			loonggpu_bo_dma_sync(ring->wb_bo, DMA_FROM_DEVICE);
			flush_dcache_page(ring->wb_bo->tbo.ttm->pages[0]);
		}
		val_lo = le32_to_cpu(READ_ONCE(ring->wb[0]));
		val_hi = le32_to_cpu(READ_ONCE(ring->wb[1]));
		if (val_lo == 0xC0FFEE11 && val_hi == 0x12345678)
			break;
		udelay(1);
	}
	ih_after = readl(ring->adev->mmio + 0x88);

	dev_info(ring->adev->drm.dev,
		 "ring_test hiq: wb64 0x%08x%08x ih 0x%08x->0x%08x hw wptr 0x%08x rptr 0x%08x (%d us)\n",
		 val_hi, val_lo, ih_before, ih_after,
		 readl(ring->adev->mmio + wptr_reg),
		 readl(ring->adev->mmio + rptr_reg), i);

	return (val_lo == 0xC0FFEE11 && val_hi == 0x12345678) ? 0 : -ETIMEDOUT;
}

/*
 * Minimal ring self test, copied from the prototype's gfx_ring_test_ring():
 * a single WB32 frame writes a sentinel into the ring's writeback word and the
 * host polls for it.  No VMID, no page-directory programming, no IB - it
 * answers exactly one question: does the pipe execute writeback packets from
 * this ring at all?
 */
/*
 * Per-VMID translation self test (bring-up, vmid_test=1).
 *
 * Answers one question: does the engine translate an address through the page
 * directory installed for VMID 1?  It builds a minimal three-level table for a
 * single client VA, maps the ring's own writeback page at that VA, installs the
 * directory with the exact packet sequence the submission path emits
 * (VM_BIND, WREG PGD, WREG FLUSH) and then writes one word *through the client
 * VA*:
 *
 *   VMID(1)  WB32(0x2000000, magic)  DBAR
 *
 * No indirect buffer is involved, so a failure here is the page table or the
 * directory install, never the IB fetch.  The written page is the writeback
 * buffer itself, so the CPU reads the result directly.
 *
 * Everything this test allocates is freed again and PGD[1] is cleared before
 * returning, so a device that was healthy stays usable.
 */
int loonggpu_ring_test_vmid(struct loonggpu_ring *ring)
{
	struct loonggpu_device *adev = ring->adev;
	struct loonggpu_bo *root = NULL, *mid = NULL, *leaf = NULL;
	const u64 va = 0x2000000ull;
	const u32 magic = 0x5eed1234;
	dma_addr_t wb_dma = 0;
	u64 val = 0;
	int i, ret, bind_type;
	u32 frame[32];
	u32 n = 0;

	if (!READ_ONCE(adev->ih.enabled))
		return -EOPNOTSUPP;

	bind_type = loonggpu_ring_vm_bind_type(ring);
	if (bind_type < 0)
		return bind_type;

	if (!ring->ready || !ring->wb || !ring->wb_bo->tbo.ttm)
		return -ENODEV;

	if (ring->wb_bo->tbo.ttm->dma_address)
		wb_dma = ring->wb_bo->tbo.ttm->dma_address[0];
	if (!wb_dma && ring->wb_bo->tbo.ttm->pages)
		wb_dma = page_to_phys(ring->wb_bo->tbo.ttm->pages[0]);
	if (!wb_dma) {
		dev_err(adev->drm.dev,
			"vmid_test: writeback page has no device address\n");
		return -EINVAL;
	}

	root = loonggpu_bo_create(adev, LOONGGPU_PAGE_SIZE, LOONGGPU_PAGE_SIZE,
				  LOONGGPU_GEM_DOMAIN_VRAM);
	if (IS_ERR(root))
		return PTR_ERR(root);
	mid = loonggpu_bo_create(adev, LOONGGPU_PAGE_SIZE, LOONGGPU_PAGE_SIZE,
				 LOONGGPU_GEM_DOMAIN_VRAM);
	if (IS_ERR(mid)) {
		ret = PTR_ERR(mid);
		mid = NULL;
		goto out;
	}
	leaf = loonggpu_bo_create(adev, LOONGGPU_PAGE_SIZE, LOONGGPU_PAGE_SIZE,
				  LOONGGPU_GEM_DOMAIN_VRAM);
	if (IS_ERR(leaf)) {
		ret = PTR_ERR(leaf);
		leaf = NULL;
		goto out;
	}

	for (i = 0; i < 3; i++) {
		struct loonggpu_bo *bo = i == 0 ? root : (i == 1 ? mid : leaf);

		ret = loonggpu_bo_kmap_noresv(bo);
		if (ret)
			goto out;
		memset(bo->kptr, 0, LOONGGPU_PAGE_SIZE);
		loonggpu_bo_kunmap(bo);
		ret = loonggpu_bo_pin(bo);
		if (ret)
			goto out;
	}

	{
		/* va 0x2000000: dir0[0] -> dir1[1] -> dir2[0] */
		struct loonggpu_bo *bos[3] = { root, mid, leaf };
		unsigned int idx[3] = { 0, 1, 0 };
		u64 values[3];

		values[0] = loonggpu_pte_encode(loonggpu_bo_gpu_offset(mid),
						LOONGGPU_PTE_VALID);
		values[1] = loonggpu_pte_encode(loonggpu_bo_gpu_offset(leaf),
						LOONGGPU_PTE_VALID);
		values[2] = loonggpu_pte_encode(wb_dma, LOONGGPU_PTE_VALID |
						LOONGGPU_PTE_WRITEABLE);

		for (i = 0; i < 3; i++) {
			ret = loonggpu_bo_kmap_noresv(bos[i]);
			if (ret)
				goto out;
			loonggpu_bo_write64(bos[i], idx[i], values[i]);
			loonggpu_bo_kunmap(bos[i]);
		}
	}
	wmb();

	dev_info(adev->drm.dev,
		 "vmid_test: va 0x%llx -> wb dma 0x%llx, pd 0x%llx (dir1 0x%llx dir2 0x%llx)\n",
		 (unsigned long long)va, (unsigned long long)wb_dma,
		 (unsigned long long)loonggpu_bo_gpu_offset(root),
		 (unsigned long long)loonggpu_bo_gpu_offset(mid),
		 (unsigned long long)loonggpu_bo_gpu_offset(leaf));

	*ring->wb = 0xCAFEDEAD;
	wmb();

	/* The exact submission-path sequence for a VMID, then a writeback
	 * through the client VA under VMID 1. */
	frame[n++] = LOONGGPU_SCMD32(LOONGGPU_SCMD32_OP_VM_BIND, 0);
	frame[n++] = bind_type;
	frame[n++] = 1;
	frame[n++] = 0;
	frame[n++] = LOONGGPU_SCMD32(LOONGGPU_SCMD32_OP_WREG, 0);
	frame[n++] = LOONGGPU_MMU_PGD_OFFSET(1);
	frame[n++] = lower_32_bits(loonggpu_bo_gpu_offset(root));
	frame[n++] = LOONGGPU_SCMD32(LOONGGPU_SCMD32_OP_WREG, 0);
	frame[n++] = LOONGGPU_MMU_PGD_OFFSET(1) + 4;
	frame[n++] = upper_32_bits(loonggpu_bo_gpu_offset(root));
	frame[n++] = LOONGGPU_SCMD32(LOONGGPU_SCMD32_OP_WREG, 0);
	frame[n++] = LOONGGPU_MMU_FLUSH_CTRL_OFFSET;
	frame[n++] = loonggpu_mmu_flush_value(1, LOONGGPU_MMU_FLUSH_VMID);
	frame[n++] = LOONGGPU_SCMD32(LOONGGPU_SCMD32_OP_VMID, 1);
	frame[n++] = LOONGGPU_SCMD32(LOONGGPU_SCMD32_OP_WB32, 0);
	frame[n++] = lower_32_bits(va);
	frame[n++] = upper_32_bits(va);
	frame[n++] = magic;
	/* Vendor XDMA fence is WB32 + INTR, with no GPIPE VMID/DBAR packets. */
	if (ring->type != LOONGGPU_RING_XDMA)
		frame[n++] = LOONGGPU_SCMD32(LOONGGPU_SCMD32_OP_DBAR, 0);

	mutex_lock(&ring->emit_lock);
	ret = loonggpu_ring_emit(ring, frame, n);
	if (!ret)
		loonggpu_ring_kick(ring);
	else
		loonggpu_ring_undo(ring);
	mutex_unlock(&ring->emit_lock);
	if (ret)
		goto out;

	for (i = 0; i < 2000; i++) {
		val = le32_to_cpu(READ_ONCE(*ring->wb));
		if (val == magic)
			break;
		udelay(10);
	}

	dev_info(adev->drm.dev,
		 "vmid_test: %s wb 0x%08x (wanted 0x%08x) rptr %u wptr %u\n",
		 val == magic ? "TRANSLATION OK" : "TRANSLATION FAILED",
		 (u32)val, magic, loonggpu_ring_get_rptr(ring), ring->wptr);
	ret = val == magic ? 0 : -EIO;

	/*
	 * Leave the writeback word at the last real sequence: it now holds the
	 * test's magic, which the fence code would read as "every job up to that
	 * number retired".
	 */
	*ring->wb = ring->fence_drv.sync_seq;
	wmb();

out:
	/* Never leave VMID 1 pointing at memory that is about to be freed. */
	if (ring->ready) {
		u32 clear[9];
		u32 m = 0;

		clear[m++] = LOONGGPU_SCMD32(LOONGGPU_SCMD32_OP_WREG, 0);
		clear[m++] = LOONGGPU_MMU_PGD_OFFSET(1);
		clear[m++] = 0;
		clear[m++] = LOONGGPU_SCMD32(LOONGGPU_SCMD32_OP_WREG, 0);
		clear[m++] = LOONGGPU_MMU_PGD_OFFSET(1) + 4;
		clear[m++] = 0;
		clear[m++] = LOONGGPU_SCMD32(LOONGGPU_SCMD32_OP_WREG, 0);
		clear[m++] = LOONGGPU_MMU_FLUSH_CTRL_OFFSET;
		clear[m++] = loonggpu_mmu_flush_value(1,
						      LOONGGPU_MMU_FLUSH_VMID);
		mutex_lock(&ring->emit_lock);
		if (!loonggpu_ring_emit(ring, clear, m)) {
			loonggpu_ring_kick(ring);
			udelay(1000);
		} else {
			/* The clear did not fit.  Nothing has taken VMID 1 off
			 * these tables yet, so wait for every published frame to
			 * retire before the tables are freed. */
			loonggpu_ring_undo(ring);
			loonggpu_ring_wait_idle(ring, 100);
		}
		mutex_unlock(&ring->emit_lock);
	}

	for (i = 0; i < 3; i++) {
		struct loonggpu_bo *bo = i == 0 ? root : (i == 1 ? mid : leaf);

		if (!bo)
			continue;
		loonggpu_bo_kunmap(bo);
		loonggpu_bo_unpin(bo);
		loonggpu_bo_free(bo);
	}

	return ret < 0 ? ret : 0;
}

/*
 * Client indirect-buffer execution self test (bring-up, ib_test=1).
 *
 * The next question after vmid_test is whether the engine fetches an IB
 * through the client page tables and executes its contents.
 *
 * Two client VAs go into a fresh three-level table, both in the VRAM window
 * form a client page table uses for device memory:
 *
 *   0x3000000 -> IB page
 *   0x3100000 -> result page
 *
 * The table is installed for VMID 1 with the submission path's packet
 * sequence, the IB itself contains "WB32 0x3100000, magic; DBAR", and the
 * frame ends with the kernel writeback so the CPU can tell the frame retired.
 * The result page is read back through its uncached mapping: a VRAM page has
 * no CPU cache to confuse the observation, so the value read is the value the
 * engine wrote.
 */
#define LOONGGPU_TEST_VRAM_WINDOW 0x1000000000000ull
#define LOONGGPU_TEST_IB_VA	0x3000000ull
/* IB length for the self test: 528 dwords matches the Vulkan driver's
 * recorded IB, the ladder sweeps smaller sizes to find the length at which
 * dispatch stops retiring. */
unsigned int loonggpu_ib_test_dw = 528;
module_param_named(ib_test_dw, loonggpu_ib_test_dw, uint, 0444);
/* Bring-up: wait this long after the frame's writeback and before the test
 * tables are torn down.  A frame retires when the command processor executes
 * its fence, not when the pipe has finished reading the buffers the fence
 * covers, so a teardown that races the pipe is one candidate for the stall
 * this test reproduces.  Zero keeps the old behaviour. */
static unsigned int loonggpu_ib_test_hold_ms;
module_param_named(ib_test_hold_ms, loonggpu_ib_test_hold_ms, uint, 0444);
/* How long the self test waits for the frame's writeback before it declares a
 * stall.  It was 20 ms; the ladder runs show the frame can take longer than
 * that to retire, and a short window then tears the test tables down while the
 * engine may still be fetching, which is worse than the slow retirement it
 * reports. */
static unsigned int loonggpu_ib_test_poll_ms = 500;
module_param_named(ib_test_poll_ms, loonggpu_ib_test_poll_ms, uint, 0444);
#define LOONGGPU_TEST_RES_VA	0x3100000ull

static u64 loonggpu_test_vram_addr(struct loonggpu_bo *bo)
{
	return LOONGGPU_TEST_VRAM_WINDOW +
	       ((u64)bo->tbo.resource->start << PAGE_SHIFT);
}

int loonggpu_ring_test_ib_vmid(struct loonggpu_ring *ring)
{
	struct loonggpu_device *adev = ring->adev;
	struct loonggpu_bo *bos[5] = { NULL };
	/* 0 root, 1 mid, 2 leaf, 3 IB page, 4 result page */
	const u32 magic = 0x1b5eed42;
	u32 frame[20];
	u32 fence[7];
	u32 n = 0, m = 0, seq = ring->fence_drv.sync_seq + 1;
	u64 val = 0;
	int i, ret, bind_type;
	u32 *ib;

	if (!READ_ONCE(adev->ih.enabled))
		return -EOPNOTSUPP;

	bind_type = loonggpu_ring_vm_bind_type(ring);
	if (bind_type < 0)
		return bind_type;

	if (!ring->ready || !ring->wb)
		return -ENODEV;

	for (i = 0; i < 5; i++) {
		bos[i] = loonggpu_bo_create(adev, LOONGGPU_PAGE_SIZE,
					    LOONGGPU_PAGE_SIZE,
					    LOONGGPU_GEM_DOMAIN_VRAM);
		if (IS_ERR(bos[i])) {
			ret = PTR_ERR(bos[i]);
			bos[i] = NULL;
			goto out;
		}
		ret = loonggpu_bo_kmap_noresv(bos[i]);
		if (ret)
			goto out;
		memset(bos[i]->kptr, 0, LOONGGPU_PAGE_SIZE);
		loonggpu_bo_kunmap(bos[i]);
		ret = loonggpu_bo_pin(bos[i]);
		if (ret)
			goto out;
	}

	/* root[0] -> mid; mid[1] -> leaf; leaf[0x400] -> IB, [0x440] -> result */
	ret = loonggpu_bo_kmap_noresv(bos[0]);
	if (ret)
		goto out;
	loonggpu_bo_write64(bos[0], 0,
			    loonggpu_pte_encode(loonggpu_bo_gpu_offset(bos[1]),
						LOONGGPU_PTE_VALID));
	loonggpu_bo_kunmap(bos[0]);

	ret = loonggpu_bo_kmap_noresv(bos[1]);
	if (ret)
		goto out;
	loonggpu_bo_write64(bos[1], 1,
			    loonggpu_pte_encode(loonggpu_bo_gpu_offset(bos[2]),
						LOONGGPU_PTE_VALID));
	loonggpu_bo_kunmap(bos[1]);

	ret = loonggpu_bo_kmap_noresv(bos[2]);
	if (ret)
		goto out;
	loonggpu_bo_write64(bos[2], (LOONGGPU_TEST_IB_VA >> 14) &
				    (LOONGGPU_PTE_COUNT - 1),
		loonggpu_pte_encode(loonggpu_test_vram_addr(bos[3]),
				    LOONGGPU_PTE_VALID |
				    LOONGGPU_PTE_WRITEABLE));
	loonggpu_bo_write64(bos[2], (LOONGGPU_TEST_RES_VA >> 14) &
				    (LOONGGPU_PTE_COUNT - 1),
		loonggpu_pte_encode(loonggpu_test_vram_addr(bos[4]),
				    LOONGGPU_PTE_VALID |
				    LOONGGPU_PTE_WRITEABLE));
	loonggpu_bo_kunmap(bos[2]);

	/* IB: write the magic through the client VA, then barrier. */
	ret = loonggpu_bo_kmap_noresv(bos[3]);
	if (ret)
		goto out;
	ib = bos[3]->kptr;
	ib[0] = LOONGGPU_SCMD32(LOONGGPU_SCMD32_OP_WB32, 0);
	ib[1] = lower_32_bits(LOONGGPU_TEST_RES_VA);
	ib[2] = upper_32_bits(LOONGGPU_TEST_RES_VA);
	ib[3] = magic;
	ib[4] = LOONGGPU_SCMD32(LOONGGPU_SCMD32_OP_DBAR, 0);
	/* Pad to the length the Vulkan driver's recorded IB has (528 dwords): the
	 * point is to prove a large indirect buffer fetches and runs, not only a
	 * five-dword frame.  NOP is opcode 0. */
	for (i = 5; i < loonggpu_ib_test_dw && i < 4096; i++)
		ib[i] = 0;
	loonggpu_bo_kunmap(bos[3]);

	dev_info(adev->drm.dev,
		 "ib_test: ib va 0x%llx (0x%llx), result va 0x%llx (0x%llx), pd 0x%llx\n",
		 (unsigned long long)LOONGGPU_TEST_IB_VA,
		 (unsigned long long)loonggpu_test_vram_addr(bos[3]),
		 (unsigned long long)LOONGGPU_TEST_RES_VA,
		 (unsigned long long)loonggpu_test_vram_addr(bos[4]),
		 (unsigned long long)loonggpu_bo_gpu_offset(bos[0]));

	frame[n++] = LOONGGPU_SCMD32(LOONGGPU_SCMD32_OP_VM_BIND, 0);
	frame[n++] = bind_type;
	frame[n++] = 1;
	frame[n++] = 0;
	frame[n++] = LOONGGPU_SCMD32(LOONGGPU_SCMD32_OP_WREG, 0);
	frame[n++] = LOONGGPU_MMU_PGD_OFFSET(1);
	frame[n++] = lower_32_bits(loonggpu_bo_gpu_offset(bos[0]));
	frame[n++] = LOONGGPU_SCMD32(LOONGGPU_SCMD32_OP_WREG, 0);
	frame[n++] = LOONGGPU_MMU_PGD_OFFSET(1) + 4;
	frame[n++] = upper_32_bits(loonggpu_bo_gpu_offset(bos[0]));
	frame[n++] = LOONGGPU_SCMD32(LOONGGPU_SCMD32_OP_WREG, 0);
	frame[n++] = LOONGGPU_MMU_FLUSH_CTRL_OFFSET;
	frame[n++] = loonggpu_mmu_flush_value(1, LOONGGPU_MMU_FLUSH_VMID);
	frame[n++] = LOONGGPU_SCMD32(LOONGGPU_SCMD32_OP_VMID, 1);
	frame[n++] = LOONGGPU_SCMD32(LOONGGPU_SCMD32_OP_IB, 0);
	frame[n++] = lower_32_bits(LOONGGPU_TEST_IB_VA);
	frame[n++] = upper_32_bits(LOONGGPU_TEST_IB_VA);
	frame[n++] = (loonggpu_ib_test_dw & 0xffffffu) | (1u << 24);

	/* Fence the frame from the kernel context: the writeback address is a
	 * kernel GART address and cannot be reached from VMID 1. */
	fence[m++] = LOONGGPU_SCMD32(LOONGGPU_SCMD32_OP_VMID, 0);
	fence[m++] = LOONGGPU_SCMD32(LOONGGPU_SCMD32_OP_WB32, 0);
	fence[m++] = lower_32_bits(ring->wb_gpu_addr);
	fence[m++] = upper_32_bits(ring->wb_gpu_addr);
	fence[m++] = seq;
	fence[m++] = LOONGGPU_SCMD32(LOONGGPU_SCMD32_OP_DBAR, 0);
	fence[m++] = LOONGGPU_SCMD32(LOONGGPU_SCMD32_OP_INTR, 0);

	*ring->wb = 0;
	wmb();

	mutex_lock(&ring->emit_lock);
	ret = loonggpu_ring_emit(ring, frame, n);
	if (!ret)
		ret = loonggpu_ring_emit(ring, fence, m);
	if (!ret)
		loonggpu_ring_kick(ring);
	else
		loonggpu_ring_undo(ring);
	mutex_unlock(&ring->emit_lock);
	if (ret)
		goto out;

	for (i = 0; i < (int)(loonggpu_ib_test_poll_ms * 100); i++) {
		val = le32_to_cpu(READ_ONCE(*ring->wb));
		if (val == seq)
			break;
		udelay(10);
	}

	if (val != seq) {
		u32 head[4] = { 0, 0, 0, 0 };
		u64 ib_pte = 0, result = 0;
		u32 *ibp;

		ret = loonggpu_bo_kmap_noresv(bos[2]);
		if (!ret) {
			ib_pte = loonggpu_bo_read64(bos[2],
				(LOONGGPU_TEST_IB_VA >> LOONGGPU_PAGE_SHIFT) &
				(LOONGGPU_PTE_COUNT - 1));
			loonggpu_bo_kunmap(bos[2]);
		} else {
			ret = -ETIMEDOUT;
		}
		ret = loonggpu_bo_kmap_noresv(bos[3]);
		if (!ret) {
			ibp = bos[3]->kptr;
			head[0] = ibp[0];
			head[1] = ibp[1];
			head[2] = ibp[2];
			head[3] = ibp[3];
			loonggpu_bo_kunmap(bos[3]);
		} else {
			ret = -ETIMEDOUT;
		}
		ret = loonggpu_bo_kmap_noresv(bos[4]);
		if (!ret) {
			result = loonggpu_bo_read64(bos[4], 0);
			loonggpu_bo_kunmap(bos[4]);
		} else {
			ret = -ETIMEDOUT;
		}
		/*
		 * The three readings separate the candidate causes: the result word
		 * says whether the buffer's own first packet ran, the ring pointers
		 * say whether the frame was consumed, and the leaf entry says whether
		 * the fetch had a translation at all.
		 */
		dev_info(adev->drm.dev,
			 "ib_test: frame did not retire (wb 0x%08x wanted 0x%08x dw %u) "
			 "rptr %u wptr %u ih 0x%08x ib_pte 0x%llx result 0x%llx "
			 "ib[0..3] %08x %08x %08x %08x\n",
			 (u32)val, seq, loonggpu_ib_test_dw,
			 loonggpu_ring_get_rptr(ring), ring->wptr,
			 readl(adev->mmio + 0x88),
			 (unsigned long long)ib_pte,
			 (unsigned long long)result,
			 head[0], head[1], head[2], head[3]);
		ret = -ETIMEDOUT;
		goto out;
	}

	ret = loonggpu_bo_kmap_noresv(bos[4]);
	if (ret)
		goto out;
	val = loonggpu_bo_read64(bos[4], 0) & 0xffffffffu;
	loonggpu_bo_kunmap(bos[4]);

	dev_info(adev->drm.dev,
		 "ib_test: %s dw %u result 0x%08x (wanted 0x%08x) rptr %u wptr %u ih 0x%08x retire %d us\n",
		 val == magic ? "IB EXECUTED" : "IB DID NOT RUN",
		 loonggpu_ib_test_dw, (u32)val, magic,
		 loonggpu_ring_get_rptr(ring), ring->wptr,
		 readl(adev->mmio + 0x88), i * 10);
	ret = val == magic ? 0 : -EIO;

out:
	if (loonggpu_ib_test_hold_ms)
		msleep(loonggpu_ib_test_hold_ms);

	/* Leave VMID 1 pointing at the kernel GART before the tables go away. */
	if (ring->ready) {
		u32 clear[9];
		u32 c = 0;

		clear[c++] = LOONGGPU_SCMD32(LOONGGPU_SCMD32_OP_WREG, 0);
		clear[c++] = LOONGGPU_MMU_PGD_OFFSET(1);
		clear[c++] = 0;
		clear[c++] = LOONGGPU_SCMD32(LOONGGPU_SCMD32_OP_WREG, 0);
		clear[c++] = LOONGGPU_MMU_PGD_OFFSET(1) + 4;
		clear[c++] = 0;
		clear[c++] = LOONGGPU_SCMD32(LOONGGPU_SCMD32_OP_WREG, 0);
		clear[c++] = LOONGGPU_MMU_FLUSH_CTRL_OFFSET;
		clear[c++] = loonggpu_mmu_flush_value(1,
						      LOONGGPU_MMU_FLUSH_VMID);
		mutex_lock(&ring->emit_lock);
		if (!loonggpu_ring_emit(ring, clear, c))
			loonggpu_ring_kick(ring);
		else
			loonggpu_ring_undo(ring);
		mutex_unlock(&ring->emit_lock);
		udelay(1000);
	}

	*ring->wb = ring->fence_drv.sync_seq;
	wmb();

	for (i = 0; i < 5; i++) {
		if (!bos[i])
			continue;
		loonggpu_bo_kunmap(bos[i]);
		loonggpu_bo_unpin(bos[i]);
		loonggpu_bo_free(bos[i]);
	}

	return ret;
}

int loonggpu_ring_test(struct loonggpu_ring *ring, bool diagnostic)
{
	u32 frame[4], intr[1];
	u32 val = 0, ih_before, ih_after;
	int i, ret;

	if (!ring->ready || !ring->wb)
		return -ENODEV;

	if (ring->bo->tbo.ttm && ring->bo->tbo.ttm->pages &&
	    ring->adev->gart.table) {
		u64 pte = ((u64 *)ring->adev->gart.table)
				[ring->gpu_addr >> LOONGGPU_PAGE_SHIFT];

		dev_info(ring->adev->drm.dev,
			 "ring_test pages: cpu phys 0x%llx pte 0x%llx\n",
			 (unsigned long long)page_to_phys(ring->bo->tbo.ttm->pages[0]),
			 (unsigned long long)pte);
	}

	dev_info(ring->adev->drm.dev,
		 "ring_test regs: ec_ctrl 0x%08x status 0x%08x fwver 0x%08x mmuen 0x%08x\n",
		 readl(ring->adev->mmio + 0x80),
		 readl(ring->adev->mmio + 0x04),
		 readl(ring->adev->mmio + 0x40),
		 readl(ring->adev->mmio + 0x18) == 0x18 ? 0 : 0);

	if (loonggpu_iova_probe && ring->bo->tbo.ttm && ring->bo->tbo.ttm->pages) {
		struct device *dev = ring->adev->drm.dev;
		struct page *pg = ring->bo->tbo.ttm->pages[0];
		dma_addr_t iova = dma_map_page(dev, pg, 0, PAGE_SIZE,
					       DMA_BIDIRECTIONAL);

		if (dma_mapping_error(dev, iova)) {
			dev_info(dev, "iova probe: map failed\n");
		} else {
			dev_info(dev, "iova probe: phys 0x%llx iova 0x%llx %s\n",
				 (unsigned long long)page_to_phys(pg),
				 (unsigned long long)iova,
				 (u64)page_to_phys(pg) == (u64)iova ?
				 "IDENTITY" : "TRANSLATED");
			dma_unmap_page(dev, iova, PAGE_SIZE, DMA_BIDIRECTIONAL);
		}
	}

	dev_info(ring->adev->drm.dev,
		 "ring_test addr: ring va 0x%llx wb va 0x%llx wbslot 0x%llx\n",
		 (unsigned long long)ring->gpu_addr,
		 (unsigned long long)ring->wb_gpu_addr,
		 (unsigned long long)page_to_phys(ring->wb_bo->tbo.ttm->pages[0]));

	*ring->wb = 0xCAFEDEAD;
	wmb();
	dev_info(ring->adev->drm.dev, "ring_test wb pre: 0x%08x wb pte 0x%llx\n",
		 le32_to_cpu(READ_ONCE(*ring->wb)),
		 (unsigned long long)((u64 *)ring->adev->gart.table)
			[ring->wb_gpu_addr >> LOONGGPU_PAGE_SHIFT]);

	/*
	 * Bring-up experiment: with ring_test_wb64 the whole test is the HIQ
	 * packet sequence above.  Off by default, so the legacy GPIPE sequence
	 * below still emits exactly the same bytes as before.
	 */
	if (diagnostic && loonggpu_ring_test_wb64)
		return loonggpu_ring_test_hiq(ring);

	frame[0] = LOONGGPU_SCMD32(LOONGGPU_SCMD32_OP_WB32, 0);
	frame[1] = lower_32_bits(ring->wb_gpu_addr);
	frame[2] = upper_32_bits(ring->wb_gpu_addr);
	frame[3] = 0xDEADBEEF;
	if (loonggpu_bgq_phys && ring->wb_bo->tbo.ttm &&
	    ring->wb_bo->tbo.ttm->pages) {
		frame[1] = lower_32_bits(page_to_phys(ring->wb_bo->tbo.ttm->pages[0]));
		frame[2] = upper_32_bits(page_to_phys(ring->wb_bo->tbo.ttm->pages[0]));
	}

	ih_before = readl(ring->adev->mmio + 0x88);
	mutex_lock(&ring->emit_lock);
	ret = loonggpu_ring_emit(ring, frame, 4);
	if (!ret)
		loonggpu_ring_kick(ring);
	mutex_unlock(&ring->emit_lock);
	if (ret)
		return ret;

	for (i = 0; i < 100000; i++) {
		if (ring->wb_bo->tbo.ttm && ring->wb_bo->tbo.ttm->pages) {
			loonggpu_bo_dma_sync(ring->wb_bo, DMA_FROM_DEVICE);
			flush_dcache_page(ring->wb_bo->tbo.ttm->pages[0]);
		}
		val = le32_to_cpu(READ_ONCE(*ring->wb));
		if (val == 0xDEADBEEF)
			break;
		udelay(1);
	}
	ih_after = readl(ring->adev->mmio + 0x88);

	dev_info(ring->adev->drm.dev,
		 "ring_test: wb 0x%08x ih 0x%08x->0x%08x hw wptr 0x%08x rptr 0x%08x (%d us)\n",
		 val, ih_before, ih_after,
		 readl(ring->adev->mmio +
		       loonggpu_ring_wptr_reg(ring)),
		 readl(ring->adev->mmio +
		       loonggpu_ring_rptr_reg(ring)), i);

	/* skip_ih deliberately leaves the GPU interrupt source disabled. The
	 * WB32 result above still proves packet execution, while the NOP/INTR/IB
	 * probes below would manufacture an unhandled interrupt in this mode. */
	if (!READ_ONCE(ring->adev->ih.enabled)) {
		dev_info(ring->adev->drm.dev,
			 "ring_test: IH disabled, skipping interrupt probes\n");
		return val == 0xDEADBEEF ? 0 : -ETIMEDOUT;
	}

	if (!loonggpu_ring_test_interrupts) {
		dev_info(ring->adev->drm.dev,
			 "ring_test: interrupt probes disabled by default\n");
		return val == 0xDEADBEEF ? 0 : -ETIMEDOUT;
	}

	/* Control: a NOP frame must not move HOST_INT. */
	intr[0] = LOONGGPU_SCMD32(LOONGGPU_SCMD32_OP_NOP, 0);
	mutex_lock(&ring->emit_lock);
	ret = loonggpu_ring_emit(ring, intr, ARRAY_SIZE(intr));
	if (!ret)
		loonggpu_ring_kick(ring);
	mutex_unlock(&ring->emit_lock);
	if (!ret) {
		udelay(1000);
		dev_info(ring->adev->drm.dev, "ring_test nop: ih 0x%08x\n",
			 readl(ring->adev->mmio + 0x88));
	}

	/* An interrupt-only frame: if the pipe executes packets at all, HOST_INT
	 * must move after this. */
	intr[0] = LOONGGPU_SCMD32(LOONGGPU_SCMD32_OP_INTR, 0);
	mutex_lock(&ring->emit_lock);
	ret = loonggpu_ring_emit(ring, intr, ARRAY_SIZE(intr));
	if (!ret)
		loonggpu_ring_kick(ring);
	mutex_unlock(&ring->emit_lock);
	if (!ret) {
		udelay(1000);
		dev_info(ring->adev->drm.dev, "ring_test intr: ih 0x%08x\n",
			 readl(ring->adev->mmio + 0x88));
	}

	/*
	 * Second phase: put the packets in an indirect buffer.  The ring frame
	 * carries VMID(0)+IB only; the IB itself is stored at the ring page's
	 * second half (mapped by GART for VMID 0) and contains INTR, then a
	 * WB32.  This separates "executes IB" from "executes inline packets".
	 */
	{
		u32 ib_off = LOONGGPU_RING_SIZE / 2;
		u32 *ib = (u32 *)((u8 *)ring->ring + ib_off);
		u32 f[5];
		u32 ih0, ih1;
		u64 ib_va = ring->gpu_addr + ib_off;

		ib[0] = LOONGGPU_SCMD32(LOONGGPU_SCMD32_OP_INTR, 0);
		ib[1] = LOONGGPU_SCMD32(LOONGGPU_SCMD32_OP_WB32, 0);
		ib[2] = lower_32_bits(ring->wb_gpu_addr);
		ib[3] = upper_32_bits(ring->wb_gpu_addr);
		ib[4] = 0xFEEDFACE;
		wmb();

		f[0] = LOONGGPU_SCMD32(LOONGGPU_SCMD32_OP_VMID, 0);
		f[1] = LOONGGPU_SCMD32(LOONGGPU_SCMD32_OP_IB, 0);
		f[2] = lower_32_bits(ib_va);
		f[3] = upper_32_bits(ib_va);
		f[4] = 5 | (0u << 24);

		mutex_lock(&ring->emit_lock);
		ret = loonggpu_ring_emit(ring, f, ARRAY_SIZE(f));
		if (!ret)
			loonggpu_ring_kick(ring);
		mutex_unlock(&ring->emit_lock);

		ih0 = ih_after;
		if (!ret) {
			udelay(5000);
			ih1 = readl(ring->adev->mmio + 0x88);
			dev_info(ring->adev->drm.dev,
				 "ring_test ib: ih 0x%08x->0x%08x wb 0x%08x\n",
				 ih0, ih1,
				 le32_to_cpu(READ_ONCE(*ring->wb)));
		}
	}

	return val == 0xDEADBEEF ? 0 : -ETIMEDOUT;
}

/* Dispatch is stopped and job cleanup drained; do not release DMA backing. */
void loonggpu_ring_quiesce(struct loonggpu_ring *ring)
{
	WRITE_ONCE(ring->fence_stopped, true);
	cancel_delayed_work_sync(&ring->fence_work);
	loonggpu_ring_fence_fallback_fini(ring);
}

void loonggpu_ring_fini(struct loonggpu_ring *ring)
{
	if (ring->overflow_count)
		dev_info(ring->adev->drm.dev,
			 "ring %s: %u submissions did not fit\n",
			 loonggpu_ring_name(ring),
			 ring->overflow_count);

	/* No per-job fallback may read the writeback buffer once it is freed. */
	loonggpu_ring_quiesce(ring);

	/*
	 * Hardware teardown owns unbind and controller stop. Do not send more
	 * commands during storage release if an earlier unbind reply was lost.
	 */
	loonggpu_fence_driver_fini(ring);
	/*
	 * The ring and writeback buffers are pinned at init (conditional on
	 * loonggpu.pin_ring); release those pins before the BOs go away or TTM
	 * reports a leaked pin at teardown.  unpin is a no-op when not pinned.
	 */
	loonggpu_bo_unpin(ring->wb_bo);
	loonggpu_bo_unpin(ring->bo);
	loonggpu_bo_free(ring->wb_bo);
	loonggpu_bo_free(ring->bo);
	ring->bo = NULL;
	ring->ring = NULL;
	ring->wb_bo = NULL;
	ring->wb = NULL;
	kvfree(ring->frame);
	ring->frame = NULL;
	mutex_destroy(&ring->emit_lock);
}

/* Match the address used by bind, including the bring-up physical mode. */
static u64 loonggpu_ring_queue_addr(struct loonggpu_ring *ring)
{
	if (loonggpu_bgq_phys && ring->bo->tbo.ttm && ring->bo->tbo.ttm->pages)
		return page_to_phys(ring->bo->tbo.ttm->pages[0]);

	return ring->gpu_addr;
}

int loonggpu_ring_enable(struct loonggpu_ring *ring)
{
	struct loonggpu_device *adev = ring->adev;
	u64 addr = loonggpu_ring_queue_addr(ring);

	/* The caller excludes dispatch and owns hardware reinitialization. */
	ring->ready = false;
	/*
	 * Preserve the vendor's CSYNC before rewriting queue state. A missing
	 * response must not be followed by clearing the ring. This command's
	 * completion is not proof that every native engine has retired DMA.
	 */
	if (loonggpu_cmd_exec(adev, LOONGGPU_ICMD32(LOONGGPU_MOP_SYNC,
						LOONGGPU_SOP_SYNC_CSYNC),
			      1, ~1) == ~0ULL)
		return -ETIMEDOUT;

	/*
	 * An already-unbound queue may not answer the probe-time unbind. Keep
	 * that bring-up behavior, but never discard a known binding after a
	 * timeout: its firmware consumer might still reference this buffer.
	 */
	if (loonggpu_cmd_exec(adev, loonggpu_ring_unbind_cmd(ring),
			      lower_32_bits(addr), upper_32_bits(addr)) == ~0ULL) {
		if (ring->bound)
			return -ETIMEDOUT;
		dev_info(adev->drm.dev,
			 "ring %s: initial unbind did not answer\n",
			 loonggpu_ring_name(ring));
	} else {
		ring->bound = false;
	}

	/*
	 * A/B: the reference driver zeroes the read pointer *before* the bind; this
	 * driver followed the vendor's other documented order (bind, then zero).
	 * On a boot whose ring test fails deterministically, flipping this is a
	 * single-variable test of which order the CP actually needs.
	 */
	if (loonggpu_ring_zero_before_bind || ring->type == LOONGGPU_RING_BPIPE ||
	    ring->type == LOONGGPU_RING_XDMA) {
		mutex_lock(&ring->emit_lock);
		ring->wptr = 0;
		ring->rptr = 0;
		if (ring->ring)
			memset(ring->ring, 0, ring->size_dw * sizeof(u32));
		writel(0, adev->mmio + loonggpu_ring_wptr_reg(ring));
		writel(0, adev->mmio + loonggpu_ring_rptr_reg(ring));
		mutex_unlock(&ring->emit_lock);
		mdelay(1);
	}

	/* A lost bind reply can still leave the buffer visible to firmware. */
	ring->bound = true;
	/* Bind the queue (BCQ/BGQ), then program its length (CQSZ/GQSZ). */
	if (loonggpu_cmd_exec(adev, loonggpu_ring_bind_cmd(ring),
			      lower_32_bits(addr), upper_32_bits(addr)) == ~0ULL)
		return -ETIMEDOUT;

	/*
	 * GQSZ/CQSZ take the queue length in dwords as argument 0.  The return
	 * value is the command port's status, not a size, so it is only used to
	 * tell success from timeout.
	 */
	if (loonggpu_cmd_exec(adev, loonggpu_ring_size_cmd(ring),
			      ring->size_dw, 0) == ~0ULL)
		return -ETIMEDOUT;

	/*
	 * Clear the ring and zero CB_WPTR/CB_RPTR *after* the bind, exactly the
	 * vendor HIQ load order (BCQ -> CQSZ -> zero CB_WPTR/CB_RPTR,
	 * loonggpu_lgkcd_gfx_lg2xx.c:29-56).  v2 used to zero the pointers
	 * before the bind; that ordering is E1's single variable in the CPIPE
	 * experiments (reviews/hw-cpipe-reality.md §4.2), so keep the vendor
	 * order from now on.  The 1 ms settle is the prototype's post-load wait.
	 */
	if (ring->type == LOONGGPU_RING_BPIPE || ring->type == LOONGGPU_RING_XDMA) {
		ring->ready = true;
		return 0;
	}

	mutex_lock(&ring->emit_lock);
	ring->wptr = 0;
	ring->rptr = 0;
	if (ring->ring)
		memset(ring->ring, 0, ring->size_dw * sizeof(u32));
	writel(0, adev->mmio + loonggpu_ring_wptr_reg(ring));
	writel(0, adev->mmio + loonggpu_ring_rptr_reg(ring));
	mutex_unlock(&ring->emit_lock);
	mdelay(1);

	ring->ready = true;

	return 0;
}

int loonggpu_ring_disable(struct loonggpu_ring *ring)
{
	struct loonggpu_device *adev = ring->adev;
	u64 addr;

	ring->ready = false;
	if (!ring->bound)
		return 0;

	addr = loonggpu_ring_queue_addr(ring);
	if (loonggpu_cmd_exec(adev, loonggpu_ring_unbind_cmd(ring),
			      lower_32_bits(addr), upper_32_bits(addr)) == ~0ULL) {
		dev_warn(adev->drm.dev, "ring %s: unbind timed out\n",
			 loonggpu_ring_name(ring));
		return -ETIMEDOUT;
	}
	ring->bound = false;
	/* Clear the doorbell while the engine is unbound. On restart the CP
	 * must not see the old producer before the queue base is installed. */
	writel(0, adev->mmio + loonggpu_ring_wptr_reg(ring));
	writel(0, adev->mmio + loonggpu_ring_rptr_reg(ring));
	return 0;
}

/*
 * Every pipe in this family fetches ring packets in 16-dword units (the
 * prototype sets .align_mask = 0xf for gpipe, cpipe, bpipe, dpipe and xdma and
 * pads every committed frame to it).  An unaligned frame end leaves the next
 * frame's packets straddling a fetch unit; publish wptr only after NOP-padding
 * the frame, exactly like the prototype's commit path.  Both the staging space
 * check below and kick's padding need the constant, so it lives here.
 */
#define LOONGGPU_RING_ALIGN_DW	16

/*
 * How many frames bringup_debug prints in full.  A graphics submission publishes
 * a frame per draw, and a texture run issues thousands; printing all of them
 * floods the log and slows the run down enough to change what it measures.
 */
#define RING_FRAME_DUMP_MAX	24

static unsigned int ring_frame_dumps;

int loonggpu_ring_check_space(struct loonggpu_ring *ring, u32 count)
{
	u64 needed = (u64)ring->frame_dw + count;
	u32 rptr, mask;

	lockdep_assert_held(&ring->emit_lock);
	loonggpu_reset_assert_held(ring->adev);
	if (!ring->ready)
		return -ENODEV;
	if (!count || !is_power_of_2(ring->size_dw))
		return -EINVAL;
	needed += -(ring->wptr + needed) & (LOONGGPU_RING_ALIGN_DW - 1);
	/* Reject an impossible frame before MMIO; never fill the whole ring. */
	if (needed > ring->frame_size_dw || needed >= ring->size_dw)
		return -EINVAL;
	mask = ring->size_dw - 1;

	/* Keep emit_lock through publication after success. On EAGAIN the caller
	 * can release its producer locks and retry, but must check again: another
	 * producer may consume the space while those locks are released. */
	rptr = loonggpu_ring_get_rptr(ring);
	return ((ring->wptr - rptr) & mask) < ring->size_dw - needed ? 0 : -EAGAIN;
}

int loonggpu_ring_emit(struct loonggpu_ring *ring, const u32 *dw, u32 count)
{
	u32 rptr, used, mask = ring->size_dw - 1;
	u32 pad;

	if (!count || count > ring->frame_size_dw)
		return -EINVAL;

	/*
	 * The frame is NOP-padded to the pipe's fetch unit when it is published,
	 * so the space this call has to leave free is the payload plus that
	 * padding.  Checking only the payload let a frame that exactly filled the
	 * staging buffer or the ring be accepted and then overshoot by up to 15
	 * dwords: kick either wrote past the end of the ring or bailed out and
	 * left frame_dw set, and the next emit appended to a frame that could
	 * never be published.  Reserving the padding up front makes both cases
	 * impossible, at the cost of up to 15 dwords of headroom per frame.
	 */
	pad = (LOONGGPU_RING_ALIGN_DW -
	       ((ring->wptr + ring->frame_dw + count) &
		(LOONGGPU_RING_ALIGN_DW - 1))) &
	      (LOONGGPU_RING_ALIGN_DW - 1);
	if (ring->frame_dw + count + pad > ring->frame_size_dw)
		return -EINVAL;

	/*
	 * A frame only becomes visible when it is committed, but the space it
	 * will occupy must be free now: the ring cannot pass the read pointer
	 * without overwriting commands the pipe has not executed yet.
	 */
	/*
	 * Both pointers are ring-relative dword indexes, not free-running
	 * counters: this pipe stops fetching once the write pointer it was given
	 * is exactly one ring long (measured on hardware: wptr 528 / rptr 512
	 * after a lap, then no further submissions were consumed).  Keep the
	 * cursor masked to the ring size and compute occupancy modulo it.
	 */
	rptr = loonggpu_ring_get_rptr(ring) & mask;
	used = (ring->wptr - rptr) & mask;

	/*
	 * Strictly less than the ring: a published write pointer exactly one
	 * ring past the read pointer is the shape this pipe stops fetching on
	 * (the comment above records the measured case), so the frame that would
	 * fill the ring completely has to be refused, not accepted.
	 */
	if (used + ring->frame_dw + count + pad >= ring->size_dw) {
		ring->overflow_count++;
		dev_warn_ratelimited(ring->adev->drm.dev,
				     "ring full: used=%u frame=%u need=%u of %u\n",
				     used, ring->frame_dw, count, ring->size_dw);
		return -ENOSPC;
	}

	memcpy(&ring->frame[ring->frame_dw], dw, count * sizeof(u32));
	ring->frame_dw += count;

	return 0;
}

void loonggpu_ring_undo(struct loonggpu_ring *ring)
{
	ring->frame_dw = 0;
}

void loonggpu_ring_kick(struct loonggpu_ring *ring)
{
	struct loonggpu_device *adev = ring->adev;
	u32 mask = ring->size_dw - 1;
	u32 pos = ring->wptr & mask;
	u32 first = ring->size_dw - pos;
	u32 old_wptr = ring->wptr;
	u32 pad, i;

	if (!ring->frame_dw)
		return;

	pad = (LOONGGPU_RING_ALIGN_DW -
	       ((ring->wptr + ring->frame_dw) & (LOONGGPU_RING_ALIGN_DW - 1))) &
	      (LOONGGPU_RING_ALIGN_DW - 1);
	if (WARN_ON_ONCE(ring->frame_dw + pad > ring->frame_size_dw)) {
		/*
		 * emit() reserves the padding, so this cannot happen; if it ever
		 * does, dropping the staged frame is the only safe action - but it
		 * must not be silent, and frame_dw must be cleared or every later
		 * emit appends to a frame that is never published.
		 */
		dev_err(ring->adev->drm.dev,
			"ring %s: frame %u + pad %u exceeds the staging buffer, dropping it\n",
			loonggpu_ring_name(ring),
			ring->frame_dw, pad);
		ring->frame_dw = 0;
		return;
	}
	for (i = 0; i < pad; i++)
		ring->frame[ring->frame_dw++] = LOONGGPU_SCMD32(
			LOONGGPU_SCMD32_OP_NOP, 0);

	/*
	 * bringup_debug: print the exact dwords the pipe is about to consume.
	 * "the frame was published and its fence completed" and "the pipe executed
	 * what the frame says" are different claims, and the only way to tell them
	 * apart from a failing submission is to see the bytes.
	 */
	if (loonggpu_bringup_debug && ring_frame_dumps < RING_FRAME_DUMP_MAX) {
		ring_frame_dumps++;
		dev_info(ring->adev->drm.dev,
			 "ring %s: publish %u dw at %u (wptr %u -> %u)\n",
			 loonggpu_ring_name(ring),
			 ring->frame_dw, pos, old_wptr,
			 (old_wptr + ring->frame_dw) & mask);
		for (i = 0; i < ring->frame_dw; i++)
			dev_info(ring->adev->drm.dev, "ring dw[%u] 0x%08x\n",
				 i, ring->frame[i]);
	}

	/* The frame was staged; only a complete frame is ever published. */
	if (first >= ring->frame_dw) {
		memcpy(&ring->ring[pos], ring->frame,
		       ring->frame_dw * sizeof(u32));
	} else {
		memcpy(&ring->ring[pos], ring->frame, first * sizeof(u32));
		memcpy(&ring->ring[0], ring->frame + first,
		       (ring->frame_dw - first) * sizeof(u32));
	}

	ring->wptr = (old_wptr + ring->frame_dw) & mask;

	/* Publish the whole frame before the pipe can see the new index. */
	wmb();
	if (loonggpu_dma_sync_enable)
		loonggpu_bo_dma_sync(ring->bo, DMA_TO_DEVICE);
	writel(ring->wptr & mask, adev->mmio + loonggpu_ring_wptr_reg(ring));

	ring->frame_dw = 0;
}

/* CPIPE publishes the process producer before this MMIO write. Read the
 * pointer back under emit_lock so it still belongs to this frame. This
 * confirms publication only; the caller also waits for firmware completion.
 */
bool loonggpu_ring_kick_checked(struct loonggpu_ring *ring)
{
	u32 previous = ring->wptr;

	lockdep_assert_held(&ring->emit_lock);
	loonggpu_reset_assert_held(ring->adev);
	loonggpu_ring_kick(ring);
	return previous != ring->wptr &&
	       readl(ring->adev->mmio + loonggpu_ring_wptr_reg(ring)) == ring->wptr;
}

u32 loonggpu_ring_get_rptr(struct loonggpu_ring *ring)
{
	struct loonggpu_device *adev = ring->adev;

	return readl(adev->mmio + loonggpu_ring_rptr_reg(ring)) &
	       (ring->size_dw - 1);
}

int loonggpu_ring_emit_ib(struct loonggpu_ring *ring, u64 ib_addr,
			  u32 length_dw, u32 vmid)
{
	u32 frame[5];
	u32 n = 0;

	/* XDMA selects its IB VMID in the length word, without a VMID command. */
	if (ring->type != LOONGGPU_RING_XDMA)
		frame[n++] = LOONGGPU_SCMD32(LOONGGPU_SCMD32_OP_VMID, vmid);
	frame[n++] = LOONGGPU_SCMD32(LOONGGPU_SCMD32_OP_IB, 0);
	frame[n++] = lower_32_bits(ib_addr);
	frame[n++] = upper_32_bits(ib_addr);
	frame[n++] = length_dw | (vmid << 24);

	return loonggpu_ring_emit(ring, frame, n);
}

bool loonggpu_ring_probe_alive(struct loonggpu_ring *ring)
{
	u32 frame[4] = { LOONGGPU_SCMD32(LOONGGPU_SCMD32_OP_NOP, 0) };
	u32 count = 1, receipt = 0;
	u32 *wb = NULL;
	u32 old_wptr, target, hw_wptr, rptr, i;
	int ret;

	if (!ring || !ring->ready)
		return false;

	/* Reset/resume owns the rings exclusively through this probe. */
	loonggpu_reset_assert_exclusive(ring->adev);
	mutex_lock(&ring->emit_lock);
	old_wptr = ring->wptr;
	hw_wptr = readl(ring->adev->mmio + loonggpu_ring_wptr_reg(ring));
	rptr = loonggpu_ring_get_rptr(ring);
	if (ring->frame_dw || rptr != old_wptr || hw_wptr != old_wptr) {
		dev_err(ring->adev->drm.dev,
			"ring probe: %s expected an empty ring: staged %u wptr %u hw wptr %u rptr %u\n",
			loonggpu_ring_name(ring), ring->frame_dw, old_wptr, hw_wptr, rptr);
		mutex_unlock(&ring->emit_lock);
		return false;
	}
	if (ring->type == LOONGGPU_RING_XDMA) {
		/* Fetching zeroes can advance RPTR through NOPs. Require a new
		 * writeback on the second page, away from the job fence word. */
		u64 addr = ring->wb_gpu_addr + LOONGGPU_PAGE_SIZE;

		wb = &ring->wb[LOONGGPU_PAGE_SIZE / sizeof(*wb)];
		loonggpu_bo_dma_sync(ring->wb_bo, DMA_FROM_DEVICE);
		if (++ring->probe_seq == le32_to_cpu(READ_ONCE(*wb)))
			++ring->probe_seq;
		frame[0] = LOONGGPU_SCMD32(LOONGGPU_SCMD32_OP_WB32, 0);
		frame[1] = lower_32_bits(addr);
		frame[2] = upper_32_bits(addr);
		frame[3] = ring->probe_seq;
		count = ARRAY_SIZE(frame);
	}
	ret = loonggpu_ring_emit(ring, frame, count);
	if (ret) {
		loonggpu_ring_undo(ring);
		mutex_unlock(&ring->emit_lock);
		dev_err(ring->adev->drm.dev,
			"ring probe: %s could not queue probe (%d)\n",
			loonggpu_ring_name(ring), ret);
		return false;
	}

	loonggpu_ring_kick(ring);
	target = ring->wptr;
	hw_wptr = readl(ring->adev->mmio + loonggpu_ring_wptr_reg(ring));
	mutex_unlock(&ring->emit_lock);
	if (target == old_wptr || hw_wptr != target) {
		dev_err(ring->adev->drm.dev,
			"ring probe: %s probe publication failed: previous %u target %u hw wptr %u\n",
			loonggpu_ring_name(ring), old_wptr, target, hw_wptr);
		return false;
	}

	/* An advance partway through the frame is insufficient to prove
	 * consumption of the probe through its padded end. */
	for (i = 0; i < 5000; i++) {
		rptr = loonggpu_ring_get_rptr(ring);
		if (rptr == target) {
			if (!wb)
				return true;
			loonggpu_bo_dma_sync(ring->wb_bo, DMA_FROM_DEVICE);
			receipt = le32_to_cpu(READ_ONCE(*wb));
			if (receipt == ring->probe_seq)
				return true;
		}
		udelay(10);
	}

	dev_err(ring->adev->drm.dev,
		"ring probe: %s timed out: rptr %u target %u hw wptr %u\n",
		loonggpu_ring_name(ring), rptr, target, hw_wptr);

	if (wb && rptr == target)
		dev_err(ring->adev->drm.dev, "XDMA probe writeback %u expected %u\n",
			receipt, ring->probe_seq);
	return false;
}

static bool loonggpu_fence_vmid0 = true;
module_param_named(fence_vmid0, loonggpu_fence_vmid0, bool, 0644);
MODULE_PARM_DESC(fence_vmid0,
		 "switch to VMID 0 before the fence writeback (vendor sequence; default on)");

int loonggpu_ring_emit_fence(struct loonggpu_ring *ring, u32 seq)
{
	u32 frame[7];
	u32 n = 0;

	/*
	 * Switch the pipe back to the kernel context before the writeback.
	 *
	 * The writeback targets the ring's writeback buffer, a kernel GART
	 * address.  A job that ran under a client VMID leaves the pipe
	 * translating with that VM's page tables, where the kernel address is
	 * not mapped: the write would not land and the job could never
	 * complete.  The vendor emits this packet in front of the writeback
	 * (loonggpu-dkms-vendor/loonggpu/loonggpu_gfx.c, gfx_ring_emit_fence:
	 * SCMD32 VMID, 0, then WB32/DBAR).  fence_vmid0=0 keeps the previous
	 * shape for an A/B on hardware.
	 */
	if (loonggpu_fence_vmid0 && ring->type != LOONGGPU_RING_XDMA)
		frame[n++] = LOONGGPU_SCMD32(LOONGGPU_SCMD32_OP_VMID, 0);

	frame[n++] = LOONGGPU_SCMD32(LOONGGPU_SCMD32_OP_WB32, 0);
	frame[n++] = lower_32_bits(ring->wb_gpu_addr);
	frame[n++] = upper_32_bits(ring->wb_gpu_addr);
	frame[n++] = seq;
	/* Vendor XDMA fence is WB32 + INTR, with no GPIPE VMID/DBAR packets. */
	if (ring->type != LOONGGPU_RING_XDMA)
		frame[n++] = LOONGGPU_SCMD32(LOONGGPU_SCMD32_OP_DBAR, 0);
	/*
	 * Without the interrupt the writeback is only ever noticed by the
	 * driver's delayed-work poll: the IH is what turns a completed fence
	 * into a signaled dma_fence.
	 */
	frame[n++] = LOONGGPU_SCMD32(LOONGGPU_SCMD32_OP_INTR, 0);

	return loonggpu_ring_emit(ring, frame, n);
}

int loonggpu_ring_emit_wreg(struct loonggpu_ring *ring, u32 reg, u32 value)
{
	u32 frame[3];

	frame[0] = LOONGGPU_SCMD32(LOONGGPU_SCMD32_OP_WREG, 0);
	frame[1] = reg;
	frame[2] = value;

	return loonggpu_ring_emit(ring, frame, ARRAY_SIZE(frame));
}

/*
 * SCMD32 VM_BIND {ring type, vmid, pasid}.  The vendor emits this in front of
 * the page-directory write whenever the VMID's PASID association is not known
 * to be current (loonggpu_mmu.c:629-649, mmu_emit_pasid_mapping); the sealed
 * user-queue path emits the same packet before it can use a KCD VMID.  GFX
 * jobs carry PASID 0, i.e. "this VMID is not a compute process".
 */
int loonggpu_ring_emit_vm_bind(struct loonggpu_ring *ring, u32 vmid, u32 pasid)
{
	u32 frame[4];
	int bind_type = loonggpu_ring_vm_bind_type(ring);

	if (bind_type < 0)
		return bind_type;
	frame[0] = LOONGGPU_SCMD32(LOONGGPU_SCMD32_OP_VM_BIND, 0);
	frame[1] = bind_type;
	frame[2] = vmid;
	frame[3] = pasid;

	return loonggpu_ring_emit(ring, frame, ARRAY_SIZE(frame));
}

/*
 * The engine's completion record: the sequence of the last job it retired,
 * read straight out of the writeback word the fence packet targets.  Used by
 * paths that must be ordered after the work without holding a dma_fence.
 */
u32 loonggpu_ring_fence_seq(struct loonggpu_ring *ring)
{
	if (!ring || !ring->wb)
		return 0;

	return le32_to_cpu(READ_ONCE(ring->wb[0]));
}

int loonggpu_ring_wait_idle(struct loonggpu_ring *ring, unsigned int timeout_ms)
{
	return loonggpu_fence_wait_empty(ring, timeout_ms);
}

_Static_assert(LOONGGPU_MOP_SYNC == LOONGGPU_SPEC_ICMD32_MOP_SYNC &&
	       LOONGGPU_SOP_SYNC_CSYNC == LOONGGPU_SPEC_ICMD32_SYNC_SOP_CSYNC,
	       "ring sync command agreement");
