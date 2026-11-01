#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/overflow.h>
#include <drm/drm_debugfs.h>
#include "loonggpu.h"
#include "loonggpu_drm.h"
#include "loonggpu_vm_it.h"

#define LOONGGPU_IB_TEST_TIMEOUT	msecs_to_jiffies(1000)

/*
 * IB
 * IBs (Indirect Buffers) and areas of GPU accessible memory where
 * commands are stored.  You can put a pointer to the IB in the
 * command ring and the hw will fetch the commands from the IB
 * and execute them.  Generally userspace acceleration drivers
 * produce command buffers which are send to the kernel and
 * put in IBs for execution by the requested ring.
 */
static int loonggpu_debugfs_sa_init(struct loonggpu_device *adev);

/**
 * loonggpu_ib_get - request an IB (Indirect Buffer)
 *
 * @adev: loonggpu_device pointer
 * @vm: VM the IB is used from, or NULL for a kernel IB
 * @size: requested IB size
 * @ib: IB object returned
 *
 * Request an IB (all asics).  IBs are allocated using the
 * suballocator.
 * Returns 0 on success, error on failure.
 */
int loonggpu_ib_get(struct loonggpu_device *adev, struct loonggpu_vm *vm,
		  unsigned size, struct loonggpu_ib *ib)
{
	int r;

	if (size) {
		r = loonggpu_sa_bo_new(&adev->ring_tmp_bo,
				      &ib->sa_bo, size, 256);
		if (r) {
			dev_err(adev->dev, "failed to get a new IB (%d)\n", r);
			return r;
		}

		ib->ptr = loonggpu_sa_bo_cpu_addr(ib->sa_bo);

		if (!vm)
			ib->gpu_addr = loonggpu_sa_bo_gpu_addr(ib->sa_bo);
	}

	return 0;
}

/**
 * loonggpu_ib_free - free an IB (Indirect Buffer)
 *
 * @adev: loonggpu_device pointer
 * @ib: IB object to free
 * @f: the fence the SA BO has to wait on before it can be reused
 *
 * Free an IB (all asics).
 */
void loonggpu_ib_free(struct loonggpu_device *adev, struct loonggpu_ib *ib,
		    struct dma_fence *f)
{
	loonggpu_sa_bo_free(adev, &ib->sa_bo, f);
}

/**
 * loonggpu_ib_schedule - schedule an IB (Indirect Buffer) on the ring
 *
 * @ring: ring to schedule the IBs on
 * @num_ibs: number of IBs to schedule
 * @ibs: IB objects to schedule
 * @job: job that owns the IBs, or NULL for a ring test
 * @f: fence created during this submission
 *
 * Schedule an IB on the associated ring (all asics).
 * Returns 0 on success, error on failure.
 */
int loonggpu_ib_schedule(struct loonggpu_ring *ring, unsigned num_ibs,
		       struct loonggpu_ib *ibs, struct loonggpu_job *job,
		       struct dma_fence **f)
{
	struct loonggpu_device *adev = ring->adev;
	/* A frame may carry no indirect buffer at all - see the num_ibs == 0
	 * comment below.  Keep the pointer nullable so every use is explicit. */
	struct loonggpu_ib *ib = (num_ibs && ibs) ? &ibs[0] : NULL;
	struct dma_fence *tmp = NULL;
	bool skip_preamble, need_ctx_switch;
	struct loonggpu_vm *vm;
	uint64_t fence_ctx;
	typeof(ring->submit_log[0]) snapshot = { 0 };
	uint32_t status = 0, alloc_size, committed_seq;
	unsigned fence_flags = 0;

	unsigned i;
	int r = 0;
	bool need_pipe_sync = false;

	/*
	 * A frame may consist of a VM flush and a fence with no indirect buffer
	 * in it.  The user queue's VMID bind is such a frame: its whole content
	 * is "install this page-directory base for this vmid and invalidate".
	 * Giving it an IB is worse than useless, because the CP has to fetch an
	 * IB through the page directory that is in force when the frame runs, so
	 * the frame would install the client's page directory and then ask the
	 * CP to translate a kernel buffer through it - a fault that cannot be
	 * resolved.  A frame with num_ibs == 0 emits the flush and the fence and
	 * nothing else, which is exactly what this submission is.
	 */

	/* ring tests don't use a job */
	if (job) {
		vm = job->vm;
		fence_ctx = job->base.s_fence ?
			job->base.s_fence->scheduled.context : 0;
	} else {
		vm = NULL;
		fence_ctx = 0;
	}

	if (!ring->ready) {
		dev_err(adev->dev, "couldn't schedule ib on ring <%s>\n", ring->name);
		return -EINVAL;
	}

	if (vm && !job->vmid) {
		dev_err(adev->dev, "VM IB without ID\n");
		return -EINVAL;
	}

	/*
	 * An indirect buffer at GPU address 0 can never be valid: the VA
	 * allocator starts at LOONG_GPU_VA_BASE and the kernel's own ring
	 * buffers are mapped above the framebuffer aperture, so 0 means the
	 * submitter never had an address to give.  The CP fetches the IB through
	 * the vmid's page tables, so letting it through costs a protection fault
	 * at address 0 and a pipe quarantine, while refusing it costs one
	 * submission.  Name the submitter, because the fix belongs in the client
	 * that produced it.
	 */
	if (vm && job && job->num_ibs && !job->ibs[0].gpu_addr &&
	    job->ibs[0].length_dw) {
		dev_err_ratelimited(adev->dev,
				    "refusing an IB at GPU address 0 (pid %d comm %s, %u dwords, vmid %u)\n",
				    job->submitter_pid, job->submitter_comm,
				    job->ibs[0].length_dw, job->vmid);
		return -EINVAL;
	}

	/*
	 * The IB has to be reachable through the page directory this frame is
	 * about to install for this vmid: loonggpu_vm_flush() emits
	 * "MMU_VMID_OF_PGD(vmid) = vm_pd_addr" immediately before the IB packet,
	 * so the base in force when the CP fetches is job->vm_pd_addr, not
	 * whatever the vmid used before.
	 *
	 * The two kinds of base are not interchangeable.  adev->gart.table_addr
	 * maps the GART and VRAM apertures, so a kernel IB - allocated from
	 * ring_tmp_bo and therefore a GART address - resolves under it; a client
	 * VM's root maps that VM's own VAs and nothing else.  Mixing them makes
	 * the CP fetch a GART-addressed IB through the client's page directory,
	 * and that fault cannot be resolved: it quarantines the CPIPE.  Refusing
	 * here costs one submission and names the reason.
	 */
	if (vm && job && job->num_ibs && job->ibs[0].gpu_addr &&
	    job->ibs[0].length_dw &&
	    job->vm_pd_addr != LOONGGPU_BO_INVALID_OFFSET) {
		const u64 ib_addr = job->ibs[0].gpu_addr;
		bool resolvable;

		if (job->vm_pd_addr == adev->gart.table_addr) {
			resolvable =
				(ib_addr >= adev->gmc.gart_start &&
				 ib_addr <= adev->gmc.gart_end) ||
				(ib_addr >= adev->gmc.vram_start &&
				 ib_addr <= adev->gmc.vram_end);
		} else {
			resolvable =
				loonggpu_vm_bo_lookup_mapping(vm,
					ib_addr / LOONGGPU_GPU_PAGE_SIZE) != NULL;
		}

		if (!resolvable) {
			dev_err_ratelimited(adev->dev,
					    "refusing an IB at 0x%llx that vmid %u's page directory 0x%llx cannot translate (pid %d comm %s, %u dwords): the CP would fault fetching it, and an unresolvable fault quarantines the CPIPE\n",
					    (unsigned long long)ib_addr, job->vmid,
					    (unsigned long long)job->vm_pd_addr,
					    job->submitter_pid, job->submitter_comm,
					    job->ibs[0].length_dw);
			return -EINVAL;
		}
	}

	if (check_mul_overflow(num_ibs, ring->funcs->emit_ib_size,
			       &alloc_size) ||
	    check_add_overflow(alloc_size, ring->funcs->emit_frame_size,
			       &alloc_size))
		return -EOVERFLOW;

	r = loonggpu_ring_alloc(ring, alloc_size,
		job && job->base.s_fence ? LOONGGPU_EMIT_SCHEDULER :
					 LOONGGPU_EMIT_DIRECT);
	if (r) {
		dev_err(adev->dev, "scheduling IB failed (%d).\n", r);
		return r;
	}

	need_ctx_switch = ring->current_ctx != fence_ctx;
	if (ring->funcs->emit_pipeline_sync && job &&
	    ((tmp = loonggpu_sync_get_fence(&job->sched_sync, NULL)) ||
	    loonggpu_vm_need_pipeline_sync(ring, job))) {
		need_pipe_sync = true;
		dma_fence_put(tmp);
	}

	if (job) {
		r = loonggpu_vm_flush(ring, job, need_pipe_sync);
		if (r) {
			loonggpu_ring_undo(ring);
			return r;
		}
	}

	skip_preamble = ring->current_ctx == fence_ctx;
	if (job && ring->funcs->emit_cntxcntl) {
		if (need_ctx_switch)
			status |= LOONGGPU_HAVE_CTX_SWITCH;
		status |= job->preamble_status;

		loonggpu_ring_emit_cntxcntl(ring, status);
	}

	for (i = 0; i < num_ibs; ++i) {
		ib = &ibs[i];

		loonggpu_ring_emit_ib(ring, ib, job ? job->vmid : 0,
				    need_ctx_switch);
		need_ctx_switch = false;
	}

	if (ib && (ib->flags & LOONGGPU_IB_FLAG_TC_WB_NOT_INVALIDATE))
		fence_flags |= LOONGGPU_FENCE_FLAG_TC_WB_ONLY;

	/* wrap the last IB with fence.
	 *
	 * 32-bit writeback: both sequence spaces are u32, and the high dword of
	 * the user fence page stays zero, so a 64-bit reader still sees the
	 * right value.  The 64-bit form wrote a second data dword WB32 does not
	 * consume; see gfx_ring_emit_fence_gfx().
	 */
	if (job && job->uf_addr) {
		loonggpu_ring_emit_fence(ring, job->uf_addr, job->uf_sequence,
				       fence_flags);
	}

	r = loonggpu_fence_emit(ring, f, fence_flags);
	if (r) {
		dev_err(adev->dev, "failed to emit fence (%d)\n", r);
		if (job && job->vmid)
			loonggpu_vmid_reset(adev, job->vmid);
		if (job)
			loonggpu_vm_flush_abort(job);
		loonggpu_ring_undo(ring);
		return r;
	}
	if (job && (job->vm_flush_pending || job->pasid_mapping_pending))
		job->vm_flush_fence = dma_fence_get(*f);
	if (ring->funcs->insert_end)
		ring->funcs->insert_end(ring);

	committed_seq = ring->pending_seq;
	/* Remember what this submission was, so an MMU fault can be attributed to
	 * in-flight work (see struct loonggpu_ring.submit_log). */
	if (job) {
		const struct loonggpu_ib *ib0 = job->num_ibs ? &job->ibs[0] : NULL;
		u32 *ib_ptr = (ib0 && !ib0->snapshot_valid) ? ib0->ptr : NULL;
		u32 ib_len = job->num_ibs ? job->ibs[0].length_dw : 0;
		u32 tail;

		snapshot.pasid = job->pasid;
		snapshot.vmid = job->vmid;
		snapshot.pid = job->submitter_pid;
		snapshot.seq = committed_seq;
		snapshot.ts_ns = ktime_get_ns();
		snapshot.ib_addr = job->num_ibs ?
			job->ibs[0].gpu_addr : 0;
		snapshot.ib_len = ib_len;
			/* A client buffer contributes its reserved snapshot; a
			 * kernel IB still has its own CPU address.  Never both. */
			if (ib0 && ib0->snapshot_valid) {
				snapshot.ib_head_len = ib0->snapshot_head_len;
				snapshot.ib_tail_len = ib0->snapshot_tail_len;
				memcpy(snapshot.ib_head, ib0->snapshot_head,
					       sizeof(snapshot.ib_head));
				memcpy(snapshot.ib_tail, ib0->snapshot_tail,
					       sizeof(snapshot.ib_tail));
			} else {
				snapshot.ib_head_len = ib_ptr ? min_t(u32, ib_len, 32) : 0;
				snapshot.ib_tail_len = ib_ptr && ib_len > 48 ? 16 : 0;
				if (snapshot.ib_head_len)
					memcpy(snapshot.ib_head, ib_ptr,
						       snapshot.ib_head_len * sizeof(u32));
				tail = ib_len - snapshot.ib_tail_len;
				if (snapshot.ib_tail_len)
					memcpy(snapshot.ib_tail, ib_ptr + tail,
						       snapshot.ib_tail_len * sizeof(u32));
			}
		snapshot.from_client = job->vm != NULL;
		memcpy(snapshot.comm, job->submitter_comm,
		       sizeof(snapshot.comm));
	}

	if (job)
		loonggpu_job_resources_publish(job, ring, *f);
	ring->current_ctx = fence_ctx;
	r = loonggpu_ring_commit(ring);
	if (r) {
		if (job)
			loonggpu_job_resources_abort(job, r);
		if (job && job->vmid)
			loonggpu_vmid_reset(adev, job->vmid);
		if (job)
			loonggpu_vm_flush_abort(job);
		return r;
	}
	if (job)
		loonggpu_vm_flush_commit(job);
	if (job) {
		unsigned int slot = atomic_inc_return(&ring->submit_log_next) &
				    (LOONGGPU_RING_SUBMIT_LOG - 1);
		unsigned long flags;

		spin_lock_irqsave(&ring->submit_log_lock, flags);
		ring->submit_log[slot] = snapshot;
		spin_unlock_irqrestore(&ring->submit_log_lock, flags);
	}

	return 0;
}

/**
 * loonggpu_ib_snapshot - copy a client buffer's edges while it is reserved
 *
 * @vm: VM the buffer is mapped in
 * @ib: IB whose snapshot is filled in
 *
 * A client IB lives in one of the client's own BOs, which the parser has
 * validated and reserved at this point.  Copying the first and last dwords
 * here - into the job, with no allocation - gives the submit ledger and the
 * fault dumps something immutable to print.  A CPU mapping of that BO would
 * have to be taken without the page-table lock, so the ledger could read a
 * mapping the client had already unmapped or moved.
 *
 * Nothing here can fail a submit: an unusable mapping leaves
 * snapshot_valid == false and the diagnostics say so.
 */
void loonggpu_ib_snapshot(struct loonggpu_vm *vm, struct loonggpu_ib *ib)
{
	struct loonggpu_bo_va_mapping *mapping;
	struct loonggpu_bo *bo;
	u64 off;
	u32 *base;
	void *kptr;

	if (!vm || !ib)
		return;

	ib->snapshot_valid = false;
	ib->snapshot_head_len = 0;
	ib->snapshot_tail_len = 0;

	if (!ib->gpu_addr || !ib->length_dw)
		return;

	mapping = loonggpu_vm_bo_lookup_mapping(vm,
					  ib->gpu_addr / LOONGGPU_GPU_PAGE_SIZE);
	if (!mapping || !mapping->bo_va || !mapping->bo_va->base.bo)
		return;

	bo = mapping->bo_va->base.bo;
	off = mapping->offset +
		  (ib->gpu_addr - mapping->start * LOONGGPU_GPU_PAGE_SIZE);
	if (off + (u64)ib->length_dw * 4 > loonggpu_bo_size(bo))
		return;
	if (loonggpu_bo_kmap(bo, &kptr) || !kptr)
		return;

	base = (u32 *)kptr + off / 4;
	ib->snapshot_head_len = min_t(u32, ib->length_dw,
				      LOONGGPU_IB_SNAPSHOT_HEAD);
	if (ib->snapshot_head_len)
		memcpy(ib->snapshot_head, base,
		       ib->snapshot_head_len * sizeof(u32));

	/* Only a buffer longer than both windows has a separate tail. */
	if (ib->length_dw > LOONGGPU_IB_SNAPSHOT_HEAD + LOONGGPU_IB_SNAPSHOT_TAIL) {
		ib->snapshot_tail_len = LOONGGPU_IB_SNAPSHOT_TAIL;
		memcpy(ib->snapshot_tail,
		       base + ib->length_dw - LOONGGPU_IB_SNAPSHOT_TAIL,
		       ib->snapshot_tail_len * sizeof(u32));
	}

	ib->snapshot_valid = true;
}

/**
 * loonggpu_ib_pool_init - Init the IB (Indirect Buffer) pool
 *
 * @adev: loonggpu_device pointer
 *
 * Initialize the suballocator to manage a pool of memory for use as IBs (all
 * asics), plus the separate block the post-reset control test builds its IB in.
 * Returns 0 on success, error on failure.
 */
int loonggpu_ib_pool_init(struct loonggpu_device *adev)
{
	int r;

	if (adev->ib_pool_ready) {
		return 0;
	}
	r = loonggpu_sa_bo_manager_init(adev, &adev->ring_tmp_bo,
				      LOONGGPU_IB_POOL_SIZE*64*1024,
				      LOONGGPU_GPU_PAGE_SIZE,
				      LOONGGPU_GEM_DOMAIN_GTT);
	if (r) {
		return r;
	}
	/*
	 * The block the post-reset control test builds its IB in.  A separate
	 * BO, not a slice of the pool, so the test cannot fail for lack of memory
	 * the device's previous epoch is still holding.
	 */
	r = loonggpu_bo_create_kernel(adev, LOONGGPU_IB_TEST_SIZE,
				      LOONGGPU_GPU_PAGE_SIZE,
				      LOONGGPU_GEM_DOMAIN_GTT,
				      &adev->ib_test_bo,
				      &adev->ib_test_gpu_addr,
				      (void **)&adev->ib_test_ptr);
	if (r) {
		dev_err(adev->dev,
			"failed to allocate the reset control IB (%d)\n", r);
		loonggpu_sa_bo_manager_fini(adev, &adev->ring_tmp_bo);
		return r;
	}

	adev->ib_pool_ready = true;
	if (loonggpu_debugfs_sa_init(adev)) {
		dev_err(adev->dev, "failed to register debugfs file for SA\n");
	}
	return 0;
}

/**
 * loonggpu_ib_pool_fini - Free the IB (Indirect Buffer) pool
 *
 * @adev: loonggpu_device pointer
 *
 * Tear down the suballocator managing the pool of memory
 * for use as IBs (all asics).
 */
void loonggpu_ib_pool_fini(struct loonggpu_device *adev)
{
	if (adev->ib_pool_ready) {
		loonggpu_sa_bo_manager_fini(adev, &adev->ring_tmp_bo);
		adev->ib_pool_ready = false;
	}
	if (adev->ib_test_bo) {
		loonggpu_bo_free_kernel(&adev->ib_test_bo,
					&adev->ib_test_gpu_addr,
					(void **)&adev->ib_test_ptr);
	}
}

/**
 * loonggpu_ib_get_for_test - an IB the recovery control test can always build
 * @adev: device
 * @size: how many bytes the test needs
 * @ib: filled in
 *
 * The same contract as loonggpu_ib_get() for a kernel IB, but from the block
 * reserved at pool init instead of the shared suballocator, so a pool pinned by
 * the epoch a reset is removing cannot stop the reset from testing the hardware.
 * The returned IB has no sa_bo, so loonggpu_ib_free() on it is a no-op and the
 * block is reusable immediately.
 *
 * The callers are the per-ring IB tests, which run one at a time under
 * lock_reset; there is deliberately no exclusion here.
 */
int loonggpu_ib_get_for_test(struct loonggpu_device *adev, unsigned size,
			     struct loonggpu_ib *ib)
{
	if (!adev->ib_test_bo || !adev->ib_test_ptr)
		return -ENODEV;
	if (size > LOONGGPU_IB_TEST_SIZE)
		return -EINVAL;

	memset(ib, 0, sizeof(*ib));
	ib->ptr = adev->ib_test_ptr;
	ib->gpu_addr = adev->ib_test_gpu_addr;
	return 0;
}

/**
 * loonggpu_ib_pool_retire_epoch - release the IB storage of a removed epoch
 * @adev: device
 * @unsignaled: out, how many blocks were still waiting on a fence
 *
 * Called once the reset's proof says the engines it covered are stopped: from
 * then on nothing can read the old epoch's ring command buffers, so the storage
 * they hold is released instead of pinning the pool for ever.
 *
 * Returns the number of blocks released.
 */
unsigned loonggpu_ib_pool_retire_epoch(struct loonggpu_device *adev,
				       unsigned *unsignaled)
{
	if (unsignaled)
		*unsignaled = 0;
	if (!adev->ib_pool_ready)
		return 0;
	return loonggpu_sa_bo_manager_retire_all(&adev->ring_tmp_bo, unsignaled);
}

/**
 * loonggpu_ib_ring_tests - test IBs on the rings
 *
 * @adev: loonggpu_device pointer
 *
 * Test an IB (Indirect Buffer) on each ring.
 * If the test fails, disable the ring.
 * Returns 0 on success, error if the primary GFX ring
 * IB test fails.
 */
int loonggpu_ib_ring_tests(struct loonggpu_device *adev)
{
	unsigned i;
	int r, ret = 0;
	long tmo_gfx, tmo_mm;

	tmo_mm = tmo_gfx = LOONGGPU_IB_TEST_TIMEOUT;

	for (i = 0; i < LOONGGPU_MAX_RINGS; ++i) {
		struct loonggpu_ring *ring = adev->rings[i];
		long tmo;

		if (!ring || !ring->ready)
			continue;

		tmo = tmo_gfx;

		r = loonggpu_ring_test_ib(ring, tmo);
		/* An occupied ring refused the exclusive lease; this says nothing
		 * about hardware health and must not disable a working ring. */
		if (r == -EBUSY || r == -EAGAIN) {
			ret = r;
			continue;
		}
		if (r) {
			ring->ready = false;

			if (ring == &adev->gfx.gfx_ring[0]) {
				/* oh, oh, that's really bad */
				DRM_ERROR("loonggpu: failed testing IB on GFX ring (%d).\n", r);
				adev->accel_working = false;
				return r;

			} else {
				/* the ring is disabled, the device stays usable */
				DRM_ERROR("loonggpu: failed testing IB on ring %d (%d).\n", i, r);
				ret = r;
			}
		}
	}
	return ret;
}

/*
 * Debugfs info
 */
#if defined(CONFIG_DEBUG_FS)

static int loonggpu_debugfs_sa_info(struct seq_file *m, void *data)
{
	struct drm_info_node *node = (struct drm_info_node *) m->private;
	struct drm_device *dev = node->minor->dev;
	struct loonggpu_device *adev = dev->dev_private;

	loonggpu_sa_bo_dump_debug_info(&adev->ring_tmp_bo, m);

	return 0;

}

static const struct drm_info_list loonggpu_debugfs_sa_list[] = {
	{"loonggpu_sa_info", &loonggpu_debugfs_sa_info, 0, NULL},
};

#endif

static int loonggpu_debugfs_sa_init(struct loonggpu_device *adev)
{
#if defined(CONFIG_DEBUG_FS)
	return loonggpu_debugfs_add_files(adev, loonggpu_debugfs_sa_list, 1);
#else
	return 0;
#endif
}

/*
 * Register-query-style admission for indirect buffers.
 *
 * Everything below is about the fields the emitters pack and the range the
 * client named.  It runs before anything is armed and before the ledger's
 * kernel mapping is taken, so a refused IB leaves no state behind.
 */

/*
 * Every ring emitter packs the dword count and the VMID into one control word:
 *
 *     control |= ib->length_dw | (vmid << 24);
 *
 * A count wider than 24 bits would therefore rewrite the VMID field instead of
 * asking for more commands, and the ring would switch address space mid-buffer.
 * The bound is the encoder's, not a hardware limit.
 */
#define LOONGGPU_IB_MAX_DW		0x00ffffffu
/* Flags this driver implements.  An unknown bit is a request nobody honours. */
#define LOONGGPU_IB_SUPPORTED_FLAGS	(LOONGGPU_IB_FLAG_CE | \
					 LOONGGPU_IB_FLAG_PREAMBLE)

static bool loonggpu_ib_bo_is_validated(struct loonggpu_cs_parser *parser,
					struct loonggpu_bo *bo)
{
	struct loonggpu_bo_list_entry *entry;

	/*
	 * A parser whose residency set was never published cannot vouch for any
	 * BO: the loop would start at a NULL head.  A wrong answer here is a
	 * refused submission; a walk over an unpublished list is an oops.
	 */
	if (!parser->validated.next || !parser->validated.prev)
		return false;

	list_for_each_entry(entry, &parser->validated, tv.head)
		if (entry->robj == bo)
			return true;

	return false;
}

/**
 * loonggpu_ib_validate - admit a client indirect buffer
 *
 * @vm: VM the buffer is mapped in
 * @parser: submission whose validated set the backing BO must belong to
 * @chunk_ib: the chunk as it arrived from userspace
 *
 * Checks the length against the encoder field, the VA range against the one
 * mapping that has to cover it, the backing BO against this submission's
 * residency set, and the BO offset against the BO's size.  Returns 0 when the
 * buffer may be emitted, a negative errno otherwise.
 *
 * The IB is read by the engine, so a mapping only has to be present; whether it
 * is writeable is irrelevant here and deliberately not checked.
 */
int loonggpu_ib_validate(struct loonggpu_vm *vm, struct loonggpu_cs_parser *parser,
			 const struct drm_loonggpu_cs_chunk_ib *chunk_ib)
{
	struct loonggpu_bo_va_mapping *mapping;
	struct loonggpu_bo *bo;
	u64 end, first, last, off, bo_end;

	if (!chunk_ib->ib_bytes || (chunk_ib->ib_bytes & 3))
		return -EINVAL;
	if (chunk_ib->ib_bytes / 4 > LOONGGPU_IB_MAX_DW)
		return -E2BIG;
	if (chunk_ib->va_start & 3)
		return -EINVAL;
	if (chunk_ib->flags & ~LOONGGPU_IB_SUPPORTED_FLAGS)
		return -EINVAL;

	end = chunk_ib->va_start + chunk_ib->ib_bytes;
	if (end < chunk_ib->va_start)
		return -EINVAL;

	mapping = loonggpu_vm_bo_lookup_mapping(vm,
				chunk_ib->va_start / LOONGGPU_GPU_PAGE_SIZE);
	if (!mapping || !mapping->bo_va || !mapping->bo_va->base.bo)
		return -ENOENT;

	first = (u64)mapping->start * LOONGGPU_GPU_PAGE_SIZE;
	last = ((u64)mapping->last + 1) * LOONGGPU_GPU_PAGE_SIZE;
	if (chunk_ib->va_start < first || end > last)
		return -ERANGE;

	if (!(mapping->flags & LOONGGPU_PTE_PRESENT))
		return -EACCES;

	bo = mapping->bo_va->base.bo;
	if (!loonggpu_ib_bo_is_validated(parser, bo))
		return -EACCES;

	off = mapping->offset + (chunk_ib->va_start - first);
	bo_end = off + chunk_ib->ib_bytes;
	if (bo_end < off || bo_end > loonggpu_bo_size(bo))
		return -ERANGE;

	return 0;
}

/**
 * loonggpu_ib_admit - admit every client indirect buffer of a submission
 *
 * @parser: submission whose residency set is already published
 *
 * The guarantee is "nothing is emitted before it is admitted", not "admission
 * happens during fill".  It has to run here because the residency set is built
 * by loonggpu_cs_parser_bos(), which runs after loonggpu_cs_ib_fill(); checking
 * during fill would compare against an empty set and refuse every client
 * buffer.
 *
 * Returns 0 when every client buffer may be emitted, the first refusal
 * otherwise.
 */
int loonggpu_ib_admit(struct loonggpu_cs_parser *parser)
{
	struct drm_loonggpu_cs_chunk_ib chunk;
	struct loonggpu_fpriv *fpriv;
	struct loonggpu_vm *vm;
	int i, r;

	if (!parser || !parser->filp || !parser->job)
		return -EINVAL;

	fpriv = parser->filp->driver_priv;
	vm = &fpriv->vm;

	for (i = 0; i < parser->job->num_ibs; i++) {
		struct loonggpu_ib *ib = &parser->job->ibs[i];

		if (!ib->client_owned)
			continue;

		/* The chunk as it arrived, reconstructed from what ib_fill kept: the
		 * validate contract only needs the VA, the byte count and the flags. */
		memset(&chunk, 0, sizeof(chunk));
		chunk.va_start = ib->gpu_addr;
		chunk.ib_bytes = ib->length_dw * 4;
		chunk.flags = ib->flags;

		r = loonggpu_ib_validate(vm, parser, &chunk);
		if (r) {
			DRM_DEBUG("IB admission refused (%d): va %llx bytes %u\n", r,
				  chunk.va_start, chunk.ib_bytes);
			return r;
		}
	}

	return 0;
}
