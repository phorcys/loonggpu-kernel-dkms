// SPDX-License-Identifier: MIT
#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint32_t u32;
typedef uint64_t u64;
#define GFP_KERNEL 0
#define LOONGGPU_VM_CREATE_KNOWN_FLAGS 1
#define LOONGGPU_LOW_VA_RANGE (1ull << 32)
#define LOONGGPU_VA_RANGE (1ull << 40)
#include "vm-constants.inc"
#include "uapi.inc"
#define min_t(t, a, b) ((t)(a) < (t)(b) ? (t)(a) : (t)(b))
#include "ids-constants.inc"
#define INIT_LIST_HEAD(p) (*(p) = 1)
#define spin_lock_init(p) (*(p) = 1)
#define init_rwsem(p) (*(p) = 1)
#define atomic_set(p, v) (*(p) = (v))
#define atomic_read(p) (*(p))
#define LOONGGPU_FAMILY_LG200 1
#define LOONGGPU_PAGE_SIZE 16384
#define LOONGGPU_MQ_SIZE (3 * LOONGGPU_PAGE_SIZE)
#define ttm_resource_manager_usage(manager) 0
#define DRM_GPUVM_IMMEDIATE_MODE 1
#define DRM_GPUVM_RESV_PROTECTED 2
#define atomic64_set atomic_set
#define dev_dbg(...) ((void)0)
#define dev_err(...) ((void)0)
#define kfree free
struct mutex { pthread_mutex_t native; };
static void mutex_init(struct mutex *m) { assert(!pthread_mutex_init(&m->native, NULL)); }
static void mutex_lock(struct mutex *m) { assert(!pthread_mutex_lock(&m->native)); }
static void mutex_unlock(struct mutex *m) { assert(!pthread_mutex_unlock(&m->native)); }
static void mutex_destroy(struct mutex *m) { assert(!pthread_mutex_destroy(&m->native)); }
static bool test_and_set_bit(unsigned int bit, unsigned long *word)
{
	return __atomic_fetch_or(word, 1ul << bit, __ATOMIC_SEQ_CST) & (1ul << bit);
}
static void clear_bit(unsigned int bit, unsigned long *word)
{
	__atomic_fetch_and(word, ~(1ul << bit), __ATOMIC_SEQ_CST);
}
static void set_bit(unsigned int bit, unsigned long *word) { test_and_set_bit(bit, word); }
static bool test_bit(unsigned int bit, unsigned long *word)
{
	return __atomic_load_n(word, __ATOMIC_SEQ_CST) & (1ul << bit);
}
static unsigned int find_first_zero_bit(unsigned long *word, unsigned int size)
{
	for (unsigned int i = 0; i < size; i++)
		if (!test_bit(i, word))
			return i;
	return size;
}
struct loonggpu_vm;
struct drm_device { void *dev; };
struct drm_file { void *driver_priv; };
struct dma_resv { int id; };
struct drm_gem_object { unsigned int refs; struct dma_resv *resv; };
struct drm_gpuvm { unsigned int refs; struct drm_gem_object *r_obj; };
struct loonggpu_bo { bool pinned; };
struct loonggpu_vmid_mgr {
	struct mutex lock;
	unsigned long used[1];
	unsigned int cursor, leaked, host_limit;
	bool rotate;
};
struct loonggpu_device {
	struct drm_device drm;
	u64 family, vram_size, gtt_size, features;
	u32 num_cu, va_bits, gpu_page_size, max_queues;
	unsigned long vm_gart_used;
	struct loonggpu_vmid_mgr vmid_mgr;
	struct loonggpu_vm *published[LOONGGPU_NUM_VMID];
};
struct loonggpu_vm {
	struct drm_gpuvm gpuvm;
	void *wait_state;
	struct loonggpu_device *adev;
	struct drm_file *file;
	int pt_list, pt_reserved, pt_free_pending, pins, bind_inflight, tickets, failed_bind;
	int range_fences, range_fence_count;
	u64 ticket_seq;
	int tickets_lock, ticket_count, lock, vmid_programmed, gart_slice, vmid, id;
	struct mutex pt_lock, pins_lock;
	bool needs_flush, gart_identity, bind_initialized;
	u64 pt_gen;
	u64 gart_base;
	struct loonggpu_bo *root_bo;
};
struct idr { struct loonggpu_vm *vm; };
struct loonggpu_fpriv { struct mutex vm_lock; struct idr vm_ids; };
static int failure, roots, reservations, publications;
static bool reclaim_ready;
static inline void loonggpu_device_reap_retained(struct loonggpu_device *adev)
{
	/* Actual VM/device reclamation has separate lifecycle fixtures. This
	 * service boundary verifies allocation consumes newly reclaimed IDs. */
	if (reclaim_ready) {
		clear_bit(3, adev->vmid_mgr.used);
		adev->vm_gart_used = 0;
		reclaim_ready = false;
	}
}
static bool loonggpu_per_vmid;
static int loonggpu_device_timestamp(struct loonggpu_device *adev, __u64 *value)
{
	return -EINVAL;
}
static const int loonggpu_vm_ops;
static int loonggpu_vmid_alloc(struct loonggpu_vmid_mgr *mgr);
static void loonggpu_vmid_free(struct loonggpu_vmid_mgr *mgr, int vmid);
static struct loonggpu_device *to_loonggpu(struct drm_device *d)
{
	return (struct loonggpu_device *)d;
}
static void *kzalloc(size_t size, int flags) { return failure == 1 ? NULL : calloc(1, size); }
static int loonggpu_vm_bind_init(struct loonggpu_vm *vm)
{
	assert(vm->lock && !vm->bind_initialized);
	vm->bind_initialized = true;
	return 0;
}
static void loonggpu_vm_bind_fini(struct loonggpu_vm *vm)
{
	assert(vm->bind_initialized);
	vm->bind_initialized = false;
}

static int loonggpu_vm_root_create(struct loonggpu_vm *vm)
{
	/* Bind lifecycle is initialized before publication or a failing root allocation. */
	assert(vm->bind_initialized);
	/* Simulate a fault lookup while initialization can still fail. */
	assert(!vm->adev->published[vm->vmid]);
	if (failure == 2)
		return -ENOMEM;
	vm->root_bo = calloc(1, sizeof(*vm->root_bo));
	assert(vm->root_bo);
	vm->root_bo->pinned = true;
	roots++;
	return 0;
}
static void loonggpu_bo_unpin(struct loonggpu_bo *bo)
{
	assert(bo->pinned);
	bo->pinned = false;
}
static void loonggpu_bo_free(struct loonggpu_bo *bo) { assert(!bo->pinned); roots--; free(bo); }
static void loonggpu_vm_pt_bo_free(struct loonggpu_bo *bo)
{
	loonggpu_bo_unpin(bo);
	loonggpu_bo_free(bo);
}
static struct drm_gem_object *drm_gpuvm_resv_object_alloc(struct drm_device *dev)
{
	if (failure == 3)
		return NULL;
	struct drm_gem_object *obj = calloc(1, sizeof(*obj));

	assert(obj);
	obj->refs = 1;
	reservations++;
	return obj;
}
static void drm_gem_object_put(struct drm_gem_object *obj)
{
	assert(obj->refs);
	if (!--obj->refs) {
		reservations--;
		free(obj);
	}
}
static void drm_gpuvm_init(struct drm_gpuvm *g, const char *name, int flags,
			  struct drm_device *dev, struct drm_gem_object *obj,
			  u64 start, u64 range, u64 reserved, u64 reserved_size,
			  const int *ops)
{
	assert(!g->refs);
	g->refs = 1;
	g->r_obj = obj;
	obj->refs++;
}
static void drm_gpuvm_put(struct drm_gpuvm *g)
{
	struct loonggpu_vm *vm = (struct loonggpu_vm *)g;

	assert(g->refs == 1 && !vm->adev->published[vm->vmid]);
	drm_gem_object_put(g->r_obj);
	loonggpu_bo_unpin(vm->root_bo);
	loonggpu_bo_free(vm->root_bo);
	if (vm->gart_slice >= 0)
		clear_bit(vm->gart_slice, &vm->adev->vm_gart_used);
	mutex_destroy(&vm->pt_lock);
	mutex_destroy(&vm->pins_lock);
	free(vm);
}
static int idr_alloc(struct idr *ids, struct loonggpu_vm *vm, int min, int max, int flags)
{
	assert(!ids->vm && vm->gpuvm.refs == 1);
	if (failure == 4)
		return -ENOMEM;
	ids->vm = vm;
	return 1;
}
static void idr_remove(struct idr *ids, int id)
{
	assert(id == 1 && ids->vm);
	ids->vm = NULL;
}
static int loonggpu_vm_register_vmid(struct loonggpu_device *adev, struct loonggpu_vm *vm)
{
	assert(vm->gpuvm.refs == 1 && vm->gpuvm.r_obj && vm->root_bo && vm->id == 1);
	assert(!adev->published[vm->vmid]);
	if (failure == 5)
		return -ENOMEM;
	if (vm->vmid)
		adev->published[vm->vmid] = vm;
	publications++;
	return 0;
}

struct kref { atomic_int refs; };
#define DRM_SCHED_FENCE_DONT_PIPELINE 7
struct dma_fence { unsigned int seq, refs, published; unsigned long flags; bool standalone; };
struct drm_sched_fence { struct dma_fence finished; };
struct drm_sched_job { struct drm_sched_fence *s_fence; unsigned int deps; };
struct loonggpu_queue {
	struct loonggpu_vm *vm;
	struct mutex submit_lock;
	struct kref kref;
	unsigned int armed, pushed;
};
struct loonggpu_vm_exec_state {
	u64 mapping_seq;
	struct dma_fence *update;
	u32 range_fence_count;
	struct dma_fence **range_fences;
};
struct loonggpu_vm_exec_scope { u32 count; };
struct loonggpu_job {
	struct drm_sched_job base;
	struct dma_fence *done;
	struct loonggpu_queue *queue;
	struct loonggpu_vm_exec_state vm_state;
	bool implicit_sync, scoped;
	struct loonggpu_vm_exec_scope scope;
};
struct drm_syncobj { unsigned int last; };
/* Model the reservation API boundary; actual ww locking stays in DRM core. */
#define DRM_EXEC_INTERRUPTIBLE_WAIT 1
#define DRM_EXEC_IGNORE_DUPLICATES 2
#define DMA_RESV_USAGE_KERNEL 0
#define DMA_RESV_USAGE_BOOKKEEP 3
struct drm_exec { struct drm_gem_object *objects[3]; bool locked; };
struct drm_gpuvm_exec {
	struct drm_gpuvm *vm;
	unsigned int flags, num_fences;
	struct drm_exec exec;
};
static struct dma_resv resvs[3] = {{0}, {1}, {2}};
static struct drm_gem_object objects[3] = {
	{.resv = &resvs[0]}, {.resv = &resvs[1]}, {.resv = &resvs[2]},
};
static int lock_error, dep_error = -1;
static _Thread_local struct drm_gpuvm_exec *active_exec;
static struct drm_gem_object *drm_exec_obj(struct drm_exec *e, unsigned long index)
{
	assert(e->locked);
	return index < 3 ? e->objects[index] : NULL;
}
static int drm_gpuvm_validate(struct drm_gpuvm *g, struct drm_exec *e)
{
	(void)g; (void)e; return 0;
}

static int loonggpu_vm_sync_mappings(struct loonggpu_vm *vm,
				    const struct loonggpu_vm_exec_scope *scope)
{
	assert(!scope);
	return 0;
}

static int drm_gpuvm_exec_lock(struct drm_gpuvm_exec *e)
{
	assert(e->vm && !active_exec && e->num_fences == 1);
	assert(e->flags == (DRM_EXEC_INTERRUPTIBLE_WAIT | DRM_EXEC_IGNORE_DUPLICATES));
	if (lock_error)
		return lock_error;
	e->exec.locked = true;
	for (int i = 0; i < 3; i++)
		e->exec.objects[i] = &objects[i];
	active_exec = e;
	return 0;
}
static void drm_gpuvm_exec_unlock(struct drm_gpuvm_exec *e)
{
	assert(active_exec == e && e->exec.locked);
	e->exec.locked = false;
	active_exec = NULL;
}
/* Exact dependency capture has a dedicated actual-source fixture. */
static int loonggpu_job_capture_kernel_deps(struct loonggpu_job *job,
					  struct drm_gpuvm_exec *exec)
{
	assert(active_exec == exec && exec->exec.locked && !job->base.s_fence);
	for (int i = 0; i < 3; i++) {
		struct dma_resv *resv = drm_exec_obj(&exec->exec, i)->resv;

		if (dep_error == resv->id)
			return -ENOMEM;
		job->base.deps |= 1u << resv->id;
	}
	return 0;
}
static void drm_gpuvm_exec_resv_add_fence(struct drm_gpuvm_exec *e,
					struct dma_fence *f, int private, int external)
{
	assert(active_exec == e && e->exec.locked && f->seq);
	assert(f->standalone);
	assert(private == DMA_RESV_USAGE_BOOKKEEP && external == DMA_RESV_USAGE_BOOKKEEP);
	assert(!f->published);
	for (int i = 0; i < 3; i++)
		f->published |= 1u << e->exec.objects[i]->resv->id;
}
static atomic_int released;
static atomic_int module_refs;
#define THIS_MODULE (&module_refs)
static void __module_get(atomic_int *refs) { atomic_fetch_add(refs, 1); }
static void kref_get(struct kref *r) { assert(atomic_fetch_add(&r->refs, 1) > 0); }
static void loonggpu_queue_release(struct kref *r)
{
	struct loonggpu_queue *q = (void *)((char *)r - offsetof(struct loonggpu_queue, kref));

	/* Caller must retain the queue until reservation and VM unlock. */
	assert(!active_exec);
	assert(!pthread_mutex_trylock(&q->submit_lock.native));
	mutex_unlock(&q->submit_lock);
	mutex_destroy(&q->submit_lock);
	atomic_fetch_add(&released, 1);
	free(q);
}
static void kref_put(struct kref *r, void (*release)(struct kref *))
{
	assert(atomic_load(&r->refs) > 0);
	if (atomic_fetch_sub(&r->refs, 1) == 1)
		release(r);
}
static struct dma_fence *dma_fence_get(struct dma_fence *f)
{
	if (f)
		f->refs++;
	return f;
}
static void dma_fence_put(struct dma_fence *f) { assert(f->refs > 1); f->refs--; }
/* Completion propagation has its own actual-code fixture. */
static void *loonggpu_exec_signal_wq;
static void loonggpu_exec_fence_arm(struct dma_fence *f, struct dma_fence *parent,
				   void *state, void *wq)
{
	(void)state;
	assert(f && f != parent);
	assert(parent->flags & (1UL << DRM_SCHED_FENCE_DONT_PIPELINE));
	f->seq = parent->seq;
	f->standalone = true;
}
static void drm_sched_job_arm(struct drm_sched_job *base)
{
	struct loonggpu_job *job = (struct loonggpu_job *)base;

	base->s_fence = calloc(1, sizeof(*base->s_fence));
	assert(base->s_fence);
	base->s_fence->finished.refs = 1;
	base->s_fence->finished.seq = ++job->queue->armed;
	sched_yield();
}
static void drm_syncobj_replace_fence(struct drm_syncobj *s, struct dma_fence *f)
{
	assert(f->seq > s->last && f->published == 7);
	s->last = f->seq;
}
static void drm_sched_entity_push_job(struct drm_sched_job *base)
{
	struct loonggpu_job *job = (struct loonggpu_job *)base;
	struct loonggpu_queue *q = job->queue;

	assert(base->s_fence->finished.seq == ++q->pushed);
	assert(base->deps == 7 && job->done->published == 7);
	assert(!base->s_fence->finished.published && job->done->refs == 1);
	assert(base->s_fence->finished.refs == 1);
	free(job->done);
	free(base->s_fence);
	free(job);
	assert(atomic_fetch_sub(&module_refs, 1) > 0);
	kref_put(&q->kref, loonggpu_queue_release);
}
/* Snapshot ownership/locking is exercised by job-resources-v2. */
static void loonggpu_vm_exec_capture(struct loonggpu_vm *vm,
				     struct loonggpu_vm_exec_state *state,
				     const struct loonggpu_vm_exec_scope *scope)
{
	assert(!scope);
	assert(active_exec && active_exec->exec.locked);
	state->update = NULL;
}
static int drm_sched_job_add_dependency(struct drm_sched_job *job, struct dma_fence *f)
{
	assert(!f);
	return 0;
}
/* Resource capture has its own production-function harness. */
static int loonggpu_job_capture_bos(struct loonggpu_job *job, struct drm_gpuvm_exec *exec)
{
	assert(active_exec == exec && exec->exec.locked);
	return 0;
}
#include "sync-native-legacy-shim.h"
static void loonggpu_track_native_job(struct loonggpu_job *job) { (void)job; }
#define dma_resv_add_fence(...) assert(!"unexpected implicit sync")
#include "production.inc"

/* EXEC now acquires the GPUVM reservations before preparing the job. */
static int prepare_submit(struct loonggpu_job *job, struct drm_gpuvm_exec *exec)
{
	int ret;

	exec->vm = &job->queue->vm->gpuvm;
	exec->num_fences = 1;
	exec->flags = DRM_EXEC_INTERRUPTIBLE_WAIT | DRM_EXEC_IGNORE_DUPLICATES;
	ret = drm_gpuvm_exec_lock(exec);
	if (ret)
		return ret;
	ret = drm_gpuvm_validate(exec->vm, &exec->exec);
	if (!ret)
		ret = loonggpu_job_prepare_resvs(job, exec);
	if (ret)
		drm_gpuvm_exec_unlock(exec);
	return ret;
}

static pthread_barrier_t barrier;
struct slice_arg { struct loonggpu_device *adev; int result; };
static void *alloc_slice(void *data)
{
	struct slice_arg *arg = data;

	pthread_barrier_wait(&barrier);
	arg->result = loonggpu_vm_gart_slice_alloc(arg->adev);
	return NULL;
}
static void *submit_jobs(void *data)
{
	struct loonggpu_queue *q = data;
	struct drm_syncobj sync = {0};
	struct drm_syncobj *out = &sync;

	pthread_barrier_wait(&barrier);
	for (unsigned int i = 0; i < 32; i++) {
		struct loonggpu_job *job = calloc(1, sizeof(*job));

		assert(job);
		job->queue = q;
		job->done = calloc(1, sizeof(*job->done));
		assert(job->done);
		job->done->refs = 1;
		kref_get(&q->kref);
		struct drm_gpuvm_exec vm_exec = {0};

		assert(!prepare_submit(job, &vm_exec));
		loonggpu_job_submit(job, &vm_exec, &out, 1, NULL);
		drm_gpuvm_exec_unlock(&vm_exec);
		kref_put(&q->kref, loonggpu_queue_release);
	}
	return NULL;
}
static void capacity_query(void)
{
	struct loonggpu_device adev = {0};
	struct loonggpu_fpriv files[LOONGGPU_NUM_VMID] = {0};
	mutex_init(&adev.vmid_mgr.lock);
	for (unsigned i = 0; i < LOONGGPU_NUM_VMID; i++)
		mutex_init(&files[i].vm_lock);

	/* Identity GART, full per-VM pool, and LG200 native compute. */
	for (unsigned mode = 0; mode < 3; mode++) {
		loonggpu_per_vmid = mode != 0;
		adev.vmid_mgr.host_limit = mode == 2 ? 4 : LOONGGPU_NUM_VMID;
		for (unsigned rotate = 0; rotate < 2; rotate++) {
			adev.vmid_mgr.rotate = rotate;
			adev.vmid_mgr.used[0] = 1;
			struct drm_loonggpu_device_query q = {
				.param = DRM_LOONGGPU_PARAM_MAX_VMS, .value = UINT64_MAX,
			};
			assert(!loonggpu_device_query(&adev.drm, &q, NULL));
			unsigned capacity = q.value;
			const unsigned int expected[] = { 6, INT_MAX, INT_MAX };
			assert(capacity == expected[mode]);
			for (unsigned i = 0; i < LOONGGPU_NUM_VMID; i++) {
				struct drm_file file = {.driver_priv = &files[i]};
				struct drm_loonggpu_vm_create create = {0};
				int ret = loonggpu_vm_create_ioctl(&adev.drm, &create, &file);
				assert(ret == (i < capacity ? 0 : -ENOSPC));
				q.value = UINT64_MAX;
				assert(!loonggpu_device_query(&adev.drm, &q, NULL));
				assert(q.value == capacity); /* Bound, not free slots. */
			}
			for (unsigned i = 0; i < min_t(unsigned, capacity, LOONGGPU_NUM_VMID); i++) {
				struct loonggpu_vm *vm = files[i].vm_ids.vm;
				adev.published[vm->vmid] = NULL;
				loonggpu_vmid_free(&adev.vmid_mgr, vm->vmid);
				files[i].vm_ids.vm = NULL;
				drm_gpuvm_put(&vm->gpuvm);
			}
			assert(!roots && !reservations && !adev.vm_gart_used);
			assert(adev.vmid_mgr.used[0] == 1);
		}
	}
	struct drm_loonggpu_device_query unknown = {.param = UINT64_MAX, .value = 91};
	assert(loonggpu_device_query(&adev.drm, &unknown, NULL) == -EINVAL);
	assert(unknown.value == 91);
	for (unsigned i = 0; i < LOONGGPU_NUM_VMID; i++)
		mutex_destroy(&files[i].vm_lock);
	mutex_destroy(&adev.vmid_mgr.lock);
	publications = 0;
	puts("PASS: actual query and VM_CREATE agree in both modes/allocator orders; exhaustion keeps the configured bound");
}

int main(void)
{
	capacity_query();
	struct loonggpu_device adev = { .vmid_mgr.host_limit = LOONGGPU_NUM_VMID };
	struct loonggpu_fpriv fpriv = {0};
	struct drm_file file = {.driver_priv = &fpriv};
	pthread_t threads[8];
	struct slice_arg slices[8];

	mutex_init(&adev.vmid_mgr.lock);
	mutex_init(&fpriv.vm_lock);
	for (int mode = 0; mode < 2; mode++) {
		loonggpu_per_vmid = mode;
		for (failure = 0; failure <= 5; failure++) {
			struct drm_loonggpu_vm_create args = {0};

			adev.vmid_mgr.used[0] = 1;
			int ret = loonggpu_vm_create_ioctl(&adev.drm, &args, &file);

			if (failure) {
				assert(ret == -ENOMEM && !fpriv.vm_ids.vm);
			} else {
				struct loonggpu_vm *vm = fpriv.vm_ids.vm;

				assert(!ret && args.vm_id == 1 && vm);
				assert(args.va_size == (mode ? LOONGGPU_VA_RANGE :
						       LOONGGPU_VM_GART_SLICE));
				assert(args.va_gpu_base == (mode ? 0 : LOONGGPU_VM_GART_BASE));
				adev.published[vm->vmid] = NULL;
				loonggpu_vmid_free(&adev.vmid_mgr, vm->vmid);
				fpriv.vm_ids.vm = NULL;
				drm_gpuvm_put(&vm->gpuvm);
			}
			assert(!roots && !reservations && !adev.vm_gart_used);
			assert(adev.vmid_mgr.used[0] == 1);
		}
	}
	assert(publications == 2);
	failure = 0;
	loonggpu_per_vmid = false;
	for (int rotate = 0; rotate < 2; rotate++) {
		struct drm_loonggpu_vm_create args = {0};

		adev.vmid_mgr.rotate = rotate;
		adev.vmid_mgr.used[0] = 0xff;
		assert(loonggpu_vm_create_ioctl(&adev.drm, &args, &file) == -ENOSPC);
		assert(!adev.vm_gart_used && !fpriv.vm_ids.vm);
	}
	puts("PASS: fully initialized publication, failure cleanup and VMID exhaustion");
	for (int mode = 0; mode < 2; mode++) {
		struct drm_loonggpu_vm_create args = {0};
		loonggpu_per_vmid = mode;
		adev.vmid_mgr.used[0] = 0xff;
		adev.vm_gart_used = (1ul << LOONGGPU_VM_GART_SLICES) - 1;
		reclaim_ready = true;
		assert(!loonggpu_vm_create_ioctl(&adev.drm, &args, &file));
		struct loonggpu_vm *vm = fpriv.vm_ids.vm;
		assert(vm && vm->vmid == (mode ? 0 : 3) && !reclaim_ready);
		adev.published[vm->vmid] = NULL;
		loonggpu_vmid_free(&adev.vmid_mgr, vm->vmid);
		fpriv.vm_ids.vm = NULL;
		drm_gpuvm_put(&vm->gpuvm);
		assert(!roots && !reservations && !adev.vm_gart_used);
	}
	puts("PASS: VM_CREATE reclaims eligible retained capacity before allocating VMID or fallback slice");
	assert(!pthread_barrier_init(&barrier, NULL, 8));
	for (int i = 0; i < 8; i++) {
		slices[i].adev = &adev;
		assert(!pthread_create(&threads[i], NULL, alloc_slice, &slices[i]));
	}
	unsigned long unique = 0;
	unsigned int exhausted = 0;

	for (int i = 0; i < 8; i++) {
		assert(!pthread_join(threads[i], NULL));
		if (slices[i].result < 0) {
			assert(slices[i].result == -ENOSPC);
			exhausted++;
		} else {
			assert(!(unique & (1ul << slices[i].result)));
			unique |= 1ul << slices[i].result;
		}
	}
	assert(unique == 0x3f && exhausted == 2 && adev.vm_gart_used == unique);
	assert(!pthread_barrier_destroy(&barrier));
	puts("PASS: eight concurrent allocators cannot share six GART windows");
	struct loonggpu_queue *q = calloc(1, sizeof(*q));

	assert(q);
	struct loonggpu_vm vm = {0};

	q->vm = &vm;
	mutex_init(&q->submit_lock);
	atomic_init(&q->kref.refs, 1);
	assert(!pthread_barrier_init(&barrier, NULL, 8));
	for (int i = 0; i < 8; i++)
		assert(!pthread_create(&threads[i], NULL, submit_jobs, q));
	for (int i = 0; i < 8; i++)
		assert(!pthread_join(threads[i], NULL));
	assert(q->armed == 256 && q->pushed == 256);
	assert(!atomic_load(&module_refs));
	assert(atomic_load(&q->kref.refs) == 1);
	assert(!pthread_barrier_destroy(&barrier));
	/* Failed admission must publish no fence and release any acquired locks. */
	for (int stage = -1; stage < 3; stage++) {
		struct loonggpu_job refused = {.queue = q};
		struct drm_gpuvm_exec vm_exec = {0};

		lock_error = stage == -1 ? -EINTR : 0;
		dep_error = stage;
		assert(prepare_submit(&refused, &vm_exec) ==
		       (stage == -1 ? -EINTR : -ENOMEM));
		assert(!active_exec && !refused.base.s_fence);
		assert(q->armed == 256 && q->pushed == 256);
		assert(atomic_load(&q->kref.refs) == 1);
	}
	lock_error = 0;
	dep_error = -1;
	puts("PASS: reservation lock/dependency failures publish no job");
	/* Push immediately frees the job; caller keeps queue alive until unlock. */
	struct loonggpu_job *last = calloc(1, sizeof(*last));

	assert(last);
	last->queue = q;
	last->done = calloc(1, sizeof(*last->done));
	assert(last->done);
	last->done->refs = 1;
	struct drm_gpuvm_exec vm_exec = {0};

	assert(!prepare_submit(last, &vm_exec));
	loonggpu_job_submit(last, &vm_exec, NULL, 0, NULL);
	assert(!atomic_load(&released) && atomic_load(&q->kref.refs) == 1);
	drm_gpuvm_exec_unlock(&vm_exec);
	kref_put(&q->kref, loonggpu_queue_release);
	assert(atomic_load(&released) == 1);
	mutex_destroy(&adev.vmid_mgr.lock);
	mutex_destroy(&fpriv.vm_lock);
	puts("PASS: KERNEL deps, BOOKKEEP before push, arm/push ordering and queue lifetime");
	return 0;
}
