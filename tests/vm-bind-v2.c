#define __user
#include "update-status.inc"
// SPDX-License-Identifier: MIT
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint32_t u32;
typedef uint64_t u64;
#define GFP_KERNEL 0
#define msecs_to_jiffies(x) (x)
static unsigned long jiffies;
#define time_after(a, b) ((long)((b) - (a)) < 0)
/* Mirrors the production retry budget in loonggpu_vm_bind.c. */
#define LOONGGPU_VM_BIND_RETRY_BUDGET_MS 8000u
#define mutex_lock(p) (assert(!*(p)), *(p) = 1)
#define GFP_KERNEL_ACCOUNT 2
#define __GFP_NOFAIL 1
#define PAGE_SIZE 4096
#define BUILD_BUG_ON(x) _Static_assert(!(x), "allocation exceeds one page")
#define U64_MAX UINT64_MAX
#define LOONGGPU_RING_COUNT 4
#define WRITE_ONCE(x, y) ((x) = (y))
#define U32_MAX UINT32_MAX
#define max_t(t, a, b) ((t)(a) > (t)(b) ? (t)(a) : (t)(b))
#define min_t(t, a, b) ((t)(a) < (t)(b) ? (t)(a) : (t)(b))
#define kvcalloc(n, size, flags) kcalloc(n, size, flags)
#define LOONGGPU_VM_BIND_FENCE_RESERVE 2
#define LOONGGPU_VM_BIND_MAX_OPS 1024
#define LOONGGPU_VM_BIND_MAX_RESV (LOONGGPU_VM_BIND_MAX_OPS * 4 + 1)
#define LOONGGPU_VM_BIND_MAX_SYNCS 16
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define DRM_EXEC_INTERRUPTIBLE_WAIT 1
#define DRM_EXEC_IGNORE_DUPLICATES 2
#define DRM_EXEC_DUMMY ((void *)~(uintptr_t)0)
#define READ_ONCE(x) (x)
#define spin_lock_irqsave(lock, flags) ((void)(lock), (void)(flags))
#define spin_unlock_irqrestore(lock, flags) ((void)(lock), (void)(flags))
#define wait_event_killable(wait, condition) \
	({ (void)(wait); test_reserve_wait(); (condition) ? 0 : -EAGAIN; })
#define wake_up_all(wait) test_reserve_wake(wait)
#define spin_lock_init(lock) ((void)(lock))
#define init_waitqueue_head(wait) ((void)(wait))
#define atomic_dec(x) (--*(x))
#define INIT_LIST_HEAD(x) (*(x) = 0)
#define list_empty(x) (!*(x))
#define WARN_ON_ONCE(x) ({ bool bad = (x); assert(!bad); bad; })
#define lockdep_assert_held(x) assert(*(x))
#define lockdep_assert_held_write(x) ((void)(x), excluded_reader())
#define dma_resv_assert_held(x) assert((x)->locked)
#define kvmalloc_array(n, size, flags) kcalloc(n, size, flags)
#define kvfree(p) kfree(p)
#define IS_ERR(p) ((uintptr_t)(p) >= (uintptr_t)-4095)
#define PTR_ERR(p) ((intptr_t)(p))
#define ERR_PTR(e) ((void *)(intptr_t)(e))
#define kzalloc(size, flags) test_kzalloc(size, flags)
#define kzalloc_obj(obj, flags) kzalloc(sizeof(obj), flags)
#define u64_to_user_ptr(x) ((void *)(uintptr_t)(x))
#define drm_exec_retry_on_contention(e) ((void)(e))
#define drm_exec_until_all_locked(e) for (int once = ((void)(e), 0); once < 1; once++)
enum {
	DRM_LOONGGPU_VM_BIND_OP_MAP,
	DRM_LOONGGPU_VM_BIND_OP_UNMAP,
	DRM_LOONGGPU_VM_BIND_OP_REPLACE
};
/* Request-level bit mirrored from include/uapi/drm/loonggpu_drm.h;
 * verify-vm-bind-async-flag-v2.py cross-checks that both sides agree. */
#define DRM_LOONGGPU_VM_BIND_ASYNC (1U << 3)
struct dma_fence { int refs, status; };
/* This transaction fixture supplies only direct fences. */
static inline struct dma_fence *dma_fence_chain_contained(struct dma_fence *f)
{
	return f;
}
struct drm_syncobj { int refs; struct dma_fence *fence; };
struct dma_resv {
	bool locked;
	struct dma_fence **fences;
	unsigned int count;
};
struct dma_resv_iter { unsigned int index; };
#define DMA_RESV_USAGE_BOOKKEEP 3
#define dma_resv_for_each_fence(cursor, resv, usage, fence) \
	for (assert((resv)->locked && (usage) == DMA_RESV_USAGE_BOOKKEEP), \
	     (cursor)->index = 0; \
	     (cursor)->index < (resv)->count && \
	     ((fence) = (resv)->fences[(cursor)->index]); (cursor)->index++)
struct drm_gem_object { int refs; struct dma_resv *resv; };
struct drm_loonggpu_vm_bind_op { u32 op, flags; u64 addr, range, offset; };
struct drm_gpuva {
	struct { struct drm_gem_object *obj; } gem;
};
struct drm_gpuvm {
	int refs;
	struct drm_gem_object *r_obj;
	u64 mm_start, mm_range;
	u64 kernel_start, kernel_range;
};
struct loonggpu_fence { struct dma_fence base; int raw; };
struct loonggpu_device { int unused; };
struct drm_device { int unused; };
struct loonggpu_fpriv { int unused; };
struct drm_file { struct loonggpu_fpriv *driver_priv; };
struct loonggpu_vm {
	struct drm_gpuvm gpuvm;
	struct loonggpu_vm_wait_state *wait_state;
	struct loonggpu_device *adev;
	pthread_rwlock_t lock;
	bool banned;
	int bind_inflight, pt_lock;
	u64 mapping_seq, installed_seq, last_destructive_seq;
	struct dma_fence *mapping_fence;
	struct dma_fence *last_use[LOONGGPU_RING_COUNT];
	struct loonggpu_vm_bind_reserve *bind_reserve;
	int bind_reserve_lock;
	int bind_admission_lock;
	int bind_reserve_wait;
};
struct drm_exec {
	unsigned int flags, num_objects, max_objects;
	struct drm_gem_object **objects;
	struct drm_gem_object *inline_objects[8];
	void *contended, *prelocked;
	bool held, initialized;
};
struct drm_loonggpu_vm_bind {
	u32 flags, pad, op_count, in_syncobj_count, out_syncobj_count, vm_id;
	u64 ops, in_syncobjs, out_syncobjs;
	u64 extensions;
};
struct drm_gpuva_op_map {
	struct { u64 addr, range; } va;
	struct { struct drm_gem_object *obj; u64 offset; } gem;
};
struct drm_gpuvm_map_req { struct drm_gpuva_op_map map; };
struct loonggpu_vm_pt_plan { int tables; };
struct loonggpu_vm_gpuva;
struct loonggpu_vm_pin;
struct loonggpu_vm_undo { int unused; };
struct loonggpu_vm_bind_ctx {
	struct loonggpu_vm *vm;
	struct loonggpu_vm_pt_plan *pt_plan;
	u64 pte_flags;
	u32 access_flags;
	int undo;
	bool prepared, pinned;
	struct loonggpu_vm_gpuva *new_va;
	struct loonggpu_vm_gpuva *prev_va, *next_va;
	struct loonggpu_vm_undo *map_undo;
	struct loonggpu_vm_pin *prev_pin, *next_pin;
	bool slots_reserved;
};
struct loonggpu_vm_gpuva { int unused; };
struct loonggpu_vm_pin { int unused; };
struct loonggpu_vm_bind_request;
struct loonggpu_vm_bind_async;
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
	struct loonggpu_fence *fences[LOONGGPU_VM_BIND_FENCE_RESERVE];
	struct loonggpu_vm_bind_fence *completion;
	struct dma_fence_chain *chains[16];
	bool busy;
};
static void list_splice_tail_init(int *src, int *dst)
{
	*dst += *src;
	*src = 0;
}
static int admission_error;
static int mutex_lock_killable(int *p) {
	if (admission_error) return admission_error;
	assert(!*p); *p = 1; return 0;
}
static void mutex_unlock(int *p) { assert(*p); *p = 0; }
static bool force_reserve_capture, allocating_single;
static struct loonggpu_vm vm;
static struct loonggpu_vm_bind_reserve bind_reserve;
static struct loonggpu_vm_bind_owners reserve_owners;
static union {
	max_align_t align;
	unsigned char bytes[8192];
} reserve_request_storage;
static struct loonggpu_vm_bind_ctx reserve_batch[LOONGGPU_VM_BIND_MAX_OPS];
static struct loonggpu_vm_bind_ctx reserve_raw_slots[LOONGGPU_VM_BIND_MAX_OPS];
static struct drm_gem_object *reserve_objs[LOONGGPU_VM_BIND_MAX_OPS];
static struct loonggpu_vm_gpuva reserve_prev_va[LOONGGPU_VM_BIND_MAX_OPS];
static struct loonggpu_vm_gpuva reserve_next_va[LOONGGPU_VM_BIND_MAX_OPS];
static struct loonggpu_vm_pin reserve_prev_pin[LOONGGPU_VM_BIND_MAX_OPS];
static struct loonggpu_vm_pin reserve_next_pin[LOONGGPU_VM_BIND_MAX_OPS];
static struct drm_gem_object *reserve_resv_owners[LOONGGPU_VM_BIND_MAX_RESV];
static struct drm_gem_object *reserve_admission_objects[LOONGGPU_VM_BIND_MAX_RESV + 1];
static struct loonggpu_device device;
static struct drm_gem_object object, old_object;
static struct dma_resv object_resv, old_resv;
static struct drm_gpuva old_va = {.gem = {.obj = &old_object}};
#define drm_gpuvm_for_each_va(va, gpuvm) \
	for ((void)(gpuvm), (va) = &old_va; (va); (va) = NULL)
#define drm_gpuvm_for_each_va_range(va, gpuvm, addr, end) \
	for ((void)(gpuvm), (void)(addr), (void)(end), (va) = &old_va; (va); (va) = NULL)

static struct dma_fence input, second_input, replacement_input, update, stub;
static struct drm_syncobj syncs[3];
static bool two_inputs, replace_second;
static int access_locked, fail_access;
static int writer, prepares, slots, maps, rollbacks, flushes, reclaimed, signals;
static int fail_flush, fail_lock, fail_wait, fail_validate, fail_reservation;
static bool ban_on_lock, ban_during_wait, fail_batch_alloc;
static int map_prepares, fail_map_prepare, fail_map;
static int batch_refs, batch_pins, expected_ops, expected_maps;
static bool reservations, mixed_ops, flush_published, prepared_unlock;
static int committed, pending_tables, reattached, freed_tables;
static unsigned int original_contents;
static u64 expected_publish_seq;
static unsigned int contents, leaf_contents;
static int pte_replays, fail_pte_replay, plan_tables;
static int raw_live, raw_allocs;
static bool fail_fence_alloc, persistent_oom;
static int nofail_calls;
static struct loonggpu_fence *raw_storage[16];
static int live_allocs, alloc_calls, fail_alloc, copies, fail_copy, exec_init_allocs;
static int waits, validations, fail_validation_at;
static bool lookup_allowed = true, missing_vm;
static void (*wait_hook)(struct dma_fence *);
static bool force_async_fallback;
static int async_dispatches;
static void (*reserve_handoff_hook)(void);
static void (*last_vm_put_hook)(void);
static void (*reserve_wait_hook)(void);
static unsigned reserve_wait_calls, reserve_wake_calls;
static void test_reserve_wait(void)
{
	reserve_wait_calls++;
	assert(!vm.bind_admission_lock && !writer && !access_locked && !reservations);
	if (reserve_wait_hook)
		reserve_wait_hook();
}
static void test_reserve_wake(void *wait)
{
	reserve_wake_calls++;
	assert(wait == &vm.bind_reserve_wait && vm.gpuvm.refs > 0);
	if (reserve_handoff_hook)
		reserve_handoff_hook();
}


/* A reader must not observe partial mutations or rollback. */
static void excluded_reader(void)
{
	int ret = pthread_rwlock_tryrdlock(&vm.lock);

	if (!ret)
		pthread_rwlock_unlock(&vm.lock);
	assert(ret == EBUSY || ret == EDEADLK);
	assert(writer == 1 && access_locked == 1);
}
static int loonggpu_reset_read_lock(struct loonggpu_device *adev)
{
	assert(!writer && !access_locked);
	if (fail_access)
		return fail_access;
	access_locked = 1;
	return 0;
}
static void loonggpu_reset_read_unlock(struct loonggpu_device *adev)
{
	assert(!writer && access_locked == 1);
	access_locked = 0;
}
static int down_read_killable(pthread_rwlock_t *lock)
{
	assert(!writer && !access_locked && !reservations);
	return -pthread_rwlock_rdlock(lock);
}
static void up_read(pthread_rwlock_t *lock)
{
	assert(!pthread_rwlock_unlock(lock));
}
static int down_write_killable(pthread_rwlock_t *lock)
{
	if (fail_lock)
		return fail_lock;
	assert(access_locked == 1 && !writer && !pthread_rwlock_wrlock(lock));
	writer = 1;
	if (ban_on_lock)
		vm.banned = true;
	return 0;
}
static void up_write(pthread_rwlock_t *lock)
{
	assert(writer == 1 && access_locked == 1);
	writer = 0;
	assert(!pthread_rwlock_unlock(lock));
}
static struct dma_fence *dma_fence_get(struct dma_fence *f)
{
	if (f)
		f->refs++;
	return f;
}
static void dma_fence_put(struct dma_fence *f)
{
	if (f)
		assert(f->refs-- > 1);
}
static struct dma_fence *drm_syncobj_fence_get(struct drm_syncobj *s)
{
	return dma_fence_get(s->fence);
}
static long dma_fence_wait(struct dma_fence *f, bool intr)
{
	waits++;
	assert(!writer && !access_locked); /* Its producer must remain able to take a read lock. */
	if (ban_during_wait)
		vm.banned = true;
	if (replace_second && f == &input)
		syncs[2].fence = &replacement_input;
	if (wait_hook)
		wait_hook(f);
	return fail_wait;
}
static int dma_fence_get_status(struct dma_fence *f) { return f->status; }
static struct dma_fence *dma_fence_get_stub(void) { return dma_fence_get(&stub); }
static void drm_syncobj_replace_fence(struct drm_syncobj *s, struct dma_fence *f)
{
	assert(s && s->refs > 0 && f->status == 1);
	if (f != &stub) {
		excluded_reader();
		assert(flushes == 1 && vm.mapping_seq == expected_publish_seq);
	}
	signals++;
}
static struct drm_syncobj *drm_syncobj_find(struct drm_file *f, u32 id)
{
	assert(lookup_allowed);
	if (id >= 3)
		return NULL;
	syncs[id].refs++;
	return &syncs[id];
}
static void drm_syncobj_put(struct drm_syncobj *s) { assert(s && s->refs-- > 0); }
static int drm_syncobj_find_fence(struct drm_file *file, u32 handle,
				u64 point, u64 flags, struct dma_fence **out)
{
	struct drm_syncobj *sync = drm_syncobj_find(file, handle);

	assert(!point && !flags);
	if (!sync)
		return -ENOENT;
	*out = drm_syncobj_fence_get(sync);
	drm_syncobj_put(sync);
	return *out ? 0 : -EINVAL;
}
static void *kcalloc(size_t n, size_t size, int flags)
{
	if (force_reserve_capture && !allocating_single && size == sizeof(struct drm_loonggpu_vm_bind_op))
		return NULL;
	if (size == sizeof(struct loonggpu_vm_bind_ctx))
		assert(!writer && !access_locked && !reservations);
	if (flags & __GFP_NOFAIL) {
		assert(n == 1 && size <= PAGE_SIZE && !writer && !access_locked && !reservations);
		nofail_calls++;
	}
	if ((++alloc_calls == fail_alloc || persistent_oom ||
	    (size == sizeof(struct loonggpu_vm_bind_ctx) && fail_batch_alloc)) &&
	    !(flags & __GFP_NOFAIL))
		return NULL;
	void *p = calloc(n ?: 1, size);

	assert(p);
	live_allocs++;
	if (size == sizeof(struct loonggpu_fence)) {
		assert(n == 1);
		unsigned int i;
		for (i = 0; i < ARRAY_SIZE(raw_storage) && raw_storage[i]; i++) {}
		assert(i < ARRAY_SIZE(raw_storage));
		raw_storage[i] = p;
		raw_storage[i]->raw = 1;
		raw_live++;
	}
	return p;
}
static void *test_kzalloc(size_t size, int flags)
{
	allocating_single = true;
	void *p = kcalloc(1, size, flags);
	allocating_single = false;
	return p;
}
static void kfree(void *p)
{
	for (unsigned int i = 0; p && i < ARRAY_SIZE(raw_storage); i++) {
		if (p != raw_storage[i])
			continue;
		assert(raw_live > 0);
		raw_live--;
		raw_storage[i] = NULL;
		break;
	}
	if (p)
		assert(live_allocs-- > 0);
	free(p);
}
static struct loonggpu_fence *loonggpu_fence_alloc(void)
{
	assert(!writer && !access_locked && !maps && !map_prepares);
	raw_allocs++;
	if (fail_fence_alloc)
		return NULL;
	return kcalloc(1, sizeof(struct loonggpu_fence), GFP_KERNEL);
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
static unsigned long copy_from_user(void *to, const void *from, size_t size)
{
	assert(lookup_allowed);
	if (++copies == fail_copy || !from)
		return size;
	memcpy(to, from, size);
	return 0;
}
static struct loonggpu_device *to_loonggpu(struct drm_device *d) { return &device; }
static struct loonggpu_vm *loonggpu_vm_lookup_bind(struct loonggpu_fpriv *f, u32 id)
{
	assert(lookup_allowed);
	if (missing_vm)
		return NULL;
	vm.bind_inflight++;
	vm.gpuvm.refs++;
	return &vm;
}
static bool drm_gpuvm_range_valid(struct drm_gpuvm *gpuvm, u64 addr, u64 range)
{
	u64 end;

	if (!range || __builtin_add_overflow(addr, range, &end))
		return false;
	return addr >= gpuvm->mm_start && end <= gpuvm->mm_start + gpuvm->mm_range &&
	       !(gpuvm->kernel_range && addr < gpuvm->kernel_start + gpuvm->kernel_range &&
		 gpuvm->kernel_start < end);
}
static void drm_gpuvm_put(struct drm_gpuvm *v)
{
	assert(v->refs > 0);
	if (!--v->refs) {
		assert(last_vm_put_hook);
		last_vm_put_hook();
	}
}
static void drm_gem_object_get(struct drm_gem_object *o) { assert(o && o->refs > 0); o->refs++; }
static void drm_gem_object_put(struct drm_gem_object *o) { assert(o && o->refs-- > 0); }
static int loonggpu_vm_bind_validate(struct loonggpu_device *d, struct drm_file *f,
				    struct drm_loonggpu_vm_bind_op *op,
				    struct drm_gem_object **obj)
{
	assert(!writer && !access_locked);
	assert(lookup_allowed);
	if (fail_validate)
		return fail_validate;
	if (++validations == fail_validation_at)
		return -ENOENT;
	if (op->op == DRM_LOONGGPU_VM_BIND_OP_UNMAP) {
		*obj = NULL;
		return 0;
	}
	*obj = &object;
	object.refs++;
	return 0;
}
static void drm_exec_init(struct drm_exec *e, int flags, int n)
{
	memset(e, 0, sizeof(*e));
	if (n == 1) { assert(!writer && !access_locked && !reservations); exec_init_allocs++; }
	e->initialized = true;
	e->held = false;
	e->flags = flags;
	e->objects = n ? kzalloc(n * sizeof(void *), GFP_KERNEL) : e->inline_objects;
	e->max_objects = e->objects ? (n ? (unsigned int)n : ARRAY_SIZE(e->inline_objects)) : 0;
	e->contended = DRM_EXEC_DUMMY;
}
static void drm_exec_unlock_obj(struct drm_exec *e, struct drm_gem_object *obj)
{
	assert(e->num_objects && e->objects[e->num_objects - 1] == obj);
	obj->resv->locked = false;
	drm_gem_object_put(obj);
	e->num_objects--;
}
static void drm_exec_fini(struct drm_exec *e)
{
	assert(e->initialized);
	e->initialized = false;
	if (e->num_objects) excluded_reader();
	assert(prepared_unlock || (!batch_refs && !batch_pins));
	for (unsigned int i = 0; i < e->num_objects; i++) {
		e->objects[i]->resv->locked = false;
		drm_gem_object_put(e->objects[i]);
	}
	e->num_objects = 0;
	e->held = reservations = false;
}
static struct drm_gem_object *drm_exec_obj(struct drm_exec *e, unsigned long i)
{
	return i < e->num_objects ? e->objects[i] : NULL;
}
static int drm_exec_prepare_obj(struct drm_exec *e, struct drm_gem_object *o, int n)
{
	excluded_reader();
	if (++prepares == fail_reservation)
		return -EINTR;
	for (unsigned int i = 0; i < e->num_objects; i++)
		if (e->objects[i]->resv == o->resv)
			return 0;
	assert(e->num_objects < e->max_objects && !o->resv->locked);
	o->resv->locked = true;
	reservations = true;
	drm_gem_object_get(o);
	e->objects[e->num_objects++] = o;
	return 0;
}
static int drm_exec_lock_obj(struct drm_exec *e, struct drm_gem_object *o)
{
	return drm_exec_prepare_obj(e, o, 0);
}
static u64 loonggpu_vm_bind_pte_flags(u32 flags) { return flags; }
static void loonggpu_vm_bind_commit(struct loonggpu_vm_bind_ctx *ctx)
{
	excluded_reader();
	assert(reservations || !ctx->undo);
	if (ctx->undo)
		assert(flushes == 1 && !fail_flush && !pending_tables);
	ctx->undo = 0;
	committed++;
}
static int loonggpu_vm_bind_prepare_map(struct loonggpu_vm_bind_ctx *ctx,
					const struct drm_gpuva_op_map *map)
{
	excluded_reader();
	assert(!maps && !ctx->prepared);
	if (++map_prepares == fail_map_prepare)
		return -ENOMEM;
	ctx->prepared = ctx->pinned = true;
	assert(ctx->pt_plan);
	ctx->pt_plan->tables++;
	plan_tables++;
	batch_refs++;
	batch_pins++;
	return 0;
}
static void loonggpu_vm_bind_map_fini(struct loonggpu_vm_bind_ctx *ctx)
{
	if (!ctx->prepared)
		return;
	excluded_reader();
	batch_refs--;
	if (ctx->pinned)
		batch_pins--;
	ctx->prepared = ctx->pinned = false;
}
static bool loonggpu_vm_range_conflict(struct loonggpu_vm *v, u64 addr, u64 range)
{
	excluded_reader();
	return contents & (1u << addr);
}
static int drm_gpuvm_sm_map(struct drm_gpuvm *v, void *ctx, struct drm_gpuvm_map_req *req)
{
	struct loonggpu_vm_bind_ctx *c = ctx;

	excluded_reader();
	assert(vm.bind_admission_lock);
	assert(map_prepares == expected_maps);
	assert(c->prepared && c->pinned);
	if (++maps == fail_map)
		return -EIO;
	c->pinned = false;
	batch_pins--;
	c->undo++;
	contents |= 1u << req->map.va.addr;
	return 0;
}
static int drm_gpuvm_sm_unmap(struct drm_gpuvm *v, void *ctx, u64 addr, u64 range)
{
	struct loonggpu_vm_bind_ctx *c = ctx;

	excluded_reader();
	assert(reservations);
	c->undo++;
	contents &= ~(1u << addr);
	return 0;
}
static void loonggpu_vm_pt_plan_fini(struct loonggpu_vm *v,
				    struct loonggpu_vm_pt_plan *plan)
{
	excluded_reader();
	assert(plan_tables == plan->tables && (reservations || !plan->tables));
	plan_tables -= plan->tables;
	plan->tables = 0;
}
static void loonggpu_vm_pt_reclaim_deferred(struct loonggpu_vm *v)
{
	excluded_reader();
	assert(reservations && !plan_tables);
}
static int loonggpu_vm_bind_apply_ptes(struct loonggpu_vm_bind_ctx *ctx)
{
	excluded_reader();
	assert(reservations && !committed && maps == expected_maps);
	assert(!pte_replays && leaf_contents == original_contents);
	pte_replays++;
	assert(plan_tables == ctx->pt_plan->tables);
	plan_tables = ctx->pt_plan->tables = 0;
	leaf_contents = contents;
	return fail_pte_replay;
}
static void loonggpu_vm_bind_rollback(struct loonggpu_vm_bind_ctx *ctx)
{
	excluded_reader();
	assert(reservations && !committed);
	rollbacks++;
	ctx->undo = 0;
	if (vm.banned)
		return; /* A published failed frame retains its resources. */
	reattached += pending_tables;
	pending_tables = 0;
	contents = original_contents;
	if (pte_replays)
		leaf_contents = original_contents;
}
static void loonggpu_vm_tlb_flush(struct loonggpu_vm *v) { excluded_reader(); }
static void loonggpu_vm_pt_reclaim(struct loonggpu_vm *v, u64 addr, u64 range)
{
	excluded_reader();
	assert(reservations && !committed && pte_replays == 1);
	reclaimed++;
	pending_tables++;
}
static bool async_pending;
static int loonggpu_vm_flush_async(struct loonggpu_vm *v,
		struct loonggpu_fence **prepared, struct dma_fence *dependency, struct dma_fence **f)
{
	excluded_reader();
	assert(reservations && !committed && pte_replays == 1);
	/*
	 * The installer never waits.  The first call publishes the maintenance
	 * dependency (freeing the prepared fence) and returns WAIT; the re-entry
	 * completes it.  A scripted failure is reported at completion, and one
	 * that was already published bans the VM, exactly like the synchronous
	 * path this model used to exercise.
	 */
	if (*prepared) {
		assert(!async_pending);
		flushes++;
		kfree(*prepared);
		*prepared = NULL;
		async_pending = true;
		return LOONGGPU_VM_UPDATE_WAIT;
	}
	if (!async_pending)
		flushes++;
	async_pending = false;
	if (fail_flush) {
		if (flush_published)
			vm.banned = true;
		return fail_flush;
	}
	freed_tables += pending_tables;
	pending_tables = 0;
	*f = dma_fence_get(&update);
	return 0;
}

/* This fixture retains the synchronous path; queued admission has its own fixture. */
struct loonggpu_vm_bind_request;
static bool loonggpu_async_bind;
/* The capability getter the ioctl entry and the request capture call. */
static bool loonggpu_vm_bind_async_enabled(void)
{
	return loonggpu_async_bind;
}
static void loonggpu_vm_bind_async_free(struct loonggpu_vm_bind_request *req) { }
static int loonggpu_vm_bind_async_submit(struct loonggpu_vm_bind_request *req);

#include "sync-native-legacy-shim.h"
#include "sync-wait-model.h"
static void sync_wait_schedule(void)
{
	struct dma_fence *fence = sync_wait_first_pending();
	int ret = dma_fence_wait(fence, true);
	if (!ret)
		fence->status = 1;
	if (ret) {
		assert(ret == -EINTR);
		current->interrupted = true;
	}
}
#include "vm-wait-model.h"
static unsigned hw_waits;
static bool hw_timeout;
static void (*hw_wait_hook)(struct dma_fence *);
static long dma_fence_wait_timeout(struct dma_fence *f, bool interruptible,
                                  unsigned long ticks)
{
	assert(interruptible && ticks == 2000);
	assert(!access_locked && !writer && !reservations && !vm.bind_admission_lock);
	hw_waits++;
	if (hw_wait_hook) hw_wait_hook(f);
	if (hw_timeout) return 0;
	assert(dma_fence_get_status(f));
	return 1;
}
#include "production.inc"

static int loonggpu_vm_bind_async_submit(struct loonggpu_vm_bind_request *req)
{
	assert(force_async_fallback);
	async_dispatches++;
	return LOONGGPU_VM_BIND_ASYNC_FALLBACK;
}

/* Model VM teardown of raw spare ownership separately from request cleanup. */
static void free_fence_reserve(void)
{
	for (unsigned int i = 0; i < LOONGGPU_VM_BIND_FENCE_RESERVE; i++) {
		kfree(bind_reserve.fences[i]);
		bind_reserve.fences[i] = NULL;
	}
}

static void reset(void)
{
	assert(!writer && !access_locked && !reservations && !raw_live &&
	       !live_allocs && !plan_tables);
	alloc_calls = fail_alloc = copies = fail_copy = waits = exec_init_allocs = 0;
	current->interrupted = false;
	admission_error = 0;
	force_reserve_capture = false;
	validations = fail_validation_at = 0;
	lookup_allowed = true;
	wait_hook = NULL;
	reserve_handoff_hook = last_vm_put_hook = NULL;
	reserve_wait_hook = NULL;
	reserve_wait_calls = reserve_wake_calls = 0;
	force_async_fallback = loonggpu_async_bind = false;
	async_dispatches = 0;
	missing_vm = false;
	raw_allocs = 0;
	fail_fence_alloc = persistent_oom = false;
	nofail_calls = 0;
	vm = (struct loonggpu_vm){.gpuvm = {.refs = 1, .r_obj = &object},
		.adev = &device, .bind_reserve = &bind_reserve};
	bind_reserve.batch = reserve_batch;
	bind_reserve.raw_slots = reserve_raw_slots;
	for (unsigned int i = 0; i < LOONGGPU_VM_BIND_MAX_OPS; i++) {
		reserve_raw_slots[i] = (struct loonggpu_vm_bind_ctx){
			.prev_va = &reserve_prev_va[i], .next_va = &reserve_next_va[i],
			.prev_pin = &reserve_prev_pin[i], .next_pin = &reserve_next_pin[i],
		};
	}
	bind_reserve.objs = reserve_objs;
	bind_reserve.request = (struct loonggpu_vm_bind_request *)
		reserve_request_storage.bytes;
	assert(!reserve_owners.refs || reserve_owners.refs == 1);
	refcount_set(&reserve_owners.refs, 1);
	bind_reserve.owners = &reserve_owners;
	bind_reserve.owners->retained = reserve_resv_owners;
	bind_reserve.owners->admission_objects = reserve_admission_objects;
	bind_reserve.owners->capacity = LOONGGPU_VM_BIND_MAX_RESV;
	bind_reserve.busy = false;
	memset(reserve_batch, 0, sizeof(reserve_batch));
	vm.gpuvm.mm_range = 1ull << 40;
	assert(!pthread_rwlock_init(&vm.lock, NULL));
	prepares = slots = maps = rollbacks = flushes = reclaimed = signals = 0;
	fail_access = fail_flush = fail_lock = fail_wait = fail_validate = 0;
	fail_reservation = 0;
	ban_on_lock = ban_during_wait = fail_batch_alloc = false;
	map_prepares = fail_map_prepare = fail_map = batch_refs = batch_pins = 0;
	committed = pending_tables = reattached = freed_tables = 0;
	mixed_ops = flush_published = prepared_unlock = false;
	contents = leaf_contents = 0;
	expected_publish_seq = 1;
	pte_replays = fail_pte_replay = 0;
	object_resv = old_resv = (struct dma_resv){};
	object = (struct drm_gem_object){ .refs = 1, .resv = &object_resv };
	old_object = (struct drm_gem_object){ .refs = 1, .resv = &old_resv };
	input = update = stub = (struct dma_fence){.refs = 1, .status = 1};
	second_input = input;
	replacement_input = (struct dma_fence){.refs = 1, .status = -EIO};
	two_inputs = replace_second = false;
	syncs[0] = (struct drm_syncobj){.refs = 1, .fence = &input};
	syncs[1] = (struct drm_syncobj){.refs = 1};
	syncs[2] = (struct drm_syncobj){.refs = 1, .fence = &second_input};
}
static int bind_ops(unsigned int count)
{
	struct drm_loonggpu_vm_bind_op ops[2] = {
		{.op = DRM_LOONGGPU_VM_BIND_OP_MAP, .addr = 0, .range = 1},
		{.op = DRM_LOONGGPU_VM_BIND_OP_MAP, .addr = 1, .range = 1},
	};
	u32 in[] = {0, 2}, out = 1;
	struct drm_loonggpu_vm_bind args = {
		.op_count = count, .in_syncobj_count = two_inputs ? 2 : 1, .out_syncobj_count = 1,
		.ops = (uintptr_t)ops, .in_syncobjs = (uintptr_t)in,
		.out_syncobjs = (uintptr_t)&out,
	};
	struct drm_file file = {0};

	expected_ops = count;
	expected_maps = mixed_ops ? 1 : count;
	if (mixed_ops) {
		ops[0].op = DRM_LOONGGPU_VM_BIND_OP_REPLACE;
		ops[1].op = DRM_LOONGGPU_VM_BIND_OP_UNMAP;
	}
	original_contents = leaf_contents = contents;
	u64 original_seq = vm.mapping_seq;
	u64 original_destructive = vm.last_destructive_seq;
	int ret = loonggpu_vm_bind_ioctl(NULL, &args, &file);
	free_fence_reserve();

	assert(vm.mapping_seq == original_seq + (!ret && count ? 1 : 0));
	assert(vm.last_destructive_seq == (!ret && count && mixed_ops ?
		vm.mapping_seq : original_destructive));
	if (!ret && count) {
		assert(vm.installed_seq == vm.mapping_seq && vm.mapping_fence == &update);
		assert(update.refs == 2);
	}
	dma_fence_put(vm.mapping_fence);
	vm.mapping_fence = NULL;
	assert(!access_locked && !writer && !vm.bind_inflight && vm.gpuvm.refs == 1);
	assert(!raw_live && !live_allocs && !plan_tables);
	if (!count)
		assert(!raw_allocs);
	assert(old_object.refs == 1 && !old_resv.locked && !object_resv.locked);
	assert(object.refs == 1 && syncs[0].refs == 1 && syncs[1].refs == 1);
	assert(input.refs == 1 && update.refs == 1 && stub.refs == 1);
	assert(syncs[2].refs == 1 && second_input.refs == 1 && replacement_input.refs == 1);
	assert(!pthread_rwlock_destroy(&vm.lock));
	return ret;
}
/* Capture owns all inputs even after the caller's arrays/handles disappear. */
static void request_lifetime(void)
{
	for (unsigned int mode = 0; mode < 4; mode++) {
		struct drm_loonggpu_vm_bind_op ops[2] = {
			{ .op = DRM_LOONGGPU_VM_BIND_OP_MAP, .addr = 0, .range = 1 },
			{ .op = DRM_LOONGGPU_VM_BIND_OP_MAP, .addr = 1, .range = 1 },
		};
		u32 in[] = {0, 2}, out[] = {1, 1};
		struct drm_loonggpu_vm_bind args = {
			.op_count = 2, .in_syncobj_count = 2, .out_syncobj_count = 2,
			.ops = (uintptr_t)ops, .in_syncobjs = (uintptr_t)in,
			.out_syncobjs = (uintptr_t)out,
		};
		struct drm_file file = {0};
		struct loonggpu_vm_bind_request *req = NULL;

		reset();
		expected_ops = expected_maps = 2;
		assert(!loonggpu_vm_bind_request_capture(&device, &file, &args, &req));
		assert(req && !req->reserve &&
		       req->ops != ops && req->objs != reserve_objs &&
		       req->txn.batch && slots == 0 &&
		       !waits && !maps && !prepares && !raw_allocs);
		assert(vm.bind_inflight == 1 && vm.gpuvm.refs == 2);
		assert(object.refs == 3 && syncs[1].refs == 3);
		memset(ops, 0xff, sizeof(ops));
		memset(in, 0xff, sizeof(in));
		memset(out, 0xff, sizeof(out));
		memset(&args, 0xff, sizeof(args));
		lookup_allowed = false;
		/* Drop subject user references; request references are sufficient. */
		object.refs--;
		syncs[1].refs--;
		syncs[0].fence = syncs[2].fence = &replacement_input;
		if (mode == 1) {
			assert(!loonggpu_vm_bind_request_run(req, false));
			assert(contents == 3 && maps == 2 && signals == 2 && !waits);
		} else if (mode == 2) {
			input.status = -ECANCELED;
			assert(loonggpu_vm_bind_request_run(req, false) == -ECANCELED);
			assert(!prepares && !maps && !signals);
		} else if (mode == 3) {
			vm.banned = true;
			assert(loonggpu_vm_bind_request_run(req, false) == -ENOENT);
			assert(!prepares && !maps && !signals);
		}
		loonggpu_vm_bind_request_free(req);
		free_fence_reserve();
		dma_fence_put(vm.mapping_fence);
		vm.mapping_fence = NULL;
		assert(!live_allocs && !object.refs && !syncs[1].refs);
		assert(input.refs == 1 && second_input.refs == 1 && replacement_input.refs == 1);
		assert(!vm.bind_inflight && vm.gpuvm.refs == 1);
		assert(!pthread_rwlock_destroy(&vm.lock));
	}
	puts("PASS: captured request survives overwritten arrays, closed handles "
	     "and syncobj replacement");
	puts("PASS: cancellation, late input error and VM ban release all captured ownership");
}

static void capture_failures(void)
{
	struct drm_loonggpu_vm_bind_op ops[2] = {
		{ .op = DRM_LOONGGPU_VM_BIND_OP_MAP, .addr = 0, .range = 1 },
		{ .op = DRM_LOONGGPU_VM_BIND_OP_MAP, .addr = 1, .range = 1 },
	};
	u32 in[] = {0, 2}, out[] = {1, 1};
	struct drm_loonggpu_vm_bind args = {
		.op_count = 2, .in_syncobj_count = 2, .out_syncobj_count = 2,
		.ops = (uintptr_t)ops, .in_syncobjs = (uintptr_t)in,
		.out_syncobjs = (uintptr_t)out,
	};
	struct drm_file file = {0};
	struct loonggpu_vm_bind_request *req;
	int steps;

	reset();
	assert(!loonggpu_vm_bind_request_capture(&device, &file, &args, &req));
	steps = alloc_calls;
	loonggpu_vm_bind_request_free(req);
	free_fence_reserve();
	assert(!pthread_rwlock_destroy(&vm.lock));
	for (int failure = 0; failure < steps + 8; failure++) {
		int expected;

		reset();
		out[0] = out[1] = 1;
		in[1] = 2;
		if (failure < steps) {
			fail_alloc = failure + 1;
			expected = -ENOMEM; /* MAP cannot borrow the UNMAP reserve. */
		} else if (failure < steps + 3) {
			fail_copy = failure - steps + 1;
			expected = -EFAULT;
		} else {
			expected = -ENOENT;
			switch (failure - steps) {
			case 3:
				out[1] = 99;
				break;
			case 4:
				fail_validation_at = 2;
				break;
			case 5:
				missing_vm = true;
				break;
			case 6:
				vm.banned = true;
				break;
			case 7:
				in[1] = 99;
				break;
			}
		}
		req = (void *)1;
		assert(loonggpu_vm_bind_request_capture(&device, &file, &args, &req) == expected);
		if (!expected) {
			loonggpu_vm_bind_request_free(req);
			req = NULL;
		}
		assert(!req && !waits && !maps && !prepares && !signals && !raw_allocs);
		assert(!live_allocs && !vm.bind_inflight && vm.gpuvm.refs == 1);
		assert(!bind_reserve.busy);
		assert(object.refs == 1 && input.refs == 1 && second_input.refs == 1);
		assert(syncs[0].refs == 1 && syncs[1].refs == 1 && syncs[2].refs == 1);
		assert(!pthread_rwlock_destroy(&vm.lock));
	}
	loonggpu_vm_bind_request_free(NULL);
	puts("PASS: MAP capture allocation pressure reports ENOMEM; user copies and partial lookups unwind");
}

static void captured_owner_generation(void)
{
	for (unsigned int phase = 0; phase < 3; phase++) {
		reset();
		force_reserve_capture = true;
		bind_reserve.owners = NULL; /* Keep the static fixture generation aside. */
		assert(!loonggpu_vm_bind_reserve_grow(&bind_reserve, 4));
		struct loonggpu_vm_bind_owners *old = bind_reserve.owners;
		struct drm_loonggpu_vm_bind_op op = {
			.op = DRM_LOONGGPU_VM_BIND_OP_UNMAP, .addr = 0, .range = 1,
		};
		struct drm_loonggpu_vm_bind args = {.op_count = 1, .ops = (uintptr_t)&op};
		struct drm_file file = {0};
		struct loonggpu_vm_bind_request *req;
		assert(!loonggpu_vm_bind_request_capture(&device, &file, &args, &req));
		assert(!req->owners && old->refs == 1);
		assert(!loonggpu_vm_bind_admission_prepare(req));
		assert(req->owners == old && old->refs == 2);
		if (phase != 1) {
			assert(!loonggpu_vm_bind_reserve_grow(&bind_reserve, 8));
			assert(old->refs == 1 && old->capacity == 4);
		}
		if (phase != 2) {
			expected_ops = 1;
			expected_maps = 0;
			assert(!loonggpu_vm_bind_request_run(req, false));
			assert(req->txn.resv_owners == old->retained && req->txn.resv_reserved);
		}
		if (phase == 1) {
			assert(!loonggpu_vm_bind_reserve_grow(&bind_reserve, 8));
			assert(old->refs == 1 && req->txn.resv_owners == old->retained);
		}
		/* Old request cleanup must put its own generation, not the new spare. */
		loonggpu_vm_bind_request_free(req);
		assert(bind_reserve.owners->refs == 1 && bind_reserve.owners->capacity == 8);
		loonggpu_vm_bind_owners_put(bind_reserve.owners);
		bind_reserve.owners = &reserve_owners;
		free_fence_reserve();
		assert(!live_allocs && !vm.bind_inflight && !bind_reserve.busy);
		assert(object.refs == 1 && old_object.refs == 1 && vm.gpuvm.refs == 1);
		assert(!pthread_rwlock_destroy(&vm.lock));
	}
	puts("PASS: actual capture, execution and cancellation retain their owner generation across spare replacement and free both generations exactly once");
}

static void pure_unmap_capture(void)
{
	struct drm_loonggpu_vm_bind_op ops[2] = {
		{ .op = DRM_LOONGGPU_VM_BIND_OP_UNMAP, .addr = 0, .range = 1 },
		{ .op = DRM_LOONGGPU_VM_BIND_OP_UNMAP, .addr = 1, .range = 1 },
	};
	struct drm_loonggpu_vm_bind args = {
		.op_count = 2, .ops = (uintptr_t)ops,
	};
	struct drm_file file = {};
	struct loonggpu_vm_bind_request *req = NULL;

	reset();
	force_reserve_capture = true;
	loonggpu_vm_bind_fence_refill(&vm);
	assert(bind_reserve.fences[0] && bind_reserve.fences[1]);
	fail_fence_alloc = true;
	assert(!loonggpu_vm_bind_request_capture(&device, &file, &args, &req));
	assert(req && req->reserve == &bind_reserve && req->ops == bind_reserve.ops &&
	       req == (struct loonggpu_vm_bind_request *)reserve_request_storage.bytes &&
	       req->txn.batch == reserve_batch && req->objs == reserve_objs && slots == 0 &&
	       reserve_batch[0].slots_reserved && reserve_batch[1].slots_reserved &&
	       reserve_batch[0].prev_va == reserve_prev_va &&
	       reserve_batch[1].next_pin == &reserve_next_pin[1] && bind_reserve.busy);
	expected_ops = 2;
	expected_maps = 0;
	assert(!loonggpu_vm_bind_request_run(req, false));
	assert(raw_allocs == 2 && raw_live == 1);
	assert(req->txn.resv_owners == reserve_resv_owners &&
	       req->txn.resv_reserved && req->txn.resv_count == 2);
	loonggpu_vm_bind_request_free(req);
	free_fence_reserve();
	assert(object.refs == 1 && old_object.refs == 1 && !bind_reserve.busy);
	assert(!vm.bind_inflight && vm.gpuvm.refs == 1);
	assert(!pthread_rwlock_destroy(&vm.lock));

	reset();
	force_reserve_capture = true;
	assert(!loonggpu_vm_bind_request_capture(&device, &file, &args, &req));
	bind_reserve.owners->capacity = 0;
	assert(loonggpu_vm_bind_request_run(req, false) == -E2BIG);
	assert(!contents && !pte_replays && !req->txn.resv_owners);
	loonggpu_vm_bind_request_free(req);
	free_fence_reserve();
	assert(object.refs == 1 && old_object.refs == 1);
	assert(!bind_reserve.busy);
	assert(!vm.bind_inflight && vm.gpuvm.refs == 1);
	assert(!pthread_rwlock_destroy(&vm.lock));
	puts("PASS: pure UNMAP capture uses request/context reserve and rejects owner overflow");
}

static void range_validation(void)
{
	struct drm_loonggpu_vm_bind_op op = {
		.op = DRM_LOONGGPU_VM_BIND_OP_MAP, .addr = 1ull << 40, .range = 1,
	};
	struct drm_loonggpu_vm_bind args = {
		.op_count = 1, .ops = (uintptr_t)&op,
	};
	struct drm_file file = {};
	struct loonggpu_vm_bind_request *req = NULL;

	reset();
	assert(loonggpu_vm_bind_request_capture(&device, &file, &args, &req) == -EINVAL);
	assert(!req && object.refs == 1 && !validations && !raw_live &&
	       !vm.bind_inflight && vm.gpuvm.refs == 1);
	assert(!pthread_rwlock_destroy(&vm.lock));

	reset();
	op.addr = UINT64_MAX;
	op.range = 1;
	assert(loonggpu_vm_bind_request_capture(&device, &file, &args, &req) == -EINVAL);
	assert(!req && object.refs == 1 && !validations && !raw_live &&
	       !vm.bind_inflight && vm.gpuvm.refs == 1);
	assert(!pthread_rwlock_destroy(&vm.lock));

	reset();
	vm.gpuvm.kernel_start = 0x2000;
	vm.gpuvm.kernel_range = 0x1000;
	op.addr = 0x2000;
	op.range = 1;
	assert(loonggpu_vm_bind_request_capture(&device, &file, &args, &req) == -EINVAL);
	assert(!req && object.refs == 1 && !validations && !raw_live &&
	       !vm.bind_inflight && vm.gpuvm.refs == 1);
	assert(!pthread_rwlock_destroy(&vm.lock));
	puts("PASS: VM_BIND rejects overflow, out-of-window and reserved-kernel ranges before lookup");
}

/* Model a suspended phase without extending any stack-local drm_exec lifetime. */
static void prepared_lifetime(void)
{
	for (int cancel = 0; cancel < 3; cancel++) {
		struct drm_loonggpu_vm_bind_op ops[2] = {
			{ .op = DRM_LOONGGPU_VM_BIND_OP_REPLACE, .addr = 0, .range = 1 },
			{ .op = DRM_LOONGGPU_VM_BIND_OP_UNMAP, .addr = 1, .range = 1 },
		};
		struct drm_loonggpu_vm_bind args = { .op_count = 2, .ops = (uintptr_t)ops };
		struct drm_file file = {};
		struct loonggpu_vm_bind_request *req;
		struct dma_fence *done = NULL;
		struct drm_exec first, later;
		struct drm_gem_object alias;

		reset();
		expected_ops = 2;
		expected_maps = 1;
		contents = leaf_contents = original_contents = 3;
		assert(!loonggpu_vm_bind_request_capture(&device, &file, &args, &req));
		req->txn.prepared_fence = loonggpu_fence_alloc();
		assert(!loonggpu_vm_bind_admission_prepare(req));
		assert(!loonggpu_reset_read_lock(&device));
		assert(!down_write_killable(&vm.lock));
		drm_exec_init(&first, DRM_EXEC_IGNORE_DUPLICATES, 0);
		assert(!drm_exec_prepare_obj(&first, &object, 1));
		assert(!drm_exec_prepare_obj(&first, &old_object, 0));
		/* A second object sharing a reservation is not an additional lock. */
		alias = (struct drm_gem_object){ .refs = 1, .resv = &old_resv };
		assert(!drm_exec_prepare_obj(&first, &alias, 0));
		assert(first.num_objects == 2 && alias.refs == 1);
		assert(!loonggpu_vm_bind_transaction_prepare(req, &first));
		assert(req->txn.logical_ready && req->txn.batch && req->txn.ctx.undo);
		assert(req->txn.ctx.pt_plan == &req->txn.pt_plan);
		assert(req->txn.batch[0].pt_plan == &req->txn.pt_plan);
		assert(contents == 1 && leaf_contents == 3 && !pte_replays && !signals);
		assert(req->txn.resv_count == 2 && old_object.refs == 3);

		/* Lose the old mapping's external owner and all temporary lock storage. */
		drm_gem_object_put(&old_object);
		prepared_unlock = true;
		drm_exec_fini(&first);
		memset(&first, 0xa5, sizeof(first));
		assert(old_object.refs == 1 && !old_resv.locked);
		assert(!signals && !pte_replays && vm.mapping_seq == 0);
		lookup_allowed = false;
		drm_exec_init(&later, DRM_EXEC_IGNORE_DUPLICATES, 0);
		for (unsigned int i = 0; i < req->txn.resv_count; i++)
			assert(!drm_exec_prepare_obj(&later, req->txn.resv_owners[i], 0));
		assert(old_resv.locked && object_resv.locked && later.num_objects == 2);
		prepared_unlock = false;
		if (cancel == 2) {
			assert(loonggpu_vm_bind_transaction_apply(req, &done, NULL) == LOONGGPU_VM_UPDATE_WAIT);
			assert(req->txn.pt_applied && req->txn.logical_ready && pte_replays == 1);
			int pending = pending_tables, reclaimed_once = reclaimed;
			assert(pending && !freed_tables);
			assert(!loonggpu_vm_bind_transaction_apply(req, &done, NULL));
			assert(reclaimed == reclaimed_once && pte_replays == 1 && freed_tables == pending);
		} else if (!cancel) {
			/* Every install is the non-blocking step now: publish, wait, re-enter. */
			assert(loonggpu_vm_bind_transaction_apply(req, &done, NULL) ==
			       LOONGGPU_VM_UPDATE_WAIT);
			assert(!loonggpu_vm_bind_transaction_apply(req, &done, NULL));
		}
		loonggpu_vm_bind_transaction_retire(req, cancel == 1 ? -ECANCELED : 0);
		assert(!req->txn.batch && !req->txn.ctx.undo && !req->txn.logical_ready);
		assert(!plan_tables && !batch_refs && !batch_pins);
		assert(contents == (cancel == 1 ? 3u : 1u) && leaf_contents == contents);
		drm_exec_fini(&later);
		up_write(&vm.lock);
		loonggpu_reset_read_unlock(&device);
		dma_fence_put(done);
		loonggpu_vm_bind_request_free(req);
		free_fence_reserve();
		assert(!old_object.refs && object.refs == 1 && alias.refs == 1);
		assert(!live_allocs && !raw_live && !vm.bind_inflight && vm.gpuvm.refs == 1);
		assert(!pthread_rwlock_destroy(&vm.lock));
	}
	puts("PASS: prepared transaction retains old owner beyond temporary locks");
	puts("PASS: shared reservations, separate apply/cancel and resource retirement");
}

static void transaction_alloc_failures(void)
{
	int steps;

	reset();
	assert(!bind_ops(2));
	steps = alloc_calls;
	for (int at = 1; at <= steps; at++) {
		reset();
		fail_alloc = at;
		int ret = bind_ops(2);
		if (ret) {
			assert(ret == -ENOMEM);
			assert(!contents && !leaf_contents && !signals && !maps && !pte_replays);
		} else {
			/* A best-effort refill failure must not reject a healthy MAP. */
			assert(contents == 3 && leaf_contents == 3 && signals == 1 && pte_replays == 1);
		}
		assert(!batch_refs && !batch_pins && !live_allocs && !plan_tables);
	}
	puts("PASS: all allocation failures precede edits and release ownership");
}

/* At release/wakeup, a new capture can finish before old cleanup returns. */
static struct loonggpu_vm_bind_request *successor;
static struct loonggpu_vm_bind_request successor_snapshot;
static struct loonggpu_vm_bind_ctx successor_batch;
static unsigned int handoffs, final_puts;

static void capture_successor(void)
{
	struct drm_loonggpu_vm_bind_op op = {
		.op = DRM_LOONGGPU_VM_BIND_OP_UNMAP, .addr = 2, .range = 1,
	};
	u32 in = 0, out = 1;
	struct drm_loonggpu_vm_bind args = {
		.op_count = 1, .ops = (uintptr_t)&op,
		.in_syncobj_count = 1, .in_syncobjs = (uintptr_t)&in,
		.out_syncobj_count = 1, .out_syncobjs = (uintptr_t)&out,
	};
	struct drm_file file = {};

	reserve_handoff_hook = NULL;
	handoffs++;
	assert(!bind_reserve.busy && vm.bind_inflight == 1 && vm.gpuvm.refs == 2);
	assert(!writer && !access_locked && !reservations);
	/* All old captured references must be gone before the slot can be reused. */
	assert(object.refs == 1 && input.refs == 1 && syncs[1].refs == 1);
	assert(!loonggpu_vm_bind_request_capture(&device, &file, &args, &successor));
	assert(successor == bind_reserve.request && successor->reserve == &bind_reserve);
	memcpy(&successor_snapshot, successor, sizeof(successor_snapshot));
	memcpy(&successor_batch, successor->txn.batch, sizeof(successor_batch));
}

static void request_slot_handoff(void)
{
	for (int mode = 0; mode < 3; mode++) {
		struct drm_loonggpu_vm_bind_op ops[2] = {
			{.op = DRM_LOONGGPU_VM_BIND_OP_UNMAP, .addr = 0, .range = 1},
			{.op = DRM_LOONGGPU_VM_BIND_OP_UNMAP, .addr = 1, .range = 1},
		};
		u32 in = 0, out = 1;
		struct drm_loonggpu_vm_bind args = {
			.op_count = 2, .ops = (uintptr_t)ops,
			.in_syncobj_count = 1, .in_syncobjs = (uintptr_t)&in,
			.out_syncobj_count = 1, .out_syncobjs = (uintptr_t)&out,
		};
		struct drm_file file = {};
		struct loonggpu_vm_bind_request *req = NULL;

		reset();
		force_reserve_capture = true;
		contents = leaf_contents = 7;
		handoffs = 0;
		successor = NULL;
		reserve_handoff_hook = capture_successor;
		if (mode == 1) {
			fail_validation_at = 2;
			assert(loonggpu_vm_bind_request_capture(&device, &file, &args, &req) == -ENOENT);
			assert(!req);
		} else {
			assert(!loonggpu_vm_bind_request_capture(&device, &file, &args, &req));
			if (mode == 2) {
				expected_ops = 2; expected_maps = 0;
				original_contents = contents;
				assert(!loonggpu_vm_bind_request_run(req, false));
			}
			loonggpu_vm_bind_request_free(req);
		}
		assert(handoffs == 1 && successor && bind_reserve.busy);
		assert(!memcmp(successor, &successor_snapshot, sizeof(successor_snapshot)));
		assert(!memcmp(successor->txn.batch, &successor_batch, sizeof(successor_batch)));
		assert(vm.bind_inflight == 1 && vm.gpuvm.refs == 2);
		assert(object.refs == 1 && input.refs == 2 && syncs[1].refs == 2);
		expected_ops = 1; expected_maps = 0;
		original_contents = contents;
		expected_publish_seq = vm.mapping_seq + 1;
		maps = map_prepares = flushes = pte_replays = committed = signals = 0;
		assert(!loonggpu_vm_bind_request_run(successor, false));
		assert(contents == (original_contents & ~4u) && leaf_contents == contents && signals == 1);
		loonggpu_vm_bind_request_free(successor);
		dma_fence_put(vm.mapping_fence);
		vm.mapping_fence = NULL;
		free_fence_reserve();
		assert(!bind_reserve.busy && !vm.bind_inflight && vm.gpuvm.refs == 1);
		assert(object.refs == 1 && input.refs == 1 && syncs[1].refs == 1);
		assert(!live_allocs && !raw_live && !pthread_rwlock_destroy(&vm.lock));
	}
	puts("PASS: immediate reserved-request reuse survives old cancellation, partial capture failure and completed transaction cleanup");
}

static void final_vm_release(void)
{
	assert(!vm.gpuvm.refs && !vm.bind_inflight && !bind_reserve.busy);
	assert(!writer && !access_locked && !reservations);
	assert(object.refs == 1 && !live_allocs && !raw_live);
	final_puts++;
	/* Model final VM destruction invalidating all VM-owned request storage. */
	memset(reserve_request_storage.bytes, 0xa5, sizeof(reserve_request_storage.bytes));
}

static void request_last_vm_reference(void)
{
	for (unsigned int nonempty = 0; nonempty < 2; nonempty++) {
		struct drm_loonggpu_vm_bind_op op = {
			.op = DRM_LOONGGPU_VM_BIND_OP_UNMAP, .addr = 0, .range = 1,
		};
		struct drm_loonggpu_vm_bind args = {
			.op_count = nonempty, .ops = (uintptr_t)&op,
		};
		struct drm_file file = {};
		struct loonggpu_vm_bind_request *req;

		reset();
		force_reserve_capture = true;
		final_puts = 0;
		assert(!loonggpu_vm_bind_request_capture(&device, &file, &args, &req));
		drm_gpuvm_put(&vm.gpuvm); /* Drop the file/registry owner. */
		assert(vm.gpuvm.refs == 1);
		last_vm_put_hook = final_vm_release;
		loonggpu_vm_bind_request_free(req);
		assert(final_puts == 1);
		for (unsigned int i = 0; i < sizeof(reserve_request_storage.bytes); i++)
			assert(reserve_request_storage.bytes[i] == 0xa5);
		assert(!pthread_rwlock_destroy(&vm.lock));
	}
	puts("PASS: request's final VM reference outlives slot wakeup and inflight cleanup for reserved and heap requests");
}

/* Async admission resource failure is injected here; the production ioctl,
 * fallback, locking, transaction and cleanup all execute below. */
enum fallback_case {
	FALLBACK_OLD_USERS, FALLBACK_NEW_EXEC, FALLBACK_LARGE_SET,
	FALLBACK_FAILED_USER, FALLBACK_LATE_ERROR, FALLBACK_INTERRUPT,
	FALLBACK_BAN, FALLBACK_ZERO_OP, DEFAULT_SYNC, FALLBACK_FAILED_MAPPING,
	FALLBACK_CASES
};
static enum fallback_case fallback_case;
static int wait_allocs, wait_raw_allocs;
static struct dma_fence *expected_mapping;

static void fallback_wait(struct dma_fence *f)
{
	assert(!vm.bind_admission_lock && !writer && !access_locked && !reservations);
	assert(!object_resv.locked && !old_resv.locked);
	assert(!pthread_rwlock_tryrdlock(&vm.lock));
	assert(!pthread_rwlock_unlock(&vm.lock));
	assert(contents == original_contents && leaf_contents == original_contents);
	assert(!vm.mapping_seq && !vm.installed_seq && vm.mapping_fence == expected_mapping);
	assert(!maps && !map_prepares && !pte_replays && !flushes && !signals);
	/* Retry reuses the same prepared maintenance fence and capture storage. */
	if (waits == 1) {
		wait_allocs = alloc_calls - exec_init_allocs;
		wait_raw_allocs = raw_allocs;
	}
	assert(alloc_calls - exec_init_allocs == wait_allocs && raw_allocs == wait_raw_allocs);
	assert(f->status == 0);
	f->status = fallback_case == FALLBACK_LATE_ERROR ? -EIO : 1;
	if (fallback_case == FALLBACK_NEW_EXEC && waits == 1)
		object_resv.count++; /* New EXEC accepted with all submit locks dropped. */
}

static void ordered_fallback(bool synchronous)
{
	static const char *names[] = {
		"old mapping and EXEC finish before fallback edits",
		"fallback rescan includes an EXEC admitted during wait",
		"fallback handles 4098 EXEC dependencies without snapshot allocation",
		"failed EXEC behind pending mapping rejects before waiting",
		"late dependency error preserves mappings and output",
		"interrupted fallback preserves mappings and output",
		"VM ban during fallback wait prevents publication",
		"zero-op fallback waits users without PTE or generation changes",
		"default synchronous bind waits accepted EXEC before edits",
		"failed previous mapping rejects fallback before edits",
	};
	for (fallback_case = 0; fallback_case < FALLBACK_CASES; fallback_case++) {
		struct dma_fence previous = {.refs = 1};
		struct dma_fence users[LOONGGPU_VM_BIND_MAX_RESV + 1];
		struct dma_fence *fences[ARRAY_SIZE(users)];
		struct drm_loonggpu_vm_bind_op op = {
			.op = DRM_LOONGGPU_VM_BIND_OP_UNMAP, .addr = 0, .range = 1,
		};
		u32 out = 1;
		struct drm_loonggpu_vm_bind args = {
			.op_count = 1, .ops = (uintptr_t)&op,
			.out_syncobj_count = 1, .out_syncobjs = (uintptr_t)&out,
		};
		struct drm_file file = {};
		int expected_error = 0, expected_waits = 2;

		reset();
		for (unsigned int i = 0; i < ARRAY_SIZE(users); i++) {
			users[i] = (struct dma_fence){.refs = 1};
			fences[i] = &users[i];
		}
		object_resv.fences = fences;
		object_resv.count = 1;
		vm.mapping_fence = dma_fence_get(&previous);
		expected_mapping = &previous;
		contents = leaf_contents = original_contents = 1;
		expected_ops = 1;
		expected_maps = 0;
		loonggpu_async_bind = force_async_fallback = !synchronous;
		if (!synchronous)
			args.flags |= DRM_LOONGGPU_VM_BIND_ASYNC;
		wait_hook = fallback_wait;
		switch (fallback_case) {
		case FALLBACK_NEW_EXEC:
			expected_waits = 3;
			break;
		case FALLBACK_LARGE_SET:
			object_resv.count = ARRAY_SIZE(users);
			expected_waits = ARRAY_SIZE(users) + 1;
			break;
		case FALLBACK_FAILED_USER:
			users[0].status = -ECANCELED;
			expected_error = -ECANCELED;
			expected_waits = 0;
			break;
		case FALLBACK_LATE_ERROR:
			expected_error = -EIO;
			expected_waits = 1;
			break;
		case FALLBACK_INTERRUPT:
			fail_wait = expected_error = -EINTR;
			expected_waits = 1;
			break;
		case FALLBACK_BAN:
			ban_during_wait = true;
			expected_error = -ENOENT;
			expected_waits = 1;
			break;
		case FALLBACK_ZERO_OP:
			args.op_count = expected_ops = 0;
			if (synchronous)
				expected_waits = 0;
			break;
		case DEFAULT_SYNC:
			/* Same request without the per-request asynchronous bit. */
			args.flags &= ~DRM_LOONGGPU_VM_BIND_ASYNC;
			force_async_fallback = false;
			break;
		case FALLBACK_FAILED_MAPPING:
			previous.status = expected_error = -ENODEV;
			expected_waits = 0;
			break;
		default:
			break;
		}
		assert(loonggpu_vm_bind_ioctl(NULL, &args, &file) == expected_error);
		assert(waits == expected_waits && async_dispatches == (!synchronous && fallback_case != DEFAULT_SYNC));
		bool edited = !expected_error && args.op_count;
		assert(contents == (edited ? 0u : 1u) && leaf_contents == contents);
		assert(vm.mapping_seq == edited && vm.installed_seq == edited);
		assert(vm.mapping_fence == (edited ? &update : &previous));
		assert(pte_replays == edited && flushes == edited);
		assert(signals == !expected_error);
		if (expected_waits)
			assert(alloc_calls - exec_init_allocs == wait_allocs && raw_allocs == wait_raw_allocs);
		if (!args.op_count)
			assert(!raw_allocs);
		for (unsigned int i = 0; i < ARRAY_SIZE(users); i++) {
			assert(users[i].refs == 1);
			if (!expected_error && (args.op_count || !synchronous) && i < object_resv.count)
				assert(users[i].status == 1);
		}
		dma_fence_put(vm.mapping_fence);
		vm.mapping_fence = NULL;
		assert(previous.refs == 1 && update.refs == 1 && stub.refs == 1);
		free_fence_reserve();
		assert(!writer && !access_locked && !reservations && !bind_reserve.busy);
		assert(!vm.bind_inflight && vm.gpuvm.refs == 1 && !live_allocs && !raw_live);
		assert(object.refs == 1 && old_object.refs == 1);
		assert(!object_resv.locked && !old_resv.locked && syncs[1].refs == 1);
		assert(!pthread_rwlock_destroy(&vm.lock));
		printf("PASS: %s: %s\n", synchronous ? "default" : "fallback", names[fallback_case]);
	}
}

static void default_mutation_order(void)
{
	unsigned int kinds[] = {DRM_LOONGGPU_VM_BIND_OP_MAP,
		DRM_LOONGGPU_VM_BIND_OP_REPLACE, DRM_LOONGGPU_VM_BIND_OP_UNMAP};

	for (unsigned int i = 0; i < ARRAY_SIZE(kinds); i++) {
		for (unsigned int error = 0; error < 2; error++) {
			for (unsigned prior_pending = 0; prior_pending < 2; prior_pending++) {
				struct dma_fence previous = {.refs = 1, .status = 1};
				struct dma_fence user = {.refs = 1};
				struct dma_fence *fences[] = {&user};
				bool unmap = kinds[i] == DRM_LOONGGPU_VM_BIND_OP_UNMAP;
				struct drm_loonggpu_vm_bind_op op = {
					.op = kinds[i], .range = 1,
				};
				u32 out = 1;
				struct drm_loonggpu_vm_bind args = {
					.op_count = 1, .ops = (uintptr_t)&op,
					.out_syncobj_count = 1, .out_syncobjs = (uintptr_t)&out,
				};
				struct drm_file file = {};

				reset();
				bool additive = kinds[i] == DRM_LOONGGPU_VM_BIND_OP_MAP;
				previous.status = !prior_pending;
				/* MAP skips pending EXECs but rejects errors already visible. */
				if (additive && error && !prior_pending) user.status = -EIO;
				object_resv.fences = fences;
				object_resv.count = 1;
				vm.mapping_fence = dma_fence_get(&previous);
				expected_mapping = &previous;
				contents = leaf_contents = original_contents =
					kinds[i] != DRM_LOONGGPU_VM_BIND_OP_MAP;
				expected_ops = 1;
				expected_maps = !unmap;
				fallback_case = error ? FALLBACK_LATE_ERROR : FALLBACK_OLD_USERS;
				wait_hook = fallback_wait;
				assert(loonggpu_vm_bind_ioctl(NULL, &args, &file) == (error ? -EIO : 0));
				assert(waits == (prior_pending ? (error || additive ? 1 : 2) :
					additive ? 0 : 1) && !async_dispatches);
				if (additive && !error) assert(!user.status);
				assert(contents == (error ? original_contents : !unmap));
				assert(leaf_contents == contents && pte_replays == !error);
				assert(vm.mapping_seq == !error && vm.installed_seq == !error);
				assert(vm.last_destructive_seq == (!error && !additive));
				assert(signals == !error && user.refs == 1);
				dma_fence_put(vm.mapping_fence);
				vm.mapping_fence = NULL;
				free_fence_reserve();
				assert(previous.refs == 1 && update.refs == 1);
				assert(!writer && !access_locked && !reservations && !vm.bind_inflight);
				assert(!live_allocs && !raw_live && !bind_reserve.busy);
				assert(!pthread_rwlock_destroy(&vm.lock));
			}
		}
	}
	puts("PASS: default MAP bypasses pending EXEC but orders prior bind; REPLACE/UNMAP wait both, errors preserve old view and floor");
}

static void unmap_required_maintenance(void)
{
	for (unsigned int mode = 0; mode < 4; mode++) {
		struct drm_loonggpu_vm_bind_op op = {
			.op = DRM_LOONGGPU_VM_BIND_OP_UNMAP, .addr = 0, .range = 1,
		};
		u32 in = 0, out = 1;
		struct drm_loonggpu_vm_bind args = {
			.op_count = 1, .ops = (uintptr_t)&op,
			.in_syncobj_count = 1, .in_syncobjs = (uintptr_t)&in,
			.out_syncobj_count = 1, .out_syncobjs = (uintptr_t)&out,
		};
		struct drm_file file = {};
		reset();
		contents = leaf_contents = original_contents = 1;
		expected_ops = 1;
		expected_maps = 0;
		fail_fence_alloc = persistent_oom = true;
		if (mode == 1) {
			loonggpu_async_bind = force_async_fallback = true;
			args.flags |= DRM_LOONGGPU_VM_BIND_ASYNC;
		}
		if (mode == 2)
			op.addr = vm.gpuvm.mm_range;
		if (mode == 3)
			input.status = -EIO;
		int expected = mode == 2 ? -EINVAL : mode == 3 ? -EIO : 0;
		assert(loonggpu_vm_bind_ioctl(NULL, &args, &file) == expected);
		assert(nofail_calls == !expected && pte_replays == !expected && signals == !expected);
		assert(contents == (expected ? 1u : 0u) && leaf_contents == contents);
		assert(!writer && !access_locked && !reservations && !bind_reserve.busy);
		assert(!raw_live && !live_allocs && !vm.bind_inflight && vm.gpuvm.refs == 1);
		dma_fence_put(vm.mapping_fence);
		vm.mapping_fence = NULL;
		assert(update.refs == 1 && input.refs == 1);
		assert(!pthread_rwlock_destroy(&vm.lock));
	}
	puts("PASS: synchronous and async-fallback UNMAP allocate mandatory maintenance outside locks after reserve exhaustion; invalid ranges and failed inputs publish nothing");
}

static void ordinary_capture_pressure(void)
{
	struct drm_file file = {0};
	for (unsigned int kind = 0; kind < 2; kind++) {
		int steps = 0;
		for (int failure = 0; failure <= steps; failure++) {
			reset();
			force_reserve_capture = false;
			struct drm_loonggpu_vm_bind_op ops[2] = {
				{.op = kind ? DRM_LOONGGPU_VM_BIND_OP_UNMAP : DRM_LOONGGPU_VM_BIND_OP_MAP, .range = 1},
				{.op = kind ? DRM_LOONGGPU_VM_BIND_OP_UNMAP : DRM_LOONGGPU_VM_BIND_OP_MAP, .addr = 1, .range = 1},
			};
			struct drm_loonggpu_vm_bind args = {.op_count = 2, .ops = (uintptr_t)ops};
			struct loonggpu_vm_bind_request *req = NULL;
			fail_alloc = failure;
			int ret = loonggpu_vm_bind_request_capture(&device, &file, &args, &req);
			if (!failure) {
				steps = alloc_calls;
				assert(!ret && req && !req->reserve && !req->owners && !bind_reserve.busy);
				assert(req->ops != ops && req->txn.batch != reserve_batch);
			} else if (kind) {
				assert(!ret && req->reserve == &bind_reserve && bind_reserve.busy);
				if (failure > 2)
					assert(req != bind_reserve.request && req->ops != bind_reserve.ops);
			} else {
				assert(ret == -ENOMEM && !req);
			}
			assert(copies == (failure && failure <= 2 && kind ? 3 : 1)); /* Eligibility reads precede the sole accepted snapshot. */
			memset(ops, 0xa5, sizeof(ops));
			if (req) {
				assert(req->ops[0].range == 1 && req->ops[1].addr == 1);
				loonggpu_vm_bind_request_free(req);
			}
			assert(!live_allocs && !vm.bind_inflight && !bind_reserve.busy);
			assert(!vm.bind_admission_lock && vm.gpuvm.refs == 1 && object.refs == 1);
			assert(!pthread_rwlock_destroy(&vm.lock));
		}
	}
	puts("PASS: every ordinary MAP/UNMAP capture allocation failure has balanced ownership; UNMAP alone borrows reserve, revalidating the full snapshot after eligibility reads");

	for (unsigned int kind = 0; kind < 2; kind++) {
		for (unsigned int failure = 1; failure <= 4; failure++) {
			reset();
			force_reserve_capture = false;
			struct drm_loonggpu_vm_bind_op op = {
				.op = kind ? DRM_LOONGGPU_VM_BIND_OP_UNMAP : DRM_LOONGGPU_VM_BIND_OP_MAP, .range = 1,
			};
			struct drm_loonggpu_vm_bind args = {.op_count = 1, .ops = (uintptr_t)&op};
			struct loonggpu_vm_bind_request *req;
			assert(!loonggpu_vm_bind_request_capture(&device, &file, &args, &req));
			assert(!req->reserve);
			fail_alloc = alloc_calls + failure;
			int ret = loonggpu_vm_bind_admission_prepare(req);
			if (kind) {
				assert(!ret && req->reserve == &bind_reserve && req->owners == bind_reserve.owners);
				assert(req->ops != bind_reserve.ops && req->txn.batch != reserve_batch);
			} else {
				assert(ret == -ENOMEM && !req->owners && !req->reserve && !vm.bind_admission_lock);
			}
			loonggpu_vm_bind_request_free(req);
			assert(reserve_owners.refs == 1 && !live_allocs && !vm.bind_inflight);
			assert(!vm.bind_admission_lock && !bind_reserve.busy && object.refs == 1);
			assert(!pthread_rwlock_destroy(&vm.lock));
		}
	}
	puts("PASS: all four private owner-storage failures preserve MAP errors and give UNMAP the current prepaid arrays while keeping its heap capture");
	reset();
	force_reserve_capture = false;
	struct drm_loonggpu_vm_bind_op op = {.op = DRM_LOONGGPU_VM_BIND_OP_UNMAP, .range = 1};
	struct drm_loonggpu_vm_bind args = {.op_count = 1, .ops = (uintptr_t)&op};
	struct loonggpu_vm_bind_request *req;
	assert(!loonggpu_vm_bind_request_capture(&device, &file, &args, &req));
	admission_error = -EINTR;
	assert(loonggpu_vm_bind_request_run(req, false) == -EINTR);
	assert(!vm.bind_admission_lock && !req->owners && !prepares && !signals && !maps);
	loonggpu_vm_bind_request_free(req);
	assert(!live_allocs && !vm.bind_inflight && vm.gpuvm.refs == 1);
	assert(!pthread_rwlock_destroy(&vm.lock));
	puts("PASS: interrupted admission mutex acquisition releases the captured request without owners, edits or publication");
}

static struct loonggpu_vm_bind_request *pressure_blocker;
static void admit_pressure_blocker(void)
{
	reserve_wait_hook = NULL;
	assert(!vm.bind_admission_lock && bind_reserve.busy);
	assert(!loonggpu_vm_bind_admission_prepare(pressure_blocker));
	struct loonggpu_vm_bind_owners *old = pressure_blocker->owners;
	assert(old == bind_reserve.owners && old->refs == 2);
	/* A later MAP can replace the spare after this borrower's publication. */
	loonggpu_vm_bind_admission_end(pressure_blocker);
	assert(!mutex_lock_killable(&vm.bind_admission_lock));
	assert(!loonggpu_vm_bind_reserve_grow(&bind_reserve, 8));
	mutex_unlock(&vm.bind_admission_lock);
	assert(old != bind_reserve.owners && old->refs == 1);
	loonggpu_vm_bind_request_free(pressure_blocker);
	pressure_blocker = NULL;
}

static void pressure_admission_handoff(void)
{
	reset();
	force_reserve_capture = true;
	struct drm_file file = {0};
	struct drm_loonggpu_vm_bind_op op = {.op = DRM_LOONGGPU_VM_BIND_OP_UNMAP, .range = 1};
	struct drm_loonggpu_vm_bind args = {.op_count = 1, .ops = (uintptr_t)&op};
	bind_reserve.owners = NULL;
	assert(!loonggpu_vm_bind_reserve_grow(&bind_reserve, 4));
	assert(!loonggpu_vm_bind_request_capture(&device, &file, &args, &pressure_blocker));
	assert(pressure_blocker->reserve && !pressure_blocker->owners);
	force_reserve_capture = false;
	struct loonggpu_vm_bind_request *req;
	assert(!loonggpu_vm_bind_request_capture(&device, &file, &args, &req));
	fail_alloc = alloc_calls + 1;
	reserve_wait_hook = admit_pressure_blocker;
	assert(!loonggpu_vm_bind_admission_prepare(req));
	assert(!pressure_blocker && req->reserve && req->owners == bind_reserve.owners);
	assert(req->owners->capacity == 8 && req->owners->refs == 2);
	loonggpu_vm_bind_request_free(req);
	loonggpu_vm_bind_owners_put(bind_reserve.owners);
	bind_reserve.owners = &reserve_owners;
	assert(!live_allocs && !vm.bind_inflight && !vm.bind_admission_lock && !bind_reserve.busy);
	assert(!pthread_rwlock_destroy(&vm.lock));
	puts("PASS: owner-pressure wait drops admission mutex so prior borrower can enter; retry captures the replacement prepaid generation");
}

static void reserved_exec_initialization(void)
{
	for (int oom = 0; oom < 2; oom++) {
		reset();
		struct drm_gem_object *prepaid[3] = {0};
		struct drm_exec exec = {0};
		persistent_oom = oom;
		loonggpu_vm_bind_exec_init_reserved(&exec,
			DRM_EXEC_IGNORE_DUPLICATES, prepaid, ARRAY_SIZE(prepaid));
		assert(exec.initialized && exec.objects == prepaid && exec.max_objects == 3);
		assert(exec_init_allocs == 1 && !live_allocs && !exec.num_objects);
		assert(exec.contended == DRM_EXEC_DUMMY && !exec.prelocked);
		loonggpu_vm_bind_exec_fini_reserved(&exec);
		assert(!exec.initialized && !exec.objects && !live_allocs);
		persistent_oom = false;
		assert(!pthread_rwlock_destroy(&vm.lock));
	}
	puts("PASS: public drm_exec initialization uses prepaid storage under OOM and supports cleanup before runtime locks");
}

static void required_capture_policy(void)
{
	for (unsigned kind = 0; kind < 4; kind++) {
		reset();
		struct drm_file file = {0};
		struct drm_loonggpu_vm_bind_op ops[2] = {
			{.op = DRM_LOONGGPU_VM_BIND_OP_UNMAP, .range = 1},
			{.op = kind == 2 ? DRM_LOONGGPU_VM_BIND_OP_MAP : DRM_LOONGGPU_VM_BIND_OP_UNMAP,
			 .addr = 1, .range = 1},
		};
		struct drm_loonggpu_vm_bind args = {
			.op_count = kind ? 2 : 0, .ops = (uintptr_t)ops,
		};
		struct loonggpu_vm_bind_request *req = NULL;
		if (kind == 3) ops[0].range = 0;
		int ret = loonggpu_vm_bind_request_capture(&device, &file, &args, &req);
		assert(ret == (kind == 3 ? -EINVAL : 0));
		if (!ret) {
			assert(req->inputs.required == (kind == 1));
			loonggpu_vm_bind_request_free(req);
		}
		free_fence_reserve();
		assert(!live_allocs && !vm.bind_inflight);
		assert(!pthread_rwlock_destroy(&vm.lock));
	}
	puts("PASS: only validated nonempty pure UNMAP opts into required input capture; empty, mixed and invalid batches do not");
}

static struct drm_loonggpu_vm_bind_op *changing_ops;
static unsigned changing_mode;
static void change_pressure_operations(void)
{
	assert(bind_reserve.busy && !writer && !access_locked && !reservations);
	assert(!validations && !maps && !signals && !nofail_calls);
	if (changing_mode == 0) changing_ops[1].op = DRM_LOONGGPU_VM_BIND_OP_MAP;
	if (changing_mode == 1) changing_ops[0].addr = UINT64_MAX;
	if (changing_mode == 2) changing_ops[1].addr = 3;
	if (changing_mode == 3) fail_copy = copies + 1;
	if (changing_mode == 4) { vm.banned = true; return; }
	if (changing_mode == 5) return; /* Interrupted/model wait failure keeps prior borrower. */
	bind_reserve.busy = false; /* Previous borrower retires while this caller is unlocked. */
}
static void capture_pressure_snapshot(void)
{
	for (changing_mode = 0; changing_mode < 6; changing_mode++) {
		reset(); force_reserve_capture = true; persistent_oom = true;
		struct drm_loonggpu_vm_bind_op ops[2] = {
			{.op = DRM_LOONGGPU_VM_BIND_OP_UNMAP, .range = 1},
			{.op = DRM_LOONGGPU_VM_BIND_OP_UNMAP, .addr = 1, .range = 1},
		};
		struct drm_loonggpu_vm_bind args = {.op_count = 2, .ops = (uintptr_t)ops};
		struct drm_file file = {0};
		struct loonggpu_vm_bind_request *req = NULL;
		changing_ops = ops; reserve_wait_hook = change_pressure_operations;
		bind_reserve.busy = true;
		int expected = changing_mode == 0 ? -ENOMEM : changing_mode == 1 ? -EINVAL :
			changing_mode == 3 ? -EFAULT : changing_mode == 4 ? -ENOENT :
			changing_mode == 5 ? -EAGAIN : 0;
		assert(loonggpu_vm_bind_request_capture(&device, &file, &args, &req) == expected);
		assert(reserve_wait_calls == 1 && !maps && !signals && !nofail_calls);
		if (!expected) {
			assert(req && req->reserve && req->ops[1].addr == 3);
			memset(ops, 0xa5, sizeof(ops));
			assert(req->ops[0].op == DRM_LOONGGPU_VM_BIND_OP_UNMAP && req->ops[1].addr == 3);
			loonggpu_vm_bind_request_free(req);
		} else assert(!req && !validations);
		assert(bind_reserve.busy == (changing_mode >= 4));
		assert(reserve_wake_calls == (changing_mode < 4));
		assert(!live_allocs && !vm.bind_inflight && vm.gpuvm.refs == 1 && object.refs == 1);
		bind_reserve.busy = false;
		assert(!pthread_rwlock_destroy(&vm.lock));
	}
	for (unsigned count = 1; count <= LOONGGPU_VM_BIND_MAX_OPS; count *= 2) {
		for (unsigned fault = 0; fault < 4; fault++) {
			reset(); force_reserve_capture = true;
			struct drm_loonggpu_vm_bind_op *ops = calloc(count, sizeof(*ops));
			assert(ops);
			for (unsigned i = 0; i < count; i++)
				ops[i] = (struct drm_loonggpu_vm_bind_op){.op = DRM_LOONGGPU_VM_BIND_OP_UNMAP, .addr = i, .range = 1};
			struct drm_loonggpu_vm_bind args = {.op_count = count, .ops = (uintptr_t)ops};
			struct drm_file file = {0};
			struct loonggpu_vm_bind_request *req = NULL;
			fail_copy = fault == 1 ? 1 : fault == 2 ? count : fault == 3 ? count + 1 : 0;
			assert(loonggpu_vm_bind_request_capture(&device, &file, &args, &req) == (fault ? -EFAULT : 0));
			if (!fault) {
				assert(req->reserve && req->ops[count - 1].addr == count - 1 && copies == (int)count + 1);
				loonggpu_vm_bind_request_free(req);
			} else assert(!req && !validations);
			assert(!reserve_wait_calls && !live_allocs && !vm.bind_inflight && !bind_reserve.busy);
			assert(reserve_wake_calls == (!fault || fault == 3));
			assert(vm.gpuvm.refs == 1 && object.refs == 1);
			free(ops); assert(!pthread_rwlock_destroy(&vm.lock));
		}
	}
	puts("PASS: pressure eligibility is not publication; authoritative UNMAP snapshot survives user mutation, rejects MAP/range/copy changes after wait, and preserves prior borrower on ban/wait failure; 1..1024 operation/fault boundaries unwind exactly");
}

static void nonrelease_capture_pressure(void)
{
	for (unsigned op = 0; op < 3; op++)
	for (unsigned busy = 0; busy < 2; busy++)
	for (unsigned stage = 0; stage < 2; stage++) {
		reset();
		struct drm_loonggpu_vm_bind_op ops[2] = {
			{.op = DRM_LOONGGPU_VM_BIND_OP_UNMAP, .addr = 0, .range = 1},
			{.op = op == 0 ? DRM_LOONGGPU_VM_BIND_OP_MAP :
				op == 1 ? DRM_LOONGGPU_VM_BIND_OP_REPLACE : 99, .addr = 1, .range = 1},
		};
		struct drm_loonggpu_vm_bind args = {.op_count = 2, .ops = (uintptr_t)ops};
		struct drm_file file = {0};
		struct loonggpu_vm_bind_request *req = NULL;
		force_reserve_capture = true;
		if (!stage) fail_alloc = 1;
		bind_reserve.busy = busy;
		assert(loonggpu_vm_bind_request_capture(&device, &file, &args, &req) == -ENOMEM);
		assert(!req && bind_reserve.busy == busy && !validations && !maps);
		assert(!reserve_wait_calls && !reserve_wake_calls);
		assert(!live_allocs && !vm.bind_inflight && vm.gpuvm.refs == 1);
		bind_reserve.busy = false;
		assert(!pthread_rwlock_destroy(&vm.lock));
	}
	puts("PASS: MAP/REPLACE/mixed or unknown operations cannot borrow or wait for emergency capture storage after request/vector allocation failure");
}

static void barrier_retained_lifetime(void)
{
	for (unsigned overflow = 0; overflow < 2; overflow++) {
		struct drm_loonggpu_vm_bind args = {0};
		struct drm_file file = {0};
		struct loonggpu_vm_bind_request *req;
		struct drm_exec exec;
		reset();
		expected_ops = expected_maps = 0;
		assert(!loonggpu_vm_bind_request_capture(&device, &file, &args, &req));
		assert(!loonggpu_vm_bind_admission_prepare(req));
		assert(loonggpu_vm_bind_exec_prepare(req, &exec));
		assert(!loonggpu_reset_read_lock(&device));
		assert(!down_write_killable(&vm.lock));
		assert(!loonggpu_vm_bind_lock(req, &exec));
		int allocations_before = alloc_calls;
		if (overflow) exec.num_objects++;
		assert(loonggpu_vm_bind_transaction_prepare(req, &exec) == (overflow ? -E2BIG : 0));
		assert(alloc_calls == allocations_before && !maps && !pte_replays && !signals);
		if (overflow) exec.num_objects--;
		else {
			assert(req->txn.resv_owners == req->barrier_retained && req->txn.resv_reserved);
			assert(req->txn.resv_count == 1 && req->txn.resv_owners[0] == vm.gpuvm.r_obj);
			loonggpu_vm_bind_transaction_retire(req, 0);
		}
		loonggpu_vm_bind_exec_fini(&exec, req->txn.exec_reserved);
		up_write(&vm.lock);
		loonggpu_reset_read_unlock(&device);
		loonggpu_vm_bind_request_free(req);
		free_fence_reserve();
		assert(object.refs == 1 && old_object.refs == 1 && !live_allocs && !raw_live);
		assert(!vm.bind_inflight && vm.gpuvm.refs == 1);
		assert(!pthread_rwlock_destroy(&vm.lock));
	}
	puts("PASS: actual zero-op transaction retains root inline without allocation, rejects extra owner before editing, and returns references exactly");
}

static void retained_request_free(void)
{
	struct drm_loonggpu_vm_bind args = {0};
	struct drm_file file = {0};
	struct loonggpu_vm_bind_request *req;

	reset();
	assert(!loonggpu_vm_bind_request_capture(&device, &file, &args, &req));
	int before_allocs = live_allocs;
	int before_refs = vm.gpuvm.refs;
	req->retained = true;
	loonggpu_vm_bind_request_free(req);
	assert(live_allocs == before_allocs && vm.gpuvm.refs == before_refs);
	assert(vm.bind_inflight == 1);
	/* Fixture-only release of an empty request; no production force-free. */
	req->retained = false;
	loonggpu_vm_bind_request_free(req);
	free_fence_reserve();
	assert(!live_allocs && !vm.bind_inflight && vm.gpuvm.refs == 1);
	assert(!pthread_rwlock_destroy(&vm.lock));
	puts("PASS: ioctl cleanup cannot free a retained synchronous request or its VM owner");
}

/* The request-level asynchronous bit is the only selector: the module
 * parameter just decides whether the capability exists, so a request that
 * names an undefined bit or asks for a missing capability is refused instead
 * of being admitted on the synchronous path. */
static void async_flag_admission(void)
{
	struct drm_loonggpu_vm_bind_op op = {
		.op = DRM_LOONGGPU_VM_BIND_OP_UNMAP, .addr = 0, .range = 1,
	};
	u32 out = 1;
	struct drm_file file = {0};
	struct drm_loonggpu_vm_bind args = {
		.op_count = 1, .ops = (uintptr_t)&op,
		.out_syncobj_count = 1, .out_syncobjs = (uintptr_t)&out,
	};

	/* Undefined request-level bits fail before the VM is looked up, so no
	 * request, reservation or publication can be observed. */
	reset();
	contents = leaf_contents = original_contents = 1;
	args.flags = 1U << 4;
	assert(loonggpu_vm_bind_ioctl(NULL, &args, &file) == -EINVAL);
	assert(!async_dispatches && !pte_replays && !signals && !vm.bind_inflight);
	assert(vm.gpuvm.refs == 1 && contents == 1 && leaf_contents == 1);
	assert(!pthread_rwlock_destroy(&vm.lock));

	/* The bit without the advertised capability is refused, not silently
	 * turned into the synchronous path. */
	reset();
	contents = leaf_contents = original_contents = 1;
	loonggpu_async_bind = false;
	force_async_fallback = true;
	args.flags = DRM_LOONGGPU_VM_BIND_ASYNC;
	assert(loonggpu_vm_bind_ioctl(NULL, &args, &file) == -EINVAL);
	assert(!async_dispatches && !pte_replays && !signals && !vm.bind_inflight);
	assert(vm.gpuvm.refs == 1 && contents == 1 && !vm.mapping_seq);
	assert(!pthread_rwlock_destroy(&vm.lock));

	/* Same request with the capability: admitted asynchronously. */
	reset();
	contents = leaf_contents = original_contents = 1;
	expected_ops = 1;
	expected_maps = 0;
	loonggpu_async_bind = true;
	force_async_fallback = true;
	args.flags = DRM_LOONGGPU_VM_BIND_ASYNC;
	assert(loonggpu_vm_bind_ioctl(NULL, &args, &file) == 0);
	assert(async_dispatches == 1 && pte_replays == 1 && signals == 1);
	assert(!contents && leaf_contents == 0 && vm.installed_seq == vm.mapping_seq);
	if (vm.mapping_fence) {
		dma_fence_put(vm.mapping_fence);
		vm.mapping_fence = NULL;
	}
	free_fence_reserve();
	assert(!vm.bind_inflight && vm.gpuvm.refs == 1 && !live_allocs && !raw_live);
	assert(!pthread_rwlock_destroy(&vm.lock));

	/* The module parameter alone no longer implies asynchronous admission:
	 * the identical caller without the bit keeps the synchronous contract. */
	reset();
	contents = leaf_contents = original_contents = 1;
	expected_ops = 1;
	expected_maps = 0;
	loonggpu_async_bind = true;
	force_async_fallback = true;
	args.flags = 0;
	assert(loonggpu_vm_bind_ioctl(NULL, &args, &file) == 0);
	assert(!async_dispatches && pte_replays == 1 && signals == 1 && !contents);
	if (vm.mapping_fence) {
		dma_fence_put(vm.mapping_fence);
		vm.mapping_fence = NULL;
	}
	free_fence_reserve();
	assert(!vm.bind_inflight && vm.gpuvm.refs == 1 && !live_allocs && !raw_live);
	assert(!pthread_rwlock_destroy(&vm.lock));
	puts("PASS: per-request async bit selects admission; unknown bits and a missing capability are -EINVAL before any VM state, the parameter alone stays synchronous");
}

int main(void)
{
	retained_request_free();
	barrier_retained_lifetime();
	nonrelease_capture_pressure();
	capture_pressure_snapshot();
	required_capture_policy();
	reserved_exec_initialization();
	ordinary_capture_pressure();
	pressure_admission_handoff();
	request_slot_handoff();
	request_last_vm_reference();
	ordered_fallback(false);
	ordered_fallback(true);
	async_flag_admission();
	default_mutation_order();
	prepared_lifetime();
	transaction_alloc_failures();
	unmap_required_maintenance();
	reset();
	mixed_ops = true;
	contents = 3;
	fail_reservation = 3;
	assert(bind_ops(2) == -EINTR && contents == 3 && !maps && !pte_replays && !signals);
	puts("PASS: partial reservation failure releases locks without preparing a transaction");
	reset();
	vm.mapping_seq = U64_MAX;
	assert(bind_ops(2) == -EOVERFLOW && !maps && !prepares && !signals);
	reset();
	vm.mapping_seq = U64_MAX;
	assert(!bind_ops(0) && signals == 1 && !maps);
	puts("PASS: generation cannot wrap; zero-op does not consume a generation");
	request_lifetime();
	capture_failures();
	captured_owner_generation();
	pure_unmap_capture();
	range_validation();
	reset();
	assert(!bind_ops(2) && contents == 3 && maps == 2 && signals == 1);
	assert(pte_replays == 1 && leaf_contents == 3);
	puts("PASS: readers excluded through logical edits, one PTE replay and publication");
	reset();
	fail_batch_alloc = true;
	assert(bind_ops(2) == -ENOMEM && !contents && !maps && !rollbacks && !signals);
	reset();
	fail_map_prepare = 2;
	assert(bind_ops(2) == -ENOMEM && !contents && !maps && !rollbacks && !signals);
	reset();
	fail_alloc = 3;
	assert(bind_ops(2) == -ENOMEM && !maps && !map_prepares && !rollbacks);
	puts("PASS: later slot/map preparation failure releases resources before any mutation");
	reset();
	fail_map = 2;
	assert(bind_ops(2) == -EIO && !contents && rollbacks == 1 && !signals);
	assert(!pte_replays && !leaf_contents);
	puts("PASS: logical failure rolls back without entering PTE replay");
	reset();
	fail_pte_replay = -EIO;
	assert(bind_ops(2) == -EIO && pte_replays == 1 && !contents && !leaf_contents);
	assert(rollbacks == 1 && !flushes && !signals);
	puts("PASS: PTE replay failure rolls back without reclamation or publication");
	reset();
	fail_flush = -EIO;
	flush_published = true;
	assert(bind_ops(2) == -EIO && !signals && flushes == 1 && vm.banned);
	reset();
	fail_flush = -ENOMEM;
	assert(bind_ops(2) == -ENOMEM && !signals && !vm.banned && !contents && rollbacks == 1);
	for (int failure = 0; failure < 2; failure++) {
		reset();
		mixed_ops = true;
		contents = 3;
		fail_flush = failure ? -ENOMEM : 0;
		assert(bind_ops(2) == fail_flush && !vm.banned && reclaimed == 2);
		assert(!pending_tables && committed == 1);
		assert(contents == (failure ? 3 : 1));
		assert(leaf_contents == contents && pte_replays == 1);
		assert(reattached == (failure ? 2 : 0));
		assert(freed_tables == (failure ? 0 : 2));
		assert(signals == !failure);
	}
	puts("PASS: maintenance failure restores old mappings; success retires before commit");
	reset();
	fail_fence_alloc = true;
	assert(bind_ops(2) == -ENOMEM && !maps && !slots && !map_prepares && !flushes);
	assert(!signals && !vm.banned && raw_allocs == 2);
	reset();
	fail_access = -EBUSY;
	assert(bind_ops(2) == -EBUSY && !prepares && !maps && !signals && !vm.banned);
	reset();
	fail_lock = -EINTR;
	assert(bind_ops(2) == -EINTR && !prepares && !signals);
	reset();
	ban_on_lock = true;
	assert(bind_ops(2) == -ENOENT && !prepares && !signals);
	puts("PASS: update failure, interrupted lock and concurrent ban unwind ownership");
	reset();
	input.status = -EIO;
	assert(bind_ops(2) == -EIO && !prepares && !signals);
	reset();
	fail_wait = -EINTR;
	input.status = 0;
	assert(bind_ops(2) == -ERESTARTSYS && !prepares && !signals);
	reset();
	fail_validate = -EINVAL;
	assert(bind_ops(2) == -EINVAL && !prepares && !signals);
	puts("PASS: failed input completion cannot mutate mappings or publish output");
	reset();
	assert(!bind_ops(0) && signals == 1 && !prepares && !flushes && !maps);
	reset();
	input.status = -EIO;
	assert(bind_ops(0) == -EIO && !signals && !prepares);
	reset();
	ban_during_wait = true;
	input.status = 0;
	assert(bind_ops(0) == -ENOENT && !signals && !prepares);
	puts("PASS: zero-op bind waits inputs and performs no page-table update");
	reset();
	two_inputs = replace_second = true;
	input.status = 0;
	assert(!bind_ops(2) && maps == 2 && signals == 1);
	assert(syncs[2].fence == &replacement_input);
	reset();
	syncs[0].fence = NULL;
	assert(bind_ops(2) == -EINVAL && !maps && !signals);
	puts("PASS: ioctl snapshots every input before waiting and rejects empty syncobjs");
	return 0;
}
