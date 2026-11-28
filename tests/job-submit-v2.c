// SPDX-License-Identifier: MIT
/* Exercise the production publisher: finished must be protected before exposure. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

typedef uint32_t u32;
#define DRM_SCHED_FENCE_DONT_PIPELINE 7
#define DMA_RESV_USAGE_BOOKKEEP 3
struct dma_fence { unsigned long flags; int refs; };
struct drm_sched_fence { struct dma_fence scheduled, finished; };
struct drm_sched_job { struct drm_sched_fence *s_fence; };
struct loonggpu_vm { void *wait_state; };
struct loonggpu_queue { int kref, submit_lock; struct loonggpu_vm *vm; };
struct loonggpu_job {
	struct loonggpu_queue *queue;
	struct drm_sched_job base;
	struct dma_fence *done;
};
struct drm_gpuvm_exec { struct dma_fence *tracked; };
struct drm_syncobj { struct dma_fence *fence; };
static struct drm_sched_fence sf;
static struct dma_fence output;
static int published, pushed;
static int module_refs;
#define THIS_MODULE (&module_refs)
static void __module_get(int *refs) { ++*refs; }
static void kref_get(int *ref) { ++*ref; }
static void mutex_lock(int *lock) { assert(!*lock); *lock = 1; }
static void mutex_unlock(int *lock)
{
	assert(*lock);
	*lock = 0;
}
static void set_bit(unsigned int bit, unsigned long *flags) { *flags |= 1UL << bit; }
static void drm_sched_job_arm(struct drm_sched_job *job)
{
	assert(!job->s_fence);
	sf = (struct drm_sched_fence){ .finished.refs = 1 };
	job->s_fence = &sf;
}
static struct dma_fence *dma_fence_get(struct dma_fence *f) { f->refs++; return f; }
static void dma_fence_put(struct dma_fence *f) { assert(f->refs > 1); f->refs--; }
/* Same-scheduler optimization must not substitute the scheduled fence. */
static struct dma_fence *scheduler_dependency(struct dma_fence *f)
{
	if (f == &output)
		return f;
	return f->flags & (1UL << DRM_SCHED_FENCE_DONT_PIPELINE) ? f : &sf.scheduled;
}
/* The relay itself is exercised by exec-fence-v2. */
static void loonggpu_exec_fence_arm(struct dma_fence *f, struct dma_fence *parent, void *state)
{
	(void)state;
	assert(f == &output && parent == &sf.finished);
	assert(scheduler_dependency(parent) == parent);
}
static void drm_gpuvm_exec_resv_add_fence(struct drm_gpuvm_exec *vm,
					struct dma_fence *f, int read, int write)
{
	assert(read == DMA_RESV_USAGE_BOOKKEEP && write == DMA_RESV_USAGE_BOOKKEEP);
	assert(scheduler_dependency(f) == &output);
	vm->tracked = f;
}
static void drm_syncobj_replace_fence(struct drm_syncobj *sync, struct dma_fence *f)
{
	assert(scheduler_dependency(f) == &output);
	sync->fence = f;
	published++;
}
static void drm_sched_entity_push_job(struct drm_sched_job *job)
{
	assert(job->s_fence == &sf && scheduler_dependency(&sf.finished) == &sf.finished);
	pushed++;
}
static void loonggpu_track_native_job(struct loonggpu_job *job) { (void)job; }
#include "sync-native-legacy-shim.h"
#include "production.inc"
int main(void)
{
	for (u32 count = 0; count <= 2; count++) {
		struct loonggpu_vm gpuvm = {0};
		struct loonggpu_queue q = { .kref = 1, .vm = &gpuvm };
		struct loonggpu_job job = { .queue = &q, .done = &output };
		struct drm_gpuvm_exec vm = {0};
		struct drm_syncobj outputs[2] = {0};
		struct drm_syncobj *ptrs[] = { &outputs[0], &outputs[1] };

		published = pushed = 0;
		module_refs = 0;
		output = (struct dma_fence){ .refs = 1 };
		loonggpu_job_submit(&job, &vm, ptrs, count, NULL);
		assert(q.kref == 2 && !q.submit_lock && sf.finished.refs == 1);
		assert(vm.tracked == &output && published == (int)count && pushed == 1);
		assert(output.refs == 1);
		assert(module_refs == 1);
		for (u32 i = 0; i < count; i++)
			assert(outputs[i].fence == &output);
	}
	puts("PASS production publication preserves finished dependency with 0/1/2 outputs");
	return 0;
}
