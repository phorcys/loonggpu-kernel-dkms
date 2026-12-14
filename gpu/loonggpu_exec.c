// SPDX-License-Identifier: MIT
/*
 * LoongGPU queues and EXEC.
 *
 * A queue is a drm_sched entity bound to one VM and one engine type.  EXEC
 * submits an array of IBs to a queue. A self-contained out fence mirrors the
 * scheduler's finished fence without retaining scheduler metadata externally.
 *
 * Each job emits its IBs and fence packet after final VM preparation and
 * publishes them. Successful completion includes hardware writeback and CPU
 * cache maintenance; dispatch failures and cancellation propagate their errors.
 * A failed emission undoes the staged frame before the write pointer is published.
 *
 * Because the writeback word is written before the INTR packet, each job also
 * arms one delayed check of that word: if the interrupt is lost while the
 * engine is healthy, the job completes from that check instead of ending in the
 * scheduler timeout and a full engine reset.
 */
#include <linux/bsearch.h>
#include <linux/delay.h>
#include <linux/dma-fence.h>
#include <linux/dma-fence-chain.h>
#include <linux/dma-map-ops.h>
#include <linux/jiffies.h>


#include <linux/kref.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>

#include <drm/drm_device.h>
#include <drm/drm_exec.h>
#include <drm/drm_file.h>
#include <drm/drm_gem.h>
#include <drm/drm_gpuvm.h>
#include <drm/drm_ioctl.h>
#include <drm/drm_managed.h>
#include <drm/drm_print.h>
#include <drm/drm_syncobj.h>
#include <drm/gpu_scheduler.h>

#include <drm/loonggpu_drm.h>
#include <drm/ttm/ttm_tt.h>

#include "loonggpu_drv.h"
#include "loonggpu_cpipe.h"
#include "loonggpu_fwq.h"
#include "loonggpu_gart.h"
#include "loonggpu_fence.h"
#include "loonggpu_exec_fence.h"
#include "loonggpu_hw.h"
#include "loonggpu_ih.h"
#include "loonggpu_reset.h"
#include "loonggpu_mmu.h"
#include "loonggpu_ttm.h"
#include "loonggpu_vm.h"
#include "loonggpu_sync.h"
#include "loonggpu_sync_native.h"

#define LOONGGPU_EXEC_MAX_IBS	64
#define LOONGGPU_EXEC_MAX_SYNCS	16
#define LOONGGPU_EXEC_MAX_IB_DW	LOONGGPU_VM_IB_MAX_DW	/* 4 MiB of command stream */

static bool loonggpu_bpipe_exec = true;
module_param_named(bpipe_exec, loonggpu_bpipe_exec, bool, 0444);
MODULE_PARM_DESC(bpipe_exec,
		 "LG200 BPIPE EXEC queues (also requires enable_bpipe)");

static bool loonggpu_xdma_exec = true;
module_param_named(xdma_exec, loonggpu_xdma_exec, bool, 0444);
MODULE_PARM_DESC(xdma_exec,
		 "LG200 XDMA EXEC queues (also requires enable_xdma)");

static bool loonggpu_cpipe_workgroups_512;
module_param_named(cpipe_workgroups_512, loonggpu_cpipe_workgroups_512, bool, 0444);
MODULE_PARM_DESC(cpipe_workgroups_512,
		 "enable experimental LG200 CPIPE workgroups of up to 512 invocations");

u64 loonggpu_exec_features(struct loonggpu_device *adev)
{
	u64 features = DRM_LOONGGPU_FEATURE_TIMELINE_SYNCS |
		       DRM_LOONGGPU_FEATURE_LARGE_SYNC_INPUTS;

	/* Native client-VM BPIPE execution is still opt-in during bring-up. */
	if (loonggpu_bpipe_exec && adev->family == LOONGGPU_FAMILY_LG200 &&
	    READ_ONCE(adev->bpipe.ready))
		features |= DRM_LOONGGPU_FEATURE_BPIPE_QUEUE;
	if (loonggpu_xdma_exec && adev->family == LOONGGPU_FAMILY_LG200 &&
	    READ_ONCE(adev->xdma.ready))
		features |= DRM_LOONGGPU_FEATURE_XDMA_QUEUE;
	/* Native compute requires both the CPIPE ring and interrupt handling. */
	if (loonggpu_native_compute_configured(adev) && READ_ONCE(adev->cpipe.ready) &&
	    READ_ONCE(adev->ih.enabled)) {
		features |= DRM_LOONGGPU_FEATURE_COMPUTE_QUEUE;
		if (loonggpu_cpipe_workgroups_512)
			features |= DRM_LOONGGPU_FEATURE_COMPUTE_WORKGROUP_512;
	}
	return features;
}

static struct loonggpu_ring *
loonggpu_queue_ring(struct loonggpu_device *adev, u32 type)
{
	switch (type) {
	case DRM_LOONGGPU_QUEUE_GFX:
	case DRM_LOONGGPU_QUEUE_COMPUTE:
		return &adev->gpipe;
	case DRM_LOONGGPU_QUEUE_COMPUTE_NATIVE:
		if (adev->features & DRM_LOONGGPU_FEATURE_COMPUTE_QUEUE)
			return &adev->cpipe;
		return ERR_PTR(-EOPNOTSUPP);
	case DRM_LOONGGPU_QUEUE_BPIPE:
		if (adev->features & DRM_LOONGGPU_FEATURE_BPIPE_QUEUE)
			return &adev->bpipe;
		return ERR_PTR(-EOPNOTSUPP);
	case DRM_LOONGGPU_QUEUE_XDMA:
		if (adev->features & DRM_LOONGGPU_FEATURE_XDMA_QUEUE)
			return &adev->xdma;
		return ERR_PTR(-EOPNOTSUPP);
	default:
		return ERR_PTR(-EINVAL);
	}
}

struct loonggpu_queue {
	struct drm_sched_entity entity;
	/* Protected by adev->entity_lock, including the last-reference path. */
	struct list_head entity_node;
	/* Keep fence sequence assignment and SPSC queue insertion ordered. */
	struct mutex submit_lock;
	struct loonggpu_device *adev;
	struct loonggpu_vm *vm;
	struct loonggpu_ring *ring;
	struct kref kref;
	u64 fence_context;
	u32 id;
	u32 type;
};

/* Independent allocation: external fence references can outlive the job. */
struct loonggpu_cpu_fence {
	struct dma_fence base;
	spinlock_t lock;
};

static unsigned int loonggpu_job_timeout_ms = 5000;
module_param_named(job_timeout_ms, loonggpu_job_timeout_ms, uint, 0444);
MODULE_PARM_DESC(job_timeout_ms, "submission timeout in milliseconds");

/* A descriptor address is known only after an EXEC input has signalled.
 * Preserve its submission-time GPUVA translations independently of later
 * logical bind publications. The admitted BO set owns these objects.
 */
struct loonggpu_mq_mapping {
	u64 start, end, offset;
	u32 access;
	struct loonggpu_bo *bo;
};

struct lg200_kernel_descriptor {
	u32 flags;
	u16 local[3], reserved;
	u32 grid[3], private_bytes, shared_bytes;
	u32 entry[2], kernarg[2], rsrc0, rsrc1;
	u32 reserved_tail[10];
};
static_assert(sizeof(struct lg200_kernel_descriptor) == 96);
static_assert(LOONGGPU_MQ_KD_OFFSET >= LOONGGPU_MQ_PRODUCER_OFFSET + sizeof(u64));
static_assert(IS_ALIGNED(LOONGGPU_MQ_KD_OFFSET, 8));
static_assert(LOONGGPU_MQ_KD_OFFSET + sizeof(struct lg200_kernel_descriptor) <=
	      LOONGGPU_MQ_WRITEBACK_OFFSET);

struct loonggpu_job {
	struct loonggpu_vm_ticket ticket;
	struct drm_sched_job base;
	struct work_struct cleanup_work;
	/* Scheduler preparation holds wait ownership, never installed PT state. */
	struct work_struct prepare_work;
	/* Final maintenance races complete on the same drained worker queue. */
	struct work_struct dispatch_work;
#ifdef __KERNEL__
	struct dma_fence_cb native_finished_cb;
	struct dma_fence_cb consumed_cb;
	struct dma_fence *consumed_parent;
#endif
	struct dma_fence *prepare_done;
	struct dma_fence *prepare_dependency;
	struct loonggpu_fence *prepare_raw;
	struct loonggpu_fence *emit_raw;
	bool prepare_queued;
	unsigned long prepare_deadline;
	bool prepare_started;
	int prepare_error;
	bool cleanup_from_kill;
	struct loonggpu_queue *queue;
	struct drm_gpuvm *gpuvm;
	struct loonggpu_sync_inputs inputs;
	/* Scheduler context pruning preserves ordering, not every fence error. */
	struct dma_fence **kernel_deps;
	size_t kernel_dep_count;
	struct loonggpu_vm_exec_state vm_state;
	/* Optional explicit VA scope. NULL/zero preserves whole-VM admission. */
	struct loonggpu_vm_exec_scope scope;
	bool scoped;
	bool implicit_sync;
	struct drm_loonggpu_exec_ib *ibs;
	struct loonggpu_mq_mapping *mq_mappings;
	size_t mq_mapping_count;
	struct lg200_kernel_descriptor *mq_kd;
	u32 *mq_stream;
	u32 mq_count;
	unsigned long mq_deadline;
	u32 ib_count;
	/* Watches this job's writeback in case the IH interrupt is lost. */
	struct loonggpu_fence_fallback fence_fallback;
	/*
	 * Read-side cache maintenance: when the job retires, the buffers it
	 * wrote are still potentially cached on the CPU side, so the next
	 * userspace read could see pre-submission data.  The work runs from the
	 * fence callback (irq context cannot do cache maintenance itself).
	 */
	struct work_struct cpu_sync_work;
	struct dma_fence_cb cpu_sync_cb;
	struct dma_fence *cpu_parent;
	struct dma_fence *cpu_done;
	/* Detached from all job/device metadata when scheduler completion arrives. */
	struct dma_fence *done;
	/* Immutable submission resources, including one reference per BO. */
	struct loonggpu_bo **bos;
	size_t bo_count;
	bool cpu_sync;
	/* Zeroed with the job, including any entries not reached on failure. */
	struct loonggpu_vm_ib_snapshot ib_views[];
};

static void loonggpu_queue_register_entity(struct loonggpu_queue *queue)
{
	struct loonggpu_device *adev = queue->adev;

	/* The ioctl's unplug gate keeps the scheduler alive during publication. */
	mutex_lock(&adev->entity_lock);
	list_add_tail(&queue->entity_node, &adev->entities);
	mutex_unlock(&adev->entity_lock);
}

bool loonggpu_native_jobs_queued(struct loonggpu_device *adev)
{
	struct loonggpu_queue *queue;
	bool queued = false;

	if (!loonggpu_native_compute_configured(adev))
		return false;

	mutex_lock(&adev->entity_lock);
	list_for_each_entry(queue, &adev->entities, entity_node) {
		if (queue->type == DRM_LOONGGPU_QUEUE_COMPUTE_NATIVE &&
		    spsc_queue_count(&queue->entity.job_queue)) {
			queued = true;
			break;
		}
	}
	mutex_unlock(&adev->entity_lock);
	return queued;
}

static void loonggpu_queue_entity_fini_locked(struct loonggpu_queue *queue)
{
	lockdep_assert_held(&queue->adev->entity_lock);
	if (list_empty(&queue->entity_node))
		return;

	/*
	 * fini kills queued jobs without waiting for their external dependencies.
	 * Core kill work keeps those dependencies and eventually calls free_job;
	 * each such job retains its queue and GPUVM. Never finalize the entity
	 * again when that last job reference drops after scheduler destruction.
	 */
	drm_sched_entity_fini(&queue->entity);
	list_del_init(&queue->entity_node);
}

static void loonggpu_queue_entity_fini(struct loonggpu_queue *queue)
{
	mutex_lock(&queue->adev->entity_lock);
	loonggpu_queue_entity_fini_locked(queue);
	mutex_unlock(&queue->adev->entity_lock);
}

/* Caller has excluded new submissions, including ioctls holding a queue ref. */
static void loonggpu_queue_stop_all(struct loonggpu_device *adev)
{
	struct loonggpu_queue *queue, *tmp;

	/*
	 * A zero-kref release also takes this lock before unlinking/freeing.
	 * Thus even a queue whose final put is racing us remains valid here.
	 * Include queues removed from a file IDR but still owned by pending jobs.
	 */
	mutex_lock(&adev->entity_lock);
	list_for_each_entry_safe(queue, tmp, &adev->entities, entity_node)
		loonggpu_queue_entity_fini_locked(queue);
	mutex_unlock(&adev->entity_lock);
}

static void loonggpu_queue_release(struct kref *kref)
{
	struct loonggpu_queue *queue =
		container_of(kref, struct loonggpu_queue, kref);

	loonggpu_queue_entity_fini(queue);
	if (queue->type == DRM_LOONGGPU_QUEUE_COMPUTE_NATIVE)
		loonggpu_cpipe_close(queue->vm);
	mutex_destroy(&queue->submit_lock);
	drm_gpuvm_put(&queue->vm->gpuvm);
	kfree(queue);
}

/* Bring-up diagnostics: per-job VM and IB address breadcrumbs. */
bool loonggpu_bringup_debug;
module_param_named(bringup_debug, loonggpu_bringup_debug, bool, 0644);
MODULE_PARM_DESC(bringup_debug,
		 "log per-job VM/IB address breadcrumbs (bring-up only)");

static bool loonggpu_stall_kick;
module_param_named(stall_kick, loonggpu_stall_kick, bool, 0644);
MODULE_PARM_DESC(stall_kick, "bring-up: publish nothing so jobs time out (recovery test)");

/* The debug inline path uses the captured BO and offset, never a newer tree. */
static int loonggpu_job_emit_inline(struct loonggpu_ring *ring,
				    const struct loonggpu_vm_ib_snapshot *snapshot)
{
	struct loonggpu_bo *bo = snapshot->inline_bo;
	struct iosys_map map;
	u32 done = 0;
	int ret;

	if (!bo)
		return -EINVAL;
	/* The caller holds VM and ring locks in the fence signalling path. */
	if (!dma_resv_trylock(bo->tbo.base.resv))
		return -EBUSY;
	ret = loonggpu_gem_vmap(&bo->tbo.base, &map);
	if (ret)
		goto out_unlock;
	while (done < snapshot->size_dw) {
		u32 words[64];
		u32 count = min_t(u32, ARRAY_SIZE(words), snapshot->size_dw - done);

		iosys_map_memcpy_from(words, &map, snapshot->inline_offset +
				      (u64)done * sizeof(u32), count * sizeof(u32));
		ret = loonggpu_ring_emit(ring, words, count);
		if (ret)
			break;
		done += count;
	}
	loonggpu_gem_vunmap(&bo->tbo.base, &map);
out_unlock:
	dma_resv_unlock(bo->tbo.base.resv);
	return ret;
}

/*
 * Client buffers keep their DMA mappings across CPU writes and engine use.
 * Preserve both DMA ownership handoffs; the DMA API accounts for the device's
 * reported coherency and any bounce mapping. Mapping once does not establish
 * visibility for later CPU writes on a non-coherent device. Conversely, these
 * calls do not prove that this platform is non-coherent, nor do they implement
 * the GPU's shader, texture or render-cache dependencies.
 *
 * Capture the mapped BO set under submission reservations. Both cache
 * directions use that immutable set; later binds cannot change it. The
 * scheduler's finished fence covers CPU visibility as well as hardware work.
 */
static bool loonggpu_client_dma_sync = true;
module_param_named(client_dma_sync, loonggpu_client_dma_sync, bool, 0644);
MODULE_PARM_DESC(client_dma_sync,
		 "clean the VM's mapped buffers before submitting (non-coherent DMA)");

static const char *loonggpu_cpu_fence_driver_name(struct dma_fence *fence)
{
	return "loonggpu";
}

static const char *loonggpu_cpu_fence_timeline_name(struct dma_fence *fence)
{
	return "cpu-sync";
}

static const struct dma_fence_ops loonggpu_cpu_fence_ops = {
	.get_driver_name = loonggpu_cpu_fence_driver_name,
	.get_timeline_name = loonggpu_cpu_fence_timeline_name,
	/* base is first; the core's default release is RCU safe. */
};

/* Also serves as a deferred dispatch parent when no CPU sync is needed.
 * The allocation contains no job/device pointer and can outlive cleanup. */
static int loonggpu_job_alloc_cpu_done(struct loonggpu_job *job)
{
	struct loonggpu_cpu_fence *done;

	if (job->cpu_done)
		return 0;
	done = kzalloc_obj(*done, GFP_KERNEL);
	if (!done)
		return -ENOMEM;
	spin_lock_init(&done->lock);
	dma_fence_init(&done->base, &loonggpu_cpu_fence_ops, &done->lock,
		       dma_fence_context_alloc(1), 1);
	job->cpu_done = &done->base;
	return 0;
}

static void loonggpu_job_sync_bos(struct loonggpu_job *job,
				 enum dma_data_direction direction)
{
	if (!job->cpu_sync)
		return;
	for (size_t i = 0; i < job->bo_count; i++)
		loonggpu_bo_dma_sync(job->bos[i], direction);
}

static void loonggpu_job_cpu_sync_work(struct work_struct *work)
{
	struct loonggpu_job *job = container_of(work, struct loonggpu_job, cpu_sync_work);
	bool cookie = dma_fence_begin_signalling();
	int status = dma_fence_get_status(job->cpu_parent);

	/* Error signalling is not evidence that DMA has stopped. */
	if (status <= 0)
		dma_fence_set_error(job->cpu_done, status ?: -EIO);
	else
		loonggpu_job_sync_bos(job, DMA_FROM_DEVICE);
	dma_fence_signal(job->cpu_done);
	dma_fence_end_signalling(cookie);
}

static void loonggpu_job_cpu_sync_cb(struct dma_fence *fence,
				     struct dma_fence_cb *cb)
{
	struct loonggpu_job *job = container_of(cb, struct loonggpu_job, cpu_sync_cb);

	queue_work(job->queue->adev->cpu_sync_wq, &job->cpu_sync_work);
}

#ifdef __KERNEL__
static void loonggpu_job_consumed_cb(struct dma_fence *fence,
				     struct dma_fence_cb *cb)
{
	struct loonggpu_job *job =
		container_of(cb, struct loonggpu_job, consumed_cb);

	if (!READ_ONCE(fence->error))
		loonggpu_vm_note_consumed_generation(job->queue->vm,
						    &job->vm_state);
}
#endif

/* Consume the hardware caller reference and return the scheduler's parent. */
static struct dma_fence *loonggpu_job_arm_cpu_sync(struct loonggpu_job *job,
						struct dma_fence *fence)
{
	if (!job->cpu_done)
		return fence;

	job->cpu_parent = fence;
	/* -ENOENT means an immediate IRQ already retired this frame. */
	if (dma_fence_add_callback(fence, &job->cpu_sync_cb, loonggpu_job_cpu_sync_cb))
		queue_work(job->queue->adev->cpu_sync_wq, &job->cpu_sync_work);
	return dma_fence_get(job->cpu_done);
}

static void loonggpu_job_kernel_deps_fini(struct loonggpu_job *job)
{
	for (size_t i = 0; i < job->kernel_dep_count; i++)
		dma_fence_put(job->kernel_deps[i]);
	kvfree(job->kernel_deps);
	job->kernel_deps = NULL;
	job->kernel_dep_count = 0;
}

/* An earlier pending peer must not hide an already known kernel error. */
static int loonggpu_job_kernel_deps_status(struct loonggpu_job *job)
{
	int status = 0;

	for (size_t i = 0; i < job->kernel_dep_count; i++) {
		int ret = dma_fence_get_status(job->kernel_deps[i]);

		if (ret < 0)
			return ret;
		if (!ret)
			status = -EAGAIN;
	}
	return status;
}

static void loonggpu_job_prepare_release(struct loonggpu_job *job)
{
	kfree(job->prepare_raw);
	job->prepare_raw = NULL;
	dma_fence_put(job->prepare_dependency);
	job->prepare_dependency = NULL;
}

static void loonggpu_job_release_resources(struct loonggpu_job *job)
{
	/* Entity kill skips prepare_job and need not wait for its private fence.
	 * Join the producer before dropping any job/VM/device/module owner. */
	flush_work(&job->prepare_work);
	loonggpu_job_prepare_release(job);
	kfree(job->mq_kd);
	kvfree(job->mq_mappings);
	kfree(job->mq_stream);
	kfree(job->emit_raw);
	dma_fence_put(job->prepare_done);
	if (job->cpu_parent)
		dma_fence_remove_callback(job->cpu_parent, &job->cpu_sync_cb);
	/* Never cancel cache maintenance after successful hardware completion. */
	flush_work(&job->cpu_sync_work);
#ifdef __KERNEL__
	/* Removing even an already signaled callback joins the IRQ before
	 * the VM and the job containing its callback can be released. */
	if (job->consumed_parent) {
		dma_fence_remove_callback(job->consumed_parent, &job->consumed_cb);
		dma_fence_put(job->consumed_parent);
	}
#endif
	dma_fence_put(job->cpu_parent);
	dma_fence_put(job->cpu_done);
	loonggpu_vm_ticket_fini(&job->ticket);
	dma_fence_put(job->done);
	for (size_t i = 0; i < job->bo_count; i++)
		drm_gem_object_put(&job->bos[i]->tbo.base);
	kvfree(job->bos);
	for (u32 i = 0; i < job->ib_count; i++)
		loonggpu_vm_ib_fini(&job->ib_views[i]);
	loonggpu_sync_inputs_fini(&job->inputs);
	loonggpu_job_kernel_deps_fini(job);
	dma_fence_put(job->vm_state.update);
	dma_fence_put(job->vm_state.range);
	for (u32 i = 0; i < job->vm_state.range_fence_count; i++)
		dma_fence_put(job->vm_state.range_fences[i]);
}

/* A VM_BIND allocating page tables may enter reclaim with VM access held.
 * A published fence must be able to finish even if reclaim waits for it.
 * Drop the whole acquisition on contention before deferring to the worker.
 */
static int loonggpu_job_trylock_vm(struct loonggpu_job *job)
{
	struct loonggpu_vm *vm = job->queue->vm;
	int ret;

	ret = loonggpu_reset_read_trylock(vm->adev);
	if (ret)
		return ret == -EAGAIN ? LOONGGPU_VM_UPDATE_RETRY : ret;
	if (!mutex_trylock(&vm->bind_admission_lock))
		goto unlock_reset;
	if (!down_read_trylock(&vm->lock))
		goto unlock_admission;
	if (mutex_trylock(&vm->pt_lock))
		return 0;
	up_read(&vm->lock);
unlock_admission:
	mutex_unlock(&vm->bind_admission_lock);
unlock_reset:
	loonggpu_reset_read_unlock(vm->adev);
	return LOONGGPU_VM_UPDATE_RETRY;
}

/* Bound CPU-side contention separately from the maintenance frame budget. */
#define LOONGGPU_EXEC_ACCESS_TIMEOUT_MS 2000

/* Successful return keeps admission/reset/VM/PT locked through IB publication. A
 * maintenance wait instead retains only the exact dependency and raw storage.
 * Every retry revalidates the captured view and all IB pages before any emit.
 * prepare_job and run_job take one step; a slow step moves to a shared worker.
 * Dispatch rechecks under the same locks: preparation is not a reservation.
 * The fixed retry budget spans both stages, not scheduler/lock acquisition. */
static int loonggpu_job_lock_vm(struct loonggpu_job *job, bool nonblock)
{
	struct loonggpu_ring *ring = job->queue->ring;
	struct loonggpu_vm *vm = job->queue->vm;
	struct loonggpu_fence *raw = job->prepare_raw;
	struct dma_fence *dependency = job->prepare_dependency;
	unsigned long deadline = job->prepare_deadline;
	unsigned long slot_deadline = jiffies + msecs_to_jiffies(loonggpu_job_timeout_ms);
	unsigned long access_deadline = jiffies + msecs_to_jiffies(LOONGGPU_EXEC_ACCESS_TIMEOUT_MS);
	bool started = job->prepare_started;
	unsigned int access_retries = 0;
	int ret;
	u32 i;

	/* Keep a slot long enough for this worker to observe its own PGD
	 * installation under contention. The successful final step holds
	 * pt_lock until the hardware-use fence is published. */
	if (!nonblock)
		atomic_inc(&vm->dispatch_preparing);
	for (;;) {
		struct dma_fence *next = NULL;

		/* Slot replacement, close or reset refusal cannot hide a late
		 * error on the exact maintenance dependency already observed. */
		ret = dependency ? dma_fence_get_status(dependency) : 0;
		if (ret < 0)
			break;
		ret = loonggpu_sync_inputs_status(&job->inputs);
		if (!ret)
			ret = loonggpu_job_kernel_deps_status(job);
		if (ret)
			break;
		ret = loonggpu_job_trylock_vm(job);
		if (ret) {
			if (ret != LOONGGPU_VM_UPDATE_RETRY)
				break;
			if (READ_ONCE(vm->banned)) {
				ret = job->vm_state.update ? dma_fence_get_status(job->vm_state.update) : 0;
				ret = ret < 0 ? ret : -ENODEV;
				break;
			}
			if (nonblock)
				break;
			if (time_after_eq(jiffies, access_deadline)) {
				ret = -ETIMEDOUT;
				break;
			}
			/* EXEC publication normally releases admission within a few
			 * microseconds. Avoid parking the engine for a millisecond
			 * on this common, short-lived contention. Longer contention
			 * retains the existing bounded sleep and timeout. */
			if (access_retries < 8) {
				access_retries++;
				usleep_range(50, 100);
			} else {
				usleep_range(1000, 2000);
			}
			continue;
		}
		access_retries = 0;
		if (!ring->ready) {
			ret = -ENODEV;
		} else if (READ_ONCE(vm->banned)) {
			/* A later close must not hide the causal mapping error. */
			ret = job->vm_state.update ? dma_fence_get_status(job->vm_state.update) : 0;
			ret = ret < 0 ? ret : -ENODEV;
		} else {
			ret = loonggpu_vm_exec_check(vm, &job->vm_state);
			/* A published update may still be settling when scheduler
			 * dispatch rechecks the immutable EXEC snapshot.  Convert that
			 * race into the exact canonical dependency instead of exposing
			 * -EAGAIN to userspace. */
#ifdef __KERNEL__
			if (ret == -EAGAIN && job->vm_state.update) {
				int update_status =
					dma_fence_get_status(job->vm_state.update);

				if (update_status <= 0) {
					next = dma_fence_get(job->vm_state.update);
					ret = update_status ?: LOONGGPU_VM_UPDATE_WAIT;
				}
			}
#endif
			for (i = 0; !ret && i < job->ib_count; i++)
				ret = loonggpu_vm_ib_check(vm, &job->ib_views[i]);
			if (!ret) {
				/* A bind admitted after this EXEC may already have published
				 * additive PTEs while its command-port completion waits for this
				 * submission's ticket.  This older immutable mapping snapshot is
				 * still valid for the EXEC and must be allowed to dispatch, or the
				 * update worker would wait on this job while this job waited on the
				 * same update fence.  Destructive binds cannot reach this state
				 * because their publication waits for prior consumers first. */
				bool newer_mapping_pending =
					vm->mapping_seq > job->vm_state.mapping_seq &&
					job->vm_state.mapping_seq <= vm->installed_seq;

				u32 hardware_epoch = atomic_read(&ring->adev->vmid_gen);

				/* A parked job keeps its mappings across sleep, but even
				 * an additive bind cannot supply the lost PGD installation.
				 * Record the epoch used by completion only after revalidation.
				 */
				if (!newer_mapping_pending || (!vm->gart_identity && !vm->pgd_ready) ||
				    job->vm_state.hardware_epoch != hardware_epoch)
					ret = loonggpu_vm_prepare_step_locked(vm, &raw,
									 dependency, &next);
				if (!ret)
					job->vm_state.hardware_epoch = hardware_epoch;
			}
		}
		dma_fence_put(dependency);
		dependency = next;
		if (!ret)
			break; /* Caller keeps reset/VM/PT through publication or unlock. */
		mutex_unlock(&vm->pt_lock);
		up_read(&vm->lock);
		loonggpu_reset_read_unlock(ring->adev);
		mutex_unlock(&vm->bind_admission_lock);
		if (ret < 0)
			break;
		if (ret == LOONGGPU_VM_WAIT_SLOT) {
			/* Other clients may legitimately occupy all host slots for
			 * longer than one page-table update. No update is in flight
			 * for this dispatch until it has a slot of its own. */
			started = false;
			if (nonblock)
				break;
			if (time_after_eq(jiffies, slot_deadline)) {
				ret = -EBUSY;
				break;
			}
			usleep_range(1000, 2000);
			continue;
		}
		if (!started) {
			started = true;
			deadline = jiffies + msecs_to_jiffies(LOONGGPU_VM_FLUSH_TIMEOUT_MS);
		}
		if (!time_before(jiffies, deadline)) {
			ret = -ETIMEDOUT;
			break;
		}
		if (nonblock)
			break;
		if (ret == LOONGGPU_VM_UPDATE_ALLOC) {
			raw = kzalloc_obj(*raw, GFP_NOWAIT);
			if (!raw) {
				ret = -ENOMEM;
				break;
			}
		} else if (ret == LOONGGPU_VM_UPDATE_WAIT || ret == LOONGGPU_VM_UPDATE_RETRY) {
			/* The next GPUVM step polls WB as well as IRQ completion. */
			usleep_range(50, 100);
		} else {
			ret = -EIO;
			break;
		}
	}
	if (!nonblock)
		atomic_dec(&vm->dispatch_preparing);
	job->prepare_raw = raw;
	job->prepare_dependency = dependency;
	job->prepare_deadline = deadline;
	job->prepare_started = started;
	return ret;
}

static void loonggpu_job_unlock_vm(struct loonggpu_job *job)
{
	mutex_unlock(&job->queue->vm->pt_lock);
	up_read(&job->queue->vm->lock);
	loonggpu_reset_read_unlock(job->queue->ring->adev);
	mutex_unlock(&job->queue->vm->bind_admission_lock);
}

static int loonggpu_mq_read_bo(struct loonggpu_job *job, struct loonggpu_bo *bo,
			       u64 offset, void *dst, size_t bytes, unsigned long deadline)
{
	struct drm_gem_object *obj = &bo->tbo.base;
	struct iosys_map map;
	int ret;

	if (offset > bo->size || bytes > bo->size - offset)
		return -EINVAL;
	while (!dma_resv_trylock(obj->resv)) {
		if (READ_ONCE(job->queue->vm->banned))
			return -ENODEV;
		if (time_after_eq(jiffies, deadline))
			return -ETIMEDOUT;
		usleep_range(100, 200);
	}
	ret = loonggpu_gem_vmap(obj, &map);
	if (!ret) {
		loonggpu_bo_dma_sync(bo, DMA_FROM_DEVICE);
		iosys_map_memcpy_from(dst, &map, offset, bytes);
		loonggpu_gem_vunmap(obj, &map);
	}
	dma_resv_unlock(obj->resv);
	return ret;
}

static int loonggpu_job_prepare_mcs(struct loonggpu_job *job);

/* Native IBs are byte streams for the private MQ. Copy after scheduler
 * dependencies have finished and before acquiring VM/reset publication locks.
 * Captured BOs and offsets stay owned by the job until its fence retires. */
static int loonggpu_job_copy_mcs(struct loonggpu_job *job)
{
	unsigned long deadline = jiffies + msecs_to_jiffies(LOONGGPU_EXEC_ACCESS_TIMEOUT_MS);
	u32 copied = 0;

	for (u32 i = 0; i < job->ib_count; i++) {
		struct loonggpu_vm_ib_snapshot *ib = &job->ib_views[i];
		u32 remaining = ib->size_dw;

		for (u32 p = 0; p < ib->page_count; p++) {
			struct loonggpu_vm_ib_page *page = &ib->pages[p];
			u32 count = min_t(u32, remaining, LOONGGPU_PAGE_SIZE / sizeof(u32));
			int ret = loonggpu_mq_read_bo(job, page->bo, page->offset,
						      job->mq_stream + copied,
						      count * sizeof(u32), deadline);
			if (ret)
				return ret;
			copied += count;
			remaining -= count;
		}
		if (remaining)
			return -EINVAL;
	}
	return 0;
}

static void loonggpu_job_prepare_work(struct work_struct *work)
{
	struct loonggpu_job *job = container_of(work, struct loonggpu_job, prepare_work);
	int ret = 0;

	if (job->queue->type == DRM_LOONGGPU_QUEUE_COMPUTE_NATIVE) {
		ret = loonggpu_sync_inputs_status(&job->inputs);
		if (!ret)
			ret = loonggpu_job_kernel_deps_status(job);
		if (!ret)
			ret = loonggpu_job_copy_mcs(job);
		if (!ret)
			ret = loonggpu_job_prepare_mcs(job);
	}
	if (!ret) {
		ret = loonggpu_job_lock_vm(job, false);
		if (!ret)
			loonggpu_job_unlock_vm(job);
	}
	job->prepare_error = ret;
	/* Lock acquisition above may sleep. Keep the signalling section limited
	 * to publishing the private completion fence. */
	{
		bool cookie = dma_fence_begin_signalling();

		if (ret)
			dma_fence_set_error(job->prepare_done, ret);
		/* No job-owned state is accessed after signalling: run_job may start
		 * immediately. Cleanup still joins this worker before freeing the job. */
		dma_fence_signal(job->prepare_done);
		dma_fence_end_signalling(cookie);
	}
}

static struct dma_fence *loonggpu_prepare_job(struct drm_sched_job *sched_job,
					    struct drm_sched_entity *entity)
{
	struct loonggpu_job *job = container_of(sched_job, struct loonggpu_job, base);
	int ret;

	if (job->prepare_queued)
		return dma_fence_get_status(job->prepare_done) ? NULL :
			dma_fence_get(job->prepare_done);
	if (job->prepare_error)
		return NULL;
	/* Snapshot native IBs after input fences and before consuming the
	 * single hardware credit. The worker can sleep on a BO reservation. */
	if (job->queue->type == DRM_LOONGGPU_QUEUE_COMPUTE_NATIVE)
		goto queue_prepare;
	ret = loonggpu_job_lock_vm(job, true);
	if (!ret) {
		loonggpu_job_unlock_vm(job);
		return NULL;
	}
	if (ret < 0) {
		job->prepare_error = ret;
		return NULL;
	}
	/* A private context prevents scheduler same-entity/pipelining shortcuts.
	 * The independently allocated fence can outlive both job and worker. */
queue_prepare:
	job->prepare_queued = true;
	queue_work(job->queue->ring->adev->exec_prepare_wq, &job->prepare_work);
	return dma_fence_get(job->prepare_done);
}

/* Caller holds admission/reset/VM/PT from the final successful GPUVM step. */
static struct dma_fence *loonggpu_job_emit(struct loonggpu_job *job)
{
	struct loonggpu_ring *ring = job->queue->ring;
	struct dma_fence *fence;
	u32 i;
	int ret;

	mutex_lock(&ring->emit_lock);
	/* Firmware pipe association is separate from shared page-table state. */
	if (!job->queue->vm->gart_identity) {
		ret = loonggpu_ring_emit_vm_bind(ring, job->queue->vm->vmid, job->queue->vm->pasid);
		if (ret)
			goto err_unlock;
	}

	/* The engine is about to read these buffers: make the CPU's stores
	 * visible first (see loonggpu_job_sync_bos). */
	loonggpu_job_sync_bos(job, DMA_TO_DEVICE);

	for (i = 0; i < job->ib_count; i++) {

		if (loonggpu_ring_inline_ib && ring->type == LOONGGPU_RING_GPIPE) {
			ret = loonggpu_job_emit_inline(ring, &job->ib_views[i]);
			if (ret)
				goto err_unlock;
			continue;
		}
		if (loonggpu_bringup_debug)
			dev_info(ring->adev->drm.dev,
				 "ib: vm %u vmid %u ib[%u] addr 0x%llx dw %u\n",
				 job->queue->vm->id, job->queue->vm->vmid, i,
				 (unsigned long long)job->ibs[i].addr,
				 job->ibs[i].size_dw);
		ret = loonggpu_ring_emit_ib(ring,
				job->queue->vm->gart_identity ?
				job->queue->vm->gart_base +
				job->ibs[i].addr :
				job->ibs[i].addr,
				job->ibs[i].size_dw,
				job->queue->vm->gart_identity ?
				0 : job->queue->vm->vmid);
		if (ret)
			goto err_unlock;
	}

	ret = loonggpu_ring_emit_fence(ring, ring->fence_drv.sync_seq + 1);
	if (ret)
		goto err_unlock;

	fence = dma_fence_get(loonggpu_fence_arm(ring, job->emit_raw));
	job->emit_raw = NULL;

	if (!loonggpu_stall_kick) {
		/* Record hardware ownership before an immediate completion IRQ. */
		loonggpu_vm_ticket_issue(&job->ticket);
		loonggpu_vm_note_use(job->queue->vm, ring, fence);
	#ifdef __KERNEL__
		job->consumed_parent = dma_fence_get(fence);
		if (dma_fence_add_callback(fence, &job->consumed_cb,
					   loonggpu_job_consumed_cb))
			loonggpu_job_consumed_cb(fence, &job->consumed_cb);
	#endif
		loonggpu_ring_kick(ring);
	} else {
		loonggpu_ring_undo(ring);
	}
	mutex_unlock(&ring->emit_lock);
	mutex_unlock(&job->queue->vm->pt_lock);
	up_read(&job->queue->vm->lock);

	/*
	 * The IH is the only completion path; a lost interrupt on a healthy
	 * engine must not turn into a timeout and a full reset.  The writeback
	 * packet precedes the INTR in the published frame, so arm one bounded
	 * check of the job's sequence number.  Only a published frame has a
	 * writeback to check (the stall experiment publishes nothing).
	 */
	if (!loonggpu_stall_kick) {
		loonggpu_ring_fence_fallback_arm(ring, &job->fence_fallback,
						 fence);
		/* Arm the read-side cache maintenance: when this fence retires,
		 * the buffers the engine wrote must be invalidated for the CPU. */
		if (job->cpu_sync)
			fence = loonggpu_job_arm_cpu_sync(job, fence);
	}

	loonggpu_reset_read_unlock(ring->adev);
	mutex_unlock(&job->queue->vm->bind_admission_lock);
	return fence;

err_unlock:
	/* Nothing was published: drop the staged frame and leave wptr alone. */
	loonggpu_ring_undo(ring);
	mutex_unlock(&ring->emit_lock);
	mutex_unlock(&job->queue->vm->pt_lock);
	up_read(&job->queue->vm->lock);
	loonggpu_reset_read_unlock(ring->adev);
	mutex_unlock(&job->queue->vm->bind_admission_lock);

	return ERR_PTR(ret);
}

/* LG200 firmware MCS, fixed Vulkan KD flags 0x0fac. Accept one complete
 * no-scratch launch per IB. State-command offsets select firmware registers,
 * so validate each offset and payload width in order before publication. */
#define LG200_MCS_CFG(offset, count) (0x89u | ((offset) >> 2 << 8) | ((count) << 20))
struct lg200_mcs_launch {
	u32 apertures, local, group_hi, private_hi;
	u32 program, entry[2], rsrc0, rsrc1;
	u32 private_buffer, descriptor[4];
	u32 dispatch_ptr, kd[2];
	u32 kernarg_ptr, kernarg[2];
	u32 private_init, backing[2];
	u32 private_size, slot_size;
	u32 group, groups[3], wait, cinv, submit, signal[2], barrier;
};

static int loonggpu_mq_mapping_cmp(const void *key, const void *element)
{
	const struct loonggpu_mq_mapping *mapping = element;
	u64 addr = *(const u64 *)key;

	if (addr < mapping->start)
		return -1;
	return addr >= mapping->end;
}

/* Walk the same admitted translations for the access check and the copy.
 * Both the scope ranges and the GPUVA intervals are in address order.
 */
static int loonggpu_mq_range(struct loonggpu_job *job, u64 addr, size_t bytes,
			     u32 access, void *dst)
{
	unsigned long deadline = jiffies + msecs_to_jiffies(LOONGGPU_EXEC_ACCESS_TIMEOUT_MS);
	const struct loonggpu_mq_mapping *m;

	if (!bytes || !job->mq_mapping_count || addr > U64_MAX - bytes)
		return -EINVAL;
	m = bsearch(&addr, job->mq_mappings, job->mq_mapping_count,
		    sizeof(*m), loonggpu_mq_mapping_cmp);
	if (!m)
		return -EINVAL;
	for (; m < job->mq_mappings + job->mq_mapping_count; m++) {
		size_t chunk = min_t(u64, bytes, m->end - addr);
		int ret;

		if (addr < m->start || (m->access & access) != access)
			return -EINVAL;
		if (dst) {
			ret = loonggpu_mq_read_bo(job, m->bo, m->offset + (addr - m->start),
						 dst, chunk, deadline);
			if (ret)
				return ret;
			dst += chunk;
		}
		bytes -= chunk;
		if (!bytes)
			return 0;
		addr += chunk;
	}
	return -EINVAL;
}

static bool loonggpu_mcs_address(struct loonggpu_job *job, const u32 pair[2],
				 u32 alignment, u32 bytes, u32 access)
{
	u64 addr = pair[0] | (u64)pair[1] << 32;

	return IS_ALIGNED(addr, alignment) &&
		!loonggpu_mq_range(job, addr, bytes, access, NULL);
}

static bool loonggpu_mcs_launch_valid(struct loonggpu_job *job,
				      const u32 *stream, u32 count)
{
	const struct lg200_mcs_launch *cmd = (const void *)stream;
	const u32 max_invocations = loonggpu_cpipe_workgroups_512 ? 512 : 256;
	u32 x, y, z, threads;

	if (count != ALIGN(sizeof(*cmd), 64) / sizeof(u32))
		return false;
	if (cmd->apertures != LG200_MCS_CFG(4, 3) ||
	    cmd->program != LG200_MCS_CFG(0x20, 4) ||
	    cmd->private_buffer != LG200_MCS_CFG(0x40, 4) ||
	    cmd->dispatch_ptr != LG200_MCS_CFG(0x50, 2) ||
	    cmd->kernarg_ptr != LG200_MCS_CFG(0x58, 2) ||
	    cmd->private_init != LG200_MCS_CFG(0x60, 2) ||
	    cmd->private_size != LG200_MCS_CFG(0x68, 1))
		return false;
	if (cmd->group_hi != 0x10000 || cmd->private_hi != 0x20000 ||
	    memchr_inv(cmd->descriptor, 0, sizeof(cmd->descriptor)) ||
	    memchr_inv(cmd->backing, 0, sizeof(cmd->backing)) || cmd->slot_size)
		return false;

	x = (cmd->local & 1023) + 1;
	y = ((cmd->local >> 10) & 1023) + 1;
	z = ((cmd->local >> 20) & 1023) + 1;
	threads = x * y * z;
	/* RSRC0 encodes VGPR/SGPR granules and 128-byte LDS granules.
	 * RSRC1 carries the ABI SGPR count, denormal mode and wave count. */
	if (cmd->local >> 30 || threads > max_invocations || z > 64 ||
	    (cmd->rsrc0 >> 10) > 1024 ||
	    cmd->rsrc1 != ((DIV_ROUND_UP(threads, 32) << 27) | 0x3c2076))
		return false;
	if (cmd->group != 0x787 || cmd->wait != 0x8d || cmd->cinv != 0xf8b ||
	    cmd->submit != 0x8a || cmd->barrier != 0x16 ||
	    memchr_inv(cmd + 1, 0, count * sizeof(u32) - sizeof(*cmd)))
		return false;
	for (unsigned int i = 0; i < ARRAY_SIZE(cmd->groups); i++)
		if (!cmd->groups[i] || cmd->groups[i] > 65535)
			return false;

	return loonggpu_mcs_address(job, cmd->entry, 4, 4, DRM_LOONGGPU_VM_BIND_EXEC) &&
		IS_ALIGNED(cmd->kd[0], 8) &&
		loonggpu_mcs_address(job, cmd->kernarg, 16, 416, DRM_LOONGGPU_VM_BIND_READ) &&
		!cmd->signal[0] && !cmd->signal[1];
}

static bool loonggpu_kd_valid(const struct lg200_kernel_descriptor *kd,
			     const struct lg200_mcs_launch *cmd)
{
	if (kd->flags != 0x0fac || kd->reserved || kd->private_bytes ||
	    memchr_inv(kd->reserved_tail, 0, sizeof(kd->reserved_tail)) ||
	    kd->shared_bytes > 128 * 1024 ||
	    DIV_ROUND_UP(kd->shared_bytes, 128) != (cmd->rsrc0 >> 10) ||
	    kd->rsrc0 != cmd->rsrc0 || kd->rsrc1 != cmd->rsrc1 ||
	    memcmp(kd->entry, cmd->entry, sizeof(kd->entry)) ||
	    memcmp(kd->kernarg, cmd->kernarg, sizeof(kd->kernarg)))
		return false;
	for (u32 i = 0; i < 3; i++) {
		u32 local = ((cmd->local >> (10 * i)) & 1023) + 1;

		if (kd->local[i] != local || kd->grid[i] != cmd->groups[i] * local)
			return false;
	}
	return true;
}

static int loonggpu_job_prepare_mcs(struct loonggpu_job *job)
{
	if (job->mq_count && job->mq_stream[0] == LG200_MCS_CFG(4, 3)) {
		const struct lg200_mcs_launch *cmd = (const void *)job->mq_stream;
		struct lg200_kernel_descriptor *kd;
		u64 addr;
		int ret;

		if (job->ib_count != 1 ||
		    !loonggpu_mcs_launch_valid(job, job->mq_stream, job->mq_count))
			return -EINVAL;
		kd = kmalloc(sizeof(*kd), GFP_KERNEL);
		if (!kd)
			return -ENOMEM;
		addr = cmd->kd[0] | ((u64)cmd->kd[1] << 32);
		ret = loonggpu_mq_range(job, addr, sizeof(*kd), DRM_LOONGGPU_VM_BIND_READ, kd);
		if (!ret && !loonggpu_kd_valid(kd, cmd))
			ret = -EINVAL;
		if (ret)
			kfree(kd);
		else
			job->mq_kd = kd;
		return ret;
	}

	for (u32 i = 0; i < job->mq_count;) {
		u32 op = job->mq_stream[i++];
		u64 addr;

		if (!op)
			continue;
		if (op != LOONGGPU_SCMD32(LOONGGPU_SCMD32_OP_WB32, 0) ||
		    job->mq_count - i < 3)
			return -EINVAL;
		addr = job->mq_stream[i] | (u64)job->mq_stream[i + 1] << 32;
		if ((addr & 3) || loonggpu_mq_range(job, addr, sizeof(u32),
						 DRM_LOONGGPU_VM_BIND_WRITE, NULL))
			return -EINVAL;
		i += 3;
	}
	return 0;
}

/* Firmware SBMT interrupt signal. The mailbox is a separate slot in
 * the same reserved page, outside the firmware timestamp area. */
struct lg200_dispatch_signal {
	u64 count;
	u32 event_id;
	u32 reserved0;
	u32 kind;
	u32 reserved1;
	u64 mailbox_va;
	u64 start_timestamp;
	u64 end_timestamp;
	u64 reserved2[2];
	u64 mailbox;
};

struct loonggpu_mq_submission {
	struct loonggpu_job *job;
	u32 sequence;
	u64 event;
};

/* Called after all fallible checks and ring reservation, before the DMA
 * barrier that publishes the producer. Only now replace the previous slots.
 */
static void loonggpu_job_issue_mq(void *data)
{
	struct loonggpu_mq_submission *submit = data;
	struct loonggpu_job *job = submit->job;
	struct loonggpu_vm *vm = job->queue->vm;

	if (job->mq_kd) {
		struct lg200_dispatch_signal *signal = vm->mq_cpu + LOONGGPU_MQ_DISPATCH_SIGNAL_OFFSET;
		u64 va = vm->gpuvm.kernel_alloc_node.va.addr + LOONGGPU_MQ_DISPATCH_SIGNAL_OFFSET;

		memcpy(vm->mq_cpu + LOONGGPU_MQ_KD_OFFSET, job->mq_kd, sizeof(*job->mq_kd));
		/* Firmware returns the low 28 bits in IH dword 2. */
		vm->adev->mq_event_id = ((vm->adev->mq_event_id + 1) & LOONGGPU_CPIPE_EVENT_ID_MASK) ?: 1;
		*signal = (struct lg200_dispatch_signal) {
			.count = 1, .kind = 1, .event_id = vm->adev->mq_event_id,
			.mailbox_va = va + offsetof(struct lg200_dispatch_signal, mailbox),
			.mailbox = U64_MAX,
		};
		submit->event = ((u64)vm->pasid << 32) | vm->adev->mq_event_id;
		/* Arm before publishing the producer. Only the matching IH
		 * vector changes this token into a receipt. A canceled or
		 * unarmed slot cannot satisfy the dispatch wait.
		 */
		atomic64_set(&vm->adev->mq_dispatch_event, submit->event);
	}
	vm->mq_sequence = submit->sequence;
	WRITE_ONCE(*(u32 *)(vm->mq_cpu + LOONGGPU_MQ_COMPLETION_OFFSET), 0);
	job->mq_deadline = jiffies + msecs_to_jiffies(loonggpu_job_timeout_ms);
	loonggpu_vm_ticket_issue(&job->ticket);
	loonggpu_vm_note_use(vm, job->queue->ring, job->cpu_done);
}

/* Check the published tail and the job-specific signal before accepting the
 * result in its original hardware generation. A reserved-VMID fault invalidates
 * the native backend even when device reset has not advanced the epoch yet.
 */
static int loonggpu_job_wait_mq(const struct loonggpu_mq_submission *submit, u64 tail,
				const struct lg200_dispatch_signal *signal)
{
	struct loonggpu_job *job = submit->job;
	struct loonggpu_vm *vm = job->queue->vm;
	u64 receipt = signal ? submit->event | LOONGGPU_CPIPE_EVENT_RECEIVED : 0;
	unsigned long deadline = job->mq_deadline;
	bool draining = false;

	for (;;) {
		/* A worker can wake after its deadline. Still sample the actual
		 * completion before deciding that this publication timed out.
		 */
		bool expired = time_after_eq(jiffies, deadline);
		u64 consumer = READ_ONCE(*(u64 *)(vm->mq_cpu + LOONGGPU_MQ_CONSUMER_OFFSET));
		u32 wb = READ_ONCE(*(u32 *)(vm->mq_cpu + LOONGGPU_MQ_COMPLETION_OFFSET));
		u64 count = signal ? READ_ONCE(signal->count) : 0;
		u64 event_state = signal ? atomic64_read(&vm->adev->mq_dispatch_event) : 0;
		bool done = consumer == tail && wb == submit->sequence && !count &&
			    event_state == receipt;

		if (done)
			dma_rmb();
		if (READ_ONCE(vm->adev->mq_faulted) ||
		    (u32)atomic_read(&vm->adev->vmid_gen) != job->vm_state.hardware_epoch)
			return -EIO;
		if (done)
			return 0;
		if (expired) {
			struct loonggpu_ring *hiq = &vm->adev->cpipe;
			u64 producer;

			if (draining)
				return -ETIMEDOUT;
			producer = READ_ONCE(*(u64 *)(vm->mq_cpu + LOONGGPU_MQ_PRODUCER_OFFSET));

			dev_err(vm->adev->drm.dev,
				"MQ timeout after publication: VM %u sequence %u wb %u consumer %llu tail %llu producer %llu count %llu event_state %#llx expected_receipt %#llx\n",
				vm->id, submit->sequence, wb, consumer, tail, producer, count,
				event_state, receipt);
			if (!loonggpu_reset_read_trylock(vm->adev)) {
				dev_err(vm->adev->drm.dev,
					"MQ timeout HIQ: VM %u sequence %u rptr %u wptr %u\n",
					vm->id, submit->sequence,
					loonggpu_ring_get_rptr(hiq),
					READ_ONCE(hiq->wptr));
				loonggpu_reset_read_unlock(vm->adev);
			}
			if (job->mq_kd) {
				const struct lg200_mcs_launch *cmd =
					(const void *)job->mq_stream;

				dev_err(vm->adev->drm.dev,
					"MQ launch: VM %u sequence %u entry %#llx kernarg %#llx local %ux%ux%u groups %ux%ux%u rsrc0 %#x rsrc1 %#x\n",
					vm->id, submit->sequence,
					((u64)cmd->entry[1] << 32) | cmd->entry[0],
					((u64)cmd->kernarg[1] << 32) | cmd->kernarg[0],
					(cmd->local & 1023) + 1,
					((cmd->local >> 10) & 1023) + 1,
					((cmd->local >> 20) & 1023) + 1,
					cmd->groups[0], cmd->groups[1], cmd->groups[2],
					cmd->rsrc0, cmd->rsrc1);
			}
			/* Close admission now. Recovery joins this worker before
			 * rebuilding hardware, so the original dispatch can still
			 * supply its own receipt during the bounded drain.
			 */
			loonggpu_reset_request_mq_recovery(vm->adev);
			deadline = jiffies + msecs_to_jiffies(LOONGGPU_RESET_DRAIN_MS);
			draining = true;
		}
		usleep_range(30, 80);
	}
}

static void loonggpu_job_mq_work(struct loonggpu_job *job)
{
	struct loonggpu_vm *vm = job->queue->vm;
	const u64 offset = LOONGGPU_MQ_COMPLETION_OFFSET;
	struct lg200_dispatch_signal *dispatch_signal = NULL;
	struct loonggpu_mq_submission submit = { .job = job };
	u64 published_tail = 0;
	bool cookie;
	int ret;

	ret = loonggpu_sync_inputs_status(&job->inputs);
	if (!ret)
		ret = loonggpu_job_kernel_deps_status(job);
	if (!ret)
		ret = loonggpu_cpipe_switch_vm(vm);
	if (!ret)
		ret = loonggpu_job_lock_vm(job, false);
	if (ret)
		goto signal;

	ret = loonggpu_cpipe_restore(vm);
	if (!ret && job->mq_kd) {
		struct lg200_mcs_launch *cmd = (void *)job->mq_stream;
		u64 va = vm->gpuvm.kernel_alloc_node.va.addr + LOONGGPU_MQ_DISPATCH_SIGNAL_OFFSET;
		u64 kd_addr = vm->gpuvm.kernel_alloc_node.va.addr + LOONGGPU_MQ_KD_OFFSET;

		cmd->kd[0] = lower_32_bits(kd_addr);
		cmd->kd[1] = upper_32_bits(kd_addr);

		/* SBMT decrements this value after the launched waves finish.
		 * The WB32 trailer can execute while those waves are running. */
		cmd->signal[0] = lower_32_bits(va);
		cmd->signal[1] = upper_32_bits(va);
		dispatch_signal = vm->mq_cpu + LOONGGPU_MQ_DISPATCH_SIGNAL_OFFSET;
	}
	if (!ret) {
		submit.sequence = (vm->mq_sequence + 1) ?: 1;
		ret = loonggpu_fwq_emit_wb32(job->mq_stream + job->mq_count, 4,
					     vm->gpuvm.kernel_alloc_node.va.addr + offset,
					     submit.sequence);
	}
	if (ret > 0) {
		loonggpu_job_sync_bos(job, DMA_TO_DEVICE);
		ret = loonggpu_cpipe_publish(vm, job->mq_stream, job->mq_count + ret,
					     loonggpu_job_issue_mq, &submit);
		if (!ret)
			published_tail = vm->mq_tail;
	}
	loonggpu_job_unlock_vm(job);
	if (ret)
		goto signal;

	/* The scheduler grants one CPIPE credit. Only this job owns the MQ
	 * trailer until the scheduler receives its completion. */
	ret = loonggpu_job_wait_mq(&submit, published_tail, dispatch_signal);
	if (!ret) {
		loonggpu_job_sync_bos(job, DMA_FROM_DEVICE);
		loonggpu_vm_note_consumed_generation(vm, &job->vm_state);
	} else {
		loonggpu_vm_ban_reason(vm, LOONGGPU_VM_DEAD_RETIREMENT, ret);
	}
signal:
	if (submit.event && ret)
		atomic64_cmpxchg(&vm->adev->mq_dispatch_event, submit.event, 0);
	cookie = dma_fence_begin_signalling();
	if (ret)
		dma_fence_set_error(job->cpu_done, ret);
	dma_fence_signal(job->cpu_done);
	dma_fence_end_signalling(cookie);
}

/* run_job already returned cpu_done. Retain scheduler credit until actual
 * hardware/CPU completion, or report the exact pre-publication failure. */
static void loonggpu_job_dispatch_work(struct work_struct *work)
{
	struct loonggpu_job *job = container_of(work, struct loonggpu_job, dispatch_work);
	struct dma_fence *fence;
	int ret;

	if (job->queue->type == DRM_LOONGGPU_QUEUE_COMPUTE_NATIVE) {
		loonggpu_job_mq_work(job);
		return;
	}
	ret = loonggpu_job_lock_vm(job, false);
	loonggpu_job_prepare_release(job);
	fence = ret ? ERR_PTR(ret) : loonggpu_job_emit(job);
	if (IS_ERR(fence)) {
		bool cookie = dma_fence_begin_signalling();

		dma_fence_set_error(job->cpu_done, PTR_ERR(fence));
		dma_fence_signal(job->cpu_done);
		dma_fence_end_signalling(cookie);
	} else {
		/* Empty/CPU-sync-disabled jobs and the unpublished stall diagnostic
		 * return a raw hardware parent. Relay it even without cache work,
		 * so normal completion or cancellation reaches the scheduler. */
		if (fence != job->cpu_done)
			fence = loonggpu_job_arm_cpu_sync(job, fence);
		dma_fence_put(fence);
	}
	/* Cleanup joins this work before cancelling fallback or dropping owners. */
}

static struct dma_fence *loonggpu_run_job(struct drm_sched_job *sched_job)
{
	struct loonggpu_job *job = container_of(sched_job, struct loonggpu_job, base);
	int ret;

	if (!job->queue->ring)
		return ERR_PTR(-ENODEV);
	ret = job->prepare_error;
	if (!ret && job->queue->type == DRM_LOONGGPU_QUEUE_COMPUTE_NATIVE) {
		queue_work(job->queue->adev->exec_prepare_wq, &job->dispatch_work);
		return dma_fence_get(job->cpu_done);
	}
	if (!ret)
		ret = loonggpu_job_lock_vm(job, true);
	if (ret > 0) {
		/* Preparation is not a reservation: a final maintenance race must
		 * yield the scheduler worker, without skipping any revalidation.
		 * Reuse the existing hardware/CPU completion relay as the parent. */
		queue_work(job->queue->ring->adev->exec_prepare_wq, &job->dispatch_work);
		return dma_fence_get(job->cpu_done);
	}
	loonggpu_job_prepare_release(job);
	if (ret)
		return ERR_PTR(ret);
	return loonggpu_job_emit(job);
}

/*
 * Module-wide rather than device-managed: entity kill work may call free_job
 * after explicit scheduler teardown. Each accepted job pins the module until
 * its cleanup ends; module exit drains this queue before freeing module text.
 */
static struct workqueue_struct *loonggpu_job_free_wq;
/* Late entity cancellation can complete after device-managed queues are gone. */
static struct workqueue_struct *loonggpu_exec_signal_wq;

int loonggpu_exec_module_init(void)
{
	loonggpu_job_free_wq = alloc_workqueue("loonggpu-job-free",
					    WQ_UNBOUND | WQ_MEM_RECLAIM, 0);
	if (!loonggpu_job_free_wq)
		return -ENOMEM;
	loonggpu_exec_signal_wq = alloc_ordered_workqueue("loonggpu-exec-signal",
							 WQ_MEM_RECLAIM);
	if (!loonggpu_exec_signal_wq) {
		destroy_workqueue(loonggpu_job_free_wq);
		loonggpu_job_free_wq = NULL;
		return -ENOMEM;
	}
	return 0;
}

void loonggpu_exec_module_fini(void)
{
	/* Includes the worker tail after its last module_put(). */
	destroy_workqueue(loonggpu_job_free_wq);
	loonggpu_job_free_wq = NULL;
	destroy_workqueue(loonggpu_exec_signal_wq);
	loonggpu_exec_signal_wq = NULL;
}

static void loonggpu_job_cleanup_work(struct work_struct *work)
{
	struct loonggpu_job *job = container_of(work, struct loonggpu_job, cleanup_work);

	/* Core killed-job work is not drained by drm_sched_fini(). */
	if (job->cleanup_from_kill)
		flush_work(&job->base.work);

	/* Deferred dispatch may still arm fallback or CPU completion. Join it
	 * before cancelling either producer or releasing captured resources. */
	flush_work(&job->dispatch_work);

	/*
	 * The fallback work reads job-owned memory and the ring's writeback
	 * buffer: it must be cancelled (and waited for) before the job is freed.
	 * It is a no-op for a job that never armed one (allocation failure,
	 * stalled submission, teardown before run_job).
	 */
	loonggpu_ring_fence_fallback_cancel(&job->fence_fallback);

	loonggpu_job_release_resources(job);
	drm_sched_job_cleanup(&job->base);

	drm_gpuvm_put(job->gpuvm);
	kref_put(&job->queue->kref, loonggpu_queue_release);
	kfree(job->ibs);
	kfree(job);
	module_put(THIS_MODULE);
}

static void loonggpu_free_job(struct drm_sched_job *sched_job)
{
	struct loonggpu_job *job = container_of(sched_job, struct loonggpu_job, base);

	/* Wait for the producer callback as well as our own worker tail. */
	job->cleanup_from_kill = current_work() == &sched_job->work;
	queue_work(loonggpu_job_free_wq, &job->cleanup_work);
}

static void loonggpu_cancel_job(struct drm_sched_job *sched_job)
{
	struct loonggpu_job *job = container_of(sched_job, struct loonggpu_job, base);

	/*
	 * Scheduler teardown has stopped dispatch and will cancel every pending
	 * job. Retire the software fences while CPU-sync callbacks can still run;
	 * ring teardown is too late, after the scheduler/workqueue are gone.
	 * Failed hardware-use fences remain on the VM: this is not DMA retirement.
	 */
	/* No deferred producer may emit after force-complete. An unstarted
	 * producer has no hardware parent; retire only its software completion. */
	cancel_work_sync(&job->dispatch_work);
	if (job->cpu_done && !job->cpu_parent &&
	    !dma_fence_is_signaled(job->cpu_done)) {
		bool cookie = dma_fence_begin_signalling();

		dma_fence_set_error(job->cpu_done, -ECANCELED);
		dma_fence_signal(job->cpu_done);
		dma_fence_end_signalling(cookie);
	}
#ifdef __KERNEL__
	loonggpu_fence_force_complete_source(job->queue->ring, -ECANCELED,
					     LOONGGPU_FENCE_ERROR_CANCEL);
#else
	loonggpu_fence_force_complete(job->queue->ring, -ECANCELED);
#endif
	flush_work(&job->cpu_sync_work);
}

/*
 * A submission that never completes must not put userspace to sleep forever.
 * The scheduler calls this from its timeout workqueue when the job exceeds
 * args.timeout; every fence on the ring is force-completed with -ETIMEDOUT so
 * the waiters see the failure, and a full engine reset is queued (the firmware
 * reload is the only reset mechanism with evidence on this part).
 */
static enum drm_gpu_sched_stat
loonggpu_job_timedout(struct drm_sched_job *sched_job)
{
	struct loonggpu_job *job = container_of(sched_job, struct loonggpu_job,
						base);
	struct loonggpu_device *adev = job->queue->adev;
	struct loonggpu_ring *ring = job->queue->ring;
	int ret;

	/* Claim before diagnostics: another reset must not rebind this ring. */
	if (!loonggpu_reset_begin(adev))
		return DRM_GPU_SCHED_STAT_NO_HANG;

	dev_err(adev->drm.dev,
		"job timed out on %s: VM %u output %llu:%llu ring sync_seq %u, resetting\n",
		loonggpu_ring_name(ring), job->queue->vm->id,
		job->done->context, job->done->seqno, READ_ONCE(ring->fence_drv.sync_seq));
	{
		/* Capture VMID0 translations through the same bounded accessor
		 * used by GPUVM. A matching PTE alone does not establish that
		 * the engine fetched the IB or executed its writeback. */
		dma_addr_t wb_dma = 0;

		if (ring->wb_bo && ring->wb_bo->tbo.ttm &&
		    ring->wb_bo->tbo.ttm->dma_address)
			wb_dma = ring->wb_bo->tbo.ttm->dma_address[0];

		dev_info(adev->drm.dev,
			 "ring state: wptr %u rptr %u wb 0x%08x fence_seq %u vmflag %d programmed %d\n",
			 ring->wptr, loonggpu_ring_get_rptr(ring),
			 ring->wb ? ring->wb[0] : 0xdeaddead,
			 loonggpu_ring_fence_seq(ring),
			 job->queue->vm->needs_flush,
			 job->queue->vm->vmid_programmed);
		for (u32 i = 0; i < job->ib_count && i < 4; i++) {
			dev_info(adev->drm.dev,
				 "ring state: ib[%u] va 0x%llx dw %u expected_pte 0x%llx\n",
				 i, (unsigned long long)job->ibs[i].addr,
				 job->ibs[i].size_dw,
				 (unsigned long long)job->ib_views[i].pages[0].pte_at_capture);
			loonggpu_vm_dump_translation(job->queue->vm, &job->ib_views[i]);
		}

		dev_info(adev->drm.dev,
			 "ring state: wb_gart 0x%llx pte 0x%llx dma 0x%llx ring_gart 0x%llx ring_pte 0x%llx\n",
			 (unsigned long long)ring->wb_gpu_addr,
			 loonggpu_gart_read_pte(adev, ring->wb_gpu_addr),
			 (unsigned long long)wb_dma,
			 (unsigned long long)ring->gpu_addr,
			 loonggpu_gart_read_pte(adev, ring->gpu_addr));
	}

	ret = loonggpu_reset_recover(adev, sched_job, -ETIMEDOUT);

	if (ret)
		return DRM_GPU_SCHED_STAT_ENODEV;

	return DRM_GPU_SCHED_STAT_RESET;
}

static const struct drm_sched_backend_ops loonggpu_sched_ops = {
	.prepare_job = loonggpu_prepare_job,
	.run_job = loonggpu_run_job,
	.timedout_job = loonggpu_job_timedout,
	.free_job = loonggpu_free_job,
	.cancel_job = loonggpu_cancel_job,
};


int loonggpu_sched_init(struct loonggpu_device *adev)
{
	struct drm_sched_init_args args = {
		.ops = &loonggpu_sched_ops,
		/*
		 * One run queue per UAPI priority: the scheduler validates an
		 * entity's priority against num_rqs (arguments.num_rqs, i.e.
		 * num_user_rqs) even under the FAIR policy, where the scheduler
		 * itself keeps a single physical run queue.  With num_rqs=1 a
		 * client queue at priority 1 (Mesa asks for it) logged
		 * "entity with out-of-bounds priority: 1 num_user_rqs: 1" on every
		 * real Vulkan device creation.
		 */
		.num_rqs = DRM_SCHED_PRIORITY_COUNT,
		/*
		 * A delayed dispatch returns an unsignalled CPU completion fence while
		 * it performs VM maintenance under the same ring.  With one credit that
		 * job blocks every other queue on the ring for the whole maintenance
		 * window; keep headroom so an unrelated submission still starts.
		 */
		.credit_limit = 4,
		.hang_limit = 3,
		.name = "loonggpu",
		.dev = adev->drm.dev,
	};
	int ret;

	INIT_LIST_HEAD(&adev->entities);
	/* May still be used by late queue releases after sched_fini(). */
	ret = drmm_mutex_init(&adev->drm, &adev->entity_lock);
	if (ret)
		return ret;

	adev->cpu_sync_wq = alloc_workqueue("loonggpu-cpu-sync", WQ_UNBOUND | WQ_MEM_RECLAIM, 0);
	if (!adev->cpu_sync_wq)
		return -ENOMEM;
	adev->exec_prepare_wq = alloc_workqueue("loonggpu-exec-prepare",
					      WQ_UNBOUND | WQ_MEM_RECLAIM, 0);
	if (!adev->exec_prepare_wq) {
		ret = -ENOMEM;
		goto err_cpu_sync;
	}
	ret = loonggpu_vm_bind_wq_init(adev);
	if (ret)
		goto err_prepare;
	/* Physical rings have independent execution credits. GFX and the
	 * compatibility COMPUTE class still share GPIPE; firmware CPIPE/MQD
	 * scheduling is not introduced by creating these software schedulers. */
	static const char * const names[LOONGGPU_RING_COUNT] = {
		[LOONGGPU_RING_GPIPE] = "loonggpu-gpipe",
		[LOONGGPU_RING_CPIPE] = "loonggpu-cpipe",
		[LOONGGPU_RING_BPIPE] = "loonggpu-bpipe",
		[LOONGGPU_RING_XDMA] = "loonggpu-xdma",
	};
	bool queue_priority = true;
	for (unsigned int i = 0; i < LOONGGPU_RING_COUNT; i++) {
		/* One MQ completion slot per active compute queue. */
		args.credit_limit = i == LOONGGPU_RING_CPIPE ? 1 : 4;
		/* The MQ worker starts its hardware deadline at the producer
		 * store, after the final GPUVM recheck in dispatch_work. */
		args.timeout = adev->chip->rings[i].mq_timeout ? MAX_SCHEDULE_TIMEOUT :
			msecs_to_jiffies(loonggpu_job_timeout_ms);
		args.name = names[i];
		ret = drm_sched_init(&adev->sched[i], &args);
		if (ret)
			goto err_sched;
		adev->sched_list[i] = &adev->sched[i];
		adev->sched_count++;
		queue_priority &= adev->sched[i].num_rqs > DRM_SCHED_PRIORITY_LOW;
	}
	if (queue_priority)
		adev->features |= DRM_LOONGGPU_FEATURE_QUEUE_PRIORITY;

	return 0;

err_sched:
	while (adev->sched_count) {
		unsigned int i = --adev->sched_count;

		drm_sched_fini(&adev->sched[i]);
		adev->sched_list[i] = NULL;
	}
	loonggpu_vm_bind_wq_fini(adev);
err_prepare:
	destroy_workqueue(adev->exec_prepare_wq);
	adev->exec_prepare_wq = NULL;
err_cpu_sync:
	destroy_workqueue(adev->cpu_sync_wq);
	adev->cpu_sync_wq = NULL;
	return ret;
}

void loonggpu_sched_fini(struct loonggpu_device *adev)
{
	/*
	 * timedout_job can restart scheduler work after recovery. Drain and
	 * disable it before core fini frees runqueues; core's later cancellation
	 * alone cannot prevent that restart. The reset action already disabled
	 * the separate asynchronous recovery worker.
	 */
	for (unsigned int i = 0; i < adev->sched_count; i++)
		disable_delayed_work_sync(&adev->sched[i].work_tdr);
	loonggpu_queue_stop_all(adev);
	while (adev->sched_count) {
		unsigned int i = --adev->sched_count;

		drm_sched_fini(&adev->sched[i]);
		adev->sched_list[i] = NULL;
	}
	/* Dispatch can no longer enqueue preparation. Keep rings/VM owners alive
	 * until every preparation producer has returned, including killed jobs. */
	destroy_workqueue(adev->exec_prepare_wq);
	adev->exec_prepare_wq = NULL;
	/* Drain cleanup already handed to us before releasing ring/CPU resources. */
	flush_workqueue(loonggpu_job_free_wq);
	/*
	 * VM operation references can be dropped by scheduler/free callbacks.
	 * Keep the bind queues alive until those callbacks and CPU completion work
	 * have drained.  Destroying vm_bind_release_wq before scheduler teardown
	 * leaves loonggpu_vm_op_put() with a freed queue as its only deferred
	 * release target.  That window is especially reachable during unplug,
	 * where drm_sched_fini() cancels jobs after file close has already started.
	 */
	flush_workqueue(adev->cpu_sync_wq);
	destroy_workqueue(adev->cpu_sync_wq);
	adev->cpu_sync_wq = NULL;
	/* A failed DMA retirement deliberately keeps the VM, rings and device
	 * references alive for the retained-device quarantine.  Late fence
	 * callbacks and deferred VM/BO releases can still arrive after scheduler
	 * teardown, so their release queue must remain available with the retained
	 * hardware.  The retained device is released only after normal retirement
	 * proves that no VM owner remains. */
	if (!READ_ONCE(adev->dma_retained))
		loonggpu_vm_bind_wq_fini(adev);
}

/* Park dispatch and cleanup while keeping the scheduler's completion callbacks
 * attached. Reset can still collect real writeback and finish CPU cache sync. */
void loonggpu_sched_quiesce_all(struct loonggpu_device *adev,
				struct drm_sched_job *bad)
{
	/* Core removes a timed-out job from pending_list before calling us.
	 * A competing TDR must finish its NO_HANG reinsertion before stop walks
	 * that list. Disable rearming too; only our own callback cannot be joined.
	 * The reset owner has already claimed PREPARING, so other callbacks do
	 * not wait for this recovery or take its access writer.
	 */
	for (unsigned int i = 0; i < adev->sched_count; i++) {
		if (bad && bad->sched == &adev->sched[i])
			disable_delayed_work(&adev->sched[i].work_tdr);
		else
			disable_delayed_work_sync(&adev->sched[i].work_tdr);
	}
	for (unsigned int i = 0; i < adev->sched_count; i++)
		drm_sched_wqueue_stop(&adev->sched[i]);
	/* Reset has refused new readers; join private preparation before its
	 * access writer invalidates hardware. No page-table ownership is here. */
	if (adev->exec_prepare_wq)
		flush_workqueue(adev->exec_prepare_wq);
}

void loonggpu_sched_stop_all(struct loonggpu_device *adev, struct drm_sched_job *bad)
{
	for (unsigned int i = 0; i < adev->sched_count; i++)
		drm_sched_stop(&adev->sched[i],
			       bad && bad->sched == &adev->sched[i] ? bad : NULL);
}

void loonggpu_sched_start_all(struct loonggpu_device *adev, int error)
{
	for (unsigned int i = 0; i < adev->sched_count; i++) {
		enable_delayed_work(&adev->sched[i].work_tdr);
		drm_sched_start(&adev->sched[i], error);
	}
}

void loonggpu_sched_park_all(struct loonggpu_device *adev)
{
	for (unsigned int i = 0; i < adev->sched_count; i++)
		drm_sched_wqueue_stop(&adev->sched[i]);
	/* PARKING still admits readers. Complete preparation before QUIESCED,
	 * so normal sleep does not turn a queued job into an EBUSY failure. */
	if (adev->exec_prepare_wq)
		flush_workqueue(adev->exec_prepare_wq);
}

void loonggpu_sched_unpark_all(struct loonggpu_device *adev)
{
	for (unsigned int i = 0; i < adev->sched_count; i++)
		drm_sched_wqueue_start(&adev->sched[i]);
}

void loonggpu_sched_drain_cpu_sync(struct loonggpu_device *adev)
{
	/* Caller stopped dispatch and signalled every hardware parent. */
	flush_workqueue(adev->cpu_sync_wq);
}

int loonggpu_queue_create_ioctl(struct drm_device *dev, void *data,
				       struct drm_file *file)
{
	struct loonggpu_device *adev = to_loonggpu(dev);
	struct loonggpu_fpriv *fpriv = file->driver_priv;
	struct drm_loonggpu_queue_create *args = data;
	struct loonggpu_queue *queue;
	struct loonggpu_ring *ring;
	int id, ret;

	static_assert((int)DRM_LOONGGPU_QUEUE_PRIORITY_HIGH == (int)DRM_SCHED_PRIORITY_HIGH);
	static_assert((int)DRM_LOONGGPU_QUEUE_PRIORITY_NORMAL == (int)DRM_SCHED_PRIORITY_NORMAL);
	static_assert((int)DRM_LOONGGPU_QUEUE_PRIORITY_LOW == (int)DRM_SCHED_PRIORITY_LOW);
	if (args->flags || args->pad || args->extensions)
		return -EINVAL;
	if (args->priority > DRM_LOONGGPU_QUEUE_PRIORITY_LOW)
		return -EINVAL;
	if (args->priority == DRM_LOONGGPU_QUEUE_PRIORITY_LOW &&
	    !(adev->features & DRM_LOONGGPU_FEATURE_QUEUE_PRIORITY))
		return -EOPNOTSUPP;
	ret = loonggpu_reset_wait_recovery(adev, msecs_to_jiffies(loonggpu_job_timeout_ms));
	if (ret)
		return ret;
	ring = loonggpu_queue_ring(adev, args->type);
	if (IS_ERR(ring))
		return PTR_ERR(ring);

	queue = kzalloc(sizeof(*queue), GFP_KERNEL);
	if (!queue)
		return -ENOMEM;

	queue->adev = adev;
	queue->type = args->type;
	queue->ring = ring;
	queue->fence_context = dma_fence_context_alloc(1);
	kref_init(&queue->kref);
	mutex_init(&queue->submit_lock);

	queue->vm = loonggpu_vm_lookup(fpriv, args->vm_id);
	if (!queue->vm) {
		kfree(queue);
		return -ENOENT;
	}
	/*
	 * A banned VM's page tables are not trusted any more; a queue bound to it
	 * would only fail every submission at dispatch.  Refuse it here, where
	 * the caller can still see why.
	 */
	if (loonggpu_vm_state(queue->vm) != LOONGGPU_VM_STATE_LIVE) {
		drm_gpuvm_put(&queue->vm->gpuvm);
		kfree(queue);
		return -ENOENT;
	}

	ret = drm_sched_entity_init(&queue->entity,
				    (enum drm_sched_priority)args->priority,
				    &adev->sched_list[ring->type], 1, NULL);
	if (ret) {
		drm_gpuvm_put(&queue->vm->gpuvm);
		kfree(queue);
		return ret;
	}
	if (queue->type == DRM_LOONGGPU_QUEUE_COMPUTE_NATIVE) {
		ret = loonggpu_cpipe_open(queue->vm);
		if (ret) {
			drm_sched_entity_destroy(&queue->entity);
			drm_gpuvm_put(&queue->vm->gpuvm);
			kfree(queue);
			return ret;
		}
	}
	loonggpu_queue_register_entity(queue);

	mutex_lock(&fpriv->queue_lock);
	id = idr_alloc(&fpriv->queue_ids, queue, 1, 0, GFP_KERNEL);
	mutex_unlock(&fpriv->queue_lock);
	if (id < 0) {
		kref_put(&queue->kref, loonggpu_queue_release);
		return id;
	}

	queue->id = id;
	args->queue_id = id;

	return 0;
}

int loonggpu_queue_destroy_ioctl(struct drm_device *dev, void *data,
					struct drm_file *file)
{
	struct loonggpu_fpriv *fpriv = file->driver_priv;
	struct drm_loonggpu_queue_destroy *args = data;
	struct loonggpu_queue *queue;

	if (args->pad || args->extensions)
		return -EINVAL;

	mutex_lock(&fpriv->queue_lock);
	queue = idr_remove(&fpriv->queue_ids, args->queue_id);
	mutex_unlock(&fpriv->queue_lock);
	if (!queue)
		return -ENOENT;

	/* The entity is finished when the last job reference drops; destroying
	 * a queue must not wait for in-flight work (I8). */
	kref_put(&queue->kref, loonggpu_queue_release);

	return 0;
}

static struct loonggpu_queue *loonggpu_queue_lookup(struct loonggpu_fpriv *fpriv,
						    u32 id)
{
	struct loonggpu_queue *queue;

	mutex_lock(&fpriv->queue_lock);
	queue = idr_find(&fpriv->queue_ids, id);
	if (queue)
		kref_get(&queue->kref);
	mutex_unlock(&fpriv->queue_lock);

	return queue;
}

/* Capture only real BOs, never GPUVM's dummy reservation object. */
static int loonggpu_job_capture_bos(struct loonggpu_job *job,
				    struct drm_gpuvm_exec *vm_exec)
{
	struct drm_gem_object *obj;
	unsigned long index;
	int ret;
	size_t count = 0;

	for (index = 0; (obj = drm_exec_obj(&vm_exec->exec, index)); index++)
		if (obj != vm_exec->vm->r_obj)
			count++;
	if (count) {
		job->bos = kvcalloc(count, sizeof(*job->bos), GFP_KERNEL);
		if (!job->bos)
			return -ENOMEM;
	}
	/*
	 * The DMA API already accounts for the device's coherency contract.  On
	 * a coherent device its sync helpers are no-ops, but walking every mapped
	 * BO and page still adds a submission and completion tax.  Keep the module
	 * parameter as an explicit diagnostic override for platforms whose cache
	 * contract is not represented by dev_is_dma_coherent().
	 */
	job->cpu_sync = count && READ_ONCE(loonggpu_client_dma_sync) &&
		!dev_is_dma_coherent(&job->queue->adev->pdev->dev);
	/* Prepay the final dispatch parent even for an empty VM or disabled
	 * CPU sync. No deferred-parent allocation is needed in run_job(). */
	ret = loonggpu_job_alloc_cpu_done(job);
	if (ret) {
		kvfree(job->bos);
		job->bos = NULL;
		return ret;
	}
	for (index = 0; (obj = drm_exec_obj(&vm_exec->exec, index)); index++) {
		if (obj == vm_exec->vm->r_obj)
			continue;
		drm_gem_object_get(obj);
		job->bos[job->bo_count++] = loonggpu_bo_from_obj(obj);
	}
	return 0;
}

/* Borrow the captured fence; scheduler ordering and our error snapshot own
 * independent references. This applies to explicit and KERNEL dependencies. */
static int loonggpu_job_add_completion_dep(struct loonggpu_job *job,
				     struct dma_fence *fence)
{
	struct drm_sched_fence *s_fence = to_drm_sched_fence(fence);

	/* Keep scheduled fences recognizable: core kill work promotes them to
	 * their finished sibling before retiring a never-dispatched job. A chain
	 * around scheduled would hide that safety wait and complete too early. */
	if (s_fence && fence == &s_fence->finished) {
		struct dma_fence_chain *chain = dma_fence_chain_alloc();

		if (!chain)
			return -ENOMEM;
		/* A fresh context and non-scheduler ops prevent both same-entity
		 * elision and scheduled-only pipelining. The payload is a scheduler
		 * fence, never another chain; original status stays in our snapshot.
		 * Do not change flags on another producer's fence. */
		dma_fence_chain_init(chain, NULL, dma_fence_get(fence), 1);
		fence = &chain->base;
	} else {
		fence = dma_fence_get(fence);
	}
	/* Scheduler consumes this reference, including on allocation failure. */
	return drm_sched_job_add_dependency(&job->base, fence);
}

/* All reservations remain locked across both passes. The locked iterator also
 * returns signaled fences still present in the reservation. Preserve these
 * exact references separately from scheduler same-context deduplication. */
static int loonggpu_job_capture_kernel_deps(struct loonggpu_job *job,
					  struct drm_gpuvm_exec *vm_exec)
{
	struct drm_gem_object *obj;
	struct dma_resv_iter cursor;
	struct dma_fence *fence;
	unsigned long index;
	size_t count = 0;
	int ret;

	for (index = 0; (obj = drm_exec_obj(&vm_exec->exec, index)); index++) {
		enum dma_resv_usage usage = job->implicit_sync && obj != vm_exec->vm->r_obj ?
			DMA_RESV_USAGE_READ : DMA_RESV_USAGE_KERNEL;
		dma_resv_for_each_fence(&cursor, obj->resv, usage, fence) {
			ret = dma_fence_get_status(fence);
			if (ret < 0)
				return ret;
			if (count == SIZE_MAX / sizeof(*job->kernel_deps))
				return -E2BIG;
			count++;
		}
	}
	if (!count)
		return 0;
	job->kernel_deps = kvcalloc(count, sizeof(*job->kernel_deps), GFP_KERNEL);
	if (!job->kernel_deps)
		return -ENOMEM;
	for (index = 0; (obj = drm_exec_obj(&vm_exec->exec, index)); index++) {
		enum dma_resv_usage usage = job->implicit_sync && obj != vm_exec->vm->r_obj ?
			DMA_RESV_USAGE_READ : DMA_RESV_USAGE_KERNEL;
		dma_resv_for_each_fence(&cursor, obj->resv, usage, fence) {
			ret = dma_fence_get_status(fence);
			if (ret < 0)
				return ret;
			job->kernel_deps[job->kernel_dep_count++] = dma_fence_get(fence);
			/* Several BOs may share one producer. Keep every error
			 * snapshot but only wrap and schedule that fence once. */
			if (job->kernel_dep_count > 1 &&
			    job->kernel_deps[job->kernel_dep_count - 2] == fence)
				continue;
			ret = loonggpu_job_add_completion_dep(job, fence);
			if (ret)
				return ret;
		}
	}
	return 0;
}

/* The capture lock holds every intersecting BO reservation and the VM reader
 * across both walks. job->bos retains each object until cleanup.
 */
static size_t loonggpu_mq_collect_mappings(struct loonggpu_job *job,
					 struct loonggpu_mq_mapping *maps)
{
	struct drm_gpuvm *gpuvm = job->gpuvm;
	struct drm_gpuva *va;
	size_t count = 0;

	for (u32 i = 0; i < (job->scoped ? job->scope.count : 1); i++) {
		u64 start = job->scoped ? job->scope.ranges[i].addr : gpuvm->mm_start;
		u64 end = start + (job->scoped ? job->scope.ranges[i].range : gpuvm->mm_range);

		drm_gpuvm_for_each_va_range(va, gpuvm, start, end) {
			if (!va->gem.obj)
				continue;
			if (maps) {
				const struct loonggpu_vm_gpuva *m =
					container_of(va, struct loonggpu_vm_gpuva, base);
				u64 first = max(start, va->va.addr);

				maps[count] = (struct loonggpu_mq_mapping) {
					.start = first, .end = min(end, va->va.addr + va->va.range),
					.offset = va->gem.offset + (first - va->va.addr),
					.bo = loonggpu_bo_from_obj(va->gem.obj), .access = m->access_flags,
				};
			}
			count++;
		}
	}
	return count;
}

/* All mapped objects remain pinned; collect kernel-operation dependencies. */
static int loonggpu_job_prepare_resvs(struct loonggpu_job *job,
				      struct drm_gpuvm_exec *vm_exec)
{
	int ret;

	ret = loonggpu_vm_sync_mappings(job->queue->vm,
					job->scoped ? &job->scope : NULL);
	if (ret)
		return ret;

	ret = loonggpu_job_capture_kernel_deps(job, vm_exec);
	if (ret)
		return ret;
	ret = loonggpu_job_capture_bos(job, vm_exec);
	if (ret)
		return ret;
	/* The VM reader covers both the BO set and this mapping/update snapshot. */
	loonggpu_vm_exec_capture(job->queue->vm, &job->vm_state,
				job->scoped ? &job->scope : NULL);
#ifdef __KERNEL__
	job->vm_state.ring_type = job->queue->ring->type;
#endif
	ret = drm_sched_job_add_dependency(&job->base,
					 dma_fence_get(job->vm_state.update));
	if (ret)
		return ret;
	for (u32 i = 0; i < job->vm_state.range_fence_count; i++) {
		ret = drm_sched_job_add_dependency(&job->base,
					 dma_fence_get(job->vm_state.range_fences[i]));
		if (ret)
			return ret;
	}
	return ret;
}

static int loonggpu_exec_scope_capture(u64 extensions,
					struct loonggpu_vm_exec_scope *scope)
{
	struct drm_loonggpu_exec_va_scope ext;
	struct drm_loonggpu_exec_range ranges[LOONGGPU_VM_EXEC_MAX_RANGES];
	u32 count;

	memset(scope, 0, sizeof(*scope));
	if (!extensions)
		return 0;
	if (copy_from_user(&ext, u64_to_user_ptr(extensions), sizeof(ext)))
		return -EFAULT;
	if (ext.base.name != DRM_LOONGGPU_EXEC_EXT_VA_SCOPE || ext.base.flags ||
	    ext.base.next || ext.pad || !ext.range_count ||
	    ext.range_count > LOONGGPU_VM_EXEC_MAX_RANGES || !ext.ranges)
		return -EINVAL;
	count = ext.range_count;
	if (copy_from_user(ranges, u64_to_user_ptr(ext.ranges),
			   (size_t)count * sizeof(*ranges)))
		return -EFAULT;

	/* Normalize in place so the lock and PTE walks never process overlap twice. */
	for (u32 i = 0; i < count; i++) {
		if (!ranges[i].range ||
		    (ranges[i].addr & (LOONGGPU_PAGE_SIZE - 1)) ||
		    (ranges[i].range & (LOONGGPU_PAGE_SIZE - 1)) ||
		    ranges[i].addr + ranges[i].range < ranges[i].addr)
			return -EINVAL;
		for (u32 j = i; j && ranges[j].addr < ranges[j - 1].addr; j--) {
			struct drm_loonggpu_exec_range tmp = ranges[j];

			ranges[j] = ranges[j - 1];
			ranges[j - 1] = tmp;
		}
	}
	for (u32 i = 0; i < count; i++) {
		u64 end = ranges[i].addr + ranges[i].range;

		if (scope->count &&
		    ranges[i].addr <= scope->ranges[scope->count - 1].addr +
				    scope->ranges[scope->count - 1].range) {
			u64 old_end = scope->ranges[scope->count - 1].addr +
				      scope->ranges[scope->count - 1].range;

			if (end > old_end)
				scope->ranges[scope->count - 1].range =
					end - scope->ranges[scope->count - 1].addr;
			continue;
		}
		scope->ranges[scope->count++] = (struct loonggpu_vm_exec_range){
			.addr = ranges[i].addr, .range = ranges[i].range,
		};
	}
	return scope->count ? 0 : -EINVAL;
}

static bool loonggpu_exec_scope_contains(
		const struct loonggpu_vm_exec_scope *scope, u64 addr, u64 bytes)
{
	if (!scope || !scope->count || !bytes || addr + bytes < addr)
		return false;
	for (u32 i = 0; i < scope->count; i++) {
		u64 end = scope->ranges[i].addr + scope->ranges[i].range;

		if (addr >= scope->ranges[i].addr && addr + bytes <= end)
			return true;
	}
	return false;
}

static int loonggpu_exec_scope_validate_vm(struct loonggpu_vm *vm,
					   const struct loonggpu_vm_exec_scope *scope)
{
	for (u32 i = 0; i < scope->count; i++) {
		if (!drm_gpuvm_range_valid(&vm->gpuvm, scope->ranges[i].addr,
					   scope->ranges[i].range))
			return -EINVAL;
	}
	return 0;
}

static void loonggpu_native_job_finished(struct dma_fence *fence, struct dma_fence_cb *cb)
{
	struct loonggpu_job *job = container_of(cb, struct loonggpu_job, native_finished_cb);

	atomic_dec(&job->queue->adev->mq_unfinished_jobs);
}

static void loonggpu_track_native_job(struct loonggpu_job *job)
{
	if (job->queue->type != DRM_LOONGGPU_QUEUE_COMPUTE_NATIVE)
		return;

	/* The scheduler owns the job through finished signalling, even if its
	 * entity is closed or the job is cancelled before dispatch. Install
	 * the callback before publishing the job to the scheduler.
	 */
	atomic_inc(&job->queue->adev->mq_unfinished_jobs);
	if (WARN_ON_ONCE(dma_fence_add_callback(&job->base.s_fence->finished,
					       &job->native_finished_cb,
					       loonggpu_native_job_finished)))
		atomic_dec(&job->queue->adev->mq_unfinished_jobs);
}

/* Caller retains its queue reference until VM/reservation locks are released. */
static void loonggpu_job_submit(struct loonggpu_job *job,
				struct drm_gpuvm_exec *vm_exec,
				struct drm_syncobj **out_sync, u32 out_count,
				struct loonggpu_sync_native *native)
{
	struct loonggpu_queue *queue = job->queue;
	struct dma_fence *fence;

	/* This additional reference belongs to the submitted job. */
	kref_get(&queue->kref);
	/* The submitting DRM file already pins THIS_MODULE; acquisition cannot fail. */
	__module_get(THIS_MODULE);
	mutex_lock(&queue->submit_lock);
	drm_sched_job_arm(&job->base);
	loonggpu_track_native_job(job);
	/* Cross-engine consumers require finished/CPU-visible, not just scheduled. */
	set_bit(DRM_SCHED_FENCE_DONT_PIPELINE, &job->base.s_fence->finished.flags);
	loonggpu_exec_fence_arm(job->done, &job->base.s_fence->finished,
			       queue->vm->wait_state, loonggpu_exec_signal_wq);
	fence = dma_fence_get(job->done);
	if (job->implicit_sync) {
		struct drm_gem_object *obj;
		unsigned long index;

		/* All dependencies were captured under these same reservations.
		 * Publish before releasing them, including for exported local BOs. */
		for (index = 0; (obj = drm_exec_obj(&vm_exec->exec, index)); index++)
			dma_resv_add_fence(obj->resv, fence,
				obj == vm_exec->vm->r_obj ? DMA_RESV_USAGE_BOOKKEEP :
				DMA_RESV_USAGE_WRITE);
	} else {
		drm_gpuvm_exec_resv_add_fence(vm_exec, fence, DMA_RESV_USAGE_BOOKKEEP,
					    DMA_RESV_USAGE_BOOKKEEP);
	}
	loonggpu_sync_publish(out_sync, out_count, native, fence);
	dma_fence_put(fence);
	drm_sched_entity_push_job(&job->base);
	mutex_unlock(&queue->submit_lock);
}

int loonggpu_exec_ioctl(struct drm_device *dev, void *data,
			struct drm_file *file)
{
	struct loonggpu_fpriv *fpriv = file->driver_priv;
	struct drm_loonggpu_exec *args = data;
	struct drm_loonggpu_exec_ib *ibs = NULL;
	struct drm_syncobj **out_sync = NULL;
	struct loonggpu_sync_native *native = NULL;
	struct loonggpu_sync_inputs inputs = {0};
	u32 *in_handles = NULL, *out_handles = NULL;
	struct loonggpu_queue *queue;
	struct loonggpu_job *job = NULL;
	u32 i;
	int ret = 0;
	bool vm_locked = false, resv_locked = false;
	struct drm_gpuvm_exec vm_exec = {0};
	struct loonggpu_vm_exec_scope scope = {0};

	/*
	 * Per-submission breadcrumb, off by default: it printed on every EXEC and
	 * buried the messages that matter.  bringup_debug turns the whole set back
	 * on when a boot has to be traced.
	 */
	if (loonggpu_bringup_debug)
		dev_info(dev->dev,
			 "exec: q=%u flags=%u pad=%u ibs=%u in=%u out=%u\n",
			 args->queue_id, args->flags, args->pad, args->ib_count,
			 args->in_syncobj_count, args->out_syncobj_count);

	inputs.defer_exec_input_errors = args->flags & DRM_LOONGGPU_EXEC_DEP_ERROR_FENCE;
	if ((inputs.defer_exec_input_errors && !(args->flags & DRM_LOONGGPU_SUBMIT_SYNCS)) ||
	    args->flags & ~(DRM_LOONGGPU_SUBMIT_SYNCS | DRM_LOONGGPU_EXEC_DEP_ERROR_FENCE |
			    DRM_LOONGGPU_EXEC_IMPLICIT_SYNC) ||
	    args->pad)
		return -EINVAL;
	ret = loonggpu_exec_scope_capture(args->extensions, &scope);
	if (ret)
		return ret;
	/*
	 * An empty IB list is a legal submission: it carries only the fence.
	 *
	 * Mesa's command submission relies on that (a command buffer whose work is
	 * all host-side transfers has no GPU packet to send), and rejecting it made
	 * a pure-transfer submit fail with -EINVAL, which surfaces as
	 * VK_ERROR_INITIALIZATION_FAILED.  The run path already handles a job with no
	 * IBs - it rings the doorbell for the fence alone.
	 */
	if (args->ib_count > LOONGGPU_EXEC_MAX_IBS)
		return -EINVAL;
	if (!loonggpu_sync_counts_valid(args->flags & DRM_LOONGGPU_SUBMIT_SYNCS,
				       args->in_syncobj_count, args->out_syncobj_count))
		return -EINVAL;

	queue = loonggpu_queue_lookup(fpriv, args->queue_id);
	if (!queue)
		return -ENOENT;
	if (loonggpu_vm_state(queue->vm) != LOONGGPU_VM_STATE_LIVE) {
		kref_put(&queue->kref, loonggpu_queue_release);
		return -ENOENT;
	}
	if (scope.count) {
		ret = loonggpu_exec_scope_validate_vm(queue->vm, &scope);
		if (ret)
			goto out_queue;
	}

	ibs = NULL;
	if (args->ib_count) {
		ibs = memdup_array_user(u64_to_user_ptr(args->ibs), args->ib_count,
					sizeof(*ibs));
		if (IS_ERR(ibs)) {
			ret = PTR_ERR(ibs);
			goto out_queue;
		}
	}

	/* Pass 1: validate the IB array before anything can be submitted. */
	for (i = 0; i < args->ib_count; i++) {
		if (ibs[i].flags || ibs[i].pad) {
			dev_info(dev->dev, "exec: ib%u flags/pad %u/%llu\n", i,
				 ibs[i].flags, (unsigned long long)ibs[i].pad);
			goto einval;
		}
		if (!ibs[i].size_dw || ibs[i].size_dw > LOONGGPU_EXEC_MAX_IB_DW ||
		    (queue->ring->type == LOONGGPU_RING_XDMA &&
		     ibs[i].size_dw > DRM_LOONGGPU_LG200_XDMA_MAX_IB_DW)) {
			dev_info(dev->dev, "exec: ib%u size_dw %u\n", i,
				 ibs[i].size_dw);
			goto einval;
		}
		if (ibs[i].addr & (LOONGGPU_PAGE_SIZE - 1)) {
			dev_info(dev->dev, "exec: ib%u addr 0x%llx unaligned\n", i,
				 (unsigned long long)ibs[i].addr);
			goto einval;
		}
		if ((ibs[i].addr + (u64)ibs[i].size_dw * 4) < ibs[i].addr) {
			dev_info(dev->dev, "exec: ib%u range wraps\n", i);
			goto einval;
		}
		if (scope.count && !loonggpu_exec_scope_contains(&scope, ibs[i].addr,
						(u64)ibs[i].size_dw * 4))
			goto einval;
	}

	if (args->flags & DRM_LOONGGPU_SUBMIT_SYNCS) {
		ret = loonggpu_sync_native_capture(file, args->in_syncobjs,
				args->in_syncobj_count, args->out_syncobjs,
				args->out_syncobj_count, &inputs, &native, &out_sync);
		if (ret)
			goto out_out;
		goto lock_vm;
	}

	if (args->in_syncobj_count) {
		in_handles = memdup_array_user(u64_to_user_ptr(args->in_syncobjs),
					       args->in_syncobj_count,
					       sizeof(*in_handles));
		if (IS_ERR(in_handles)) {
			ret = PTR_ERR(in_handles);
			in_handles = NULL;
			goto out_ibs;
		}
		ret = loonggpu_sync_inputs_capture(&inputs, file, in_handles,
						   args->in_syncobj_count);
		if (ret)
			goto out_out;
	}

	if (args->out_syncobj_count) {
		out_handles = memdup_array_user(u64_to_user_ptr(args->out_syncobjs),
						args->out_syncobj_count,
						sizeof(*out_handles));
		if (IS_ERR(out_handles)) {
			ret = PTR_ERR(out_handles);
			out_handles = NULL;
			goto out_out;
		}
		out_sync = kcalloc(args->out_syncobj_count, sizeof(*out_sync),
				   GFP_KERNEL);
		if (!out_sync) {
			ret = -ENOMEM;
			goto out_out;
		}
		for (i = 0; i < args->out_syncobj_count; i++) {
			out_sync[i] = drm_syncobj_find(file, out_handles[i]);
			if (!out_sync[i]) {
				ret = -ENOENT;
				goto out_out;
			}
		}
	}

lock_vm:
	ret = loonggpu_reset_wait_recovery(queue->adev, msecs_to_jiffies(loonggpu_job_timeout_ms));
	if (ret)
		goto out_out;
	if (native) {
		ret = loonggpu_sync_native_prepare(native);
		if (ret)
			goto out_out;
	}
	ret = loonggpu_vm_lock_capture(queue->vm, &vm_exec,
				       scope.count ? &scope : NULL);
	if (ret)
		goto out_out;
	vm_locked = true;
	resv_locked = true;
	if (loonggpu_vm_state(queue->vm) != LOONGGPU_VM_STATE_LIVE) {
		ret = -ENOENT;
		goto out_out;
	}

	job = kzalloc(struct_size(job, ib_views, args->ib_count), GFP_KERNEL);
	if (!job) {
		ret = -ENOMEM;
		goto out_out;
	}

	job->queue = queue;
	job->scope = scope;
	job->scoped = scope.count != 0;
	job->implicit_sync = args->flags & DRM_LOONGGPU_EXEC_IMPLICIT_SYNC;
	job->gpuvm = drm_gpuvm_get(&queue->vm->gpuvm);
	/*
	 * Cleanup drains this work even if admission fails before run_job().
	 * Initialise it with the job so all failure paths can use the same cleanup.
	 */
	INIT_WORK(&job->prepare_work, loonggpu_job_prepare_work);
	INIT_WORK(&job->dispatch_work, loonggpu_job_dispatch_work);
	INIT_WORK(&job->cpu_sync_work, loonggpu_job_cpu_sync_work);
	INIT_WORK(&job->cleanup_work, loonggpu_job_cleanup_work);
	/*
	 * The job owns the validated IB array from here: run_job emits every
	 * entry and free_job frees it.  Without this assignment the ring frame
	 * carried only the fence (the loop in run_job saw ib_count 0), so the
	 * submission completed without ever executing the indirect buffer.
	 */
	job->ibs = ibs;
	job->ib_count = args->ib_count;
	ibs = NULL;


	ret = drm_sched_job_init(&job->base, &queue->entity, 1, NULL, 0);
	if (ret) {
		dev_info(dev->dev, "exec: job_init %d\n", ret);
		drm_gpuvm_put(job->gpuvm);
		/* The job took ownership of the IB array already. */
		kfree(job->ibs);
		kfree(job);
		/* The queue reference is dropped once, at out_queue. */
		goto out_out;
	}

	/* Transfer ownership only after job_init; all exits then release one owner. */
	job->inputs = inputs;
	memset(&inputs, 0, sizeof(inputs));
	job->done = loonggpu_exec_fence_alloc_scoped(queue->fence_context, &scope);
	/* Reserve the hardware parent and the first maintenance frame before
	 * publication. Reset/generation changes may consume a second frame.
	 */
	job->emit_raw = loonggpu_fence_alloc();
	job->prepare_raw = loonggpu_fence_alloc();
	job->prepare_done = loonggpu_exec_fence_alloc(dma_fence_context_alloc(1));
	if (!job->done || !job->emit_raw || !job->prepare_raw || !job->prepare_done) {
		ret = -ENOMEM;
		goto out_job;
	}
	if (queue->type == DRM_LOONGGPU_QUEUE_COMPUTE_NATIVE) {
		const u32 max_payload = LOONGGPU_MQ_LENGTH_DW / 2 - 4;

		for (i = 0; i < job->ib_count; i++) {
			if (job->ibs[i].size_dw > max_payload - job->mq_count) {
				ret = -E2BIG;
				goto out_job;
			}
			job->mq_count += job->ibs[i].size_dw;
		}
		job->mq_stream = kmalloc_array(job->mq_count + 4, sizeof(u32), GFP_KERNEL);
		if (!job->mq_stream) {
			ret = -ENOMEM;
			goto out_job;
		}
	}
	for (i = 0; i < job->inputs.count; i++) {
		ret = loonggpu_job_add_completion_dep(job,
					 loonggpu_sync_input_fence(&job->inputs, i));
		if (ret)
			goto out_job;
	}

	ret = loonggpu_job_prepare_resvs(job, &vm_exec);
	if (ret)
		goto out_job;

	if (queue->type == DRM_LOONGGPU_QUEUE_COMPUTE_NATIVE && job->ib_count) {
		size_t count = loonggpu_mq_collect_mappings(job, NULL);

		job->mq_mappings = kvmalloc_array(count, sizeof(*job->mq_mappings), GFP_KERNEL_ACCOUNT);
		if (!job->mq_mappings) {
			ret = -ENOMEM;
			goto out_job;
		}
		job->mq_mapping_count = loonggpu_mq_collect_mappings(job, job->mq_mappings);
	}

	for (i = 0; i < job->ib_count; i++) {
		ret = loonggpu_vm_ib_capture(queue->vm, job->ibs[i].addr,
					    job->ibs[i].size_dw, &job->ib_views[i]);
		if (ret)
			goto out_job;
	}

	/*
	 * bringup_debug: print the IB dwords as the *kernel* sees them.  A client
	 * IB the engine never executes has two very different explanations - the
	 * bytes never reached memory (a mapping/coherency problem) or they did and
	 * the fetch/translation failed - and this tells them apart without a second
	 * boot: what is printed here is what the ring packet points at.
	 */
	if (loonggpu_bringup_debug) {
		struct loonggpu_vm *vm = job->queue->vm;
		unsigned int i;

		for (i = 0; i < job->ib_count; i++) {
			struct iosys_map map;
			u64 off = 0;
			struct loonggpu_bo *bo =
				loonggpu_vm_va_bo(vm, job->ibs[i].addr, &off);
			u32 n = min_t(u32, job->ibs[i].size_dw, 8), k;

			if (!bo || off + (u64)n * 4 > bo->size) {
				dev_info(dev->dev,
					 "exec: ib%u 0x%llx no buffer\n", i,
					 (unsigned long long)job->ibs[i].addr);
				continue;
			}
			if (loonggpu_gem_vmap(&bo->tbo.base, &map))
				continue;
			/*
			 * Invalidate the CPU's lines first: the client writes this page
			 * through a write-combined mapping, so a plain cached read here
			 * reports the zeros the kernel left in the cache instead of what
			 * the memory holds.
			 */
			loonggpu_bo_dma_sync(bo, DMA_FROM_DEVICE);
			dev_info(dev->dev,
				 "exec: ib%u next-page pte 0x%llx\n", i,
				 (unsigned long long)loonggpu_vm_read_pte(
					vm, job->ibs[i].addr + LOONGGPU_PAGE_SIZE));
			dev_info(dev->dev,
				 "exec: ib%u bo mt %u dma 0x%llx pte 0x%llx off 0x%llx\n",
				 i,
				 bo->tbo.resource ? bo->tbo.resource->mem_type : 0xff,
				 (unsigned long long)(bo->tbo.ttm && bo->tbo.ttm->dma_address ?
					bo->tbo.ttm->dma_address[off >> PAGE_SHIFT] : 0),
				 (unsigned long long)loonggpu_vm_read_pte(vm, job->ibs[i].addr),
				 (unsigned long long)off);
			{
				u32 ib[8];

				iosys_map_memcpy_from(ib, &map, off, n * sizeof(*ib));

				for (k = 0; k < n; k++)
					dev_info(dev->dev,
						 "exec: ib%u[%u] 0x%08x\n", i, k,
						 le32_to_cpu(ib[k]));
				/*
				 * The page after the IB is where the bring-up canaries write, so
				 * it answers "did the engine execute the previous submission"
				 * without trusting the client's own mapping of it.
				 */
				if (off + 2 * (u64)LOONGGPU_PAGE_SIZE <= bo->size) {
					u32 tgt[4];

					iosys_map_memcpy_from(tgt, &map, off + LOONGGPU_PAGE_SIZE,
							      sizeof(tgt));

					dev_info(dev->dev,
						 "exec: ib%u next page 0x%08x 0x%08x 0x%08x 0x%08x\n",
						 i, le32_to_cpu(tgt[0]),
						 le32_to_cpu(tgt[1]),
						 le32_to_cpu(tgt[2]),
						 le32_to_cpu(tgt[3]));
				}
			}
			loonggpu_gem_vunmap(&bo->tbo.base, &map);
		}
	}

	/* The reservation set is already locked. Never block behind the reset
	 * writer here. Revalidate the epoch captured before taking this reader. */
	ret = loonggpu_reset_admission_trylock(queue->vm->adev);
	if (ret)
		goto out_job;
	if (job->vm_state.hardware_epoch != atomic_read(&queue->vm->adev->vmid_gen)) {
		loonggpu_reset_read_unlock(queue->vm->adev);
		ret = -EAGAIN;
		goto out_job;
	}
	ret = loonggpu_vm_ticket_admit(&job->ticket, queue->vm, job->done);
	if (ret) {
		loonggpu_reset_read_unlock(queue->vm->adev);
		goto out_job;
	}
	/* Keep the mapping snapshot stable through fence registration and push. */
	loonggpu_job_submit(job, &vm_exec, out_sync, args->out_syncobj_count, native);
	loonggpu_reset_read_unlock(queue->vm->adev);
	job = NULL;

	goto out_out;

einval:
	ret = -EINVAL;
out_job:
	if (job) {
		loonggpu_job_release_resources(job);
		drm_sched_job_cleanup(&job->base);
		drm_gpuvm_put(job->gpuvm);
		/*
		 * The job owns the validated IB array from the assignment above;
		 * a job that fails admission never reaches free_job() (the
		 * scheduler owns that only after it was pushed), so the array
		 * was leaked on every refused submission.
		 */
		kfree(job->ibs);
		kfree(job);
		/* The queue reference is dropped once, at out_queue: putting it
		 * here too leaves a freed queue behind for that last put. */
	}
out_out:
	if (resv_locked)
		drm_gpuvm_exec_unlock(&vm_exec);
	if (vm_locked)
		loonggpu_vm_unlock_capture(queue->vm);
	if (native) {
		loonggpu_sync_native_free(native);
	} else {
		loonggpu_sync_outputs_fini(out_sync, args->out_syncobj_count);
		kfree(out_sync);
	}
	kfree(out_handles);
	loonggpu_sync_inputs_fini(&inputs);
	kfree(in_handles);
out_ibs:
	kfree(ibs);
out_queue:
	kref_put(&queue->kref, loonggpu_queue_release);

	return ret;
}

void loonggpu_queue_close_all(struct loonggpu_fpriv *fpriv)
{
	struct loonggpu_queue *queue;
	int id;

	idr_for_each_entry(&fpriv->queue_ids, queue, id) {
		/*
		 * File release excludes new ioctls. Detach now, before VM close;
		 * job-held references must not postpone entity teardown. The
		 * scheduler keeps dependencies for canceled, never-dispatched
		 * jobs, so their fences may remain pending after close returns.
		 */
		loonggpu_queue_entity_fini(queue);
		kref_put(&queue->kref, loonggpu_queue_release);
	}
	idr_destroy(&fpriv->queue_ids);
}
