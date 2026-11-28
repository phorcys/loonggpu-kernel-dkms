// SPDX-License-Identifier: MIT
#include <assert.h>
#include <errno.h>
#include <stddef.h>
#include <stdio.h>

enum { PM_SUSPEND_ON, PM_SUSPEND_TO_IDLE, PM_SUSPEND_STANDBY, PM_SUSPEND_MEM };
enum { DRM_LOONGGPU_QUEUE_GFX, DRM_LOONGGPU_QUEUE_COMPUTE_NATIVE };
static unsigned int pm_suspend_target_state;
struct loonggpu_device { int mq_unfinished_jobs; };
struct device { struct loonggpu_device *adev; };
struct loonggpu_queue { int type; struct loonggpu_device *adev; };
struct dma_fence_cb { int unused; };
struct dma_fence {
	void (*signal)(struct dma_fence *, struct dma_fence_cb *);
	struct dma_fence_cb *cb;
};
struct drm_sched_fence { struct dma_fence finished; };
struct drm_sched_job { struct drm_sched_fence *s_fence; };
struct loonggpu_job {
	struct loonggpu_queue *queue;
	struct drm_sched_job base;
	struct dma_fence_cb native_finished_cb;
};
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
#define atomic_read(p) (*(p))
#define atomic_inc(p) (++*(p))
#define atomic_dec(p) (--*(p))
#define dev_info(...) ((void)0)
#define dev_get_drvdata(dev) ((dev)->adev)
#define WARN_ON_ONCE(x) (x)

static int dma_fence_add_callback(struct dma_fence *f, struct dma_fence_cb *cb,
				  void (*signal)(struct dma_fence *, struct dma_fence_cb *))
{
	assert(!f->cb);
	f->cb = cb;
	f->signal = signal;
	return 0;
}

#include "pm-prepare.inc"

int main(void)
{
	struct loonggpu_device gpu = {0};
	struct device dev = {&gpu};
	struct loonggpu_queue queue = {DRM_LOONGGPU_QUEUE_GFX, &gpu};
	struct drm_sched_fence fences[2] = {0};
	struct loonggpu_job jobs[2] = {
		{ .queue = &queue, .base.s_fence = &fences[0] },
		{ .queue = &queue, .base.s_fence = &fences[1] },
	};

	loonggpu_track_native_job(&jobs[0]);
	assert(!gpu.mq_unfinished_jobs && !fences[0].finished.cb);
	queue.type = DRM_LOONGGPU_QUEUE_COMPUTE_NATIVE;
	for (size_t i = 0; i < 2; i++)
		loonggpu_track_native_job(&jobs[i]);
	assert(gpu.mq_unfinished_jobs == 2);
	for (pm_suspend_target_state = PM_SUSPEND_ON;
	     pm_suspend_target_state <= PM_SUSPEND_MEM; pm_suspend_target_state++)
		assert(loonggpu_pm_prepare(&dev) ==
		       (pm_suspend_target_state == PM_SUSPEND_MEM ? -EBUSY : 0));

	pm_suspend_target_state = PM_SUSPEND_MEM;
	for (int i = 1; i >= 0; i--) {
		struct dma_fence *f = &fences[i].finished;

		f->signal(f, f->cb);
		assert(gpu.mq_unfinished_jobs == i);
		assert(loonggpu_pm_prepare(&dev) == (i ? -EBUSY : 0));
	}
	puts("PASS: native jobs defer deep suspend until every finished fence signals");
	return 0;
}
