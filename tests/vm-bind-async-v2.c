#define __user
#include "update-status.inc"
#define LOONGGPU_VM_FLUSH_TIMEOUT_MS 200
#define atomic_read(p) (*(p))
// SPDX-License-Identifier: MIT
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint32_t u32;
typedef uint64_t u64;
typedef int spinlock_t;
static int allocation_locks, nofail_calls;
static bool require_unlocked_exec_init, fail_exec_init;
static int active_exec_contexts;
#define GFP_KERNEL 0
#define GFP_KERNEL_ACCOUNT 2
#define __GFP_NOFAIL 1
#define PAGE_SIZE 4096
#define BUILD_BUG_ON(x) _Static_assert(!(x), "allocation exceeds one page")
#define U64_MAX UINT64_MAX
#define WRITE_ONCE(x, y) ((x) = (y))
#define U32_MAX UINT32_MAX
#define max_t(t, a, b) ((t)(a) > (t)(b) ? (t)(a) : (t)(b))
#define min_t(t, a, b) ((t)(a) < (t)(b) ? (t)(a) : (t)(b))
#define DRM_EXEC_IGNORE_DUPLICATES 2
#define DRM_EXEC_INTERRUPTIBLE_WAIT 1
#define DRM_EXEC_DUMMY ((void *)~(uintptr_t)0)
#define DMA_RESV_USAGE_BOOKKEEP 3
#define DMA_FENCE_FLAG_SEQNO64_BIT 0
#define set_bit(b, p) (*(p) |= 1ul << (b))
#define READ_ONCE(x) (x)
#define atomic_read(p) (*(p))
#define lockdep_assert_held(p) assert(*(p))
#define lockdep_assert_held_write(p) assert(*(p) == 2)
#define dma_resv_assert_held(p) assert((p)->locked)
#define mutex_lock(p) (assert(!*(p)), *(p) = 1)
#define mutex_unlock(p) (assert(*(p)), *(p) = 0)
#define WARN_ON_ONCE(x)         \
	({                      \
		bool bad = (x); \
		assert(!bad);   \
		bad;            \
	})
#define msecs_to_jiffies(x) (x)
#ifndef time_after
#define time_after(a, b) ((long)((b) - (a)) < 0)
#endif
/* Mirrors the production retry budget in loonggpu_vm_bind.c. */
#define LOONGGPU_VM_BIND_RETRY_BUDGET_MS 8000u
#define time_before(a, b) ((long)((a) - (b)) < 0)
static unsigned long jiffies;
#define spin_lock_init(x) (*(x) = 0)
#define init_waitqueue_head(x) (*(x) = 0)
#define wake_up_all(x) ((void)(x))
#define spin_lock_irqsave(p, f) ((f) = 0, assert(!*(p)), *(p) = 1, allocation_locks++)
#define spin_unlock_irqrestore(p, f) ((void)(f), assert(*(p)), *(p) = 0, allocation_locks--)
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define LOONGGPU_NUM_VMID 8
#define LOONGGPU_VM_BIND_FENCE_RESERVE 2
#define LOONGGPU_VM_BIND_MAX_SYNCS 16
#define LOONGGPU_VM_BIND_MAX_OPS 1024
#define LOONGGPU_VM_BIND_INITIAL_RESV (LOONGGPU_VM_BIND_MAX_OPS * 4 + 1)
#define LOONGGPU_VM_BIND_MAX_DEPS LOONGGPU_VM_BIND_INITIAL_RESV
#define dev_err(...) ((void)0)
#define cond_resched() ((void)0)
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
#define kfree_rcu(p, m) ((void)sizeof((p)->m), kfree(p))
#define kzalloc_obj(obj, flags) kzalloc(sizeof(obj), flags)
#define drm_exec_until_all_locked(e) \
	for (int once = ((void)(e), 0); !once; once++)
#define drm_exec_retry_on_contention(e) ((void)(e))
struct list_head {
	struct list_head *next, *prev;
};
static void INIT_LIST_HEAD(struct list_head *h)
{
	h->next = h->prev = h;
}
static bool list_empty(struct list_head *h)
{
	return h->next == h;
}
static void list_add_tail(struct list_head *n, struct list_head *h)
{
	n->prev = h->prev;
	n->next = h;
	h->prev->next = n;
	h->prev = n;
}
static void list_del_init(struct list_head *n)
{
	n->prev->next = n->next;
	n->next->prev = n->prev;
	INIT_LIST_HEAD(n);
}
#define list_for_each_entry(p, h, m)                                      \
	for (struct list_head *n = (h)->next;                             \
	     n != (h) && ((p) = container_of(n, __typeof__(*(p)), m), 1); \
	     n = n->next)
#define list_first_entry_or_null(h, t, m) \
	(list_empty(h) ? NULL : container_of((h)->next, t, m))
struct dma_fence;
struct dma_fence_cb {
	struct dma_fence_cb *next;
	void (*func)(struct dma_fence *fence, struct dma_fence_cb *cb);
};
struct dma_fence_ops {
	const char *(*get_driver_name)(struct dma_fence *fence);
	const char *(*get_timeline_name)(struct dma_fence *fence);
	void (*release)(struct dma_fence *fence);
	void (*wait)(void);
};
struct dma_fence {
	const struct dma_fence_ops *ops;
	int refs, error, rcu;
	bool signaled;
	u64 seqno, context;
	unsigned long flags;
	struct dma_fence_cb *callbacks;
};
#define WQ_UNBOUND 1
#define WQ_FREEZABLE 2
#define WQ_MEM_RECLAIM 4
struct workqueue_struct { unsigned int flags, pending; };
static struct workqueue_struct *live_wqs[16];
static unsigned int queues_live, queue_allocs, fail_queue_alloc;
static int mutex_init_error, sched_init_error;
#define DRM_SCHED_PRIORITY_COUNT 3
static const int loonggpu_sched_ops;
static const unsigned int loonggpu_job_timeout_ms = 1000;
struct drm_device { void *dev; };
enum { LOONGGPU_RING_GPIPE, LOONGGPU_RING_CPIPE, LOONGGPU_RING_BPIPE, LOONGGPU_RING_XDMA, LOONGGPU_RING_COUNT };
struct drm_gpu_scheduler { bool live; };
struct drm_sched_init_args {
	const void *ops;
	unsigned int num_rqs, credit_limit, hang_limit, timeout;
	const char *name;
	void *dev;
};
struct work_struct {
	void (*func)(struct work_struct *work);
};
struct delayed_work {
	struct work_struct work;
	bool queued;
	struct workqueue_struct *owner;
	unsigned int delay;
};
#define to_delayed_work(w) container_of(w, struct delayed_work, work)
#define INIT_DELAYED_WORK(w, f) ((w)->work.func = (f))
#define system_freezable_wq NULL
struct dma_resv {
	struct dma_fence *fences[LOONGGPU_VM_BIND_MAX_DEPS + 1];
	unsigned int count;
	bool locked;
};
struct dma_resv_iter {
	struct dma_resv *resv;
	unsigned int index;
};
static void (*resv_iter_hook)(void);
static void test_dma_resv_iter_begin(struct dma_resv_iter *iter,
					     struct dma_resv *resv, int usage)
{
	assert(resv->locked && usage == DMA_RESV_USAGE_BOOKKEEP);
	if (resv_iter_hook)
		resv_iter_hook();
	iter->resv = resv;
	iter->index = 0;
}
static struct dma_fence *test_dma_resv_iter_next(struct dma_resv_iter *iter)
{
	return iter->index < iter->resv->count ?
		iter->resv->fences[iter->index++] : NULL;
}
#define dma_resv_for_each_fence(iter, resv, usage, fence) \
	for (test_dma_resv_iter_begin((iter), (resv), (usage)), \
	     (fence) = test_dma_resv_iter_next(iter); \
	     (fence); (fence) = test_dma_resv_iter_next(iter))
struct drm_gem_object {
	struct dma_resv *resv;
};
struct drm_gpuvm {
	struct drm_gem_object *r_obj;
	unsigned int refs;
};
struct loonggpu_device {
	u32 vmid_gen;
	struct workqueue_struct *vm_bind_wq, *cpu_sync_wq, *exec_prepare_wq;
	struct drm_device drm;
	struct drm_gpu_scheduler sched[LOONGGPU_RING_COUNT], *sched_list[LOONGGPU_RING_COUNT];
	unsigned int sched_count;
	struct list_head entities;
	int entity_lock;
	spinlock_t vmid_lock;
	struct loonggpu_vm *vmid_vm[LOONGGPU_NUM_VMID];
};
struct loonggpu_vm_bind_reserve;
struct loonggpu_vm {
	struct drm_gpuvm gpuvm;
	struct loonggpu_vm_wait_state *wait_state;
	struct loonggpu_device *adev;
	int lock, pt_lock, bind_admission_lock;
	bool banned, rollback_failed;
	u64 mapping_seq, last_destructive_seq, installed_seq, bind_context;
	struct dma_fence *mapping_fence;
	struct dma_fence *last_use[LOONGGPU_RING_COUNT];
	struct list_head bind_pending;
	struct delayed_work bind_work;
	struct loonggpu_vm_bind_reserve *bind_reserve;
	spinlock_t bind_reserve_lock;
	int bind_reserve_wait;
	unsigned int bind_inflight, logical, installed;
};
struct drm_gpuva { struct { struct drm_gem_object *obj; } gem; };
static struct drm_gpuva modeled_vas[2];
static unsigned int modeled_va_count;
#define drm_gpuvm_for_each_va(va, gpuvm) \
	for ((va) = modeled_vas; (va) < modeled_vas + modeled_va_count; (va)++)
#define mutex_init(p) (*(p) = 0)
static int admission_error;
static int mutex_lock_killable(int *p) {
	if (admission_error) return admission_error;
	assert(!*p); *p = 1; return 0;
}
static int down_read_killable(int *p) { assert(!*p); *p = 1; allocation_locks++; return 0; }
struct loonggpu_vm_pt_plan {
	struct list_head tables;
};
struct loonggpu_vm_gpuva;
struct loonggpu_vm_pin;
struct loonggpu_vm_gpuva { int unused; };
struct loonggpu_vm_pin { int unused; };
struct loonggpu_vm_undo { int unused; };
struct loonggpu_vm_bind_ctx {
	struct loonggpu_vm *vm;
	struct loonggpu_vm_pt_plan *pt_plan;
	u64 pte_flags;
	u32 access_flags;
	struct list_head undo;
	struct loonggpu_vm_gpuva *new_va, *prev_va, *next_va;
	struct loonggpu_vm_undo *map_undo;
	struct loonggpu_vm_pin *prev_pin, *next_pin;
	bool slots_reserved, withdrawal_cleared, pte_started;
};
struct loonggpu_fence {
	int unused;
};
struct drm_loonggpu_vm_bind_op {
	unsigned int op;
	unsigned int value;
	u32 flags;
	u64 addr, range;
};
typedef unsigned int refcount_t;
static void refcount_set(refcount_t *r, unsigned int n) { assert(n); *r = n; }
static void refcount_inc(refcount_t *r) { assert(*r); (*r)++; }
static bool refcount_dec_and_test(refcount_t *r) { assert(*r); return !--*r; }
#include "owner-types.inc"
struct loonggpu_vm_bind_reserve {
	struct drm_loonggpu_vm_bind_op ops[LOONGGPU_VM_BIND_MAX_OPS];
	struct loonggpu_vm_bind_request *request;
	struct loonggpu_vm_bind_async *async;
	struct loonggpu_vm_bind_ctx *batch;
	struct drm_gem_object **objs;
	struct loonggpu_vm_bind_ctx *raw_slots;
	struct loonggpu_vm_bind_owners *owners;
	struct dma_fence **users;
	struct loonggpu_sync_wait_cb *user_waits;
	struct loonggpu_fence *fences[LOONGGPU_VM_BIND_FENCE_RESERVE];
	struct loonggpu_vm_bind_fence *completion;
	struct dma_fence_chain *chains[16];
	bool busy;
};
#define DRM_LOONGGPU_VM_BIND_OP_MAP 0
#define DRM_LOONGGPU_VM_BIND_OP_UNMAP 1
#define DRM_LOONGGPU_VM_BIND_OP_REPLACE 2
/* Request-level bit mirrored from include/uapi/drm/loonggpu_drm.h;
 * verify-vm-bind-async-flag-v2.py cross-checks every fixture that compiles
 * the real request capture.  This fixture never selects it. */
#define DRM_LOONGGPU_VM_BIND_ASYNC (1U << 3)
struct drm_syncobj {
	struct dma_fence *fence;
};
#include "sync-types.inc"

struct drm_exec {
	struct dma_resv *resv;
	struct drm_gem_object **objects;
	unsigned int max_objects, num_objects;
	void *contended, *prelocked;
	unsigned int flags;
	bool owned, initialized;
};
struct loonggpu_vm_bind_request;
static int loonggpu_vm_bind_lock(struct loonggpu_vm_bind_request *,
				 struct drm_exec *);
static int
loonggpu_vm_bind_transaction_prepare(struct loonggpu_vm_bind_request *,
				     struct drm_exec *);
static int loonggpu_vm_bind_transaction_apply(struct loonggpu_vm_bind_request *,
					      struct dma_fence **, struct dma_fence *);
static void
loonggpu_vm_bind_transaction_retire(struct loonggpu_vm_bind_request *, int);
static void loonggpu_vm_bind_request_free(struct loonggpu_vm_bind_request *);
static void loonggpu_vm_bind_async_free(struct loonggpu_vm_bind_request *);
static int access, allocations, alloc_at, fail_alloc, reset_error, lock_error, exec_init_allocs;
static size_t fail_alloc_size, fail_user_wait_bytes, fail_snapshot_bytes;
static unsigned int size_failures;
static bool worker_running, fail_maintenance_alloc;
static struct dma_fence *install_gate, *rollback_user;
static int install_capacity;
static bool install_needs_raw;
static struct dma_fence *withdraw_gate;
static int withdraw_capacity;
static bool withdraw_need_raw;
static unsigned int withdraw_steps, withdraw_clears, withdraw_quarantines;
static void (*sleep_hook)(void);
static int prepare_error, apply_error, discard_error,
	relock_error;
static unsigned int prepared, applied, retired, discarded, freed,
	hardware_writes, waits;
static unsigned int execution_order[32], execution_count;
static u64 freed_sequence;
static struct dma_fence *signal_during_add;
static struct dma_fence *wait_signal;
static void (*wait_hook)(struct dma_fence *);
static struct dma_fence sync_done = {.refs = 1, .signaled = true};
static struct loonggpu_device *stopping;
static bool stop_first;

static void drm_gpuvm_get(struct drm_gpuvm *v)
{
	assert(v->refs);
	v->refs++;
}
static void drm_gpuvm_put(struct drm_gpuvm *v)
{
	assert(v->refs > 1); /* Teardown must keep registry/file/request ownership. */
	v->refs--;
}

static size_t grow_hook_bytes;
static void (*grow_alloc_hook)(void);
static void *kzalloc(size_t size, int flags)
{
	if (grow_alloc_hook && size == grow_hook_bytes) {
		void (*hook)(void) = grow_alloc_hook;
		grow_alloc_hook = NULL;
		hook();
	}
	if (worker_running) assert(!access && !allocation_locks);
	if (flags & __GFP_NOFAIL) {
		assert(size <= PAGE_SIZE && !access && !allocation_locks);
		nofail_calls++;
	}
	if (size == fail_user_wait_bytes || size == fail_snapshot_bytes) {
		assert(!access && !allocation_locks);
		return NULL;
	}
	if (++alloc_at == fail_alloc && !(flags & __GFP_NOFAIL))
		return NULL;
	if (fail_alloc_size && size == fail_alloc_size && !(flags & __GFP_NOFAIL)) {
		assert(!access);
		size_failures++;
		return NULL;
	}
	void *p = calloc(1, size);

	assert(p);
	allocations++;
	return p;
}
static void kfree(void *p)
{
	if (p) {
		assert(allocations-- > 0);
		free(p);
	}
}
struct dma_fence_chain { int unused; };
static struct dma_fence_chain *dma_fence_chain_alloc(void)
{
	return kzalloc(sizeof(struct dma_fence_chain), GFP_KERNEL);
}
static void dma_fence_chain_free(struct dma_fence_chain *chain)
{
	kfree(chain);
}
static u64 dma_fence_context_alloc(unsigned int n)
{
	static u64 next;

	return next += n;
}
static void dma_fence_init(struct dma_fence *f, const struct dma_fence_ops *ops,
			   spinlock_t *lock, u64 context, u64 seqno)
{
	f->refs = 1;
	f->ops = ops;
	f->context = context;
	f->seqno = seqno;
}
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
		assert(!f->callbacks);
		if (f->ops && f->ops->release)
			f->ops->release(f);
		else
			/* No concurrent RCU readers in this worker ownership model. */
			kfree(f);
	}
}
static struct dma_fence *dma_fence_get_stub(void)
{
	return dma_fence_get(&sync_done);
}
static bool dma_fence_is_signaled(struct dma_fence *f)
{
	return f->signaled;
}
static int dma_fence_get_status(struct dma_fence *f)
{
	assert(f->refs > 0);
	return f->signaled ? (f->error ?: 1) : 0;
}
static void dma_fence_signal(struct dma_fence *f);
static long dma_fence_wait(struct dma_fence *f, bool interruptible)
{
	(void)interruptible;
	waits++;
	if (wait_hook)
		wait_hook(f);
	/* The fixture has no scheduler thread; make the selected wait explicit. */
	if (!f->signaled && f == wait_signal) {
		wait_signal = NULL;
		dma_fence_signal(f);
	}
	return f->signaled ? 0 : -EAGAIN;
}
static void dma_fence_set_error(struct dma_fence *f, int e)
{
	assert(!f->signaled && e < 0);
	f->error = e;
}
static void dma_fence_signal(struct dma_fence *f)
{
	if (f->signaled)
		return;
	if (f->ops && !f->error)
		assert(f->seqno == freed_sequence);
	f->signaled = true;
	if (f->ops && !f->ops->release && !f->ops->wait)
		f->ops = NULL;
	while (f->callbacks) {
		struct dma_fence_cb *cb = f->callbacks;

		f->callbacks = cb->next;
		cb->next = NULL;
		cb->func(f, cb);
	}
}
static int dma_fence_add_callback(struct dma_fence *f, struct dma_fence_cb *cb,
				  void (*func)(struct dma_fence *,
					       struct dma_fence_cb *))
{
	assert(!access); /* Dependency registration must be outside reset access. */
	if (f == signal_during_add) {
		signal_during_add = NULL;
		dma_fence_signal(f);
	}
	if (f->signaled)
		return -ENOENT;
	cb->func = func;
	cb->next = f->callbacks;
	f->callbacks = cb;
	return 0;
}
static bool dma_fence_remove_callback(struct dma_fence *f,
				      struct dma_fence_cb *cb)
{
	struct dma_fence_cb **p = &f->callbacks;

	while (*p && *p != cb)
		p = &(*p)->next;
	if (!*p)
		return false;
	*p = cb->next;
	cb->next = NULL;
	return true;
}
static struct workqueue_struct *alloc_workqueue(const char *name,
						 unsigned int flags, int max_active)
{
	assert(!worker_running && !access && !max_active);
	assert(flags == (WQ_UNBOUND | WQ_MEM_RECLAIM |
		(!strcmp(name, "loonggpu-vm-bind") ? WQ_FREEZABLE : 0)));
	if (++queue_allocs == fail_queue_alloc)
		return NULL;
	struct workqueue_struct *q = calloc(1, sizeof(*q));
	assert(q && queues_live < ARRAY_SIZE(live_wqs));
	q->flags = flags;
	live_wqs[queues_live++] = q;
	return q;
}
static void destroy_workqueue(struct workqueue_struct *q)
{
	unsigned int i;
	for (i = 0; i < queues_live && live_wqs[i] != q; i++) {}
	assert(i < queues_live && !q->pending && !worker_running && !access);
	live_wqs[i] = live_wqs[--queues_live];
	free(q);
}
static int drmm_mutex_init(struct drm_device *drm, int *lock)
{
	*lock = 0;
	return mutex_init_error;
}
static int drm_sched_init(struct drm_gpu_scheduler *sched,
			  const struct drm_sched_init_args *args)
{
	assert(queues_live == 3 && args->ops == &loonggpu_sched_ops);
	/* Headroom over one: a delayed-maintenance job must not block the ring. */
	assert(args->num_rqs == DRM_SCHED_PRIORITY_COUNT && args->credit_limit >= 2);
	if (sched_init_error)
		return sched_init_error;
	sched->live = true;
	return 0;
}
static void drm_sched_fini(struct drm_gpu_scheduler *sched)
{
	assert(sched->live);
	sched->live = false;
}
static void mod_delayed_work(struct workqueue_struct *wq, struct delayed_work *work,
			     unsigned int delay)
{
	struct loonggpu_vm *target = container_of(work, struct loonggpu_vm, bind_work);
	unsigned int i;
	for (i = 0; i < queues_live && live_wqs[i] != wq; i++) {}
	assert(i < queues_live && wq == target->adev->vm_bind_wq);
	assert(wq->flags & WQ_MEM_RECLAIM);
	if (!work->queued)
		wq->pending++;
	else
		assert(work->owner == wq);
	work->owner = wq;
	work->queued = true;
	work->delay = delay;
}
static void pump(struct delayed_work *w)
{
	for (int n = 0; w->queued && !w->delay; n++) {
		assert(n < 30);
		assert(w->owner && w->owner->pending);
		w->owner->pending--;
		w->queued = false;
		assert(!worker_running);
		worker_running = true;
		w->work.func(&w->work);
		worker_running = false;
	}
}
static void flush_delayed_work(struct delayed_work *w)
{
	if (stopping)
		assert(container_of(w, struct loonggpu_vm, bind_work)->bind_admission_lock);
	w->delay = 0;
	pump(w);
}
static void msleep(unsigned int ms)
{
	assert(!access && !allocation_locks);
	jiffies += ms;
	if (sleep_hook) sleep_hook();
}
static void cancel_delayed_work_sync(struct delayed_work *w)
{
	if (w->queued) {
		assert(w->owner && w->owner->pending);
		w->owner->pending--;
	}
	w->queued = false;
}
static int loonggpu_reset_read_lock(struct loonggpu_device *adev)
{
	assert(!access);
	if (stopping) {
		assert(!stopping->vmid_lock);
		for (unsigned int i = 0; i < LOONGGPU_NUM_VMID; i++) {
			struct loonggpu_vm *v = stopping->vmid_vm[i];

			if (v)
				assert(v->banned && v->gpuvm.refs >= (stop_first ? 2u : 1u));
		}
		stop_first = false;
	}
	if (reset_error)
		return reset_error;
	access = 1;
	return 0;
}
static void (*sync_yield_hook)(void);
static void usleep_range(unsigned int min, unsigned int max)
{
	assert(!access && !allocation_locks && !active_exec_contexts);
	jiffies++;
	if (sync_yield_hook)
		sync_yield_hook();
}
static void loonggpu_reset_read_unlock(struct loonggpu_device *adev)
{
	assert(access);
	access = 0;
}
static void down_read(int *lock)
{
	assert(!*lock);
	*lock = 1;
	allocation_locks++;
}
static void up_read(int *lock)
{
	assert(*lock == 1);
	*lock = 0;
	assert(allocation_locks-- > 0);
}
static void down_write(int *lock)
{
	assert(!*lock);
	*lock = 2;
	allocation_locks++;
}
static int down_write_killable(int *lock)
{
	if (lock_error)
		return lock_error;
	down_write(lock);
	return 0;
}
static void up_write(int *lock)
{
	assert(*lock == 2);
	*lock = 0;
	assert(allocation_locks-- > 0);
}
static void drm_exec_init(struct drm_exec *e, int flags, int n)
{
	if (worker_running) assert(!access && !allocation_locks);
	if (require_unlocked_exec_init) assert(!access && !allocation_locks);
	e->initialized = true;
	active_exec_contexts++;
	e->resv = NULL;
	e->contended = DRM_EXEC_DUMMY;
	e->prelocked = NULL;
	/* Model admission's existing lock set without introducing extra failures. */
	e->owned = n > 0;
	if (n == 1) exec_init_allocs++;
	int saved_failure = fail_alloc;
	if (fail_exec_init && n) fail_alloc = alloc_at + 1;
	e->objects = n ? kzalloc(n * sizeof(void *), 0) : e;
	fail_alloc = saved_failure;
	e->max_objects = e->objects ? (unsigned int)(n ?: 1) : 0;
	e->num_objects = 0;
}
static int drm_exec_lock_obj(struct drm_exec *e, struct drm_gem_object *obj)
{
	if (relock_error)
		return relock_error;
	assert(e->objects && e->max_objects > e->num_objects);
	assert(!e->resv && !obj->resv->locked);
	e->resv = obj->resv;
	e->resv->locked = true;
	((struct drm_gem_object **)e->objects)[e->num_objects++] = obj;
	return 0;
}
static void drm_exec_unlock_obj(struct drm_exec *e, struct drm_gem_object *obj)
{
	struct drm_gem_object **objects = e->objects;

	assert(e->objects && e->num_objects);
	assert(objects[e->num_objects - 1] == obj || e->resv == obj->resv);
	assert(e->resv && e->resv->locked);
	e->resv->locked = false;
	e->resv = NULL;
	e->num_objects--;
}
static void drm_exec_fini(struct drm_exec *e)
{
	assert(e->initialized && active_exec_contexts > 0);
	e->initialized = false;
	active_exec_contexts--;
	if (e->resv) {
		assert(e->resv->locked);
		e->resv->locked = false;
		e->resv = NULL;
	}
	if (e->owned)
		kfree(e->objects);
	e->objects = NULL;
	e->num_objects = 0;
}
/* Baseline/negative-control compatibility: mirror upstream signaled filtering. */
static inline int dma_resv_get_fences(struct dma_resv *r, int usage, unsigned int *n,
			       struct dma_fence ***fences)
{
	assert(r->locked && usage == DMA_RESV_USAGE_BOOKKEEP);
	*fences = kzalloc((r->count + 1) * sizeof(**fences), 0);
	if (!*fences)
		return -ENOMEM;
	for (unsigned int i = 0; i < r->count; i++)
		if (!r->fences[i]->signaled)
			(*fences)[(*n)++] = dma_fence_get(r->fences[i]);
	return 0;
}
static bool dma_resv_test_signaled(struct dma_resv *r, int usage)
{
	assert(usage == DMA_RESV_USAGE_BOOKKEEP);
	for (unsigned int i = 0; i < r->count; i++)
		if (!r->fences[i]->signaled)
			return false;
	return true;
}
static void drm_syncobj_replace_fence(struct drm_syncobj *s,
				      struct dma_fence *f)
{
	dma_fence_put(s->fence);
	s->fence = dma_fence_get(f);
}
#define SYNC_WAIT_EXISTING_CALLBACKS
#include "sync-wait-model.h"
static void (*sync_schedule_hook)(void);
static void sync_wait_schedule(void)
{
	if (sync_schedule_hook) {
		sync_schedule_hook();
		return;
	}
	assert(wait_signal);
	assert(!dma_fence_wait(wait_signal, true));
}
#include "sync-status.inc"
static struct loonggpu_fence *loonggpu_fence_alloc(void)
{
	assert(!access);
	return fail_maintenance_alloc ? NULL : kzalloc_obj(struct loonggpu_fence, 0);
}
static void loonggpu_vm_ban(struct loonggpu_vm *vm)
{
	vm->banned = true;
}
static int loonggpu_vm_update_dependency(struct loonggpu_vm *vm,
	struct dma_fence *dependency, struct dma_fence **out)
{
	assert(access && vm->lock == 2);
	*out = NULL;
	int ret = dependency ? dma_fence_get_status(dependency) : 1;
	if (ret <= 0) {
		*out = dma_fence_get(dependency);
		return ret ?: LOONGGPU_VM_UPDATE_WAIT;
	}
	return 0;
}
static int loonggpu_vm_bind_discard(struct loonggpu_vm_bind_ctx *ctx,
				    struct loonggpu_fence **fence, bool hw,
				    struct dma_fence *dependency, struct dma_fence **out)
{
	int ret = 0;

	assert(ctx->vm->lock == 2 && ctx->vm->banned);
	*out = NULL;
	withdraw_steps++;
	if (!hw || ctx->vm->rollback_failed) { ret = -EIO; goto terminal; }
	if (dependency && dma_fence_get_status(dependency) <= 0) {
		ret = dma_fence_get_status(dependency);
		*out = dma_fence_get(dependency);
		if (!ret) return LOONGGPU_VM_UPDATE_WAIT;
		goto terminal;
	}
	if (discard_error) { ret = discard_error; goto terminal; }
	if (!ctx->withdrawal_cleared) {
		ctx->withdrawal_cleared = true;
		withdraw_clears++;
		if (withdraw_need_raw) { kfree(*fence); *fence = NULL; }
	}
	if (withdraw_capacity) return LOONGGPU_VM_UPDATE_RETRY;
	if (withdraw_gate && dma_fence_get_status(withdraw_gate) <= 0) {
		ret = dma_fence_get_status(withdraw_gate);
		*out = dma_fence_get(withdraw_gate);
		if (!ret) return LOONGGPU_VM_UPDATE_WAIT;
		goto terminal;
	}
	if (withdraw_need_raw && !*fence) return LOONGGPU_VM_UPDATE_ALLOC;
terminal:
	discarded++;
	withdraw_quarantines += ret < 0;
	if (ret < 0) ctx->vm->rollback_failed = true;
	return ret;
}

#include "sync-native-legacy-shim.h"
void loonggpu_vm_bind_fini(struct loonggpu_vm *);
#define kvcalloc(n, size, flags) kzalloc((n) * (size), (flags))
#define kvfree(p) kfree(p)
static int reserve_claim_error;
static void (*reserve_claim_hook)(void);
static int loonggpu_vm_bind_reserve_claim(struct loonggpu_vm *vm,
					 struct loonggpu_vm_bind_reserve **out)
{
	assert(!vm->bind_admission_lock && !vm->lock && !access && !allocation_locks);
	*out = NULL;
	if (reserve_claim_hook) reserve_claim_hook();
	if (reserve_claim_error) return reserve_claim_error;
	*out = vm->bind_reserve;
	(*out)->busy = true;
	return 0;
}
struct loonggpu_fpriv { struct loonggpu_vm *vm; };
struct drm_file { struct loonggpu_fpriv *driver_priv; };
struct drm_loonggpu_vm_bind {
	u32 flags, pad, op_count, in_syncobj_count, out_syncobj_count, vm_id;
	u64 ops, in_syncobjs, out_syncobjs;
	u64 extensions;
};
static int captured_gem_refs;
#define kcalloc(n, size, flags) kzalloc((n) * (size), (flags))
#define atomic_dec(p) (--*(p))
#define u64_to_user_ptr(x) ((void *)(uintptr_t)(x))
static int copy_from_user(void *to, const void *from, size_t size) {
	memcpy(to, from, size); return 0;
}
static struct loonggpu_vm *loonggpu_vm_lookup_bind(struct loonggpu_fpriv *f, u32 id) {
	f->vm->bind_inflight++;
	drm_gpuvm_get(&f->vm->gpuvm);
	return f->vm;
}
static bool drm_gpuvm_range_valid(struct drm_gpuvm *v, u64 a, u64 r) { return r && a + r >= a; }
static int loonggpu_vm_bind_validate(struct loonggpu_device *d, struct drm_file *f,
				    const struct drm_loonggpu_vm_bind_op *op,
				    struct drm_gem_object **obj) {
	if (op->op != DRM_LOONGGPU_VM_BIND_OP_UNMAP) {
		*obj = f->driver_priv->vm->gpuvm.r_obj;
		captured_gem_refs++;
	}
	return 0;
}
static u64 loonggpu_vm_bind_pte_flags(u32 flags) { return flags; }
static int loonggpu_sync_inputs_capture(struct loonggpu_sync_inputs *in,
		struct drm_file *f, const u32 *handles, u32 count) { assert(!count); return 0; }
static struct drm_syncobj *drm_syncobj_find(struct drm_file *f, u32 handle) {
	assert(!"integrated capture uses implicit prior EXEC; native sync has a separate fixture");
	return NULL;
}
static void loonggpu_vm_bind_reserve_release(struct loonggpu_vm *vm,
					   struct loonggpu_vm_bind_reserve *reserve) {
	assert(reserve == vm->bind_reserve);
	reserve->busy = false;
}
#include "sync-memory.inc"
#include "vm-wait-model.h"
static unsigned hw_waits;
static bool hw_timeout;
static void (*hw_wait_hook)(struct dma_fence *);
static long dma_fence_wait_timeout(struct dma_fence *f, bool interruptible,
                                  unsigned long ticks)
{
	assert(interruptible && ticks == 2000);
	assert(!access);
	hw_waits++;
	if (hw_wait_hook) hw_wait_hook(f);
	if (hw_timeout) return 0;
	assert(dma_fence_get_status(f));
	return 1;
}
/* The capability gate the shared request capture calls; asynchronous
 * admission itself is exercised through this fixture's own worker calls. */
static bool loonggpu_vm_bind_async_enabled(void)
{
	return false;
}
#include "production.inc"

static int admission_input_failure;
static int loonggpu_vm_bind_lock(struct loonggpu_vm_bind_request *req,
				 struct drm_exec *e)
{
	assert(req->vm->lock == 2 && access);
	if (admission_input_failure) {
		assert(req->inputs.count);
		dma_fence_set_error(req->inputs.fences[0], admission_input_failure);
		dma_fence_signal(req->inputs.fences[0]);
	}
	if (!req->txn.exec_reserved) drm_exec_init(e, 0, 0);
	return drm_exec_lock_obj(e, req->vm->gpuvm.r_obj);
}
static int
loonggpu_vm_bind_transaction_prepare(struct loonggpu_vm_bind_request *req,
				     struct drm_exec *exec)
{
	assert(req->vm->lock == 2 && access && exec->resv->locked);
	if (prepare_error)
		return prepare_error;
	if (req->owners) {
		req->txn.resv_owners = req->owners->retained;
		req->txn.resv_reserved = true;
	} else if (!req->op_count) {
		req->txn.resv_owners = req->barrier_retained;
		req->txn.resv_reserved = true;
	} else
		req->txn.resv_owners = kzalloc(sizeof(*req->txn.resv_owners), 0);
	if (!req->txn.resv_owners)
		return -ENOMEM;
	req->txn.resv_count = 1;
	req->txn.resv_owners[0] = req->vm->gpuvm.r_obj;
	req->txn.logical_ready = true;
	if (req->op_count)
		req->vm->logical = req->ops[0].value;
	prepared++;
	return 0;
}
static int
loonggpu_vm_bind_transaction_apply(struct loonggpu_vm_bind_request *req,
				   struct dma_fence **out, struct dma_fence *dependency)
{
	assert(access && req->vm->lock == 2 &&
	       req->vm->gpuvm.r_obj->resv->locked);
	assert(req->txn.logical_ready);
	assert(!loonggpu_sync_inputs_status(&req->inputs));
	if (req->async && req->async->sequence)
		assert(req->async->sequence == req->vm->installed_seq + 1);
	if (!req->txn.pt_applied) {
		/* Physical edits must never race an unfinished prior engine user. */
		for (unsigned i = 0; i < LOONGGPU_RING_COUNT; i++)
			if (req->vm->last_use[i] && !dma_fence_get_status(req->vm->last_use[i]))
				dma_fence_wait_timeout(req->vm->last_use[i], true, 2000);
		execution_order[execution_count++] = req->ops[0].value;
		applied++;
		req->txn.ctx.pte_started = true;
		if (rollback_user) {
			assert(!req->vm->last_use[0]);
			req->vm->last_use[0] = dma_fence_get(rollback_user);
		}
		hardware_writes++;
		if (apply_error)
			return apply_error;
		req->txn.pt_applied = true;
		if (install_needs_raw) {
			kfree(req->txn.prepared_fence);
			req->txn.prepared_fence = NULL;
		}
	}
	if (dependency && dma_fence_get_status(dependency) < 0)
		return dma_fence_get_status(dependency);
	/* Every install step is the non-blocking one. */
	if (install_capacity)
		return LOONGGPU_VM_UPDATE_RETRY;
	if (install_gate) {
		int status = dma_fence_get_status(install_gate);
		if (status <= 0) {
			*out = dma_fence_get(install_gate);
			return status ?: LOONGGPU_VM_UPDATE_WAIT;
		}
	}
	if (install_needs_raw && !req->txn.prepared_fence)
		return LOONGGPU_VM_UPDATE_ALLOC;
	req->vm->installed = req->ops[0].value;
	if (!req->async || !req->async->sequence)
		*out = dma_fence_get_stub();
	return 0;
}
static void
loonggpu_vm_bind_transaction_retire(struct loonggpu_vm_bind_request *req,
				    int error)
{
	assert(req->vm->lock == 2);
	if (error && req->txn.ctx.pte_started)
		for (unsigned i = 0; i < LOONGGPU_RING_COUNT; i++)
			assert(!req->vm->last_use[i] || dma_fence_get_status(req->vm->last_use[i]) > 0);
	/* A published request can only commit/discard, never reverse replay. */
	if (req->async && req->async->sequence)
		assert(!error);
	if (req->txn.logical_ready)
		retired++;
	req->txn.logical_ready = false;
}
static void loonggpu_vm_bind_request_free(struct loonggpu_vm_bind_request *req)
{
	assert(!req->txn.logical_ready && !req->vm->lock);
	loonggpu_vm_bind_admission_end(req);
	bool captured = req->txn.batch != NULL;
	if (req->async)
		freed_sequence = req->async->sequence;
	loonggpu_vm_bind_async_free(req);
	loonggpu_sync_inputs_fini(&req->inputs);
	if (!req->txn.resv_reserved)
		kfree(req->txn.resv_owners);
	loonggpu_vm_bind_owners_put(req->owners);
	loonggpu_vm_bind_fence_return(req->vm, &req->txn.prepared_fence);
	if (captured) {
		loonggpu_vm_bind_storage_free(req->txn.batch, req->op_count);
		for (u32 i = 0; req->objs && i < req->op_count; i++)
			if (req->objs[i]) { assert(captured_gem_refs); captured_gem_refs--; }
		kfree(req->objs);
		drm_gpuvm_put(&req->vm->gpuvm);
	}
	kfree(req->ops);
	if (req->reserve) loonggpu_vm_bind_reserve_release(req->vm, req->reserve);
	assert(req->vm->bind_inflight--);
	freed++;
	kfree(req);
}
static struct loonggpu_device dev;
static struct dma_resv resv;
static struct drm_gem_object obj = { &resv };
static struct loonggpu_vm vm;
static struct drm_syncobj output[8];
static struct loonggpu_vm_bind_request *
request_for(struct loonggpu_vm *target, unsigned int value,
	    struct dma_fence *input, struct drm_syncobj *out)
{
	struct loonggpu_vm_bind_request *req = kzalloc_obj(*req, 0);

	assert(req);
	req->vm = target;
	target->bind_inflight++;
	req->txn.ctx.vm = target;
	if (value) {
		req->op_count = 1;
		req->ops = kzalloc_obj(*req->ops, 0);
		assert(req->ops);
		req->ops[0].value = value;
		/* This scalar fixture replaces its previous logical value. */
		req->ops[0].op = DRM_LOONGGPU_VM_BIND_OP_REPLACE;
	}
	if (input) {
		req->inputs.count = 1;
		req->inputs.fences[0] = dma_fence_get(input);
	}
	if (out) {
		req->outputs = req->sync_storage.outputs;
		assert(req->outputs);
		req->outputs[0] = out;
		req->output_count = 1;
	}
	return req;
}
static struct loonggpu_vm_bind_request *
request(unsigned int value, struct dma_fence *input, struct drm_syncobj *out)
{
	return request_for(&vm, value, input, out);
}
static struct loonggpu_vm_bind_request *
request_reserved(unsigned int value, struct dma_fence *input,
			 struct drm_syncobj *out)
{
	struct loonggpu_vm_bind_request *req = request(value, input, out);

	req->reserve = vm.bind_reserve;

	return req;
}
static void init(void)
{
	assert(!allocations && !access && !queues_live && !active_exec_contexts);
	queue_allocs = fail_queue_alloc = 0;
	install_gate = rollback_user = NULL; install_capacity = 0; install_needs_raw = false;
	sync_yield_hook = NULL; reserve_claim_hook = NULL; reserve_claim_error = 0;
	withdraw_gate = NULL; withdraw_capacity = 0; withdraw_need_raw = false;
	withdraw_steps = withdraw_clears = withdraw_quarantines = 0; sleep_hook = NULL;
	hw_waits = 0; hw_timeout = false; hw_wait_hook = NULL; jiffies = 0;
	memset(&dev, 0, sizeof(dev));
	memset(&vm, 0, sizeof(vm));
	memset(&resv, 0, sizeof(resv));
	memset(output, 0, sizeof(output));
	vm.adev = &dev;
	vm.gpuvm.r_obj = &obj;
	vm.gpuvm.refs = 1;
	alloc_at = fail_alloc = exec_init_allocs = 0;
	grow_alloc_hook = NULL; grow_hook_bytes = 0;
	fail_alloc_size = size_failures = 0;
	fail_user_wait_bytes = 0;
	fail_maintenance_alloc = false;
	freed_sequence = 0;
	reset_error = lock_error = fail_snapshot_bytes = 0;
	prepare_error = apply_error = discard_error = relock_error = 0;
	prepared = applied = retired = discarded = freed = hardware_writes =
		execution_count = waits = 0;
	wait_signal = NULL;
	resv_iter_hook = NULL;
	wait_hook = NULL;
	sync_schedule_hook = NULL;
	admission_input_failure = 0;
	admission_error = 0;
	modeled_va_count = 0;
	assert(sync_done.refs == 1);
	assert(!loonggpu_vm_bind_wq_init(&dev));
	assert(!loonggpu_vm_bind_init(&vm));
	for (unsigned i = 0; i < LOONGGPU_VM_BIND_MAX_OPS; i++) {
		struct loonggpu_vm_bind_ctx *raw = &vm.bind_reserve->raw_slots[i];
		assert(!raw->new_va && !raw->map_undo);
		assert(raw->prev_va && raw->next_va && raw->prev_pin && raw->next_pin);
	}
}
static void finish_with_external(struct dma_fence *held)
{
	assert(!vm.bind_inflight && list_empty(&vm.bind_pending));
	vm.banned = true;
	if (dev.vm_bind_wq)
		assert(!loonggpu_vm_bind_drain(&vm));
	else
		assert(!vm.bind_work.queued);
	for (unsigned int i = 0; i < resv.count; i++)
		dma_fence_put(resv.fences[i]);
	for (unsigned int i = 0; i < 8; i++)
		dma_fence_put(output[i].fence);
	dma_fence_put(vm.mapping_fence);
	for (unsigned i = 0; i < LOONGGPU_RING_COUNT; i++)
		dma_fence_put(vm.last_use[i]);
	loonggpu_vm_bind_fini(&vm);
	loonggpu_vm_bind_wq_fini(&dev);
	assert(!queues_live && !dev.vm_bind_wq);
	if (held) {
		assert(!vm.bind_reserve && allocations == 1 && held->refs == 1);
		/* No callback or release path may need the destroyed VM/reserve. */
		memset(&vm, 0xa5, sizeof(vm));
		assert(dma_fence_get_status(held) == 1 && !held->ops);
		dma_fence_put(held);
	}
	assert(!allocations);
}
static void finish(void)
{
	finish_with_external(NULL);
}
static void submit(unsigned int value, struct dma_fence *input,
		   unsigned int out)
{
	assert(!loonggpu_vm_bind_async_submit(
		request(value, input, &output[out])));
}
static void reserve_input(struct dma_resv *r, struct dma_fence *f)
{
	assert(r->count < ARRAY_SIZE(r->fences));
	r->fences[r->count++] = dma_fence_get(f);
}
static struct dma_fence external(void)
{
	return (struct dma_fence){ .refs = 1 };
}

/* Fixture-only cleanup: no production path replenishes consumed lock storage. */
static void restore_fixture_storage(struct loonggpu_vm *target)
{
	struct loonggpu_vm_bind_async *async;

	list_for_each_entry(async, &target->bind_pending, node)
		if (!async->exec_ready)
			assert(!loonggpu_vm_bind_relock_init(async->req,
							   async->req->txn.resv_count));
}
static void device_stop_cases(void)
{
	/* All registry slots, including VMs no longer reachable through a file. */
	for (unsigned int failure = 0; failure < 3; failure++) {
		struct loonggpu_vm vms[7] = {0};
		struct dma_resv reservations[7] = {0};
		struct drm_gem_object objects[7] = {0};
		struct dma_fence gates[7];

		init();
		for (unsigned int i = 0; i < 7; i++) {
			objects[i].resv = &reservations[i];
			vms[i].gpuvm.r_obj = &objects[i];
			vms[i].gpuvm.refs = 1;
			vms[i].adev = &dev;
			loonggpu_vm_bind_init(&vms[i]);
			dev.vmid_vm[i + 1] = &vms[i];
			gates[i] = external();
			reserve_input(&reservations[i], &gates[i]);
			struct loonggpu_vm_bind_request *req =
				request_for(&vms[i], 200 + i, NULL, &output[i]);

			assert(!loonggpu_vm_bind_async_submit(req));
			pump(&vms[i].bind_work);
			assert(gates[i].callbacks && !output[i].fence->signaled);
		}
		if (failure == 1)
			relock_error = -ENOMEM;
		if (failure == 2)
			reset_error = -EBUSY; /* Quiesced hardware cannot be used on removal. */
		stopping = &dev;
		stop_first = true;
		loonggpu_vm_bind_stop_all(&dev);
		stopping = NULL;
		assert(!applied && !access && !dev.vmid_lock);
		for (unsigned int i = 0; i < 7; i++) {
			assert(vms[i].banned && vms[i].gpuvm.refs == 1 && !vms[i].bind_admission_lock);
			assert(!vms[i].bind_work.queued && !gates[i].callbacks && !gates[i].signaled);
			assert(output[i].fence->error == (failure == 1 ? -ENOMEM : -ECANCELED));
			assert(vms[i].bind_inflight == (failure == 1));
		}
		/* Destroy the device queue while failed VMs may remain retained.
		 * Late producer signals must not resurrect detached callbacks. */
		loonggpu_vm_bind_wq_fini(&dev);
		assert(!dev.vm_bind_wq && !queues_live);
		for (unsigned int i = 0; i < 7; i++) {
			assert(!gates[i].signaled && !gates[i].callbacks && !vms[i].bind_work.queued);
			dma_fence_signal(&gates[i]);
			assert(!vms[i].bind_work.queued);
		}
		assert(!loonggpu_vm_bind_wq_init(&dev)); /* Fixture cleanup only. */
		/* Fixture-only release of retained requests; not device recovery. */
		relock_error = reset_error = 0;
		for (unsigned int i = 0; i < 7; i++) {
			if (failure == 1)
				assert(loonggpu_vm_bind_drain(&vms[i]) == -EBUSY);
			restore_fixture_storage(&vms[i]);
			assert(!loonggpu_vm_bind_drain(&vms[i]));
			for (unsigned int j = 0; j < reservations[i].count; j++)
				dma_fence_put(reservations[i].fences[j]);
			dma_fence_put(vms[i].mapping_fence);
			dev.vmid_vm[i + 1] = NULL;
			assert(gates[i].refs == 1);
			loonggpu_vm_bind_fini(&vms[i]);
		}
		loonggpu_vm_bind_stop_all(&dev); /* Empty/probe-unpublished registry. */
		finish();
	}
	puts("PASS: device stop bans all registered VMs before draining callbacks and work");
	puts("PASS: relock failure and unavailable hardware cannot leave bind callbacks armed");
}

static void admission_input_errors(void)
{
	const int errors[] = { -EAGAIN, -ENOMEM, -ETIME, -ECANCELED };

	for (unsigned int shape = 0; shape < 3; shape++) {
		for (unsigned int i = 0; i < ARRAY_SIZE(errors); i++) {
			struct dma_fence gate = external(), failed = external();
			struct dma_fence payload = external(), sentinel = external();
			struct loonggpu_vm_bind_request *req;

			init();
			output[0].fence = dma_fence_get(&sentinel);
			req = request(17, shape == 1 ? &gate : &failed, &output[0]);
			if (shape == 1) {
				req->inputs.fences[1] = dma_fence_get(&failed);
				req->inputs.count = 2;
			}
			if (shape == 2)
				req->inputs.errors[0] = &payload;
			/* Pending peers/older chain points cannot hide a known error. */
			dma_fence_set_error(shape == 2 ? &payload : &failed, errors[i]);
			dma_fence_signal(shape == 2 ? &payload : &failed);
			assert(loonggpu_vm_bind_async_submit(req) == errors[i]);
			assert(!vm.mapping_seq && !vm.installed_seq && !vm.logical);
			assert(!vm.banned && !vm.mapping_fence && !vm.bind_work.queued);
			assert(list_empty(&vm.bind_pending) && !prepared && !hardware_writes);
			assert(output[0].fence == &sentinel && !sentinel.signaled);
			loonggpu_vm_bind_request_free(req);
			finish();
			assert(gate.refs == 1 && failed.refs == 1 &&
			       payload.refs == 1 && sentinel.refs == 1);
		}
	}
	puts("PASS: async admission rejects exact errors behind pending peers or chains without waiting");
}

static void explicit_input_lifecycle(void)
{
	const int outcomes[] = {0, -EAGAIN, -ENOMEM, -ETIME, -ECANCELED, 1};

	for (unsigned int chain = 0; chain < 2; chain++) {
		for (unsigned int test = 0; test < ARRAY_SIZE(outcomes); test++) {
			struct dma_fence gate = external(), payload = external();
			struct dma_fence *producer = chain ? &payload : &gate;
			struct loonggpu_vm_bind_request *req;

			init();
			/* Same input/output syncobj: replacing its head must not
			 * replace the captured dependency or introduce self-wait. */
			output[0].fence = dma_fence_get(&gate);
			req = request(17, &gate, &output[0]);
			if (chain)
				req->inputs.errors[0] = &payload;
			assert(!loonggpu_vm_bind_async_submit(req));
			submit(18, NULL, 1);
			assert(!waits && vm.mapping_seq == 2 && !vm.installed_seq);
			assert(output[0].fence != &gate && !gate.signaled);
			pump(&vm.bind_work);
			assert(producer->callbacks && !hardware_writes && !retired);
			if (outcomes[test] == 1) {
				vm.banned = true;
				assert(!loonggpu_vm_bind_drain(&vm));
				assert(!producer->callbacks && !producer->signaled);
				assert(output[0].fence->error == -ECANCELED);
				dma_fence_signal(producer);
				assert(!vm.bind_work.queued);
			} else {
				if (outcomes[test])
					dma_fence_set_error(producer, outcomes[test]);
				dma_fence_signal(producer);
				pump(&vm.bind_work);
				if (chain && !outcomes[test]) {
					/* Payload success does not bypass older points. */
					assert(!hardware_writes && gate.callbacks);
					assert(!output[0].fence->signaled);
					dma_fence_signal(&gate);
					pump(&vm.bind_work);
				}
				assert(dma_fence_get_status(output[0].fence) ==
				       (outcomes[test] ?: 1));
			}
			if (outcomes[test]) {
				assert(vm.banned && !hardware_writes && !vm.installed_seq);
				assert(output[1].fence->error == -ECANCELED && discarded == 2);
				if (chain)
					assert(!gate.signaled && !gate.callbacks);
			} else {
				assert(!vm.banned && hardware_writes == 2 && vm.installed_seq == 2);
				assert(vm.installed == 18 && output[1].fence->signaled);
			}
			assert(!waits && freed == 2 && retired == 2);
			finish();
			assert(gate.refs == 1 && payload.refs == 1);
		}
	}
	puts("PASS: explicit binary/timeline payload callbacks preserve ordering, exact late errors, alias snapshots and close cancellation");

	for (unsigned int value = 0; value < 2; value++) {
		struct dma_fence gate = external(), failed = external();
		init();
		reserve_input(&resv, &failed);
		submit(value, &gate, 0);
		dma_fence_set_error(&failed, -EIO);
		dma_fence_signal(&failed);
		pump(&vm.bind_work);
		assert(!gate.callbacks && !gate.signaled && !waits && !hardware_writes);
		assert(vm.banned && output[0].fence->error == -EIO);
		finish();
		assert(gate.refs == 1 && failed.refs == 1);
	}
	puts("PASS: known internal failure is not hidden behind pending explicit input, including zero-op bind");

	init();
	struct dma_fence gate = external();
	submit(0, &gate, 0);
	pump(&vm.bind_work);
	assert(!waits && gate.callbacks && !output[0].fence->signaled);
	dma_fence_signal(&gate);
	pump(&vm.bind_work);
	assert(output[0].fence->signaled && !hardware_writes && vm.installed_seq == 1);
	finish();
	assert(gate.refs == 1);
	puts("PASS: zero-op explicit-input barrier remains pending until its producer completes");
}

static void late_admission_input_errors(void)
{
	const int errors[] = {-EAGAIN, -ENOMEM, -E2BIG};

	for (unsigned int unmap = 0; unmap < 2; unmap++) {
		for (unsigned int i = 0; i < ARRAY_SIZE(errors); i++) {
			struct dma_fence gate = external(), sentinel = external();
			struct loonggpu_vm_bind_request *req;
			init();
			output[0].fence = dma_fence_get(&sentinel);
			req = request(19, &gate, &output[0]);
			if (unmap)
				req->ops[0].op = DRM_LOONGGPU_VM_BIND_OP_UNMAP;
			admission_input_failure = errors[i];
			int ret = loonggpu_vm_bind_async_submit(req);
			assert(ret == errors[i] && ret != LOONGGPU_VM_BIND_ASYNC_FALLBACK);
			assert(!waits && !prepared && !vm.mapping_seq && !vm.banned);
			assert(output[0].fence == &sentinel && !hardware_writes);
			loonggpu_vm_bind_request_free(req);
			finish();
			assert(gate.refs == 1 && sentinel.refs == 1);
		}
	}
	puts("PASS: inputs failing during admission are rejected before preparation and never mistaken for resource fallback");
}

static void unmap_resource_fallback(void)
{
	struct loonggpu_vm_bind_request *req;

	init();
	req = request(0, NULL, NULL);
	req->op_count = 2;
	req->ops = kzalloc(2 * sizeof(*req->ops), 0);
	assert(req->ops);
	req->ops[0].op = DRM_LOONGGPU_VM_BIND_OP_UNMAP;
	req->ops[1].op = DRM_LOONGGPU_VM_BIND_OP_UNMAP;
	assert(loonggpu_vm_bind_unmap_only(req));
	assert(!loonggpu_vm_bind_admission_prepare(req));
	fail_alloc = alloc_at + 1;
	assert(loonggpu_vm_bind_async_submit(req) == LOONGGPU_VM_BIND_ASYNC_FALLBACK);
	assert(!req->async && !vm.mapping_seq && list_empty(&vm.bind_pending));
	loonggpu_vm_bind_request_free(req);
	finish();
	puts("PASS: pure UNMAP async admission can select the synchronous resource fallback");

	init();
	req = request(0, NULL, NULL);
	req->op_count = 2;
	req->ops = kzalloc(2 * sizeof(*req->ops), 0);
	assert(req->ops);
	req->ops[0].op = DRM_LOONGGPU_VM_BIND_OP_UNMAP;
	req->ops[1].op = 0; /* MAP/REPLACE class: no resource fallback. */
	assert(!loonggpu_vm_bind_unmap_only(req));
	fail_alloc = alloc_at + 1;
	assert(loonggpu_vm_bind_async_submit(req) == -ENOMEM);
	loonggpu_vm_bind_request_free(req);
	finish();
	puts("PASS: MAP/REPLACE class keeps async admission resource errors");
}

static void exhausted_maintenance_fallback(void)
{
	init();
	struct loonggpu_vm_bind_request *req = request_reserved(22, NULL, &output[0]);
	req->ops[0].op = DRM_LOONGGPU_VM_BIND_OP_UNMAP;
	for (unsigned int i = 0; i < LOONGGPU_VM_BIND_FENCE_RESERVE; i++) {
		kfree(vm.bind_reserve->fences[i]);
		vm.bind_reserve->fences[i] = NULL;
	}
	fail_maintenance_alloc = true;
	int before = nofail_calls;
	assert(loonggpu_vm_bind_async_submit(req) == LOONGGPU_VM_BIND_ASYNC_FALLBACK);
	assert(!req->async && !output[0].fence && !vm.mapping_seq && !vm.logical);
	assert(!loonggpu_vm_bind_request_run(req, true));
	assert(nofail_calls == before + 1 && vm.logical == 22 && vm.installed == 22);
	assert(output[0].fence && dma_fence_get_status(output[0].fence) == 1);
	assert(list_empty(&vm.bind_pending) && !vm.bind_work.queued);
	loonggpu_vm_bind_request_free(req);
	finish();
	puts("PASS: actual async maintenance exhaustion cancels before publication and completes through synchronous mandatory allocation");
}

/* Admission must reject completed failures even with unrelated pending users.
 * Neither a resource-like errno nor a pressure request changes that contract. */
static void completed_user_errors(void)
{
	const int errors[] = {-EIO, -ENOMEM, -E2BIG, -ECANCELED, -ENODEV};
	for (unsigned reserved = 0; reserved < 2; reserved++) {
		for (unsigned shape = 0; shape < 4; shape++) {
			for (unsigned e = 0; e < ARRAY_SIZE(errors); e++) {
				for (unsigned position = 0; position < 3; position++) {
					struct dma_fence pending = external(), failed = external();
					struct dma_fence sentinel = external();
					init();
					dma_fence_set_error(&failed, errors[e]);
					dma_fence_signal(&failed);
					for (unsigned i = 0; i < 3; i++)
						reserve_input(&resv, i == position ? &failed : &pending);
					output[0].fence = dma_fence_get(&sentinel);
					struct loonggpu_vm_bind_request *req = reserved ?
						request_reserved(shape != 0, &pending, &output[0]) :
						request(shape != 0, &pending, &output[0]);
					if (shape == 1)
						req->ops[0].op = DRM_LOONGGPU_VM_BIND_OP_UNMAP;
					if (shape == 3)
						req->ops[0].op = DRM_LOONGGPU_VM_BIND_OP_MAP;
					assert(loonggpu_vm_bind_async_submit(req) == errors[e]);
					assert(!prepared && !applied && !waits);
					assert(!vm.banned && !vm.mapping_seq && !vm.installed_seq);
					assert(!vm.logical && !vm.installed && !hardware_writes);
					assert(output[0].fence == &sentinel && !vm.mapping_fence);
					assert(list_empty(&vm.bind_pending) && !vm.bind_work.queued);
					loonggpu_vm_bind_request_free(req);
					finish();
					assert(pending.refs == 1 && failed.refs == 1 && sentinel.refs == 1);
				}
			}
		}
	}
	puts("PASS: completed old EXEC errors reject private/reserved MAP/REPLACE/UNMAP/barrier before publication, including resource-like errno and pending peers");
}

static unsigned capture_pass, capture_error_pass;
static struct dma_fence *capture_failure;
static int capture_errno;
static void fail_between_capture_passes(void)
{
	assert(resv.locked);
	if (++capture_pass == capture_error_pass) {
		dma_fence_set_error(capture_failure, capture_errno);
		dma_fence_signal(capture_failure);
	}
}

static void user_capture_lifetime(void)
{
	const int errors[] = {-EIO, -ENOMEM, -E2BIG};
	for (unsigned reserved = 0; reserved < 2; reserved++) {
		for (unsigned e = 0; e < ARRAY_SIZE(errors); e++) {
			struct dma_fence peer = external(), failed = external();
			init();
			reserve_input(&resv, &peer);
			reserve_input(&resv, &peer);
			reserve_input(&resv, &failed);
			struct loonggpu_vm_bind_request *req = reserved ?
				request_reserved(1, NULL, &output[0]) :
				request(1, NULL, &output[0]);
			req->ops[0].op = DRM_LOONGGPU_VM_BIND_OP_UNMAP;
			capture_pass = 0;
			capture_error_pass = reserved ? 2 : 3;
			capture_failure = &failed;
			capture_errno = errors[e];
			resv_iter_hook = fail_between_capture_passes;
			assert(loonggpu_vm_bind_async_submit(req) == errors[e]);
			resv_iter_hook = NULL;
			assert(capture_pass == capture_error_pass && req->async->user_count == 2);
			assert(peer.refs == 5 && failed.refs == 2);
			assert(!prepared && !vm.mapping_seq && !output[0].fence);
			loonggpu_vm_bind_request_free(req);
			assert(peer.refs == 3 && failed.refs == 2);
			finish();
			assert(peer.refs == 1 && failed.refs == 1);
		}
	}
	puts("PASS: errors between locked capture passes preserve exact errno and unwind partially adopted duplicate references");

	for (unsigned reserved = 0; reserved < 2; reserved++) {
		struct dma_fence done = external(), pending = external();
		init();
		dma_fence_signal(&done);
		reserve_input(&resv, &done);
		reserve_input(&resv, &pending);
		reserve_input(&resv, &pending);
		struct loonggpu_vm_bind_request *req = reserved ?
			request_reserved(1, NULL, &output[0]) :
			request(1, NULL, &output[0]);
		assert(!loonggpu_vm_bind_async_submit(req));
		assert(req->async->user_count == 3 && done.refs == 3 && pending.refs == 5);
		/* Reservation replacement does not remove retained dependencies. */
		while (resv.count)
			dma_fence_put(resv.fences[--resv.count]);
		pump(&vm.bind_work);
		assert(!hardware_writes && !output[0].fence->signaled);
		dma_fence_set_error(&pending, -EIO);
		dma_fence_signal(&pending);
		pump(&vm.bind_work);
		assert(output[0].fence->error == -EIO && !hardware_writes && vm.banned);
		finish();
		assert(done.refs == 1 && pending.refs == 1);
	}
	puts("PASS: completed successes and duplicate pending users survive reservation replacement and propagate late failure");

	for (unsigned reserved = 0; reserved < 2; reserved++) {
		for (unsigned error = 0; error < 2; error++) {
			struct dma_fence peer = external(), tail = external();
			init();
			dma_fence_signal(&peer);
			if (error)
				dma_fence_set_error(&tail, -ENOMEM);
			dma_fence_signal(&tail);
			for (unsigned i = 0; i < LOONGGPU_VM_BIND_MAX_DEPS; i++)
				reserve_input(&resv, &peer);
			reserve_input(&resv, &tail);
			struct loonggpu_vm_bind_request *req = reserved ?
				request_reserved(1, NULL, &output[0]) :
				request(1, NULL, &output[0]);
			req->ops[0].op = DRM_LOONGGPU_VM_BIND_OP_UNMAP;
			int ret = loonggpu_vm_bind_async_submit(req);
			if (error || reserved) {
				assert(ret == (error ? -ENOMEM : LOONGGPU_VM_BIND_ASYNC_FALLBACK));
				assert(!prepared && !vm.mapping_seq && !output[0].fence);
				loonggpu_vm_bind_request_free(req);
			} else {
				assert(!ret && req->async->user_count == LOONGGPU_VM_BIND_MAX_DEPS + 1);
				pump(&vm.bind_work);
				assert(output[0].fence->signaled && hardware_writes == 1);
			}
			finish();
			assert(peer.refs == 1 && tail.refs == 1);
		}
	}
	puts("PASS: private snapshot admits 4098 users; reserved capacity fallback cannot hide a completed tail error");
}

static void reserved_user_capture(void)
{
	struct dma_fence gate = external();
	struct loonggpu_vm_bind_request *req;

	init();
	reserve_input(&resv, &gate);
	req = request_reserved(1, NULL, NULL);
	req->ops[0].op = DRM_LOONGGPU_VM_BIND_OP_UNMAP;
	struct loonggpu_fence *install = vm.bind_reserve->fences[0];
	struct loonggpu_fence *withdraw = vm.bind_reserve->fences[1];
	fail_maintenance_alloc = true;
	assert(!loonggpu_vm_bind_async_submit(req));
	assert(req->txn.prepared_fence == install && req->async->abort_fence == withdraw);
	assert(!vm.bind_reserve->fences[0] && !vm.bind_reserve->fences[1]);
	assert(req->async == vm.bind_reserve->async &&
	       req->async->users == vm.bind_reserve->users &&
	       req->async->users_reserved && req->async->user_count == 1 &&
	       req->async->exec_reserved &&
	       req->async->exec.objects == vm.bind_reserve->owners->relock_objects);
	pump(&vm.bind_work);
	assert(gate.callbacks && !output[0].fence);
	dma_fence_signal(&gate);
	pump(&vm.bind_work);
	/* This queue model leaves both fences unarmed; request cleanup returns them. */
	assert(vm.bind_reserve->fences[0] && vm.bind_reserve->fences[1]);
	finish();
	assert(gate.refs == 1);
	puts("PASS: pure UNMAP async users use the VM reserve and survive retirement");

	init();
	struct dma_fence many[LOONGGPU_VM_BIND_MAX_DEPS + 1];
	for (unsigned int i = 0; i < ARRAY_SIZE(many); i++) {
		many[i] = external();
		reserve_input(&resv, &many[i]);
	}
	req = request_reserved(0, NULL, NULL);
	assert(loonggpu_vm_bind_async_submit(req) == LOONGGPU_VM_BIND_ASYNC_FALLBACK);
	assert(!req->async && !vm.mapping_seq && list_empty(&vm.bind_pending));
	loonggpu_vm_bind_request_free(req);
	finish();
	for (unsigned int i = 0; i < ARRAY_SIZE(many); i++)
		assert(many[i].refs == 1);
	puts("PASS: pure UNMAP async user reserve cap falls back before publication");
}

static int fallback_alloc_at;
static void complete_fallback_dependency(struct dma_fence *f)
{
	assert(!vm.bind_admission_lock && !access && !vm.lock && !resv.locked);
	assert(!vm.mapping_seq && !vm.installed_seq && !vm.logical && !vm.installed);
	assert(!prepared && !applied && !hardware_writes && !output[0].fence);
	assert(list_empty(&vm.bind_pending));
	if (waits == 1)
		fallback_alloc_at = alloc_at - exec_init_allocs;
	assert(alloc_at - exec_init_allocs == fallback_alloc_at);
	dma_fence_signal(f);
}

static void dependency_cap_fallback(void)
{
	/* Exercise actual async partial-capture cleanup followed by actual sync
	 * execution, for private/reserved UNMAP and an ordered empty barrier. */
	for (unsigned mode = 0; mode < 4; mode++) {
		unsigned nonempty = mode & 1;
		bool reserved = mode & 2;
		struct dma_fence many[LOONGGPU_VM_BIND_MAX_DEPS + 1];
		struct dma_fence previous = external();
		struct loonggpu_vm_bind_request *req;

		init();
		vm.mapping_fence = dma_fence_get(&previous);
		for (unsigned int i = 0; i < ARRAY_SIZE(many); i++) {
			many[i] = external();
			reserve_input(&resv, &many[i]);
		}
		req = reserved ? request_reserved(nonempty, NULL, &output[0]) :
			request(nonempty, NULL, &output[0]);
		if (nonempty)
			req->ops[0].op = DRM_LOONGGPU_VM_BIND_OP_UNMAP;
		/* Private users have no reserve cap; inject snapshot OOM to exercise
		 * their fallback without turning owner storage into a pressure loan. */
		if (!reserved)
			fail_snapshot_bytes = ARRAY_SIZE(many) * sizeof(struct dma_fence *);
		assert(loonggpu_vm_bind_async_submit(req) == LOONGGPU_VM_BIND_ASYNC_FALLBACK);
		fail_snapshot_bytes = 0;
		assert(!req->async && !prepared && !output[0].fence && !waits);
		assert(previous.refs == 2);
		for (unsigned int i = 0; i < ARRAY_SIZE(many); i++)
			assert(many[i].refs == 2); /* Caller and reservation, no abandoned snapshot. */
		wait_hook = complete_fallback_dependency;
		assert(!loonggpu_vm_bind_request_run(req, true));
		assert(waits == ARRAY_SIZE(many) + 1 && hardware_writes == nonempty);
		assert(vm.mapping_seq == nonempty && vm.installed_seq == nonempty);
		assert(vm.logical == nonempty && vm.installed == nonempty);
		assert(output[0].fence && dma_fence_get_status(output[0].fence) == 1);
		assert(list_empty(&vm.bind_pending) && !vm.bind_work.queued);
		loonggpu_vm_bind_request_free(req);
		finish();
		assert(previous.refs == 1 && sync_done.refs == 1);
		for (unsigned int i = 0; i < ARRAY_SIZE(many); i++)
			assert(many[i].refs == 1);
	}
	puts("PASS: private snapshot-OOM and reserved dependency-cap fallback wait 4098 EXECs and previous mapping without per-wait allocation before UNMAP or zero-op output");
}

static void completion_reserve_cases(void)
{
	struct loonggpu_vm_bind_request *req;
	struct loonggpu_vm_bind_fence *raw;
	struct dma_fence gate = external(), sentinel = external(), *held;
	u64 context, sequence;

	init();
	raw = vm.bind_reserve->completion;
	assert(raw);
	reserve_input(&resv, &gate);
	req = request_reserved(101, NULL, &output[0]);
	req->ops[0].op = DRM_LOONGGPU_VM_BIND_OP_UNMAP;
	fail_alloc_size = sizeof(*raw);
	assert(!loonggpu_vm_bind_async_submit(req));
	assert(!vm.bind_reserve->completion && output[0].fence == &raw->base);
	held = dma_fence_get(output[0].fence);
	context = held->context;
	sequence = held->seqno;
	pump(&vm.bind_work);
	assert(gate.callbacks && !dma_fence_get_status(held));
	dma_fence_signal(&gate);
	pump(&vm.bind_work);
	assert(dma_fence_get_status(held) == 1 && !vm.bind_inflight);
	assert(vm.installed == 101 && !vm.bind_reserve->completion);

	/* Persistent allocation failure after consumption must precede publication. */
	output[1].fence = dma_fence_get(&sentinel);
	req = request_reserved(102, NULL, &output[1]);
	req->ops[0].op = DRM_LOONGGPU_VM_BIND_OP_UNMAP;
	assert(loonggpu_vm_bind_async_submit(req) == LOONGGPU_VM_BIND_ASYNC_FALLBACK);
	assert(size_failures >= 2 && !req->async && !vm.bind_reserve->completion);
	assert(vm.mapping_fence == held && vm.mapping_seq == sequence &&
	       vm.installed_seq == sequence && vm.logical == 101 && vm.installed == 101);
	assert(output[1].fence == &sentinel && !sentinel.signaled);
	assert(list_empty(&vm.bind_pending) && prepared == 1 && hardware_writes == 1);
	loonggpu_vm_bind_request_free(req);

	/* Recovery replaces raw storage; it cannot reuse an externally held fence. */
	fail_alloc_size = 0;
	req = request_reserved(103, NULL, &output[1]);
	req->ops[0].op = DRM_LOONGGPU_VM_BIND_OP_UNMAP;
	assert(!loonggpu_vm_bind_async_submit(req));
	assert(output[1].fence != held && output[1].fence->context == context &&
	       output[1].fence->seqno == sequence + 1 && !vm.bind_reserve->completion);
	pump(&vm.bind_work);
	assert(vm.installed == 103 && held->context == context && held->seqno == sequence);
	assert(dma_fence_get_status(held) == 1 && dma_fence_get_status(output[1].fence) == 1);
	finish_with_external(held);
	assert(gate.refs == 1 && sentinel.refs == 1);
	puts("PASS: UNMAP completion reserve survives persistent OOM; exhaustion falls back before publication");
	puts("PASS: completion refill is independent of old outputs; external reference outlives VM teardown");

	init();
	raw = vm.bind_reserve->completion;
	req = request_reserved(104, NULL, &output[0]); /* MAP/REPLACE class */
	fail_alloc_size = sizeof(*raw);
	assert(loonggpu_vm_bind_async_submit(req) == -ENOMEM);
	assert(size_failures == 1 && vm.bind_reserve->completion == raw && !req->async);
	assert(!vm.mapping_seq && !vm.logical && !output[0].fence);
	loonggpu_vm_bind_request_free(req);
	finish();
	puts("PASS: MAP completion OOM preserves the independent UNMAP reserve");

	init();
	int baseline = allocations;
	req = request_reserved(105, NULL, &output[0]);
	req->ops[0].op = DRM_LOONGGPU_VM_BIND_OP_UNMAP;
	reset_error = -EBUSY; /* Failure after fence initialization, before publication. */
	assert(loonggpu_vm_bind_async_submit(req) == -EBUSY);
	assert(req->async->done && !vm.bind_reserve->completion && !output[0].fence);
	assert(!vm.mapping_seq && !vm.logical && list_empty(&vm.bind_pending));
	loonggpu_vm_bind_request_free(req);
	assert(allocations == baseline - 1 && !vm.bind_reserve->completion);
	reset_error = 0;
	finish();
	puts("PASS: unpublished initialized completion is freed normally and never recycled into VM storage");
}

static int captured_view_status(struct loonggpu_vm_exec_state *state)
{
	int ret;
	down_read(&vm.lock);
	mutex_lock(&vm.pt_lock);
	ret = loonggpu_vm_exec_check(&vm, state);
	mutex_unlock(&vm.pt_lock);
	up_read(&vm.lock);
	return ret;
}

static void mapping_completion_consumers(void)
{
	for (unsigned int failure = 0; failure < 2; failure++) {
		struct dma_fence previous = external();
		struct loonggpu_vm_exec_state state = {0};
		struct loonggpu_vm_bind_request *req;
		init();
		assert(loonggpu_vm_idle(&vm));
		vm.mapping_fence = dma_fence_get(&previous);
		req = request_reserved(106, NULL, &output[0]);
		req->ops[0].op = DRM_LOONGGPU_VM_BIND_OP_UNMAP;
		assert(!loonggpu_vm_bind_async_submit(req));
		assert(!resv.count && vm.bind_inflight == 1 && !loonggpu_vm_idle(&vm));
		down_read(&vm.lock);
		loonggpu_vm_exec_capture(&vm, &state);
		up_read(&vm.lock);
		assert(state.update == output[0].fence && state.mapping_seq == 1);
		assert(captured_view_status(&state) == -EAGAIN);
		pump(&vm.bind_work);
		assert(previous.callbacks && !applied && !resv.count);
		dma_fence_signal(&previous);
		apply_error = failure ? -EIO : 0;
		pump(&vm.bind_work);
		assert(!vm.bind_inflight && !resv.count && applied == 1);
		assert(captured_view_status(&state) == (failure ? -EIO : 0));
		assert(loonggpu_vm_idle(&vm));
		dma_fence_put(state.update);
		finish();
		assert(previous.refs == 1);
	}
	puts("PASS: empty EXEC reservation still orders previous bind, blocks dispatch/destroy and propagates completion errors");

	init();
	struct dma_fence pending = external(), job = external();
	vm.mapping_fence = dma_fence_get(&pending);
	/* Model the retirement-to-signal window after the request count reaches 0. */
	assert(!vm.bind_inflight && !resv.count && !loonggpu_vm_idle(&vm));
	dma_fence_signal(&pending);
	assert(loonggpu_vm_idle(&vm));
	reserve_input(&resv, &job);
	assert(!loonggpu_vm_idle(&vm));
	dma_fence_signal(&job);
	assert(loonggpu_vm_idle(&vm));
	finish();
	assert(pending.refs == 1 && job.refs == 1);
	puts("PASS: destroy waits both the final bind signal and independent EXEC retirement");
}

static void workqueue_initialization(void)
{
	for (unsigned int mode = 0; mode < 6; mode++) {
		assert(!queues_live && !allocations);
		memset(&dev, 0, sizeof(dev));
		queue_allocs = fail_queue_alloc = 0;
	install_gate = NULL; install_capacity = 0; install_needs_raw = false;
	withdraw_gate = NULL; withdraw_capacity = 0; withdraw_need_raw = false;
	withdraw_steps = withdraw_clears = withdraw_quarantines = 0; sleep_hook = NULL;
	hw_waits = 0; hw_timeout = false; hw_wait_hook = NULL; jiffies = 0;
		mutex_init_error = mode == 0 ? -EINTR : 0;
		sched_init_error = mode == 4 ? -ENODEV : 0;
		if (mode >= 1 && mode <= 3)
			fail_queue_alloc = mode;
		int expected = mode == 0 ? -EINTR : mode < 4 ? -ENOMEM : mode == 4 ? -ENODEV : 0;
		assert(loonggpu_sched_init(&dev) == expected);
		if (!expected) {
			assert(dev.sched_count == LOONGGPU_RING_COUNT);
			for (unsigned int i = 0; i < dev.sched_count; i++)
				assert(dev.sched[i].live && dev.sched_list[i] == &dev.sched[i]);
			assert(dev.vm_bind_wq && dev.cpu_sync_wq && dev.vm_bind_wq != dev.cpu_sync_wq);
			loonggpu_vm_bind_wq_fini(&dev);
			assert(queues_live == 2 && dev.cpu_sync_wq && dev.exec_prepare_wq);
			while (dev.sched_count)
				drm_sched_fini(&dev.sched[--dev.sched_count]);
			destroy_workqueue(dev.exec_prepare_wq);
			dev.exec_prepare_wq = NULL;
			destroy_workqueue(dev.cpu_sync_wq);
			dev.cpu_sync_wq = NULL;
		}
		assert(!queues_live && !dev.vm_bind_wq && !dev.cpu_sync_wq && !dev.exec_prepare_wq);
		loonggpu_vm_bind_wq_fini(&dev); /* Partial probe/duplicate fini is harmless. */
	}
	mutex_init_error = sched_init_error = 0;
	fail_queue_alloc = 0;
	puts("PASS: actual scheduler init creates independent reclaim bind/prepare/CPU queues and unwinds mutex, each queue and scheduler failure");
}

static void delayed_retry_teardown(void)
{
	init();
	dev.vmid_vm[1] = &vm;
	submit(123, NULL, 0);
	reset_error = -EBUSY;
	pump(&vm.bind_work);
	assert(vm.bind_work.queued && vm.bind_work.delay && dev.vm_bind_wq->pending == 1);
	loonggpu_vm_bind_stop_all(&dev);
	assert(!vm.bind_work.queued && !dev.vm_bind_wq->pending && !vm.bind_inflight);
	loonggpu_vm_bind_wq_fini(&dev);
	assert(!queues_live && !dev.vm_bind_wq);
	reset_error = 0;
	dev.vmid_vm[1] = NULL;
	finish();
	puts("PASS: device stop cancels a PM/reset delayed bind retry before destroying its reclaim queue; VM storage can retire later");
}

static void reserve_init_failures(void)
{
	init();
	int allocation_count = alloc_at;
	finish();
	for (int failure = 1; failure <= allocation_count; failure++) {
		memset(&vm, 0, sizeof(vm));
		alloc_at = 0;
		fail_alloc = failure;
		assert(loonggpu_vm_bind_init(&vm) == -ENOMEM);
		assert(!vm.bind_reserve && !allocations);
	}
	fail_alloc = 0;
	puts("PASS: every VM reserve allocation failure unwinds all partially created storage");
}

static void submit_bind_input_producer(struct dma_fence *input)
{
	wait_hook = NULL;
	assert(!vm.bind_admission_lock && !access && !vm.lock);
	fail_maintenance_alloc = false;
	struct loonggpu_fpriv fpriv = {.vm = &vm};
	struct drm_file file = {.driver_priv = &fpriv};
	struct drm_loonggpu_vm_bind_op op = {.value = 7, .range = 4096};
	struct drm_loonggpu_vm_bind args = {.op_count = 1, .ops = (uintptr_t)&op};
	struct loonggpu_vm_bind_request *producer;
	assert(!loonggpu_vm_bind_request_capture(&dev, &file, &args, &producer));
	assert(!loonggpu_vm_bind_async_submit(producer));
	pump(&vm.bind_work);
	assert(vm.installed_seq == 1 && execution_order[0] == 7 && !vm.bind_admission_lock);
	modeled_vas[0].gem.obj = &obj;
	modeled_va_count = 1;
	dma_fence_signal(input);
}

static void input_wait_admission(void)
{
	init();
	struct dma_fence gate = external();
	struct loonggpu_fpriv fpriv = {.vm = &vm};
	struct drm_file file = {.driver_priv = &fpriv};
	struct drm_loonggpu_vm_bind_op op = {
		.value = 8, .range = 4096, .op = DRM_LOONGGPU_VM_BIND_OP_UNMAP,
	};
	struct drm_loonggpu_vm_bind args = {.op_count = 1, .ops = (uintptr_t)&op};
	struct loonggpu_vm_bind_request *req;
	assert(!loonggpu_vm_bind_request_capture(&dev, &file, &args, &req));
	/* Force the prepublication async-to-sync fallback with a pending input.
	 * Its producer must be able to bind in the same VM during the wait. */
	req->inputs.fences[0] = dma_fence_get(&gate);
	req->inputs.count = 1;
	for (unsigned int i = 0; i < LOONGGPU_VM_BIND_FENCE_RESERVE; i++) {
		kfree(vm.bind_reserve->fences[i]);
		vm.bind_reserve->fences[i] = NULL;
	}
	fail_maintenance_alloc = true;
	assert(loonggpu_vm_bind_async_submit(req) == LOONGGPU_VM_BIND_ASYNC_FALLBACK);
	assert(req->admission_locked && req->owners->capacity == 1 && !waits);
	wait_hook = submit_bind_input_producer;
	wait_signal = &gate;
	assert(!loonggpu_vm_bind_request_run(req, true));
	assert(req->owners->capacity == 2);
	assert(vm.mapping_seq == 2 && !vm.bind_admission_lock);
	loonggpu_vm_bind_request_free(req);
	pump(&vm.bind_work);
	assert(vm.installed_seq == 2 && execution_order[1] == 8 && freed == 2);
	assert(!captured_gem_refs && vm.gpuvm.refs == 1);
	finish();
	assert(gate.refs == 1);
	puts("PASS: synchronous fallback releases admission ownership before input wait and recaptures capacity after a same-VM producer bind");
}

static struct dma_fence *deferred_producer;
static unsigned reentry_allocation_failure;
static int reentry_error;
static bool ban_on_reentry;

static void complete_new_mapping(struct dma_fence *f)
{
	wait_hook = NULL;
	assert(!vm.bind_admission_lock && !access && !vm.lock && !resv.locked);
	assert(f == vm.mapping_fence && !applied && vm.mapping_seq == 1);
	dma_fence_signal(deferred_producer);
	pump(&vm.bind_work);
	assert(vm.installed_seq == 1 && dma_fence_get_status(f) == 1);
}

static void publish_during_internal_wait(struct dma_fence *f)
{
	wait_hook = NULL;
	assert(!vm.bind_admission_lock && !access && !vm.lock && !resv.locked);
	assert(!prepared && !applied && !output[0].fence);
	fail_maintenance_alloc = false;
	/* An independent publisher must be able to return from async admission
	 * before releasing the old user. Its worker still obeys that dependency. */
	struct loonggpu_vm_bind_request *producer = request(7, deferred_producer, NULL);
	assert(!loonggpu_vm_bind_async_submit(producer));
	pump(&vm.bind_work);
	assert(!applied && vm.mapping_seq == 1 && !vm.installed_seq);
	modeled_vas[0].gem.obj = &obj;
	modeled_va_count = 1;
	dma_fence_signal(f);
	pump(&vm.bind_work);
	if (deferred_producer) {
		assert(!vm.installed_seq && !applied);
		wait_hook = complete_new_mapping;
	} else {
		assert(vm.installed_seq == 1 && execution_order[0] == 7);
	}
	if (reentry_allocation_failure)
		fail_alloc = alloc_at + reentry_allocation_failure;
	admission_error = reentry_error;
	if (ban_on_reentry)
		loonggpu_vm_ban(&vm);
}

static void internal_wait_admission(void)
{
	for (unsigned mode = 0; mode < 4; mode++) {
		bool previous = mode & 1, reserved = mode & 2;

		for (unsigned scenario = 0; scenario < 8; scenario++) {
			if (reserved && scenario >= 1 && scenario <= 4)
				continue; /* The pressure path never allocates private owners. */
			init();
			struct dma_fence gate = external(), later = external();
			deferred_producer = scenario == 7 ? &later : NULL;
			reentry_allocation_failure = scenario >= 1 && scenario <= 4 ? scenario : 0;
			reentry_error = scenario == 5 ? -EINTR : 0;
			ban_on_reentry = scenario == 6;
			if (previous)
				vm.mapping_fence = dma_fence_get(&gate);
			else
				reserve_input(&resv, &gate);
			/* Make replacement of the pressure generation observable. */
			loonggpu_vm_bind_owners_put(vm.bind_reserve->owners);
			vm.bind_reserve->owners = loonggpu_vm_bind_owners_alloc(1);
			struct loonggpu_vm_bind_request *req = reserved ?
				request_reserved(8, NULL, &output[0]) : request(8, NULL, &output[0]);
			req->ops[0].op = DRM_LOONGGPU_VM_BIND_OP_UNMAP;
			for (unsigned i = 0; i < LOONGGPU_VM_BIND_FENCE_RESERVE; i++) {
				kfree(vm.bind_reserve->fences[i]);
				vm.bind_reserve->fences[i] = NULL;
			}
			fail_maintenance_alloc = true;
			assert(loonggpu_vm_bind_async_submit(req) == LOONGGPU_VM_BIND_ASYNC_FALLBACK);
			assert(req->admission_locked && req->owners->capacity == 1);
			struct loonggpu_vm_bind_owners *old = loonggpu_vm_bind_owners_get(req->owners);
			wait_hook = publish_during_internal_wait;
			int expected = reentry_error ?: (ban_on_reentry ? -ENOENT : 0);
			assert(loonggpu_vm_bind_request_run(req, true) == expected);
			assert(waits == (deferred_producer ? 2u : 1u));
			assert(!vm.bind_admission_lock && !access && !vm.lock && !resv.locked);
			if (expected) {
				assert(!output[0].fence && execution_count == 1 && vm.mapping_seq == 1);
				assert(vm.installed_seq == 1 && old->refs == 2);
			} else {
				assert(req->owners->capacity == 2 && old->refs == 1);
				if (reentry_allocation_failure)
					assert(req->reserve && req->owners == vm.bind_reserve->owners);
				assert(vm.mapping_seq == 2 && vm.installed_seq == 2);
				assert(execution_count == 2 && execution_order[1] == 8);
				assert(output[0].fence && dma_fence_get_status(output[0].fence) == 1);
			}
			loonggpu_vm_bind_request_free(req);
			assert(old->refs == 1);
			loonggpu_vm_bind_owners_put(old);
			admission_error = 0;
			finish();
			assert(gate.refs == 1 && later.refs == 1);
		}
	}
	puts("PASS: internal mapping/EXEC waits permit bind publication and recheck private/reserved capacity, four owner OOM positions, interrupted/banned reentry and a newly pending mapping");
}

static struct dma_fence *fallback_fail_input;
static int fallback_input_error;
static void fail_input_while_waiting(void)
{
	assert(!vm.bind_admission_lock && !vm.lock && !access);
	assert(!hardware_writes && !prepared && !vm.mapping_seq);
	dma_fence_set_error(fallback_fail_input, fallback_input_error);
	dma_fence_signal(fallback_fail_input);
}
static void fallback_late_input_errors(void)
{
	const int errors[] = {-ENOENT, -EAGAIN, -ENOMEM, -ECANCELED};
	for (unsigned timeline = 0; timeline < 2; timeline++) {
		for (unsigned e = 0; e < ARRAY_SIZE(errors); e++) {
			init();
			struct dma_fence earlier = external(), selected = external();
			struct dma_fence sentinel = external();
			output[0].fence = dma_fence_get(&sentinel);
			struct loonggpu_vm_bind_request *req =
				request_reserved(1, &earlier, &output[0]);
			req->ops[0].op = DRM_LOONGGPU_VM_BIND_OP_UNMAP;
			if (timeline) {
				/* Selected payload lifetime is borrowed from its chain;
				 * both are fixture-owned here, as in native capture tests. */
				req->inputs.errors[0] = &selected;
			} else {
				req->inputs.fences[1] = dma_fence_get(&selected);
				req->inputs.count = 2;
			}
			for (unsigned i = 0; i < LOONGGPU_VM_BIND_FENCE_RESERVE; i++) {
				kfree(vm.bind_reserve->fences[i]);
				vm.bind_reserve->fences[i] = NULL;
			}
			fail_maintenance_alloc = true;
			assert(loonggpu_vm_bind_async_submit(req) == LOONGGPU_VM_BIND_ASYNC_FALLBACK);
			assert(req->admission_locked);
			fallback_fail_input = &selected;
			fallback_input_error = errors[e];
			sync_schedule_hook = fail_input_while_waiting;
			assert(loonggpu_vm_bind_request_run(req, true) == errors[e]);
			assert(!earlier.signaled && !earlier.callbacks && !selected.callbacks);
			assert(!vm.banned && !vm.mapping_seq && !vm.installed_seq);
			assert(!hardware_writes && !prepared && output[0].fence == &sentinel);
			assert(!vm.bind_admission_lock && !req->owners);
			loonggpu_vm_bind_request_free(req);
			finish();
			assert(earlier.refs == 1 && selected.refs == 1 && sentinel.refs == 1);
			dma_fence_signal(&earlier); /* no callback may survive request cleanup */
		}
	}
	puts("PASS: fallback wakes on eight late binary/payload errors while older inputs remain pending, preserving outputs/mappings and releasing callbacks/owners");
}

static void large_input_worker(void)
{
	for (unsigned count = 17; count <= 4096; count = 4096) {
		for (unsigned mode = 0; mode < 3; mode++) {
			init();
			struct dma_fence ready = external(), chain = external(), payload = external();
			dma_fence_signal(&ready);
			struct loonggpu_vm_bind_request *req = request(1, NULL, &output[0]);
			assert(!loonggpu_sync_inputs_reserve(&req->inputs, count));
			for (unsigned i = 0; i < count - 1; i++)
				loonggpu_sync_inputs_append(&req->inputs, dma_fence_get(&ready), &ready);
			loonggpu_sync_inputs_append(&req->inputs, dma_fence_get(&chain), &payload);
			assert(!loonggpu_vm_bind_async_submit(req));
			pump(&vm.bind_work);
			assert(!hardware_writes && payload.callbacks && !freed);
			if (mode == 2) {
				vm.banned = true;
				assert(!loonggpu_vm_bind_drain(&vm));
				assert(output[0].fence->error == -ECANCELED);
			} else {
				if (mode) dma_fence_set_error(&payload, -ENOENT);
				dma_fence_signal(&payload);
				pump(&vm.bind_work);
				if (!mode) {
					assert(!hardware_writes && chain.callbacks && !freed);
					dma_fence_signal(&chain);
					pump(&vm.bind_work);
				}
				assert(hardware_writes == !mode && freed == 1);
				assert(dma_fence_get_status(output[0].fence) == (mode ? -ENOENT : 1));
			}
			assert(!chain.callbacks && !payload.callbacks);
			finish();
			assert(ready.refs == 1 && chain.refs == 1 && payload.refs == 1);
		}
		if (count == 4096) break;
	}
	puts("PASS: async worker retains 17/4096 exact inputs through overflow payload/chain success, late error and close cancellation");
}

static void captured_nonempty_fifo(void)
{
	init();
	struct dma_fence gate = external();
	reserve_input(&resv, &gate);
	struct loonggpu_fpriv fpriv = {.vm = &vm};
	struct drm_file file = {.driver_priv = &fpriv};
	struct loonggpu_vm_bind_request *req[3];
	for (unsigned int i = 0; i < 3; i++) {
		struct drm_loonggpu_vm_bind_op op = {.op = i == 2 ? DRM_LOONGGPU_VM_BIND_OP_UNMAP :
			i == 0 ? DRM_LOONGGPU_VM_BIND_OP_REPLACE : DRM_LOONGGPU_VM_BIND_OP_MAP,
			.value = i + 1, .addr = 4096 * i, .range = 4096};
		struct drm_loonggpu_vm_bind args = {.op_count = 1, .ops = (uintptr_t)&op};
		assert(!loonggpu_vm_bind_request_capture(&dev, &file, &args, &req[i]));
		assert(!req[i]->reserve && !req[i]->owners && !vm.bind_reserve->busy);
		memset(&op, 0xa5, sizeof(op));
		assert(!loonggpu_vm_bind_async_submit(req[i]));
		assert(!vm.bind_admission_lock && req[i]->owners);
		assert(req[i]->ops[0].value == i + 1 && req[i]->txn.batch);
		for (unsigned int j = 0; j < i; j++) {
			assert(req[i] != req[j] && req[i]->owners != req[j]->owners);
			assert(req[i]->txn.batch != req[j]->txn.batch);
			assert(req[i]->owners->retained != req[j]->owners->retained);
		}
		pump(&vm.bind_work);
		assert(!freed && !vm.installed_seq && vm.bind_inflight == i + 1);
	}
	assert(vm.mapping_seq == 3 && gate.callbacks && captured_gem_refs == 2);
	dma_fence_signal(&gate);
	pump(&vm.bind_work);
	assert(freed == 3 && vm.installed_seq == 3 && !vm.bind_inflight);
	assert(execution_count == 3 && execution_order[0] == 1 && execution_order[1] == 2 && execution_order[2] == 3);
	assert(!captured_gem_refs && vm.gpuvm.refs == 1 && !vm.bind_admission_lock);
	finish();
	assert(gate.refs == 1);
	puts("PASS: three actual nonempty captures publish before prior EXEC/retirement, own distinct arrays, and execute/retire FIFO");
}


static void fanin_late_errors(void)
{
	const int errors[] = {-ENOENT, -EAGAIN, -ENOMEM, -E2BIG, -ETIME};
	const unsigned counts[] = {2, 17, 4096};

	for (unsigned c = 0; c < ARRAY_SIZE(counts); c++)
	for (unsigned source = 0; source < 4; source++)
	for (unsigned e = 0; e < ARRAY_SIZE(errors); e++) {
		struct dma_fence first = external(), later = external(), payload = external();
		struct dma_fence previous = external(), user = external(), ready = external();
		struct dma_fence *failed = source == 0 ? &later : source == 1 ? &payload :
					   source == 2 ? &previous : &user;
		struct loonggpu_vm_bind_request *req;

		init();
		ready.signaled = true;
		vm.mapping_fence = dma_fence_get(&previous);
		reserve_input(&resv, &first);
		reserve_input(&resv, &user);
		req = request(19, NULL, &output[0]);
		assert(!loonggpu_sync_inputs_reserve(&req->inputs, counts[c]));
		loonggpu_sync_inputs_append(&req->inputs, dma_fence_get(&first), &first);
		for (unsigned i = 1; i + 1 < counts[c]; i++)
			loonggpu_sync_inputs_append(&req->inputs, dma_fence_get(&ready), &ready);
		loonggpu_sync_inputs_append(&req->inputs, dma_fence_get(&later), &payload);
		assert(!loonggpu_vm_bind_async_submit(req));
		submit(20, NULL, 1);
		pump(&vm.bind_work);
		assert(first.callbacks && later.callbacks && payload.callbacks &&
		       previous.callbacks && user.callbacks && !applied && !waits);
		dma_fence_set_error(failed, errors[e]);
		dma_fence_signal(failed);
		assert(vm.bind_work.queued);
		pump(&vm.bind_work);
		assert(!first.signaled && !first.callbacks && !later.callbacks &&
		       !payload.callbacks && !previous.callbacks && !user.callbacks);
		assert(output[0].fence->error == errors[e] && output[1].fence->error == -ECANCELED);
		assert(vm.banned && !hardware_writes && !vm.installed_seq &&
		       discarded == 2 && retired == 2 && freed == 2 && !waits);
		assert(!loonggpu_vm_bind_drain(&vm));
		dma_fence_signal(&first); dma_fence_signal(&later); dma_fence_signal(&payload);
		dma_fence_signal(&previous); dma_fence_signal(&user);
		assert(!vm.bind_work.queued);
		finish();
		assert(first.refs == 1 && later.refs == 1 && payload.refs == 1 &&
		       previous.refs == 1 && user.refs == 1 && ready.refs == 1);
	}
	puts("PASS: 60 late errors from binary/payload/previous/EXEC wake 2/17/4096-input workers behind pending peers, fail descendants and detach all references");
}

static void fanin_user_wait_storage(void)
{
	for (unsigned unmap = 0; unmap < 2; unmap++) {
		struct dma_fence gates[5];
		init();
		for (unsigned i = 0; i < ARRAY_SIZE(gates); i++) {
			gates[i] = external(); reserve_input(&resv, &gates[i]);
		}
		struct loonggpu_vm_bind_request *req = request(43, NULL, &output[0]);
		req->ops[0].op = unmap ? DRM_LOONGGPU_VM_BIND_OP_UNMAP : DRM_LOONGGPU_VM_BIND_OP_REPLACE;
		fail_user_wait_bytes = 5 * sizeof(struct loonggpu_sync_wait_cb);
		assert(loonggpu_vm_bind_async_submit(req) ==
		       (unmap ? LOONGGPU_VM_BIND_ASYNC_FALLBACK : -ENOMEM));
		assert(!vm.mapping_seq && !vm.mapping_fence && !prepared &&
		       !output[0].fence && !vm.bind_work.queued && !vm.banned);
		loonggpu_vm_bind_request_free(req);
		finish();
		for (unsigned i = 0; i < ARRAY_SIZE(gates); i++)
			assert(gates[i].refs == 1 && !gates[i].callbacks);
	}
	puts("PASS: old-EXEC callback allocation failure preserves publication/mappings and selects pure-UNMAP fallback only");

	init();
	for (unsigned cycle = 0; cycle < 2; cycle++) {
		fail_user_wait_bytes = 0;
		struct dma_fence gate = external();
		reserve_input(&resv, &gate);
		struct loonggpu_vm_bind_request *req = request_reserved(51 + cycle, NULL, &output[cycle]);
		req->ops[0].op = DRM_LOONGGPU_VM_BIND_OP_UNMAP;
		fail_user_wait_bytes = sizeof(struct loonggpu_sync_wait_cb);
		assert(!loonggpu_vm_bind_async_submit(req));
		assert(req->async->user_waits_reserved &&
		       req->async->user_waits == vm.bind_reserve->user_waits);
		pump(&vm.bind_work); assert(gate.callbacks && !gate.signaled);
		dma_fence_signal(&gate); pump(&vm.bind_work);
		assert(output[cycle].fence->signaled && !gate.callbacks && !vm.bind_reserve->user_waits[0].fence);
		dma_fence_put(resv.fences[--resv.count]);
		assert(gate.refs == 1);
	}
	finish();
	puts("PASS: reserved old-EXEC callbacks need no new allocation and are cleared before pressure-slot reuse");
}

static struct loonggpu_vm_bind_request *growing_req;
static struct loonggpu_vm_bind_owners *growing_old_owners;
static struct dma_fence *growing_fences, *growing_input;
static unsigned growing_mode, growing_calls;
static void alter_users_during_growth(void)
{
	assert(!access && !allocation_locks && !vm.bind_admission_lock && !vm.lock && !resv.locked);
	assert(!active_exec_contexts && !prepared && !vm.mapping_seq && !output[0].fence);
	assert(!growing_req->async->user_count && !growing_req->async->previous &&
	       !growing_req->async->dependencies_armed);
	growing_calls++;
	if (growing_calls == 2) {
		assert(growing_mode == 9 && growing_req->async->user_capacity == 7);
		fail_alloc = alloc_at + 1; /* New wait array fails; old arrays must survive. */
		return;
	}
	if (growing_mode == 0 || growing_mode == 9) {
		reserve_input(&resv, &growing_fences[7]);
		if (growing_mode == 9) {
			grow_hook_bytes = 14 * sizeof(struct loonggpu_sync_wait_cb);
			grow_alloc_hook = alter_users_during_growth;
		}
	}
	if (growing_mode == 1) {
		while (resv.count) dma_fence_put(resv.fences[--resv.count]);
		reserve_input(&resv, &growing_fences[7]);
	}
	if (growing_mode == 2) {
		dma_fence_set_error(&growing_fences[6], -ENOMEM);
		dma_fence_signal(&growing_fences[6]);
	}
	if (growing_mode == 3) {
		dma_fence_set_error(growing_input, -EIO); dma_fence_signal(growing_input);
	}
	if (growing_mode == 4) vm.banned = true;
	if (growing_mode == 5) reset_error = -EBUSY;
	if (growing_mode == 6) admission_error = -EINTR;
	if (growing_mode == 7) {
		growing_old_owners = loonggpu_vm_bind_owners_get(growing_req->owners);
		struct loonggpu_vm_bind_request *producer = request(90, NULL, &output[1]);
		producer->ops[0].op = DRM_LOONGGPU_VM_BIND_OP_MAP;
		assert(!loonggpu_vm_bind_async_submit(producer));
		modeled_vas[0].gem.obj = modeled_vas[1].gem.obj = &obj;
		modeled_va_count = 2;
	}
	if (growing_mode == 8) fail_alloc = alloc_at + 1;
}

static void user_snapshot_growth_cases(void)
{
	for (unsigned unmap = 0; unmap < 3; unmap++)
	for (growing_mode = 0; growing_mode < 10; growing_mode++) {
		init();
		struct dma_fence gates[8], input = external();
		for (unsigned i = 0; i < ARRAY_SIZE(gates); i++) {
			gates[i] = external();
			if (i < 7) reserve_input(&resv, &gates[i]);
		}
		struct loonggpu_vm_bind_request *req = request(unmap == 2 ? 0 : 77, &input, &output[0]);
		if (req->op_count) req->ops[0].op = unmap ? DRM_LOONGGPU_VM_BIND_OP_UNMAP : DRM_LOONGGPU_VM_BIND_OP_REPLACE;
		growing_req = req; growing_fences = gates; growing_input = &input;
		growing_calls = 0; growing_old_owners = NULL;
		grow_hook_bytes = 7 * sizeof(struct loonggpu_sync_wait_cb);
		grow_alloc_hook = alter_users_during_growth;
		int expected = growing_mode == 2 ? -ENOMEM : growing_mode == 3 ? -EIO :
			growing_mode == 4 ? -ENOENT : growing_mode == 5 ? -EBUSY :
			growing_mode == 6 ? -EINTR : growing_mode >= 8 ?
			(unmap ? LOONGGPU_VM_BIND_ASYNC_FALLBACK : -ENOMEM) : 0;
		assert(loonggpu_vm_bind_async_submit(req) == expected);
		assert(growing_calls == (growing_mode == 9 ? 2u : 1u));
		assert(!waits && !hardware_writes && !access && !resv.locked);
		fail_alloc = admission_error = reset_error = 0;
		if (expected) {
			assert(!prepared && !vm.mapping_seq && !vm.mapping_fence && !output[0].fence);
			if (growing_mode == 9 && !unmap)
				assert(req->async->user_capacity == 7 && req->async->users && req->async->user_waits);
			loonggpu_vm_bind_request_free(req);
		} else {
			assert(req->async->user_count == (growing_mode == 0 ? 8u : growing_mode == 1 ? 1u : 7u));
			assert(req->async->user_capacity == (growing_mode == 0 ? 14u : 7u));
			if (growing_mode == 7) {
				if (req->op_count) {
					assert(req->owners != growing_old_owners && req->owners->capacity == 3 + !unmap);
					assert(req->async->exec.objects == req->owners->relock_objects);
				} else {
					assert(!req->owners && !growing_old_owners);
					assert(req->async->exec.objects == req->barrier_relock);
				}
				assert(req->async->previous == output[1].fence && vm.mapping_seq == 2);
				loonggpu_vm_bind_owners_put(growing_old_owners);
			}
			pump(&vm.bind_work);
			assert(!output[0].fence->signaled);
			for (unsigned i = 0; i < ARRAY_SIZE(gates); i++) dma_fence_signal(&gates[i]);
			dma_fence_signal(&input); pump(&vm.bind_work);
			assert(dma_fence_get_status(output[0].fence) == 1 && vm.installed == (unmap == 2 ? (growing_mode == 7 ? 90u : 0u) : 77u));
			if (growing_mode == 7) assert(execution_order[0] == 90 &&
				(unmap == 2 ? execution_count == 1 : execution_order[1] == 77));
		}
		finish();
		assert(input.refs == 1);
		for (unsigned i = 0; i < ARRAY_SIZE(gates); i++) assert(gates[i].refs == 1 && !gates[i].callbacks);
	}
	puts("PASS: 30 lock-free dependency-growth interleavings rescan additions/replacements/errors, ban and admission/reset failures, preserve arrays on OOM, and rebind tracking after an intervening MAP/owner growth");
}

static void barrier_error_order(void)
{
	init();
	struct dma_fence gate = external();
	submit(0, &gate, 0);
	submit(0, NULL, 1);
	pump(&vm.bind_work);
	assert(!output[0].fence->signaled && !output[1].fence->signaled);
	dma_fence_set_error(&gate, -ENOENT);
	dma_fence_signal(&gate);
	pump(&vm.bind_work);
	assert(vm.banned && !applied && !hardware_writes);
	assert(output[0].fence->error == -ENOENT && output[1].fence->error == -ECANCELED);
	finish();
	assert(gate.refs == 1 && !gate.callbacks);
	puts("PASS: zero-op late input error remains exact on its request and cancels the ordered descendant without PTE writes");
}

static void reserved_exec_api_cases(void)
{
	for (int kind = 0; kind < 5; kind++)
	for (int oom = 0; oom < 2; oom++)
	for (int failure = 0; failure < 3; failure++) {
		init();
		struct loonggpu_vm_bind_request *req = kind == 0 ?
			request_reserved(301, NULL, &output[0]) : request(kind == 4 ? 0 : 301, NULL, &output[0]);
		if (req->op_count) req->ops[0].op = kind < 2 ? DRM_LOONGGPU_VM_BIND_OP_UNMAP :
			kind == 2 ? DRM_LOONGGPU_VM_BIND_OP_MAP : DRM_LOONGGPU_VM_BIND_OP_REPLACE;
		require_unlocked_exec_init = true;
		fail_exec_init = oom;
		if (failure == 1) reset_error = -EBUSY;
		if (failure == 2) lock_error = -EINTR;
		assert(loonggpu_vm_bind_async_submit(req) ==
		       (failure == 1 ? -EBUSY : failure == 2 ? -EINTR : 0));
		assert(req->async->exec_ready && req->async->exec_reserved);
		assert(req->async->exec.objects == (req->owners ? req->owners->relock_objects : req->barrier_relock));
		assert(active_exec_contexts == 1); /* Admission context already ended. */
		if (failure) {
			assert(!output[0].fence && !vm.mapping_seq);
			loonggpu_vm_bind_request_free(req);
		} else {
			pump(&vm.bind_work);
			assert(vm.installed == (kind == 4 ? 0u : 301u) && dma_fence_get_status(output[0].fence) == 1);
		}
		assert(!active_exec_contexts);
		fail_exec_init = require_unlocked_exec_init = false;
		reset_error = lock_error = 0;
		finish();
	}
	puts("PASS: reserved admission and worker exec use public initialization outside locks; optional OOM/reset/lock failures preserve exact context cleanup");
}

static void additive_map_progress(void)
{
	for (unsigned sync = 0; sync < 2; sync++) {
		for (unsigned failure = 0; failure < 3; failure++) {
			struct dma_fence old = external();
			struct loonggpu_vm_bind_request *req;
			struct loonggpu_vm_exec_state state = {0};

			init();
			vm.mapping_seq = vm.installed_seq = (1ull << 32) + 7;
			vm.last_destructive_seq = vm.installed_seq;
			reserve_input(&resv, &old);
			down_read(&vm.lock);
			loonggpu_vm_exec_capture(&vm, &state);
			up_read(&vm.lock);
			req = request(17, NULL, &output[0]);
			req->ops[0].op = DRM_LOONGGPU_VM_BIND_OP_MAP;
			prepare_error = failure == 1 ? -ENOMEM : 0;
			apply_error = failure == 2 ? -EIO : 0;
			int ret = sync ? loonggpu_vm_bind_request_run(req, true) :
				loonggpu_vm_bind_async_submit(req);
			assert(ret == (failure == 1 ? -ENOMEM : sync && failure == 2 ? -EIO : 0));
			if (sync || ret)
				loonggpu_vm_bind_request_free(req);
			else
				pump(&vm.bind_work);
			assert(!old.signaled && !old.callbacks && !waits);
			assert(vm.last_destructive_seq == state.mapping_seq);
			assert(vm.installed_seq == state.mapping_seq + !failure);
			if (!failure) {
				assert(output[0].fence->signaled && !captured_view_status(&state));
				/* A later destructive installation must still reject this view. */
				vm.last_destructive_seq = vm.installed_seq;
				assert(captured_view_status(&state) == -ESTALE);
			}
			if (!sync && failure == 2)
				assert(vm.banned && dma_fence_get_status(output[0].fence) == -EIO);
			dma_fence_put(state.update);
			dma_fence_signal(&old);
			finish();
			assert(old.refs == 1);
		}
	}
	puts("PASS: synchronous/async MAP bypasses queued EXEC, preserves 64-bit old view, and failed preparation/install never advances compatibility floor");

	for (unsigned shape = 0; shape < 3; shape++) {
		struct dma_fence old = external();
		struct loonggpu_vm_exec_state state = {0}, newer = {0};
		init();
		reserve_input(&resv, &old);
		down_read(&vm.lock);
		loonggpu_vm_exec_capture(&vm, &state);
		up_read(&vm.lock);
		struct loonggpu_vm_bind_request *req = request(shape ? 19 : 0, NULL, &output[0]);
		if (shape == 2) {
			/* A MAP followed by UNMAP is destructive, including the final op. */
			kfree(req->ops);
			req->ops = kcalloc(2, sizeof(*req->ops), 0);
			assert(req->ops);
			req->op_count = 2;
			req->ops[0].op = DRM_LOONGGPU_VM_BIND_OP_MAP;
			req->ops[0].value = 19;
			req->ops[1].op = DRM_LOONGGPU_VM_BIND_OP_UNMAP;
		}
		assert(!loonggpu_vm_bind_async_submit(req));
		down_read(&vm.lock);
		loonggpu_vm_exec_capture(&vm, &newer);
		up_read(&vm.lock);
		req = request(23, NULL, &output[1]);
		req->ops[0].op = DRM_LOONGGPU_VM_BIND_OP_MAP;
		assert(!loonggpu_vm_bind_async_submit(req));
		pump(&vm.bind_work);
		assert(!vm.installed_seq && !output[1].fence->signaled);
		assert(!captured_view_status(&state));
		dma_fence_signal(&old);
		pump(&vm.bind_work);
		assert(vm.installed_seq == 2 && output[1].fence->signaled);
		assert(vm.last_destructive_seq == (shape ? 1 : 0));
		assert(captured_view_status(&state) == (shape ? -ESTALE : 0));
		assert(!captured_view_status(&newer));
		dma_fence_put(state.update);
		dma_fence_put(newer.update);
		finish();
		assert(old.refs == 1);
	}
	puts("PASS: MAP retains previous barrier/REPLACE/mixed bind; only destructive installation invalidates older views");
}

static unsigned hardware_mode;
static struct dma_fence *hardware_successor;
static void complete_hardware_unlocked(struct dma_fence *f)
{
	assert(!access && !vm.lock && !vm.pt_lock && !resv.locked &&
	       !vm.bind_admission_lock && !active_exec_contexts);
	assert(!prepared && !applied && !vm.mapping_seq);
	if (hardware_mode == 1) dma_fence_set_error(f, -EIO);
	if (hardware_mode == 2) return;
	if (hardware_mode == 4) reset_error = -EBUSY;
	dma_fence_signal(f);
	if (hardware_mode == 3 && hw_waits == 1) {
		/* A newly emitted consumer during the unlocked wait must be rescanned. */
		dma_fence_put(vm.last_use[0]);
		vm.last_use[0] = dma_fence_get(hardware_successor);
	}
}

static void hardware_wait_progress(void)
{
	for (hardware_mode = 0; hardware_mode < 5; hardware_mode++) {
		struct dma_fence first = external(), second = external();
		init();
		vm.last_use[0] = dma_fence_get(&first);
		hardware_successor = &second;
		hw_wait_hook = complete_hardware_unlocked;
		hw_timeout = hardware_mode == 2;
		struct loonggpu_vm_bind_request *req = request(31, NULL, &output[0]);
		req->ops[0].op = DRM_LOONGGPU_VM_BIND_OP_MAP;
		int expected = hardware_mode == 1 ? -EIO : hardware_mode == 2 ? -ETIMEDOUT :
			hardware_mode == 4 ? -EBUSY : 0;
		assert(loonggpu_vm_bind_request_run(req, true) == expected);
		assert(hw_waits == (hardware_mode == 3 ? 2 : 1));
		assert(applied == !expected && vm.installed_seq == !expected);
		assert(vm.banned == (hardware_mode == 1));
		assert(!access && !vm.lock && !vm.pt_lock && !resv.locked);
		reset_error = 0;
		loonggpu_vm_bind_request_free(req);
		finish();
		assert(first.refs == 1 && second.refs == 1);
	}
	puts("PASS: synchronous hardware waits drop all locks/admission, rescan a newer user, and preserve error/timeout/reset refusal without edits");

	for (unsigned scenario = 0; scenario < 7; scenario++) {
		struct dma_fence first = external(), other = external();
		init();
		vm.last_use[0] = dma_fence_get(&first);
		vm.last_use[1] = dma_fence_get(&other);
		struct loonggpu_vm_bind_request *req = request(41, NULL, &output[0]);
		req->ops[0].op = DRM_LOONGGPU_VM_BIND_OP_MAP;
		assert(!loonggpu_vm_bind_async_submit(req));
		if (scenario == 6) {
			dma_fence_signal(&other);
			signal_during_add = &first;
		}
		pump(&vm.bind_work);
		if (scenario == 6) {
			assert(applied == 1 && !vm.bind_work.queued && !first.callbacks);
			finish();
			assert(first.refs == 1 && other.refs == 1);
			continue;
		}
		assert(first.callbacks && !applied && !hw_waits && !freed);
		assert(!access && !vm.lock && !vm.pt_lock && !resv.locked);
		assert(vm.bind_work.delay == 20 && active_exec_contexts == 1);
		if (scenario == 0) {
			dma_fence_signal(&first); pump(&vm.bind_work);
			assert(other.callbacks && !applied);
			dma_fence_signal(&other); pump(&vm.bind_work);
			assert(applied == 1 && vm.installed_seq == 1);
		} else if (scenario == 1) {
			/* A later engine error must not hide behind the first fence. */
			dma_fence_set_error(&other, -EIO); dma_fence_signal(&other);
			flush_delayed_work(&vm.bind_work);
			assert(vm.banned && dma_fence_get_status(output[0].fence) == -EIO);
		} else if (scenario == 2) {
			jiffies = 2000; flush_delayed_work(&vm.bind_work);
			assert(vm.banned && dma_fence_get_status(output[0].fence) == -ETIMEDOUT);
		} else if (scenario == 3) {
			vm.banned = true;
			assert(!loonggpu_vm_bind_drain(&vm));
			assert(dma_fence_get_status(output[0].fence) == -ECANCELED);
		} else if (scenario == 4) {
			reset_error = -EBUSY; dma_fence_signal(&first); pump(&vm.bind_work);
			assert(!vm.banned && !applied && !first.callbacks);
			reset_error = 0; dma_fence_signal(&other); flush_delayed_work(&vm.bind_work);
			assert(applied == 1 && vm.installed_seq == 1);
		} else {
			/* Completion may race callback registration at the deadline. */
			dma_fence_signal(&first); dma_fence_signal(&other);
			jiffies = 2001; pump(&vm.bind_work);
			assert(applied == 1 && !vm.banned);
		}
		assert(!first.callbacks && !other.callbacks && !active_exec_contexts);
		assert(!hw_waits && !access && !vm.lock && !vm.pt_lock && !resv.locked);
		assert(applied == (scenario == 0 || scenario == 4 || scenario == 5));
		finish();
		assert(first.refs == 1 && other.refs == 1);
	}
	puts("PASS: async emitted-user callbacks/rescans release runtime locks, preserve prepaid exec state, handle other-engine error/deadline/close/PM and detach references");
}


static void install_yield_cases(void)
{
	for (unsigned mode = 0; mode < 9; mode++) {
		init();
		struct dma_fence gate = external();
		install_gate = &gate;
		submit(31, NULL, 0);
		struct loonggpu_vm_bind_async *a = list_first_entry_or_null(
			&vm.bind_pending, struct loonggpu_vm_bind_async, node);
		void *storage = a->exec.objects;
		fail_exec_init = true; /* Resume works even if optional public init fails. */
		pump(&vm.bind_work);
		assert(applied == 1 && !freed && !vm.installed_seq && !output[0].fence->signaled);
		assert(!access && !vm.lock && !resv.locked && !waits);
		assert(a->exec_ready && a->exec.objects == storage && gate.callbacks);
		assert(a->req->txn.pt_applied && !a->exec.num_objects);
		unsigned long deadline = a->install_deadline;
		jiffies += 50;
		flush_delayed_work(&vm.bind_work);
		assert(applied == 1 && !freed && a->install_deadline == deadline);
		if (mode == 1 || mode == 8) dma_fence_set_error(&gate, -EIO);
		if (mode == 7) dma_fence_set_error(&gate, -EAGAIN);
		if (mode == 2) vm.banned = true;
		if (mode == 3) jiffies = deadline;
		if (mode == 4) {
			/* Rebuild gets a fresh wait budget but must not replay PTEs. */
			dev.vmid_gen++;
			jiffies = deadline + 100;
			flush_delayed_work(&vm.bind_work);
			assert(!freed && a->install_deadline == jiffies + 200 && applied == 1);
		}
		if (mode == 5) {
			reset_error = -EBUSY;
			flush_delayed_work(&vm.bind_work);
			assert(!freed && !access && !vm.lock && !resv.locked);
			reset_error = 0;
		}
		if (mode == 6) {
			/* The owned dependency error survives removal from the source. */
			dma_fence_set_error(&gate, -EIO);
			install_gate = NULL;
		}
		if (mode != 2 && mode != 3) dma_fence_signal(&gate);
		if (mode == 8) {
			reset_error = -EBUSY;
			flush_delayed_work(&vm.bind_work);
			assert(!freed && a->resume_error == -EIO);
			install_gate = NULL; reset_error = 0;
		}
		flush_delayed_work(&vm.bind_work);
		if (mode == 2 || mode == 3) {
			assert(!freed && !output[0].fence->signaled);
			dma_fence_signal(&gate);
			pump(&vm.bind_work);
		}
		int expected = mode == 7 ? -EAGAIN : mode == 1 || mode == 6 || mode == 8 ? -EIO : mode == 2 ?
			-ECANCELED : mode == 3 ? -ETIMEDOUT : 1;
		assert(dma_fence_get_status(output[0].fence) == expected);
		assert(freed == 1 && applied == 1 && !gate.callbacks && !waits);
		assert(vm.installed_seq == (expected == 1) && discarded == (expected < 0));
		fail_exec_init = false; install_gate = NULL;
		finish(); assert(gate.refs == 1);
	}
	init(); install_capacity = 1;
	submit(44, NULL, 0); pump(&vm.bind_work);
	assert(applied == 1 && !freed && !access && !vm.lock && !resv.locked);
	jiffies += 40; flush_delayed_work(&vm.bind_work);
	assert(applied == 1 && !freed);
	install_capacity = 0; flush_delayed_work(&vm.bind_work);
	assert(freed == 1 && applied == 1 && vm.installed_seq == 1);
	finish();
	for (unsigned unmap = 0; unmap < 2; unmap++) {
		init(); install_needs_raw = true;
		struct loonggpu_vm_bind_request *req = request(55, NULL, &output[0]);
		req->ops[0].op = unmap ? DRM_LOONGGPU_VM_BIND_OP_UNMAP : DRM_LOONGGPU_VM_BIND_OP_MAP;
		assert(!loonggpu_vm_bind_async_submit(req));
		pump(&vm.bind_work);
		assert(req->async->needs_fence && !req->txn.prepared_fence && applied == 1);
		assert(!access && !vm.lock && !resv.locked && !freed);
		fail_maintenance_alloc = true;
		flush_delayed_work(&vm.bind_work);
		assert(freed == 1 && applied == 1);
		assert(dma_fence_get_status(output[0].fence) == (unmap ? 1 : -ENOMEM));
		fail_maintenance_alloc = false; install_needs_raw = false;
		finish();
	}
	puts("PASS: async installation yields all runtime locks, preserves prepaid tracking under OOM, never replays PTEs, handles completion/error/close/deadline/reset/capacity and replenishes only requested raw storage with UNMAP reserve");
}

static void release_withdraw_on_sleep(void)
{
	assert(!vm.lock && !vm.pt_lock && !resv.locked && !access);
	if (jiffies >= 5) dma_fence_signal(withdraw_gate);
}

static void withdrawal_step_cases(void)
{
	for (unsigned int mode = 0; mode < 10; mode++) {
		init();
		struct dma_fence input = external(), gate = external();
		withdraw_gate = &gate;
		submit(61, &input, 0);
		submit(62, NULL, 1);
		pump(&vm.bind_work);
		dma_fence_set_error(&input, -ETIME);
		dma_fence_signal(&input);
		pump(&vm.bind_work);
		struct loonggpu_vm_bind_async *a = list_first_entry_or_null(
			&vm.bind_pending, struct loonggpu_vm_bind_async, node);
		assert(a && a->retiring && a->retire_error == -ETIME);
		assert(!freed && !discarded && withdraw_clears == 1 && !applied);
		assert(!output[0].fence->signaled && !output[1].fence->signaled);
		assert(!access && !vm.lock && !resv.locked && !a->exec.num_objects);
		assert(gate.callbacks && a->hardware == &gate && !waits);
		unsigned long deadline = a->install_deadline;
		void *storage = a->exec.objects;
		fail_exec_init = true;
		jiffies += 30; dev.vmid_gen++;
		flush_delayed_work(&vm.bind_work);
		assert(a->install_deadline == deadline && a->exec.objects == storage);
		assert(withdraw_clears == 1 && !freed);
		if (mode == 0 || mode == 4) {
			if (mode == 4) { withdraw_need_raw = true; kfree(a->abort_fence); a->abort_fence = NULL; }
			dma_fence_signal(&gate); pump(&vm.bind_work);
			if (mode == 4) flush_delayed_work(&vm.bind_work);
		} else if (mode == 1) {
			dma_fence_set_error(&gate, -EIO); dma_fence_signal(&gate);
			withdraw_gate = NULL; /* The owned old error must survive source replacement. */
			pump(&vm.bind_work);
		} else if (mode == 2) {
			jiffies = deadline; flush_delayed_work(&vm.bind_work);
		} else if (mode == 3) {
			/* drain drives yielding retirement without changing the public error. */
			jiffies = 0; sleep_hook = release_withdraw_on_sleep;
			assert(!loonggpu_vm_bind_drain(&vm)); sleep_hook = NULL;
		} else if (mode == 5) {
			reset_error = -ENODEV; flush_delayed_work(&vm.bind_work); reset_error = 0;
		} else if (mode == 6) {
			relock_error = -EDEADLK; flush_delayed_work(&vm.bind_work);
			assert(dma_fence_get_status(output[0].fence) == -EDEADLK);
			assert(!freed && loonggpu_vm_bind_drain(&vm) == -EBUSY);
			/* Existing fixture handles retained-request disposal; no production retry. */
			relock_error = 0; fail_exec_init = false;
			for (struct list_head *n = vm.bind_pending.next; n != &vm.bind_pending; n = n->next) {
				struct loonggpu_vm_bind_async *p = container_of(n, struct loonggpu_vm_bind_async, node);
				if (!p->exec_ready) assert(!loonggpu_vm_bind_relock_init(p->req, p->req->txn.resv_count));
			}
			dma_fence_signal(&gate); loonggpu_vm_bind_wake(&vm); pump(&vm.bind_work);
		} else if (mode == 7) {
			withdraw_capacity = 1; dma_fence_signal(&gate); pump(&vm.bind_work);
			assert(!freed && !gate.callbacks);
			withdraw_capacity = 0; flush_delayed_work(&vm.bind_work);
		} else if (mode == 8) {
			dma_fence_set_error(&gate, -ENOBUFS); dma_fence_signal(&gate); pump(&vm.bind_work);
		} else {
			withdraw_need_raw = true; kfree(a->abort_fence); a->abort_fence = NULL;
			dma_fence_signal(&gate); pump(&vm.bind_work);
			fail_maintenance_alloc = true; flush_delayed_work(&vm.bind_work); fail_maintenance_alloc = false;
		}
		/* Descendants may require their own allocation step in this model. */
		if (!list_empty(&vm.bind_pending)) flush_delayed_work(&vm.bind_work);
		assert(freed == 2 && retired == 2 && !applied && !waits);
		assert(!gate.callbacks && !input.callbacks && !active_exec_contexts);
		if (mode != 6) assert(dma_fence_get_status(output[0].fence) == -ETIME);
		assert(dma_fence_get_status(output[1].fence) < 0 && !vm.installed_seq);
		if (mode == 1 || mode == 2 || mode == 5 || mode == 8 || mode == 9)
			assert(withdraw_quarantines);
		fail_exec_init = false; withdraw_gate = NULL; withdraw_need_raw = false;
		finish(); assert(input.refs == 1 && gate.refs == 1);
	}
	puts("PASS: failed-bind withdrawal yields with exact dependency, original errno, prepaid storage, fixed deadline, successor ordering and drain/PM/relock/error ownership");
}

static void resume_on_sleep(void)
{
	assert(!vm.lock && !vm.pt_lock && !resv.locked && !access);
	if (jiffies >= 5) reset_error = 0;
}

static void withdrawal_pm_cases(void)
{
	for (unsigned mode = 0; mode < 6; mode++) {
		init();
		struct dma_fence input = external(), gate = external();
		submit(71, &input, 0);
		submit(72, NULL, 1);
		pump(&vm.bind_work);
		if (mode < 2) {
			/* Failure is observed before PM denial; close must not erase it. */
			reset_error = -EBUSY;
			dma_fence_set_error(&input, -ENOENT); dma_fence_signal(&input);
			pump(&vm.bind_work);
			assert(!freed && !vm.banned);
		} else if (mode == 2) {
			withdraw_gate = &gate;
			dma_fence_set_error(&input, -ENOENT); dma_fence_signal(&input);
			pump(&vm.bind_work);
			assert(vm.banned && !freed && withdraw_clears == 1);
			reset_error = -EBUSY;
		} else {
			reset_error = -EBUSY;
		}
		vm.banned = true;
		loonggpu_vm_bind_wake(&vm); pump(&vm.bind_work);
		assert(!freed && !discarded && !output[0].fence->signaled);
		assert(!access && !vm.lock && !vm.pt_lock && !resv.locked);
		if (mode == 0 || mode == 2 || mode == 3) {
			if (mode == 2) dma_fence_signal(&gate);
			sleep_hook = resume_on_sleep;
			assert(!loonggpu_vm_bind_drain(&vm));
			sleep_hook = NULL;
			assert(!withdraw_quarantines && !vm.rollback_failed);
			assert(jiffies < 100 && !waits);
		} else if (mode == 1 || mode == 4) {
			/* Repeated PM denial cannot extend its fixed cancellation budget. */
			assert(!loonggpu_vm_bind_drain(&vm));
			assert(jiffies >= 2000 && jiffies < 2100);
			assert(vm.rollback_failed && withdraw_quarantines == 2);
		} else {
			reset_error = -ENODEV; flush_delayed_work(&vm.bind_work);
			assert(vm.rollback_failed && withdraw_quarantines == 2 && !jiffies);
		}
		assert(freed == 2 && retired == 2 && !applied && !waits);
		assert(dma_fence_get_status(output[0].fence) == (mode < 3 ? -ENOENT : -ECANCELED));
		assert(dma_fence_get_status(output[1].fence) == -ECANCELED);
		assert(!input.callbacks && !gate.callbacks);
		if (mode >= 3) assert(!input.signaled);
		reset_error = 0; withdraw_gate = NULL;
		finish(); assert(input.refs == 1 && gate.refs == 1);
	}
	puts("PASS: PM denial defers banned withdrawal without locks; original errors survive close; bounded denial quarantines once and frees no failed DMA");
}


static void withdrawal_pm_edges(void)
{
	/* Exercise the actual unsigned clock wrap, not a renewed timeout. */
	for (unsigned mode = 0; mode < 3; mode++) {
		init();
		struct dma_fence input = external();
		submit(73, &input, 0); submit(74, NULL, 1);
		pump(&vm.bind_work);
		vm.banned = true; reset_error = -EBUSY;
		jiffies = ~0UL - 999;
		if (mode == 2) vm.rollback_failed = true;
		loonggpu_vm_bind_wake(&vm); pump(&vm.bind_work);
		if (mode != 2) {
			assert(!freed && !withdraw_steps);
			struct loonggpu_vm_bind_async *a = list_first_entry_or_null(
				&vm.bind_pending, struct loonggpu_vm_bind_async, node);
			unsigned long deadline = a->access_deadline;
			assert(deadline == 1000);
			jiffies = 999; flush_delayed_work(&vm.bind_work);
			assert(!freed && a->access_deadline == deadline);
			if (mode == 0) reset_error = 0;
			jiffies = deadline; flush_delayed_work(&vm.bind_work);
		}
		assert(freed == 2 && retired == 2 && !applied);
		assert(withdraw_quarantines == (mode == 0 ? 0 : 2));
		assert(dma_fence_get_status(output[0].fence) == -ECANCELED);
		assert(!input.signaled && !input.callbacks);
		reset_error = 0; finish(); assert(input.refs == 1);
	}
	/* A replaced engine slot must not hide the exact dependency's error,
	 * even when close and PM denial arrive before the worker resumes. */
	init();
	struct dma_fence old = external(), replacement = external();
	vm.last_use[0] = dma_fence_get(&old);
	submit(75, NULL, 0); pump(&vm.bind_work);
	assert(old.callbacks && !freed);
	dma_fence_set_error(&old, -EIO); dma_fence_signal(&old);
	dma_fence_put(vm.last_use[0]);
	dma_fence_signal(&replacement);
	vm.last_use[0] = dma_fence_get(&replacement);
	vm.banned = true; reset_error = -EBUSY; pump(&vm.bind_work);
	assert(!freed && !withdraw_steps && !old.callbacks);
	reset_error = 0; flush_delayed_work(&vm.bind_work);
	assert(freed == 1 && !applied && !waits);
	assert(dma_fence_get_status(output[0].fence) == -EIO);
	finish(); assert(old.refs == 1 && replacement.refs == 1);
	puts("PASS: cancelled PM deadline survives clock wrap; prior quarantine skips delay; exact late hardware error survives slot replacement, close and PM denial");
}


/* Execute the production default installer, using the same modeled GPUVM
 * services as the async worker tests. No physical DMA failure is injected. */
static struct loonggpu_vm_bind_request *sync_case_req;
static int sync_case_mode, sync_yields;
static void sync_install_yield(void)
{
	assert(vm.bind_admission_lock && !vm.lock && !access && !resv.locked);
	assert(!output[0].fence && !vm.mapping_seq && !vm.installed_seq);
	assert(sync_case_req->txn.logical_ready && sync_case_req->txn.resv_count == 1);
	assert(sync_case_req->txn.resv_owners[0] == &obj);
	sync_yields++;
	switch (sync_case_mode) {
	case 0: dma_fence_signal(install_gate); break;
	case 1: install_capacity = 0; break;
	case 3: break; /* Fixed deadline; producer never completes. */
	case 4: reset_error = -EBUSY; break;
	case 5: relock_error = -EIO; break;
	case 6:
		if (!install_gate->signaled) {
			dma_fence_set_error(install_gate, -ENXIO);
			dma_fence_signal(install_gate);
		}
		reset_error = -EBUSY;
		break;
	case 7: vm.banned = true; dma_fence_signal(install_gate); break;
	case 8:
		dma_fence_set_error(install_gate, -EAGAIN);
		dma_fence_signal(install_gate);
		install_gate = NULL; /* Shared slot changed; dependency must survive. */
		break;
	case 9:
		dma_fence_set_error(install_gate, -EREMOTEIO);
		dma_fence_signal(install_gate);
		relock_error = -ENOMEM;
		break;
	case 10: jiffies += LOONGGPU_VM_FLUSH_TIMEOUT_MS; break;
	case 11:
	case 12:
	case 13:
		if (sync_yields == 1) reset_error = -EBUSY;
		else {
			reset_error = 0;
			if (sync_case_mode == 12) jiffies += LOONGGPU_VM_FLUSH_TIMEOUT_MS;
			if (sync_case_mode == 13) dma_fence_set_error(install_gate, -ENXIO);
			dma_fence_signal(install_gate);
		}
		break;
	default: assert(false);
	}
}
static void sync_install_cases(void)
{
	static const int errors[] = {0, 0, 0, -ETIMEDOUT, -EBUSY, -EIO,
		-ENXIO, -ECANCELED, -EAGAIN, -EREMOTEIO, -ETIMEDOUT, 0, -ETIMEDOUT, -ENXIO};
	for (int reserved = 0; reserved < 3; reserved++) {
		for (unsigned mode = 0; mode < ARRAY_SIZE(errors); mode++) {
			init();
			struct dma_fence gate = external();
			struct loonggpu_vm_bind_request *req = reserved == 1 ?
				request_reserved(131, NULL, &output[0]) : request(131, NULL, &output[0]);
			if (reserved) req->ops[0].op = DRM_LOONGGPU_VM_BIND_OP_UNMAP;
			if (reserved == 2) fail_alloc_size = sizeof(struct loonggpu_vm_bind_async);
			sync_case_req = req; sync_case_mode = mode; sync_yields = 0;
			sync_yield_hook = sync_install_yield;
			require_unlocked_exec_init = true;
			if (mode == 1) install_capacity = 1;
			else if (mode == 2) install_needs_raw = true;
			else install_gate = &gate;
			assert(loonggpu_vm_bind_request_run(req, true) == errors[mode]);
			assert(!access && !vm.lock && !resv.locked && !vm.bind_admission_lock);
			assert(!active_exec_contexts && applied == 1);
			if (reserved == 2) assert(size_failures && req->reserve == vm.bind_reserve && req->async == req->reserve->async);
			assert((mode == 2) ? !sync_yields : sync_yields > 0);
			bool retained = mode == 4 || mode == 5 || mode == 6 || mode == 9;
			assert(req->retained == retained);
			assert(retired == (retained ? 0u : 1u));
			if (retained) {
				assert(vm.banned && vm.bind_inflight == 1 && !freed);
				assert(!list_empty(&vm.bind_pending) && req->txn.logical_ready);
				assert(!output[0].fence && !vm.mapping_seq);
				assert(loonggpu_vm_bind_drain(&vm) == -EBUSY);
				assert(!freed && !retired && !req->async->exec_ready);
				/* Host fixture teardown only. Production has no force-free
				 * or automatic recovery permission for these resources. */
				list_del_init(&req->async->node);
				req->retained = false;
				req->txn.logical_ready = false;
			} else if (!errors[mode]) {
				assert(vm.installed_seq == 1 && vm.mapping_seq == 1);
				assert(output[0].fence && dma_fence_get_status(output[0].fence) == 1);
			} else assert(!output[0].fence && !vm.mapping_seq);
			reset_error = relock_error = 0; sync_yield_hook = NULL;
			require_unlocked_exec_init = false;
			loonggpu_vm_bind_request_free(req);
			finish(); assert(gate.refs == 1);
		}
	}
	puts("PASS: default installer 42 private/reserved/metadata-OOM WAIT/RETRY/ALLOC/deadline/ban/exact-error/PM/relock cases retain admission, yield runtime locks and preserve failed owners");
}

static struct dma_fence rollback_old, rollback_new;
static unsigned rollback_mode, rollback_yields;
static void sync_rollback_yield(void)
{
	assert(vm.bind_admission_lock && !vm.lock && !access && !resv.locked);
	assert(!output[0].fence && !vm.mapping_seq && !vm.installed_seq);
	assert(applied == 1 && !retired && !discarded);
	rollback_yields++;
	switch (rollback_mode) {
	case 0: dma_fence_signal(&rollback_old); break;
	case 1: case 8: break; /* Pending timeout, including clock wrap. */
	case 2:
		dma_fence_set_error(&rollback_old, -ENXIO);
		dma_fence_signal(&rollback_old);
		break;
	case 3:
		if (rollback_yields == 1) reset_error = -EBUSY;
		else { reset_error = 0; dma_fence_signal(&rollback_old); }
		break;
	case 4: reset_error = -EBUSY; break;
	case 5: relock_error = -ENOMEM; break;
	case 6:
		dma_fence_set_error(&rollback_old, -EAGAIN);
		dma_fence_signal(&rollback_old);
		dma_fence_put(vm.last_use[0]);
		dma_fence_signal(&rollback_new);
		vm.last_use[0] = dma_fence_get(&rollback_new);
		break;
	case 7: vm.banned = true; dma_fence_signal(&rollback_old); break;
	default: assert(false);
	}
}
static void sync_rollback_cases(void)
{
	for (int reserved = 0; reserved < 3; reserved++) {
		for (unsigned mode = 0; mode < 9; mode++) {
			init();
			struct loonggpu_vm_bind_request *req = reserved == 1 ?
				request_reserved(151, NULL, &output[0]) : request(151, NULL, &output[0]);
			if (reserved) req->ops[0].op = DRM_LOONGGPU_VM_BIND_OP_UNMAP;
			if (reserved == 2) fail_alloc_size = sizeof(struct loonggpu_vm_bind_async);
			rollback_old = external(); rollback_new = external();
			rollback_user = &rollback_old;
			rollback_mode = mode; rollback_yields = 0;
			sync_yield_hook = sync_rollback_yield;
			if (mode == 8) jiffies = ~0ul - 100;
			apply_error = -ERANGE; /* Causal install error must survive cleanup. */
			require_unlocked_exec_init = true;
			assert(loonggpu_vm_bind_request_run(req, true) == -ERANGE);
			assert(!access && !vm.lock && !vm.bind_admission_lock && !resv.locked);
			assert(!active_exec_contexts && rollback_yields && !output[0].fence);
			assert(!vm.mapping_seq && !vm.installed_seq);
			bool retained = mode == 4 || mode == 5;
			bool quarantined = mode == 1 || mode == 2 || mode == 6 || mode == 8;
			assert(req->retained == retained && vm.rollback_failed == quarantined);
			assert(retired == (retained ? 0u : 1u));
			assert(withdraw_quarantines == (quarantined ? 1u : 0u));
			assert(!withdraw_clears); /* No PTE mutation during quarantine. */
			if (retained) {
				assert(req->async->retire_error == -ERANGE);
				assert(loonggpu_vm_bind_drain(&vm) == -EBUSY && !freed);
				/* Host-only disposal; not a production recovery mechanism. */
				list_del_init(&req->async->node);
				req->retained = false; req->txn.logical_ready = false;
			}
			reset_error = relock_error = 0;
			sync_yield_hook = NULL; require_unlocked_exec_init = false;
			loonggpu_vm_bind_request_free(req); finish();
			assert(rollback_old.refs == 1 && rollback_new.refs == 1);
		}
	}
	puts("PASS: 27 private/reserved/metadata-OOM default rollback cases wait outside runtime locks, resume temporary PM refusal, preserve causal error, quarantine unfinished/failed DMA and retain requests on lost access/relock failure");
}

static unsigned storage_claim_mode;
static struct loonggpu_vm_bind_request *storage_req;
static void storage_claim_event(void)
{
	assert(!prepared && !applied && !retired && !hardware_writes);
	assert(storage_req->owners && !storage_req->txn.resv_count);
	assert(!storage_req->txn.logical_ready && !storage_req->async);
	assert(!vm.bind_admission_lock && !vm.lock && !access && !resv.locked);
	if (storage_claim_mode == 0) {
		/* An earlier borrower can retire/grow the spare while admission is
		 * released. The old private generation must not survive reentry. */
		assert(!loonggpu_vm_bind_reserve_grow(vm.bind_reserve,
			vm.bind_reserve->owners->capacity + 7));
	} else if (storage_claim_mode == 1) reserve_claim_error = -EINTR;
	else if (storage_claim_mode == 2) vm.banned = true;
	else assert(false);
}
static void sync_storage_pressure_cases(void)
{
	for (unsigned kind = 0; kind < 2; kind++) {
		init();
		struct loonggpu_vm_bind_request *req = request(141, NULL, &output[0]);
		req->ops[0].op = kind ? DRM_LOONGGPU_VM_BIND_OP_REPLACE : DRM_LOONGGPU_VM_BIND_OP_MAP;
		output[0].fence = dma_fence_get_stub();
		fail_alloc_size = sizeof(struct loonggpu_vm_bind_async);
		assert(loonggpu_vm_bind_request_run(req, true) == -ENOMEM);
		assert(size_failures && !req->async && !req->reserve && !req->retained);
		assert(!prepared && !applied && !retired && !hardware_writes);
		assert(!vm.mapping_seq && !vm.installed_seq && output[0].fence == &sync_done);
		assert(!access && !vm.lock && !vm.bind_admission_lock && !resv.locked && !active_exec_contexts);
		loonggpu_vm_bind_request_free(req); finish();
	}
	for (unsigned mode = 0; mode < 3; mode++) {
		init();
		struct loonggpu_vm_bind_request *req = request(142, NULL, &output[0]);
		req->ops[0].op = DRM_LOONGGPU_VM_BIND_OP_UNMAP;
		fail_alloc_size = sizeof(struct loonggpu_vm_bind_async);
		storage_req = req; storage_claim_mode = mode; reserve_claim_hook = storage_claim_event;
		assert(loonggpu_vm_bind_request_run(req, true) ==
			(mode == 1 ? -EINTR : mode == 2 ? -ENOENT : 0));
		assert(size_failures && !req->retained);
		if (!mode) {
			assert(req->owners == vm.bind_reserve->owners);
			assert(req->owners->capacity == LOONGGPU_VM_BIND_INITIAL_RESV + 7);
			assert(req->async == vm.bind_reserve->async && vm.bind_reserve->busy);
			assert(applied == 1 && retired == 1 && output[0].fence);
		} else {
			assert(!prepared && !applied && !retired && !hardware_writes);
			assert(!req->async && !output[0].fence && !vm.mapping_seq);
		}
		assert(!access && !vm.lock && !vm.bind_admission_lock && !resv.locked && !active_exec_contexts);
		loonggpu_vm_bind_request_free(req);
		assert(!vm.bind_reserve->busy);
		finish();
	}
	puts("PASS: retention metadata OOM rejects MAP/REPLACE before edits; UNMAP claims without runtime/admission locks, reselects grown owners and preserves cancellation/ban");
}

int main(void)
{
	sync_storage_pressure_cases();
	sync_rollback_cases();
	sync_install_cases();
	barrier_error_order();
	user_snapshot_growth_cases();
	withdrawal_pm_edges();
	withdrawal_pm_cases();
	withdrawal_step_cases();
	install_yield_cases();

	hardware_wait_progress();
	additive_map_progress();
	reserved_exec_api_cases();
	setbuf(stdout, NULL);
	completed_user_errors();
	user_capture_lifetime();
	fanin_late_errors();
	fanin_user_wait_storage();
	captured_nonempty_fifo();
	input_wait_admission();
	internal_wait_admission();
	fallback_late_input_errors();
	large_input_worker();
	workqueue_initialization();
	delayed_retry_teardown();
	reserve_init_failures();
	struct dma_fence old = external(), gate = external(),
			 newer = external();

	admission_input_errors();
	explicit_input_lifecycle();
	late_admission_input_errors();
	unmap_resource_fallback();
	exhausted_maintenance_fallback();
	reserved_user_capture();
	dependency_cap_fallback();
	completion_reserve_cases();
	mapping_completion_consumers();
	init();
	gate = external();
	assert(!loonggpu_vm_bind_async_submit(request(7, &gate, &output[0])));
	assert(!waits && !gate.signaled && !output[0].fence->signaled);
	pump(&vm.bind_work);
	assert(!waits && gate.callbacks && !hardware_writes && !vm.installed_seq);
	dma_fence_signal(&gate);
	pump(&vm.bind_work);
	assert(!waits && !gate.callbacks && output[0].fence->signaled && vm.installed == 7);
	finish();
	assert(gate.refs == 1);
	puts("PASS: nonempty async bind publishes before explicit input completion and installs only after callback wakeup");

	init();
	gate = external();
	reserve_input(&resv, &old);
	reserve_input(&resv, &gate);
	submit(11, NULL, 0);
	assert(resv.count == 2 && resv.fences[0] == &old && resv.fences[1] == &gate);
	assert(vm.mapping_seq == 1 && !vm.installed_seq && vm.logical == 11 &&
	       !hardware_writes);
	/* A newly admitted EXEC waits for mapping_fence, but is NOT an installation dependency. */
	resv.fences[resv.count++] = dma_fence_get(&newer);
	pump(&vm.bind_work);
	assert(old.callbacks && gate.callbacks && !applied);
	dma_fence_signal(&old);
	pump(&vm.bind_work);
	assert(gate.callbacks && !applied);
	dma_fence_signal(&gate);
	pump(&vm.bind_work);
	assert(vm.installed == 11 && vm.installed_seq == 1 && !newer.signaled);
	assert(dma_fence_get_status(output[0].fence) == 1 && freed == 1);
	finish();
	assert(old.refs == 1 && gate.refs == 1 && newer.refs == 1);
	puts("PASS: logical publication captures old EXECs, excludes future EXECs and itself");

	init();
	gate = external();
	reserve_input(&resv, &gate);
	submit(21, NULL, 0);
	submit(22, NULL, 1);
	assert(vm.logical == 22 && vm.mapping_seq == 2 && !vm.installed_seq);
	pump(&vm.bind_work);
	assert(!applied);
	dma_fence_signal(&gate);
	pump(&vm.bind_work);
	assert(execution_count == 2 && execution_order[0] == 21 &&
	       execution_order[1] == 22);
	assert(vm.installed == 22 && vm.installed_seq == 2 && retired == 2);
	finish();
	assert(gate.refs == 1);
	puts("PASS: two published views execute and retire in FIFO order using retained requests");

	init();
	gate = external();
	newer = external();
	reserve_input(&resv, &gate);
	submit(25, NULL, 0);
	/* This EXEC captured generation 1 before generation 2 was published. */
	resv.fences[resv.count++] = dma_fence_get(&newer);
	submit(26, NULL, 1);
	dma_fence_signal(&gate);
	pump(&vm.bind_work);
	assert(vm.mapping_seq == 2 && vm.installed_seq == 1 &&
	       vm.installed == 25);
	assert(newer.callbacks && output[0].fence->signaled &&
	       !output[1].fence->signaled);
	dma_fence_signal(&newer);
	pump(&vm.bind_work);
	assert(vm.installed_seq == 2 && vm.installed == 26);
	finish();
	puts("PASS: an EXEC between two publications runs on its own installed generation");

	init();
	gate = external();
	reserve_input(&resv, &gate);
	submit(0, NULL, 0);
	submit(31, NULL, 1);
	pump(&vm.bind_work);
	assert(!applied && !output[0].fence->signaled);
	dma_fence_signal(&gate);
	pump(&vm.bind_work);
	assert(applied == 1 && vm.installed_seq == 2 &&
	       output[0].fence->signaled);
	finish();
	puts("PASS: zero-op bind is a real ordered pending barrier without PTE writes");

	init();
	gate = external();
	reserve_input(&resv, &gate);
	submit(41, NULL, 0);
	submit(42, NULL, 1);
	pump(&vm.bind_work);
	assert(gate.callbacks);
	vm.banned = true;
	assert(!loonggpu_vm_bind_drain(&vm));
	assert(!gate.callbacks && !gate.signaled && !applied &&
	       discarded == 2 && retired == 2);
	assert(output[0].fence->error == -ECANCELED &&
	       output[1].fence->error == -ECANCELED);
	/* Producer completion after close cannot wake or touch a freed request. */
	dma_fence_signal(&gate);
	assert(!vm.bind_work.queued);
	finish();
	assert(gate.refs == 1);
	puts("PASS: close cancels FIFO and detaches callbacks without signaling the producer");

	init();
	gate = external();
	reserve_input(&resv, &gate);
	submit(51, NULL, 0);
	submit(52, NULL, 1);
	pump(&vm.bind_work);
	dma_fence_set_error(&gate, -ENOENT);
	dma_fence_signal(&gate);
	pump(&vm.bind_work);
	assert(vm.banned && !applied && discarded == 2 && vm.logical == 52);
	assert(output[0].fence->error == -ENOENT &&
	       output[1].fence->error == -ECANCELED);
	finish();
	puts("PASS: late input errors ban and fail descendants without logical rollback");

	init();
	submit(61, NULL, 0);
	reset_error = -EBUSY;
	pump(&vm.bind_work);
	assert(!applied && !vm.banned && vm.bind_work.delay == 20 &&
	       !output[0].fence->signaled);
	reset_error = 0;
	vm.bind_work.delay = 0;
	pump(&vm.bind_work);
	assert(applied == 1);
	finish();
	puts("PASS: temporary PM/reset quiescence preserves pending view and resumes installation");

	init();
	gate = external();
	reserve_input(&resv, &gate);
	submit(71, NULL, 0);
	signal_during_add = &gate;
	pump(&vm.bind_work);
	assert(applied == 1 && !gate.callbacks);
	finish();
	puts("PASS: dependency signal during callback registration cannot lose a wakeup");

	init();
	submit(81, NULL, 0);
	submit(82, NULL, 1);
	apply_error = -EIO;
	pump(&vm.bind_work);
	assert(applied == 1 && discarded == 2 && !vm.installed_seq);
	assert(vm.logical == 82 && output[0].fence->error == -EIO);
	finish();
	puts("PASS: install failure neither publishes installed generation nor reverses successors");

	init();
	submit(91, NULL, 0);
	submit(92, NULL, 1);
	relock_error = -ENOMEM;
	pump(&vm.bind_work);
	assert(vm.banned && vm.bind_inflight == 2 && !applied && !retired &&
	       !discarded);
	assert(output[0].fence->error == -ENOMEM &&
	       output[1].fence->error == -ENOMEM);
	assert(loonggpu_vm_bind_drain(&vm) == -EBUSY);
	/* Test-model recovery only: retained ownership is still available for cleanup. */
	relock_error = 0;
	assert(loonggpu_vm_bind_drain(&vm) == -EBUSY);
	restore_fixture_storage(&vm);
	assert(!loonggpu_vm_bind_drain(&vm));
	finish();
	puts("PASS: relock failure retains transactions and makes drain report failure");

	init();
	vm.mapping_seq = vm.installed_seq = (1ull << 32) - 1;
	old = external();
	old.context = vm.bind_context;
	old.seqno = 1;
	old.signaled = true;
	vm.mapping_fence = dma_fence_get(&old);
	submit(99, NULL, 0);
	assert(!resv.count && vm.mapping_fence == output[0].fence);
	assert(output[0].fence->seqno == (1ull << 32) &&
	       (output[0].fence->flags & (1ul << DMA_FENCE_FLAG_SEQNO64_BIT)));
	pump(&vm.bind_work);
	assert(vm.installed_seq == (1ull << 32) && output[0].fence->signaled);
	finish();
	assert(old.refs == 1);
	puts("PASS: mapping completion preserves 64-bit chronology without reservation publication");

	for (int error = 0; error < 4; error++) {
		init();
		struct loonggpu_vm_bind_request *req =
			request(101, NULL, &output[0]);

		if (error == 0)
			prepare_error = -EEXIST;
		if (error == 1)
			lock_error = -EINTR;
		if (error == 2)
			reset_error = -ENODEV;
		if (error == 3)
			vm.mapping_seq = U64_MAX;
		assert(loonggpu_vm_bind_async_submit(req) < 0);
		assert(!output[0].fence && list_empty(&vm.bind_pending) &&
		       !applied);
		loonggpu_vm_bind_request_free(req);
		reset_error = 0;
		finish();
	}
	puts("PASS: prepublication lock/conflict/overflow errors do not publish or queue");

	for (int fail = 1; fail <= 8; fail++) {
		init();
		struct dma_fence user = external();
		reserve_input(&resv, &user);
		struct loonggpu_vm_bind_request *req =
			request(111, NULL, &output[0]);

		fail_alloc = alloc_at + fail;
		assert(loonggpu_vm_bind_async_submit(req) == -ENOMEM);
		assert(!output[0].fence && !vm.mapping_seq && !applied);
		loonggpu_vm_bind_request_free(req);
		finish();
	}
	puts("PASS: admission allocation failure releases all unpublished references");
	device_stop_cases();
	return 0;
}
