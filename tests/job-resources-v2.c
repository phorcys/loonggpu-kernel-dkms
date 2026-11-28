// SPDX-License-Identifier: MIT
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

typedef uint32_t u32;
typedef uint64_t u64;
#include "vm-state-types.inc"
struct mutex { bool held; };
#define lockdep_assert_held(p) assert((p)->held)
static void mutex_lock(struct mutex *p)
{
	assert(!p->held);
	p->held = true;
}
static void mutex_unlock(struct mutex *p)
{
	assert(p->held);
	p->held = false;
}
#define GFP_KERNEL 0
#define GFP_KERNEL_ACCOUNT 2
#define READ_ONCE(x) (x)
#define DRM_EXEC_INTERRUPTIBLE_WAIT 1
#define DRM_EXEC_IGNORE_DUPLICATES 2
#define DMA_RESV_USAGE_KERNEL 0
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
#define kzalloc_obj(t, flags) ((void)(flags), test_alloc(1, sizeof(t)))
#define kvcalloc(n, s, flags) ((void)(flags), test_alloc(n, s))
#define kvfree(p) test_free(p)
#define kfree(p) test_free(p)
#define spin_lock_init(p) (*(p) = 1)
static int allocations, alloc_calls, fail_alloc;
static void *test_alloc(size_t n, size_t size)
{
	if (++alloc_calls == fail_alloc)
		return NULL;
	void *p = calloc(n, size);

	assert(p);
	allocations++;
	return p;
}
static void test_free(void *p)
{
	if (!p)
		return;
	assert(allocations > 0);
	allocations--;
	free(p);
}
struct dma_resv { bool held; };
struct drm_gem_object { struct dma_resv *resv; int refs; bool dummy; };
struct loonggpu_bo {
	struct { struct drm_gem_object base; } tbo;
	struct dma_resv resv;
	int device_syncs, cpu_syncs;
};
struct drm_gpuvm { struct drm_gem_object *r_obj; int refs; };
struct loonggpu_vm {
	struct drm_gpuvm gpuvm;
	struct mutex lock, pt_lock;
	u64 mapping_seq;
	struct dma_fence *update_fence, *mapping_fence;
};
struct work_struct { void (*fn)(struct work_struct *); bool queued, running; };
struct workqueue_struct { bool live; };
static struct workqueue_struct free_wq = {.live = true};
static struct workqueue_struct *loonggpu_job_free_wq = &free_wq;
static int module_refs;
#define THIS_MODULE (&module_refs)
static void module_put(int *refs) { assert(*refs == 1); --*refs; }
struct device { bool dma_coherent; };
struct pci_dev { struct device dev; };
static bool dev_is_dma_coherent(struct device *dev)
{
	return dev->dma_coherent;
}
struct loonggpu_device {
	struct workqueue_struct *cpu_sync_wq;
	struct pci_dev *pdev;
};
struct loonggpu_ring { struct dma_fence *pending; };
struct kref { int refs; };
struct loonggpu_queue {
	struct loonggpu_device *adev;
	struct loonggpu_vm *vm;
	struct loonggpu_ring *ring;
	struct kref kref;
};
struct dma_fence;
struct dma_fence_cb { void (*fn)(struct dma_fence *, struct dma_fence_cb *); };
struct dma_fence_ops {
	const char *(*get_driver_name)(struct dma_fence *fence);
	const char *(*get_timeline_name)(struct dma_fence *fence);
};
struct dma_fence {
	const struct dma_fence_ops *ops;
	struct dma_fence_cb *cb;
	int refs, error;
	bool signaled;
};
struct loonggpu_cpu_fence { struct dma_fence base; int lock; };
struct drm_sched_job { struct work_struct work; bool cleaned; struct dma_fence *update_dep; };
#include "sync-types.inc"
struct loonggpu_vm_ib_snapshot { unsigned int live; };
static unsigned int snapshots_freed;
struct loonggpu_job {
	struct work_struct prepare_work, dispatch_work;
	struct dma_fence *prepare_done, *prepare_dependency;
	void *prepare_raw;
	struct loonggpu_sync_inputs inputs;
	struct dma_fence **kernel_deps;
	size_t kernel_dep_count;
	struct loonggpu_vm_exec_state vm_state;
	struct drm_sched_job base;
	struct loonggpu_queue *queue;
	struct drm_gpuvm *gpuvm;
	int fence_fallback;
	void *ibs;
	u32 ib_count;
	struct loonggpu_vm_ib_snapshot *ib_views;
	struct work_struct cpu_sync_work;
	struct work_struct cleanup_work;
	bool cleanup_from_kill;
	struct dma_fence_cb cpu_sync_cb;
	struct dma_fence *cpu_parent, *cpu_done, *done;
	struct loonggpu_bo **bos;
	size_t bo_count;
	bool cpu_sync;
};
struct drm_exec { bool locked; struct drm_gem_object *objects[4]; size_t count; };
struct drm_gpuvm_exec { struct drm_gpuvm *vm; struct drm_exec exec; int flags, num_fences; };
enum dma_data_direction { DMA_TO_DEVICE, DMA_FROM_DEVICE };
static bool loonggpu_client_dma_sync = true;
static struct work_struct *current_work(void) { return NULL; }
static struct work_struct *queued_work;
static struct work_struct *queued_cleanup;
static int deps, lock_error, dep_error, cleaned, queue_puts, signaling;
static int remaining_cpu_syncs, update_dep_error;
static bool queue_work(struct workqueue_struct *wq, struct work_struct *w)
{
	if (wq == &free_wq) {
		assert(!queued_cleanup && w->fn);
		queued_cleanup = w;
		return true;
	}
	assert(wq && wq->live && w->fn && !w->queued && !w->running && !queued_work);
	w->queued = true;
	queued_work = w;
	return true;
}
static void flush_work(struct work_struct *w)
{
	assert(!w->running);
	if (!w->queued)
		return;
	assert(queued_work == w);
	queued_work = NULL;
	w->queued = false;
	w->running = true;
	w->fn(w);
	w->running = false;
}
static void flush_workqueue(struct workqueue_struct *wq)
{
	assert(wq && wq->live);
	if (wq == &free_wq) {
		if (queued_cleanup) {
			struct work_struct *w = queued_cleanup;

			queued_cleanup = NULL;
			w->fn(w); /* May free its own storage. */
		}
		return;
	}
	if (queued_work)
		flush_work(queued_work);
}
static bool cancel_work_sync(struct work_struct *w)
{
	if (queued_work != w) return false;
	queued_work = NULL; w->queued = false; return true;
}
static bool dma_fence_is_signaled(struct dma_fence *f) { return f->signaled; }
static bool dma_fence_begin_signalling(void) { assert(!signaling); signaling++; return true; }
static void dma_fence_end_signalling(bool cookie) { assert(cookie && signaling == 1); signaling--; }
static void dma_fence_init(struct dma_fence *f, const struct dma_fence_ops *ops,
			   int *lock, uint64_t context, unsigned int seq)
{
	assert(*lock && context && seq);
	f->ops = ops;
	f->refs = 1;
}
static uint64_t dma_fence_context_alloc(unsigned int n) { static uint64_t id; return ++id; }
static struct dma_fence *dma_fence_get(struct dma_fence *f)
{
	if (f) {
		assert(f->refs > 0);
		f->refs++;
	}
	return f;
}
static void dma_fence_put(struct dma_fence *f)
{
	if (!f)
		return;
	assert(f->refs > 0);
	if (!--f->refs) {
		assert(!f->cb);
		if (f->ops)
			test_free(f); /* RCU behavior is tested by fence-lifetime-v2. */
	}
}
static int dma_fence_get_status(struct dma_fence *f)
{
	assert(f && f->refs > 0);
	return f->signaled ? f->error ?: 1 : 0;
}
static int dma_fence_add_callback(struct dma_fence *f, struct dma_fence_cb *cb,
				 void (*fn)(struct dma_fence *, struct dma_fence_cb *))
{
	assert(f->refs > 0 && !f->cb);
	if (f->signaled)
		return -ENOENT;
	cb->fn = fn;
	f->cb = cb;
	return 0;
}
static bool dma_fence_remove_callback(struct dma_fence *f, struct dma_fence_cb *cb)
{
	assert(f->refs > 0);
	if (f->cb != cb)
		return false;
	f->cb = NULL;
	return true;
}
static void dma_fence_set_error(struct dma_fence *f, int error)
{
	assert(f->refs > 0 && !f->signaled && error < 0);
	f->error = error;
}
static void dma_fence_signal(struct dma_fence *f)
{
	assert(f->refs > 0 && !f->signaled);
	if (f->ops && !f->error)
		assert(!remaining_cpu_syncs);
	f->signaled = true;
	if (f->cb) {
		struct dma_fence_cb *cb = f->cb;

		f->cb = NULL;
		cb->fn(f, cb);
	}
}
static void loonggpu_fence_force_complete(struct loonggpu_ring *ring, int error)
{
	struct dma_fence *fence = ring->pending;

	if (!fence)
		return;
	if (!fence->signaled) {
		dma_fence_set_error(fence, error);
		dma_fence_signal(fence);
	}
	ring->pending = NULL;
}
static struct loonggpu_bo *loonggpu_bo_from_obj(struct drm_gem_object *o)
{
	assert(!o->dummy);
	return (struct loonggpu_bo *)o;
}
static void drm_gem_object_get(struct drm_gem_object *o)
{
	assert(o->refs > 0 && o->resv->held);
	o->refs++;
}
static void drm_gem_object_put(struct drm_gem_object *o) { assert(o->refs > 0); o->refs--; }
static void loonggpu_bo_dma_sync(struct loonggpu_bo *bo, enum dma_data_direction dir)
{
	assert(bo->tbo.base.refs > 0 && !bo->tbo.base.dummy);
	if (dir == DMA_FROM_DEVICE) {
		assert(signaling && queued_work == NULL);
		assert(remaining_cpu_syncs > 0);
		remaining_cpu_syncs--;
		bo->cpu_syncs++;
	} else {
		bo->device_syncs++;
	}
}
static struct drm_gem_object *drm_exec_obj(struct drm_exec *e, unsigned long index)
{
	assert(e->locked);
	return index < e->count ? e->objects[index] : NULL;
}
static int drm_gpuvm_validate(struct drm_gpuvm *g, struct drm_exec *e)
{
	(void)g; (void)e; return 0;
}

static void loonggpu_vm_sync_mappings(struct loonggpu_vm *vm) { (void)vm; }

static int drm_gpuvm_exec_lock(struct drm_gpuvm_exec *e)
{
	assert(!e->exec.locked && e->num_fences == 1);
	if (lock_error)
		return lock_error;
	e->exec.locked = true;
	for (size_t i = 0; i < e->exec.count; i++)
		e->exec.objects[i]->resv->held = true;
	return 0;
}
static void drm_gpuvm_exec_unlock(struct drm_gpuvm_exec *e)
{
	assert(e->exec.locked);
	for (size_t i = 0; i < e->exec.count; i++)
		e->exec.objects[i]->resv->held = false;
	e->exec.locked = false;
}
/* Exact fence capture/dispatch is exercised by exec-kernel-deps-v2. Here keep
 * reservation-stage failure injection independent of cache/BO allocation. */
static int loonggpu_job_capture_kernel_deps(struct loonggpu_job *job,
					  struct drm_gpuvm_exec *exec)
{
	for (size_t i = 0; i < exec->exec.count; i++) {
		assert(exec->exec.objects[i]->resv->held);
		if (++deps == dep_error)
			return -ENOMEM;
	}
	return 0;
}
static bool dispatch_test;
static bool fallback_cancelled;
static void loonggpu_ring_fence_fallback_cancel(int *f)
{
	if (dispatch_test) { assert(*f == 1); fallback_cancelled = true; }
	*f = 0;
}
static int drm_sched_job_add_dependency(struct drm_sched_job *j, struct dma_fence *f)
{
	assert(!j->update_dep);
	if (update_dep_error) {
		dma_fence_put(f); /* Scheduler consumes ownership even on failure. */
		return update_dep_error;
	}
	j->update_dep = f;
	return 0;
}
static void drm_sched_job_cleanup(struct drm_sched_job *j)
{
	assert(!j->cleaned && !queued_work);
	if (dispatch_test) assert(fallback_cancelled);
	dma_fence_put(j->update_dep);
	j->cleaned = true;
	cleaned++;
}
static void drm_gpuvm_put(struct drm_gpuvm *v) { assert(v->refs > 1); v->refs--; }
static void loonggpu_queue_release(struct kref *r) { assert(false); }
static void kref_put(struct kref *r, void (*release)(struct kref *))
{
	assert(r->refs > 1 && !queued_work);
	r->refs--;
	queue_puts++;
}
static void loonggpu_vm_ib_fini(struct loonggpu_vm_ib_snapshot *snapshot)
{
	snapshots_freed += snapshot->live;
	snapshot->live = 0;
}

#include "production.inc"

static void finish_job(struct drm_sched_job *job)
{
	loonggpu_free_job(job);
	assert(module_refs == 1 && queued_cleanup);
	flush_workqueue(loonggpu_job_free_wq);
	assert(!module_refs && !queued_cleanup);
}

static struct workqueue_struct wq = {.live = true};
static struct pci_dev pdev;
static struct loonggpu_device dev = {.cpu_sync_wq = &wq, .pdev = &pdev};
static struct dma_resv dummy_resv;
static struct drm_gem_object dummy = {.resv = &dummy_resv, .refs = 1, .dummy = true};
static struct loonggpu_vm vm = {.gpuvm = {.r_obj = &dummy}};
static struct loonggpu_ring ring;
static struct loonggpu_queue queue = {.adev = &dev, .vm = &vm, .ring = &ring};
static struct loonggpu_bo a, b, replacement;
static struct drm_gpuvm_exec exec;
static struct loonggpu_job *new_job(void)
{
	struct loonggpu_job *job;

	assert(!allocations && !queued_work);
	assert(!module_refs);
	module_refs++;
	alloc_calls = fail_alloc = lock_error = dep_error = deps = 0;
	cleaned = queue_puts = update_dep_error = 0;
	vm.lock.held = true;
	vm.mapping_seq = 17;
	vm.mapping_fence = NULL;
	vm.update_fence = NULL;
	remaining_cpu_syncs = 2;
	ring.pending = NULL;
	loonggpu_client_dma_sync = true;
	a = b = replacement = (struct loonggpu_bo){0};
	a.tbo.base = (struct drm_gem_object){.refs = 1, .resv = &a.resv};
	b.tbo.base = (struct drm_gem_object){.refs = 1, .resv = &b.resv};
	replacement.tbo.base = (struct drm_gem_object){.refs = 1, .resv = &replacement.resv};
	vm.gpuvm.refs = queue.kref.refs = 2;
	exec = (struct drm_gpuvm_exec){.exec = {.count = 3,
		.objects = {&dummy, &a.tbo.base, &b.tbo.base}}};
	job = test_alloc(1, sizeof(*job));
	job->queue = &queue;
	job->gpuvm = &vm.gpuvm;
	job->cpu_sync_work.fn = loonggpu_job_cpu_sync_work;
	job->cleanup_work.fn = loonggpu_job_cleanup_work;
	return job;
}
static unsigned preparation_joined;
static void pending_prepare_finish(struct work_struct *work)
{
	struct loonggpu_job *job = container_of(work, struct loonggpu_job, prepare_work);
	assert(module_refs == 1 && job->gpuvm->refs > 1 && job->queue->kref.refs > 1);
	assert(job->prepare_dependency && job->prepare_dependency->refs == 2 && job->prepare_raw);
	assert(job->prepare_done && !job->prepare_done->signaled);
	dma_fence_set_error(job->prepare_done, -ECANCELED);
	dma_fence_signal(job->prepare_done);
	preparation_joined++;
}

/* Model a delayed producer publishing only while its owners remain live.
 * The production CPU relay/cancellation/cleanup functions run below. */
static struct dma_fence dispatch_hw;
static unsigned dispatch_emits;
static void delayed_dispatch(struct work_struct *work)
{
	struct loonggpu_job *job = container_of(work, struct loonggpu_job, dispatch_work);
	assert(module_refs == 1 && job->gpuvm->refs == 2 && job->queue->kref.refs == 2);
	assert(!fallback_cancelled && !job->fence_fallback);
	dispatch_emits++;
	job->fence_fallback = 1;
	struct dma_fence *f = loonggpu_job_arm_cpu_sync(job, dma_fence_get(&dispatch_hw));
	assert(f == job->cpu_done); dma_fence_put(f);
}
static void deferred_lifetime_cases(void)
{
	for (unsigned mode = 0; mode < 5; mode++) {
		struct loonggpu_job *job = new_job();
		assert(!loonggpu_job_prepare_resvs(job, &exec));
		drm_gpuvm_exec_unlock(&exec);
		struct dma_fence *parent = dma_fence_get(job->cpu_done);
		dispatch_hw = (struct dma_fence){.refs=1};
		dispatch_emits = 0; fallback_cancelled = false;
		job->dispatch_work.fn = delayed_dispatch;
		queue_work(dev.cpu_sync_wq, &job->dispatch_work);
		if (mode == 0) {
			loonggpu_cancel_job(&job->base);
			assert(!dispatch_emits && !queued_work && !job->cpu_parent);
			assert(parent->signaled && parent->error == -ECANCELED);
		} else if (mode == 1) {
			/* Producer completion is already signaled on attachment. */
			dispatch_hw.signaled = true;
			dispatch_test = true;
			finish_job(&job->base); job = NULL;
			assert(dispatch_emits == 1 && parent->signaled && !parent->error);
			assert(a.cpu_syncs == 1 && b.cpu_syncs == 1);
			dispatch_test = false;
		} else {
			flush_work(&job->dispatch_work);
			assert(dispatch_emits == 1 && !parent->signaled && job->cpu_parent == &dispatch_hw);
			if (mode == 2) {
				ring.pending = &dispatch_hw;
				loonggpu_cancel_job(&job->base);
				assert(parent->signaled && parent->error == -ECANCELED);
				assert(!a.cpu_syncs && !b.cpu_syncs);
			} else {
				if (mode == 3) dma_fence_set_error(&dispatch_hw, -EIO);
				dma_fence_signal(&dispatch_hw);
				assert(!parent->signaled && queued_work == &job->cpu_sync_work);
				flush_work(&job->cpu_sync_work);
				assert(parent->signaled && parent->error == (mode == 3 ? -EIO : 0));
				assert(a.cpu_syncs == (mode == 4) && b.cpu_syncs == (mode == 4));
			}
		}
		if (job) finish_job(&job->base);
		assert(parent->refs == 1 && dispatch_hw.refs == 1 && !queued_work);
		assert(a.tbo.base.refs == 1 && b.tbo.base.refs == 1 && !module_refs);
		dma_fence_put(parent); assert(!allocations);
	}
	puts("PASS: deferred dispatch cancellation before/after emit, immediate/error/success CPU relay, producer join before fallback cancel, and external parent surviving final cleanup");
}

int main(void)
{
	deferred_lifetime_cases();
	for (int failure = 0; failure < 4; failure++) {
		struct loonggpu_job *job = new_job();

		if (failure < 2)
			fail_alloc = alloc_calls + failure + 1;
		else if (failure == 2)
			lock_error = -EINTR;
		else
			dep_error = 2;
		assert(loonggpu_job_prepare_resvs(job, &exec) < 0 && !exec.exec.locked);
		assert(!job->bo_count && !job->bos && !job->cpu_done);
		finish_job(&job->base);
		assert(!allocations && a.tbo.base.refs == 1 && b.tbo.base.refs == 1);
		assert(cleaned == 1 && queue_puts == 1 && vm.gpuvm.refs == 1);
	}
	puts("PASS: resource/fence allocation, reservation and dependency failures unwind");
	/* Empty VMs still prepay a deferred dispatch completion at admission. */
	{
		struct loonggpu_job *job = new_job();
		exec.exec.count = 1;
		fail_alloc = alloc_calls + 1;
		assert(loonggpu_job_prepare_resvs(job, &exec) == -ENOMEM);
		assert(!exec.exec.locked && !job->bo_count && !job->bos && !job->cpu_done);
		finish_job(&job->base);
		assert(!allocations && vm.gpuvm.refs == 1 && cleaned == 1);
	}
	puts("PASS: empty-VM deferred completion allocation failure unwinds before publication");
	for (int mode = 0; mode < 5; mode++) {
		struct loonggpu_job *job = new_job();
		struct dma_fence hw = {.refs = 1};
		struct dma_fence *parent;

		assert(!loonggpu_job_prepare_resvs(job, &exec));
		assert(job->bo_count == 2 && job->bos[0] == &a && job->bos[1] == &b);
		assert(a.tbo.base.refs == 2 && b.tbo.base.refs == 2 && dummy.refs == 1);
		drm_gpuvm_exec_unlock(&exec);
		/* Model a later VM_BIND/handle close: only job references remain. */
		exec.exec.objects[1] = &replacement.tbo.base;
		exec.exec.count = 2;
		drm_gem_object_put(&a.tbo.base);
		drm_gem_object_put(&b.tbo.base);
		loonggpu_client_dma_sync = false; /* In-flight policy is immutable. */
		loonggpu_job_sync_bos(job, DMA_TO_DEVICE);
		assert(a.device_syncs == 1 && b.device_syncs == 1 && !replacement.device_syncs);
		if (mode == 4)
			dma_fence_set_error(&hw, -EIO);
		if (mode == 1 || mode == 4)
			dma_fence_signal(&hw); /* IRQ before registration. */
		parent = loonggpu_job_arm_cpu_sync(job, &hw);
		assert(parent != &hw && parent->refs == 2 && !parent->signaled);
		if (mode != 1 && mode != 4) {
			assert(!queued_work && !a.cpu_syncs && !b.cpu_syncs);
			if (mode == 2)
				dma_fence_set_error(&hw, -EIO);
			dma_fence_signal(&hw);
		}
		assert(queued_work && !parent->signaled && !a.cpu_syncs && !b.cpu_syncs);
		if (mode != 3)
			flush_work(&job->cpu_sync_work);
		/* Cleanup must drain queued success work, never cancel it. */
		finish_job(&job->base);
		assert(parent->signaled &&
		       dma_fence_get_status(parent) == (mode == 2 || mode == 4 ? -EIO : 1));
		assert(a.cpu_syncs == (mode != 2 && mode != 4));
		assert(b.cpu_syncs == a.cpu_syncs);
		assert(!replacement.cpu_syncs && !a.tbo.base.refs && !b.tbo.base.refs);
		assert(!hw.refs && !hw.cb && parent->refs == 1 && !queued_work);
		assert(cleaned == 1 && queue_puts == 1);
		dma_fence_put(parent);
		assert(!allocations);
	}
	puts("PASS: immutable BO snapshot, immediate IRQ and CPU visibility before completion");
	puts("PASS: error propagation skips unsafe CPU sync; cleanup drains queued work");
	for (int mode = 0; mode < 3; mode++) {
		struct loonggpu_job *job = new_job();
		struct dma_fence hw = {.refs = 1};

		if (mode == 0)
			exec.exec.count = 1; /* Only the dummy reservation object. */
		if (mode == 1)
			loonggpu_client_dma_sync = false;
		assert(!loonggpu_job_prepare_resvs(job, &exec));
		drm_gpuvm_exec_unlock(&exec);
		if (mode < 2) {
			assert(job->cpu_done && !job->cpu_sync);
			remaining_cpu_syncs = 0; hw.signaled = true;
			struct dma_fence *parent = loonggpu_job_arm_cpu_sync(job, &hw);
			assert(parent == job->cpu_done && !parent->signaled);
			flush_work(&job->cpu_sync_work);
			assert(parent->signaled && !parent->error);
			dma_fence_put(parent);
		}
		/* mode 2 was admitted but never dispatched. */
		finish_job(&job->base);
		assert(!a.cpu_syncs && !b.cpu_syncs && !allocations && !queued_work);
		assert(a.tbo.base.refs == 1 && b.tbo.base.refs == 1);
	}
	puts("PASS: empty/disabled synchronization and undispatched job cleanup");
	for (int mode = 0; mode < 3; mode++) {
		struct loonggpu_job *job = new_job();
		struct dma_fence hw = {.refs = 1};
		struct dma_fence *parent;

		assert(!loonggpu_job_prepare_resvs(job, &exec));
		drm_gpuvm_exec_unlock(&exec);
		parent = loonggpu_job_arm_cpu_sync(job, &hw);
		ring.pending = &hw;
		if (mode)
			dma_fence_signal(&hw); /* Success work queued when teardown/reset starts. */
		if (mode < 2)
			loonggpu_cancel_job(&job->base);
		else
			loonggpu_sched_drain_cpu_sync(&dev);
		assert(!queued_work && parent->signaled);
		assert(dma_fence_get_status(parent) == (mode ? 1 : -ECANCELED));
		assert(a.cpu_syncs == !!mode && b.cpu_syncs == !!mode);
		finish_job(&job->base);
		assert(!hw.cb && !hw.refs && parent->refs == 1);
		dma_fence_put(parent);
		assert(!allocations && cleaned == 1);
	}
	puts("PASS: teardown cancellation and reset drain precede resource release");
	{
		struct loonggpu_job *job = new_job();
		struct dma_fence input = { .refs = 3, .error = -EIO, .signaled = true };

		job->inputs.count = 2;
		job->inputs.fences[0] = job->inputs.fences[1] = &input;
		finish_job(&job->base);
		assert(input.refs == 1 && !allocations);
	}
	puts("PASS: undispatched job releases each captured input reference exactly once");
	for (unsigned count = 17; count <= 4096; count = 4096) {
		struct loonggpu_job *job = new_job();
		struct dma_fence input = { .refs = 1, .error = -EIO, .signaled = true };
		struct loonggpu_sync_inputs captured = {0};
		assert(!loonggpu_sync_inputs_reserve(&captured, count));
		for (unsigned i = 0; i < count; i++)
			loonggpu_sync_inputs_append(&captured, dma_fence_get(&input), &input);
		job->inputs = captured;
		memset(&captured, 0, sizeof(captured));
		finish_job(&job->base);
		assert(input.refs == 1 && !allocations);
		if (count == 4096) break;
	}
	puts("PASS: undispatched EXEC cleanup owns moved 17/4096-input overflow storage and every exact fence reference");
	{
		struct loonggpu_job *job = new_job();

		job->ib_count = 3;
		job->ib_views = test_alloc(3, sizeof(*job->ib_views));
		job->ib_views[0].live = job->ib_views[1].live = 1;
		snapshots_freed = 0;
		finish_job(&job->base);
		assert(snapshots_freed == 2 && !allocations);
	}
	puts("PASS: partial IB capture is fully retired on undispatched cleanup");
	for (unsigned int failure = 0; failure < 2; failure++) {
		struct loonggpu_job *job = new_job();
		struct dma_fence update = { .refs = 1, .signaled = true };
		struct dma_fence later = { .refs = 1, .signaled = true };

		vm.mapping_fence = &update;
		vm.update_fence = &later;
		update_dep_error = failure ? -ENOMEM : 0;
		assert(loonggpu_job_prepare_resvs(job, &exec) == update_dep_error);
		assert(job->vm_state.mapping_seq == 17 && job->vm_state.update == &update);
		assert(job->bo_count == 2 && update.refs == (failure ? 2 : 3));
		if (!failure)
			drm_gpuvm_exec_unlock(&exec);
		assert(!exec.exec.locked && !vm.pt_lock.held);
		vm.mapping_seq++;
		vm.mapping_fence = &later;
		dma_fence_put(&update); /* GPUVM replaces its own completion. */
		assert(job->vm_state.mapping_seq == 17 && job->vm_state.update == &update);
		finish_job(&job->base);
		assert(!allocations && !update.refs && later.refs == 1);
		assert(a.tbo.base.refs == 1 && b.tbo.base.refs == 1);
	}
	puts("PASS: actual VM snapshot owns old update across replacement and dependency failure");
	{
		struct loonggpu_job *job = new_job();
		struct dma_fence kernel = {.refs = 3, .signaled = true, .error = -EIO};

		job->kernel_deps = test_alloc(2, sizeof(*job->kernel_deps));
		job->kernel_dep_count = 2;
		job->kernel_deps[0] = job->kernel_deps[1] = &kernel;
		finish_job(&job->base);
		assert(kernel.refs == 1 && !allocations && cleaned == 1);
	}
	puts("PASS: actual job teardown releases every retained kernel dependency and its snapshot storage exactly once");
	{
		struct loonggpu_job *job = new_job();
		struct dma_fence *external = test_alloc(1, sizeof(*external));

		/* This fixture models refs; the actual relay has its own fixture. */
		external->ops = &loonggpu_cpu_fence_ops;
		external->refs = 2;
		job->done = external;
		finish_job(&job->base);
		assert(external->refs == 1);
		dma_fence_put(external);
		assert(!allocations);
	}
	puts("PASS: job cleanup drops its output reference while external owner survives");
	{
		struct loonggpu_job *job = new_job();
		struct dma_fence dependency = {.refs=2};
		struct dma_fence *gate = test_alloc(1, sizeof(*gate));
		gate->refs=2; gate->ops=&loonggpu_cpu_fence_ops;
		job->prepare_done=gate; job->prepare_dependency=&dependency;
		job->prepare_raw=test_alloc(1, 16);
		job->prepare_work.fn=pending_prepare_finish;
		queue_work(job->queue->adev->cpu_sync_wq, &job->prepare_work);
		finish_job(&job->base);
		assert(preparation_joined == 1 && gate->signaled && gate->error == -ECANCELED);
		assert(dependency.refs == 1 && gate->refs == 1);
		dma_fence_put(gate);
		assert(!allocations);
	}
	puts("PASS: killed job joins pending preparation before dropping VM/queue/module/raw/dependency owners; external gate survives cleanup");
	return 0;
}
