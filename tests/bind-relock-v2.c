// SPDX-License-Identifier: MIT
/* Actual DRM tracking/ww retry flow; ww mutex task ownership is modeled. */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint32_t u32;
typedef uint64_t u64;
#define U32_MAX UINT32_MAX
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define max_t(t, a, b) ((t)(a) > (t)(b) ? (t)(a) : (t)(b))
#define min_t(t, a, b) ((t)(a) < (t)(b) ? (t)(a) : (t)(b))
#define kzalloc(size, flags) kvmalloc_array(1, size, flags)
#define kfree(p) kvfree(p)
#define kvcalloc(n, size, flags) kvmalloc_array(n, size, flags)
#define DRM_LOONGGPU_VM_BIND_OP_MAP 0
#define DRM_LOONGGPU_VM_BIND_OP_REPLACE 2
#define PAGE_SIZE 16384
#define GFP_KERNEL 0
#define BIT(n) (1u << (n))
#define DRM_LOONGGPU_VM_BIND_OP_UNMAP 1
#define LOONGGPU_VM_BIND_MAX_RESV 4097
#define likely(x) (x)
#define unlikely(x) (x)
#define __maybe_unused __attribute__((unused))
#define CAT_(a, b) a##b
#define CAT(a, b) CAT_(a, b)
#define __UNIQUE_ID(x) CAT(x, __COUNTER__)
#define WARN_ON_ONCE(x) ({ bool bad = (x); assert(!bad); bad; })
#define WARN_ON(x) WARN_ON_ONCE(x)
struct ww_acquire_ctx { int owner; unsigned int acquired; bool active, done; };
struct dma_resv { struct ww_acquire_ctx *ctx; };
struct drm_gem_object { struct dma_resv *resv; unsigned int refs; };
static int reservation_ww_class;
static int task = 1, tickets, allocations, allocation_calls, slow_locks;
static bool forbid_alloc, fail_alloc, allow_fence_slots;
static int fence_reserve_calls, fail_fence_reserve;
static int fail_allocation_call, read_locked, read_error;
static struct dma_resv *contend;
static void *kvmalloc_array(size_t n, size_t size, int flags)
{
	assert(!forbid_alloc && !read_locked);
	allocation_calls++;
	if (fail_alloc || allocation_calls == fail_allocation_call)
		return NULL;
	void *p = calloc(n, size);

	assert(p);
	allocations++;
	return p;
}
static void *kvrealloc(void *p, size_t size, int flags)
{
	assert(!forbid_alloc && !read_locked);
	allocation_calls++;
	if (fail_alloc || allocation_calls == fail_allocation_call)
		return NULL;
	if (!p)
		allocations++;
	p = realloc(p, size);
	assert(p);
	return p;
}
static void kvfree(void *p)
{
	if (p) {
		assert(allocations-- > 0);
		free(p);
	}
}
static void drm_gem_object_get(struct drm_gem_object *obj)
{
	assert(obj && obj->refs);
	obj->refs++;
}
static void drm_gem_object_put(struct drm_gem_object *obj)
{
	if (obj) {
		assert(obj->refs > 1);
		obj->refs--;
	}
}
static void ww_acquire_init(struct ww_acquire_ctx *ctx, int *class)
{
	assert(!ctx->active);
	*ctx = (struct ww_acquire_ctx){ .owner = task, .active = true };
	tickets++;
}
static void ww_acquire_done(struct ww_acquire_ctx *ctx)
{
	assert(ctx->active && ctx->owner == task);
	ctx->done = true;
}
static void ww_acquire_fini(struct ww_acquire_ctx *ctx)
{
	assert(ctx->active && ctx->owner == task && !ctx->acquired);
	ctx->active = false;
	assert(tickets-- > 0);
}
static int dma_resv_lock(struct dma_resv *r, struct ww_acquire_ctx *ctx)
{
	assert(ctx->active && ctx->owner == task && !ctx->done);
	if (r->ctx == ctx)
		return -EALREADY;
	assert(!r->ctx);
	if (r == contend && ctx->acquired) {
		contend = NULL;
		return -EDEADLK;
	}
	r->ctx = ctx;
	ctx->acquired++;
	return 0;
}
static int dma_resv_lock_interruptible(struct dma_resv *r, struct ww_acquire_ctx *ctx)
{
	return dma_resv_lock(r, ctx);
}
static void dma_resv_lock_slow(struct dma_resv *r, struct ww_acquire_ctx *ctx)
{
	assert(!ctx->acquired && !r->ctx);
	slow_locks++;
	assert(!dma_resv_lock(r, ctx));
}
static int dma_resv_lock_slow_interruptible(struct dma_resv *r, struct ww_acquire_ctx *ctx)
{
	dma_resv_lock_slow(r, ctx);
	return 0;
}
static void dma_resv_unlock(struct dma_resv *r)
{
	assert(r->ctx && r->ctx->owner == task && r->ctx->acquired);
	r->ctx->acquired--;
	r->ctx = NULL;
}
static int dma_resv_reserve_fences(struct dma_resv *r, unsigned int n)
{
	assert(!forbid_alloc || allow_fence_slots); /* Only the upstream comparison reserves unused slots. */
	assert(r->ctx && n == 1);
	return ++fence_reserve_calls == fail_fence_reserve ? -ENOMEM : 0;
}
#include "drm-exec.h"
#include "drm-exec.inc"
struct loonggpu_vm_bind_async {
	struct drm_exec exec;
	bool exec_ready, exec_reserved;
};
struct drm_loonggpu_vm_bind_op { unsigned int op; u64 addr, range, offset; };
struct drm_gpuva {
	struct { struct drm_gem_object *obj; u64 offset; } gem;
	struct { u64 addr, range; } va;
};
struct drm_gpuvm {
	struct drm_gpuva *vas;
	unsigned int count;
	struct drm_gem_object *r_obj;
};
struct loonggpu_vm { struct drm_gpuvm gpuvm; int lock, bind_admission_lock; };
#define lockdep_assert_held(p) ((void)(p))
#define drm_gpuvm_for_each_va(va, vm) \
	for (unsigned int va_index = 0; \
	     va_index < (vm)->count && ((va) = &(vm)->vas[va_index], 1); va_index++)
#define drm_gpuvm_for_each_va_range(node, vm, start, end) \
	drm_gpuvm_for_each_va(node, vm) \
		if ((node)->va.addr < (end) && (node)->va.addr + (node)->va.range > (start))
static int down_read_killable(int *lock)
{
	assert(!read_locked && !tickets);
	if (read_error)
		return read_error;
	read_locked = 1;
	return 0;
}
static void up_read(int *lock) { assert(read_locked); read_locked = 0; }
struct drm_gpuva_op_map {
	struct { u64 addr, range; } va;
	struct { struct drm_gem_object *obj; u64 offset; } gem;
};
struct drm_gpuvm_map_req { struct drm_gpuva_op_map map; };
struct drm_gpuva_op_unmap { struct drm_gpuva *va; bool keep; };
struct drm_gpuva_op_remap {
	struct drm_gpuva_op_map *prev, *next;
	struct drm_gpuva_op_unmap *unmap;
};
enum { DRM_GPUVA_OP_MAP, DRM_GPUVA_OP_REMAP, DRM_GPUVA_OP_UNMAP };
struct drm_gpuva_op {
	int op;
	union {
		struct drm_gpuva_op_map map;
		struct drm_gpuva_op_unmap unmap;
		struct drm_gpuva_op_remap remap;
	};
};
struct drm_gpuvm_ops {
	int (*sm_step_map)(struct drm_gpuva_op *, void *);
	int (*sm_step_remap)(struct drm_gpuva_op *, void *);
	int (*sm_step_unmap)(struct drm_gpuva_op *, void *);
};
#define drm_gpuvm_for_each_va_range_safe(va, next, vm, start, end) \
	for (unsigned int vi = 0; vi < (vm)->count && \
	     ((va) = &(vm)->vas[vi], (next) = NULL, (void)(next), 1); vi++) \
		if ((va)->va.addr < (end) && (va)->va.addr + (va)->va.range > (start))
static bool drm_gpuvm_range_valid(struct drm_gpuvm *vm, u64 addr, u64 range)
{
	return range && addr < 64 && range <= 64 - addr;
}
#include "gpuvm-lock.inc"
typedef unsigned int refcount_t;
static void refcount_set(refcount_t *r, unsigned int n) { assert(n); *r = n; }
static void refcount_inc(refcount_t *r) { assert(*r); (*r)++; }
static bool refcount_dec_and_test(refcount_t *r) { assert(*r); return !--*r; }
#include "owner-types.inc"
struct loonggpu_vm_bind_reserve {
	struct loonggpu_vm_bind_owners *owners;
	bool busy;
};
struct loonggpu_vm_bind_request {
	struct drm_gem_object *barrier_admission[2], *barrier_relock[2], *barrier_retained[1];
	struct loonggpu_vm_bind_async *async;
	struct loonggpu_vm *vm;
	struct drm_gem_object **objs;
	struct loonggpu_vm_bind_reserve *reserve;
	struct loonggpu_vm_bind_owners *owners;
	struct drm_loonggpu_vm_bind_op *ops;
	unsigned int op_count;
	struct { struct drm_gem_object **resv_owners; unsigned int resv_count; bool exec_reserved; } txn;
};
#include "production.inc"

static void reserve_destroy(struct loonggpu_vm_bind_reserve *reserve)
{
	loonggpu_vm_bind_owners_put(reserve->owners);
	reserve->owners = NULL;
	assert(!allocations && !tickets);
}

static void prepaid_owner_cases(void)
{
	/* Cross the former cap, then a second growth boundary. The first call
	 * models MAP capture, before its new mapping becomes visible. */
	static const unsigned int sizes[] = {4096, 4097, 4098, 8195};
	for (unsigned int trial = 0; trial < sizeof(sizes) / sizeof(sizes[0]); trial++) {
		unsigned int n = sizes[trial];
		struct dma_resv *reservations = calloc(n + 1, sizeof(*reservations));
		struct drm_gem_object *bos = calloc(n + 1, sizeof(*bos));
		struct drm_gpuva *vas = calloc(n, sizeof(*vas));
		struct loonggpu_vm_bind_reserve reserve = {.busy = true};
		struct loonggpu_vm vm = {.gpuvm = {.vas = vas, .count = n - 1, .r_obj = &bos[n]}};
		struct drm_loonggpu_vm_bind_op op = {.op = DRM_LOONGGPU_VM_BIND_OP_MAP};
		struct loonggpu_vm_bind_async async = {0};
		struct loonggpu_vm_bind_request req = {
			.vm = &vm, .reserve = &reserve, .ops = &op, .op_count = 1, .async = &async,
		};
		struct drm_exec exec = {0};

		assert(reservations && bos && vas);
		for (unsigned int i = 0; i <= n; i++)
			bos[i] = (struct drm_gem_object){.resv = &reservations[i], .refs = 1};
		for (unsigned int i = 0; i < n; i++)
			vas[i] = (struct drm_gpuva){.gem.obj = &bos[i], .va = {2 * i, 1}};
		assert(!loonggpu_vm_bind_reserve_grow(&reserve, 4097));
		assert(!loonggpu_vm_bind_reserve_prepare(&vm, &reserve, &op, 1));
		assert(reserve.owners->capacity >= n + 1);
		vm.gpuvm.count = n; /* The prepaid MAP may now introduce its owner. */
		op = (struct drm_loonggpu_vm_bind_op){
			.op = DRM_LOONGGPU_VM_BIND_OP_UNMAP, .range = 2 * n,
		};
		struct drm_gem_object **admission = reserve.owners->admission_objects;
		struct drm_gem_object **relock = reserve.owners->relock_objects;
		int calls = allocation_calls;
		unsigned int capacity = reserve.owners->capacity;
		req.owners = loonggpu_vm_bind_owners_get(reserve.owners);
		forbid_alloc = true;
		assert(!loonggpu_vm_bind_reserve_prepare(&vm, &reserve, &op, 1));
		for (unsigned int retry = 0; retry < 2; retry++) {
			task = 1;
			contend = retry ? &reservations[n / 2] : NULL;
			slow_locks = 0;
			forbid_alloc = false;
			/* Both contexts are prepared before any reservation is locked.
			 * A failed optional allocation cannot reject prepaid UNMAP. */
			fail_alloc = retry;
			assert(loonggpu_vm_bind_exec_prepare(&req, &exec));
			assert(!loonggpu_vm_bind_relock_init(&req, capacity));
			fail_alloc = false;
			assert(!tickets);
			forbid_alloc = true;
			assert(!loonggpu_vm_bind_lock(&req, &exec));
			assert(exec.num_objects == n + 1 && exec.objects == admission);
			assert(slow_locks == (int)retry && req.txn.exec_reserved);
			for (unsigned int i = 0; i < exec.num_objects; i++)
				reserve.owners->retained[i] = exec.objects[i];
			req.txn.resv_owners = reserve.owners->retained;
			req.txn.resv_count = exec.num_objects;
			loonggpu_vm_bind_exec_fini(&exec, req.txn.exec_reserved);
			assert(!tickets);
			assert(async.exec.objects == relock && async.exec.max_objects == capacity + 1);
			task = 2;
			contend = retry ? &reservations[n / 3] : NULL;
			assert(!loonggpu_vm_bind_relock(&req, &async.exec));
			loonggpu_vm_bind_relock_fini(&async);
			assert(!tickets && allocation_calls == calls + 2 * (int)(retry + 1));
		}
		assert(reserve.owners->capacity == capacity && reserve.owners->admission_objects == admission &&
		       reserve.owners->relock_objects == relock);
		for (unsigned int i = 0; i <= n; i++)
			assert(bos[i].refs == 1 && !reservations[i].ctx);
		forbid_alloc = false;
		loonggpu_vm_bind_owners_put(req.owners);
		reserve_destroy(&reserve);
		free(vas);
		free(bos);
		free(reservations);
	}
	puts("PASS: MAP prepays owner capacity beyond 4097; UNMAP admission and worker replay never reallocate VM arrays");

	/* Partial growth cannot destroy the previous usable capacity. */
	for (unsigned int failure = 1; failure <= 4; failure++) {
		struct drm_gpuva vas[4] = {0};
		struct drm_gem_object obj = {0};
		struct loonggpu_vm vm = {.gpuvm = {.vas = vas, .count = 4}};
		struct loonggpu_vm_bind_reserve reserve = {.busy = true};
		struct drm_loonggpu_vm_bind_op op = {.op = DRM_LOONGGPU_VM_BIND_OP_REPLACE};
		for (unsigned int i = 0; i < 4; i++)
			vas[i].gem.obj = &obj;
		assert(!loonggpu_vm_bind_reserve_grow(&reserve, 4));
		struct drm_gem_object **owners = reserve.owners->retained;
		struct drm_gem_object **admission = reserve.owners->admission_objects;
		struct drm_gem_object **relock = reserve.owners->relock_objects;
		int calls = allocation_calls;
		read_error = -EINTR;
		assert(loonggpu_vm_bind_reserve_prepare(&vm, &reserve, &op, 1) == -EINTR);
		assert(allocation_calls == calls);
		read_error = 0;
		fail_allocation_call = calls + failure;
		assert(loonggpu_vm_bind_reserve_prepare(&vm, &reserve, &op, 1) == -ENOMEM);
		assert(reserve.owners->capacity == 4 && reserve.owners->retained == owners &&
		       reserve.owners->admission_objects == admission && reserve.owners->relock_objects == relock);
		assert(allocations == 4 && !read_locked && vm.gpuvm.count == 4);
		fail_allocation_call = 0;
		assert(!loonggpu_vm_bind_reserve_prepare(&vm, &reserve, &op, 1));
		assert(reserve.owners->capacity == 8 && allocations == 4);
		/* Removal never shrinks the retained high-water capacity. */
		vm.gpuvm.count = 0;
		forbid_alloc = true;
		assert(!loonggpu_vm_bind_reserve_prepare(&vm, &reserve, &op, 1));
		assert(reserve.owners->capacity == 8);
		forbid_alloc = false;
		reserve_destroy(&reserve);
	}
	puts("PASS: MAP/REPLACE growth interruption and each OOM preserve old capacity; retry grows all arrays outside locks");
}

static void bounded_unmap_cases(void)
{
	struct dma_resv reservations[7] = {0};
	struct drm_gem_object bos[7];
	struct drm_gpuva vas[7];
	struct loonggpu_vm_bind_reserve reserve = {.busy = true};
	struct loonggpu_vm vm = {.gpuvm = {.vas = vas, .count = 7, .r_obj = &bos[0]}};
	struct drm_loonggpu_vm_bind_op op = {
		.op = DRM_LOONGGPU_VM_BIND_OP_UNMAP, .addr = 2, .range = 5,
	};
	struct loonggpu_vm_bind_request req = {.vm = &vm, .reserve = &reserve, .ops = &op, .op_count = 1};
	struct drm_exec exec = {0};
	for (unsigned int i = 0; i < 7; i++) {
		bos[i] = (struct drm_gem_object){.resv = &reservations[i], .refs = 1};
		vas[i] = (struct drm_gpuva){.gem.obj = &bos[i], .va = {i, 1}};
	}
	/* Owners 0(root),2,3,4 fill the bound. Later mappings alias these,
	 * including a split of owner 2; VA 1 is outside the UNMAP range. */
	bos[5].resv = &reservations[3];
	vas[6].gem.obj = &bos[2];
	assert(!loonggpu_vm_bind_reserve_grow(&reserve, 4));
	req.owners = loonggpu_vm_bind_owners_get(reserve.owners);
	int calls = allocation_calls;
	task = 1;
	assert(loonggpu_vm_bind_exec_prepare(&req, &exec));
	forbid_alloc = true;
	assert(!loonggpu_vm_bind_lock(&req, &exec));
	assert(exec.num_objects == 4 && !reservations[1].ctx && !reservations[5].ctx);
	loonggpu_vm_bind_exec_fini(&exec, req.txn.exec_reserved);
	/* Fault the invariant: one more distinct owner must fail before upstream
	 * drm_exec can reallocate and invalidate the reserve's base pointer. */
	vas[6].gem.obj = &bos[6];
	struct drm_gem_object **saved = reserve.owners->admission_objects;
	forbid_alloc = false;
	assert(loonggpu_vm_bind_exec_prepare(&req, &exec));
	forbid_alloc = true;
	assert(loonggpu_vm_bind_lock(&req, &exec) == -E2BIG);
	assert(exec.objects == saved && exec.num_objects == 4);
	loonggpu_vm_bind_exec_fini(&exec, req.txn.exec_reserved);
	assert(reserve.owners->admission_objects == saved && allocation_calls == calls + 2);
	for (unsigned int i = 0; i < 7; i++)
		assert(bos[i].refs == 1 && !reservations[i].ctx);
	forbid_alloc = false;
	loonggpu_vm_bind_owners_put(req.owners);
	reserve_destroy(&reserve);
	puts("PASS: reserved UNMAP handles range edges, splits and aliases at capacity; overflow cannot reallocate VM storage");
}

/* A modeled admission replaces the VM spare while the previous request still
 * owns its generation. Use upstream drm_exec again after replacement and after
 * dropping the VM's spare to expose stale base pointers or mutable lookups. */
static void owner_generation_lifetime(void)
{
	for (unsigned int order = 0; order < 2; order++) {
		struct dma_resv reservations[3] = {0};
		struct drm_gem_object bos[3];
		struct drm_gpuva va[2];
		struct loonggpu_vm_bind_reserve reserve = {.busy = true};
		struct loonggpu_vm vm = {.gpuvm = {.vas = va, .count = 2, .r_obj = &bos[0]}};
		struct drm_loonggpu_vm_bind_op op = {.op = DRM_LOONGGPU_VM_BIND_OP_UNMAP, .range = 2};
		struct loonggpu_vm_bind_async async = {0};
		struct loonggpu_vm_bind_request req = {
			.vm = &vm, .reserve = &reserve, .ops = &op, .op_count = 1, .async = &async,
		};
		struct drm_exec exec = {0};
		for (unsigned int i = 0; i < 3; i++)
			bos[i] = (struct drm_gem_object){.resv = &reservations[i], .refs = 1};
		for (unsigned int i = 0; i < 2; i++)
			va[i] = (struct drm_gpuva){.gem.obj = &bos[i + 1], .va = {i, 1}};
		assert(!loonggpu_vm_bind_reserve_grow(&reserve, 3));
		req.owners = loonggpu_vm_bind_owners_get(reserve.owners);
		struct loonggpu_vm_bind_owners *old = req.owners;
		assert(old->refs == 2 && allocations == 4);
		task = 1;
		assert(loonggpu_vm_bind_exec_prepare(&req, &exec));
		assert(!loonggpu_vm_bind_lock(&req, &exec));
		assert(exec.objects == old->admission_objects && exec.num_objects == 3);
		for (unsigned int i = 0; i < 3; i++)
			old->retained[i] = exec.objects[i];
		req.txn.resv_owners = old->retained;
		req.txn.resv_count = 3;
		loonggpu_vm_bind_exec_fini(&exec, req.txn.exec_reserved);
		assert(!loonggpu_vm_bind_relock_init(&req, 3));
		for (unsigned int failure = 1; failure <= 4; failure++) {
			fail_allocation_call = allocation_calls + failure;
			assert(loonggpu_vm_bind_reserve_grow(&reserve, 9) == -ENOMEM);
			assert(reserve.owners == old && old->refs == 2 && allocations == 4);
		}
		fail_allocation_call = 0;
		assert(!loonggpu_vm_bind_reserve_grow(&reserve, 9));
		assert(reserve.owners != old && old->refs == 1 && allocations == 8);
		assert(old->capacity == 3 && async.exec.objects == old->relock_objects);
		assert(reserve.owners->capacity == 9 && !reserve.owners->retained[0]);
		if (!order) {
			loonggpu_vm_bind_owners_put(reserve.owners);
			reserve.owners = NULL;
			assert(allocations == 4);
		}
		forbid_alloc = true;
		task = 2;
		contend = &reservations[1];
		assert(!loonggpu_vm_bind_relock(&req, &async.exec));
		assert(async.exec.num_objects == 3 && req.txn.resv_owners == old->retained);
		loonggpu_vm_bind_relock_fini(&async);
		/* A fresh admission using the retained snapshot must not consult the
		 * VM spare, which is either different or already released. */
		task = 1;
		forbid_alloc = false;
		assert(loonggpu_vm_bind_exec_prepare(&req, &exec));
		forbid_alloc = true;
		assert(!loonggpu_vm_bind_lock(&req, &exec));
		assert(exec.objects == old->admission_objects && exec.max_objects == 4);
		loonggpu_vm_bind_exec_fini(&exec, req.txn.exec_reserved);
		forbid_alloc = false;
		loonggpu_vm_bind_owners_put(req.owners);
		req.owners = NULL;
		assert(allocations == (order ? 4 : 0));
		reserve_destroy(&reserve);
		for (unsigned int i = 0; i < 3; i++)
			assert(bos[i].refs == 1 && !reservations[i].ctx);
	}
	puts("PASS: captured owner generation survives every failed growth, replacement and either release order; upstream admission and worker use only its arrays");
}

/* Execute the public initializer and fini from Linux, including the unused
 * context path: no ww ticket may be created on the admission task. */
static void reserved_public_init_cases(void)
{
	for (unsigned int oom = 0; oom < 2; oom++) {
		struct loonggpu_vm_bind_owners *owners = loonggpu_vm_bind_owners_alloc(4);
		struct drm_loonggpu_vm_bind_op op = {.op = DRM_LOONGGPU_VM_BIND_OP_UNMAP};
		struct loonggpu_vm_bind_async async = {0};
		struct loonggpu_vm_bind_request req = {
			.owners = owners, .ops = &op, .op_count = 1, .async = &async,
		};
		struct drm_exec exec = {0};
		int live = allocations, calls = allocation_calls;

		assert(owners);
		task = 1;
		fail_alloc = oom;
		assert(loonggpu_vm_bind_exec_prepare(&req, &exec));
		assert(!loonggpu_vm_bind_relock_init(&req, owners->capacity));
		fail_alloc = false;
		assert(allocations == live && allocation_calls == calls + 2);
		assert(!tickets && !exec.num_objects && !async.exec.num_objects);
		assert(exec.objects == owners->admission_objects && exec.max_objects == 5);
		assert(async.exec.objects == owners->relock_objects && async.exec.max_objects == 5);
		forbid_alloc = true;
		task = 3;
		loonggpu_vm_bind_exec_fini(&exec, req.txn.exec_reserved);
		loonggpu_vm_bind_relock_fini(&async);
		assert(allocations == live && !tickets);
		forbid_alloc = false;
		loonggpu_vm_bind_owners_put(owners);
		assert(!allocations);
	}
	puts("PASS: public upstream init uses prepaid arrays despite optional OOM, frees temporary storage and finalizes unused contexts without a task ticket");
}

/* Compare actual Linux split/merge callbacks with the bounded production path.
 * Only the ww mutex and VA index are modeled; both algorithms and DRM tracking
 * are compiled from source. Input VAs are sorted, disjoint, and unchanged. */
static int upstream_lock(struct loonggpu_vm_bind_request *req, struct drm_exec *exec)
{
	int ret = 0;

	drm_exec_until_all_locked(exec) {
		ret = drm_exec_lock_obj(exec, req->vm->gpuvm.r_obj);
		drm_exec_retry_on_contention(exec);
		if (ret) break;
		for (unsigned i = 0; i < req->op_count; i++) {
			struct drm_loonggpu_vm_bind_op *op = &req->ops[i];
			if (op->op != DRM_LOONGGPU_VM_BIND_OP_MAP) {
				ret = drm_gpuvm_sm_unmap_exec_lock(&req->vm->gpuvm, exec, op->addr, op->range);
				drm_exec_retry_on_contention(exec);
				if (ret) break;
			}
			if (op->op != DRM_LOONGGPU_VM_BIND_OP_UNMAP) {
				struct drm_gpuvm_map_req map = {.map = {
					.va = {op->addr, op->range}, .gem = {req->objs[i], op->offset}}};
				ret = drm_gpuvm_sm_map_exec_lock(&req->vm->gpuvm, exec, 1, &map);
				drm_exec_retry_on_contention(exec);
				if (ret) break;
			}
		}
	}
	return ret;
}

static void mixed_prepaid_tracking(void)
{
	unsigned trials = 0;
	for (unsigned shape = 0; shape < 4; shape++)
	for (unsigned first = 0; first < 3; first++)
	for (unsigned second = 0; second < 3; second++)
	for (unsigned addr = 0; addr < 12; addr++)
	for (unsigned range = 1; range <= 7; range++)
	for (unsigned mode = 0; mode < 3; mode++) {
		struct dma_resv resv[6] = {0};
		struct drm_gem_object bo[6];
		struct drm_gpuva vas[3];
		for (unsigned i = 0; i < 6; i++)
			bo[i] = (struct drm_gem_object){.resv = &resv[i], .refs = 1};
		for (unsigned i = 0; i < 3; i++)
			vas[i] = (struct drm_gpuva){.gem = {&bo[i + 1], i * 4}, .va = {2 + i * 4, 3}};
		if (shape == 1) vas[2].gem.obj = &bo[1];
		if (shape == 2) bo[3].resv = bo[1].resv;
		if (shape == 3) vas[1].gem.obj = NULL;
		struct loonggpu_vm vm = {.gpuvm = {.vas = vas, .count = 3, .r_obj = &bo[0]}};
		struct drm_loonggpu_vm_bind_op ops[2] = {
			{.op = first, .addr = addr, .range = range, .offset = addr},
			{.op = second, .addr = 4, .range = 8, .offset = 2},
		};
		struct drm_gem_object *incoming[2] = {&bo[4], shape == 1 ? &bo[1] : &bo[5]};
		struct loonggpu_vm_bind_async async = {0};
		struct loonggpu_vm_bind_request req = {
			.vm = &vm, .ops = ops, .objs = incoming, .op_count = 2, .async = &async,
		};
		unsigned expected_mask = 0;
		int expected_ret = 0;
		for (unsigned bounded = 0; bounded < 2; bounded++) {
			struct drm_exec exec = {0};
			task = 1; slow_locks = 0;
			contend = mode == 1 ? &resv[1] : mode == 2 ? &resv[4] : NULL;
			fence_reserve_calls = 0; fail_fence_reserve = 0;
			if (bounded) {
				req.owners = loonggpu_vm_bind_owners_alloc(6);
				assert(req.owners);
				fail_alloc = true; /* Public init's temporary allocations are optional. */
				assert(loonggpu_vm_bind_exec_prepare(&req, &exec));
				assert(!loonggpu_vm_bind_relock_init(&req, 6));
				fail_alloc = false;
			} else drm_exec_init(&exec, DRM_EXEC_IGNORE_DUPLICATES, 7);
			int calls = allocation_calls;
			allow_fence_slots = !bounded; forbid_alloc = true;
			int ret = bounded ? loonggpu_vm_bind_lock(&req, &exec) : upstream_lock(&req, &exec);
			unsigned mask = 0;
			for (unsigned i = 0; i < 6; i++) if (resv[i].ctx) mask |= 1u << i;
			if (!bounded) { expected_ret = ret; expected_mask = mask; }
			else {
				assert(ret == expected_ret && mask == expected_mask);
				assert(!fence_reserve_calls);
				assert(exec.objects == req.owners->admission_objects);
				assert(async.exec.objects == req.owners->relock_objects);
				if (!ret) {
					req.txn.resv_count = exec.num_objects;
					for (unsigned i = 0; i < exec.num_objects; i++)
						req.owners->retained[i] = exec.objects[i];
					req.txn.resv_owners = req.owners->retained;
				}
			}
			loonggpu_vm_bind_exec_fini(&exec, bounded);
			if (bounded) {
				task = 2; contend = mode == 1 ? &resv[1] : mode == 2 ? &resv[4] : NULL;
				if (!ret) {
					assert(!loonggpu_vm_bind_relock(&req, &async.exec));
					mask = 0;
					for (unsigned i = 0; i < 6; i++) if (resv[i].ctx) mask |= 1u << i;
					assert(mask == expected_mask);
				}
				loonggpu_vm_bind_relock_fini(&async);
				loonggpu_vm_bind_owners_put(req.owners);
			}
			forbid_alloc = allow_fence_slots = false; fail_fence_reserve = 0; contend = NULL;
			assert(!allocations && !tickets && calls == allocation_calls);
			for (unsigned i = 0; i < 6; i++) assert(bo[i].refs == 1 && !resv[i].ctx);
		}
		trials++;
	}
	printf("PASS: %u mixed MAP/REPLACE/UNMAP cases match actual Linux GPUVM lock traversal; ranges, holes, aliases, old/incoming ww retry, no bind fence-slot allocation and worker owner replay use prepaid arrays\n", trials);
}

/* Reject any attempted reservation allocation. The old upstream preparation
 * asks for a slot even though bind never publishes a BO fence; the driver must
 * still lock the full owner set and hand it to the worker without that request. */
static void bind_slot_failure_cases(void)
{
	for (unsigned operation = 0; operation < 2; operation++)
	for (unsigned alias = 0; alias < 2; alias++) {
		struct dma_resv resv[3] = {0};
		struct drm_gem_object bo[3];
		for (unsigned i = 0; i < 3; i++)
			bo[i] = (struct drm_gem_object){&resv[i], 1};
		if (alias) bo[2].resv = bo[1].resv;
		struct drm_gpuva old = {.gem = {&bo[1], 0}, .va = {2, 4}};
		struct loonggpu_vm vm = {.gpuvm = {.r_obj = &bo[0], .vas = &old, .count = 1}};
		struct drm_loonggpu_vm_bind_op op = {
			.op = operation ? DRM_LOONGGPU_VM_BIND_OP_REPLACE : DRM_LOONGGPU_VM_BIND_OP_MAP,
			.addr = 1, .range = 6,
		};
		struct drm_gem_object *incoming = &bo[2];
		struct loonggpu_vm_bind_request req = {.vm = &vm, .ops = &op, .objs = &incoming, .op_count = 1};
		struct drm_exec exec = {0};
		task = 1;
		drm_exec_init(&exec, DRM_EXEC_IGNORE_DUPLICATES, 4);
		fence_reserve_calls = 0; fail_fence_reserve = 1;
		assert(upstream_lock(&req, &exec) == -ENOMEM);
		assert(fence_reserve_calls == 1);
		drm_exec_fini(&exec);

		req.owners = loonggpu_vm_bind_owners_alloc(3);
		assert(loonggpu_vm_bind_exec_prepare(&req, &exec));
		forbid_alloc = true; fence_reserve_calls = 0;
		assert(!loonggpu_vm_bind_lock(&req, &exec));
		assert(!fence_reserve_calls && exec.num_objects == (alias ? 2u : 3u));
		for (unsigned i = 0; i < 3; i++) assert(bo[i].resv->ctx == &exec.ticket);
		loonggpu_vm_bind_exec_fini(&exec, req.txn.exec_reserved);
		loonggpu_vm_bind_owners_put(req.owners);
		forbid_alloc = false; fail_fence_reserve = 0;
		assert(!allocations && !tickets);
		for (unsigned i = 0; i < 3; i++) assert(bo[i].refs == 1 && !resv[i].ctx);
	}
	puts("PASS: four MAP/REPLACE/shared-reservation cases reject unused-slot OOM in the upstream preparation control, while lock-only admission retains every owner without allocation");
}

static void bounded_incoming_owners(void)
{
	for (unsigned operation = 0; operation < 2; operation++)
	for (unsigned alias = 0; alias < 2; alias++)
	for (unsigned capacity = 0; capacity <= 2; capacity++) {
		struct dma_resv resv[2] = {0};
		struct drm_gem_object bo[2] = {{&resv[0], 1}, {&resv[1], 1}};
		if (alias) bo[1].resv = bo[0].resv;
		struct loonggpu_vm vm = {.gpuvm = {.r_obj = &bo[0]}};
		struct drm_loonggpu_vm_bind_op op = {.op = operation ? DRM_LOONGGPU_VM_BIND_OP_REPLACE : DRM_LOONGGPU_VM_BIND_OP_MAP, .addr = 1, .range = 1};
		struct drm_gem_object *incoming = &bo[1];
		struct loonggpu_vm_bind_request req = {.vm = &vm, .ops = &op, .objs = &incoming, .op_count = 1};
		struct drm_exec exec = {0};
		req.owners = loonggpu_vm_bind_owners_alloc(2);
		req.owners->capacity = capacity; /* Deliberately fault the proven bound. */
		task = 1;
		assert(loonggpu_vm_bind_exec_prepare(&req, &exec));
		struct drm_gem_object **saved = req.owners->admission_objects;
		int calls = allocation_calls;
		forbid_alloc = true;
		int expected = !capacity || (!alias && capacity < 2) ? -E2BIG : 0;
		assert(loonggpu_vm_bind_lock(&req, &exec) == expected);
		assert(exec.objects == saved && req.owners->admission_objects == saved);
		assert(exec.num_objects == (expected ? capacity : alias ? 1u : 2u));
		loonggpu_vm_bind_exec_fini(&exec, req.txn.exec_reserved);
		loonggpu_vm_bind_owners_put(req.owners);
		forbid_alloc = allow_fence_slots = false;
		assert(allocation_calls == calls && !tickets && !allocations);
		for (unsigned i = 0; i < 2; i++) assert(bo[i].refs == 1 && !resv[i].ctx);
	}
	puts("PASS: 12 MAP/REPLACE root/incoming owner-capacity cases reject overflow before reallocating and accept shared reservations at the limit");
}

static void barrier_tracking_cases(void)
{
	for (unsigned oom = 0; oom < 2; oom++)
	for (unsigned retry = 0; retry < 2; retry++) {
		struct dma_resv root_resv = {0}, other_resv = {0};
		struct drm_gem_object root = {.resv = &root_resv, .refs = 1};
		struct drm_gem_object alias = {.resv = &root_resv, .refs = 1};
		struct drm_gem_object other = {.resv = &other_resv, .refs = 1};
		struct loonggpu_vm vm = {.gpuvm = {.r_obj = &root}};
		struct loonggpu_vm_bind_async async = {0};
		struct loonggpu_vm_bind_request req = {.vm = &vm, .async = &async};
		struct drm_exec admission = {0};
		task = 1;
		fail_alloc = oom;
		assert(loonggpu_vm_bind_exec_prepare(&req, &admission));
		assert(!loonggpu_vm_bind_relock_init(&req, 1));
		fail_alloc = false;
		int calls = allocation_calls;
		assert(!allocations && !tickets && admission.objects == req.barrier_admission);
		forbid_alloc = true;
		contend = retry ? &root_resv : NULL;
		drm_exec_until_all_locked(&admission) {
			int ret = loonggpu_vm_bind_lock_obj(&req, &admission, &root);
			drm_exec_retry_on_contention(&admission);
			assert(!ret && admission.num_objects == 1);
			assert(!loonggpu_vm_bind_lock_obj(&req, &admission, &alias));
			assert(loonggpu_vm_bind_lock_obj(&req, &admission, &other) == -E2BIG);
		}
		loonggpu_vm_bind_exec_fini(&admission, req.txn.exec_reserved);
		req.barrier_retained[0] = &root;
		req.txn.resv_owners = req.barrier_retained; req.txn.resv_count = 1;
		task = 2;
		contend = retry ? &root_resv : NULL;
		assert(!loonggpu_vm_bind_relock(&req, &async.exec));
		assert(async.exec.objects == req.barrier_relock && async.exec.num_objects == 1);
		loonggpu_vm_bind_relock_fini(&async);
		assert(!allocations && !tickets && allocation_calls == calls);
		assert(root.refs == 1 && alias.refs == 1 && other.refs == 1);
		assert(!root_resv.ctx && !other_resv.ctx);
		assert(loonggpu_vm_bind_relock_init(&req, 2) == -E2BIG && !async.exec_ready);
		forbid_alloc = false;
	}
	puts("PASS: root-only barrier tracking survives optional init OOM and real DRM ww retry, accepts aliases, rejects extra owners, transfers to worker and frees no inline storage");
}

int main(void)
{
	bind_slot_failure_cases();
	barrier_tracking_cases();
	bounded_incoming_owners();
	mixed_prepaid_tracking();
	reserved_public_init_cases();
	owner_generation_lifetime();
	prepaid_owner_cases();
	bounded_unmap_cases();
	static const unsigned int counts[] = {0, 1, 2, 17, 2049, 4097};

	for (unsigned int trial = 0; trial < sizeof(counts) / sizeof(counts[0]); trial++) {
		unsigned int n = counts[trial];

		for (int mode = 0; mode < 3; mode++) {
			struct dma_resv *resv = calloc(n + 1, sizeof(*resv));
			struct drm_gem_object *bos = calloc(n + 1, sizeof(*bos));
			struct drm_gem_object **owners = calloc(n + 1, sizeof(*owners));
			struct loonggpu_vm_bind_async async = {0};
			struct loonggpu_vm_bind_request req = {
				.async = &async, .op_count = 1, .txn = { .resv_owners = owners, .resv_count = n },
			};

			assert(resv && bos && owners && !allocations && !tickets);
			for (unsigned int i = 0; i < n; i++) {
				bos[i] = (struct drm_gem_object){ .resv = &resv[i], .refs = 1 };
				owners[i] = &bos[i];
			}
			if (mode == 2 && n >= 3)
				bos[n - 1].resv = &resv[0];
			task = 1;
			assert(!loonggpu_vm_bind_relock_init(&req, n));
			assert(async.exec_ready && !tickets && !async.exec.num_objects);
			int calls = allocation_calls;

			forbid_alloc = true;
			task = 2; /* Worker is a different task from admission. */
			slow_locks = 0;
			contend = mode && n >= 3 ? &resv[n / 2] : NULL;
			assert(!loonggpu_vm_bind_relock(&req, &async.exec));
			assert(tickets == 1 && slow_locks == (mode && n >= 3));
			assert(async.exec.num_objects == n - (mode == 2 && n >= 3));
			/* End each ticket in its acquiring task. Reinitialize only the
			 * unused public context outside locks, retaining the same array. */
			for (unsigned resume = 0; resume < 3; resume++) {
				struct drm_gem_object **saved = async.exec.objects;
				unsigned int capacity = async.exec.max_objects;
				loonggpu_vm_bind_exec_fini_reserved(&async.exec);
				assert(!tickets);
				for (unsigned int i = 0; i < n; i++)
					assert(!resv[i].ctx && bos[i].refs == 1);
				forbid_alloc = false; fail_alloc = true;
				loonggpu_vm_bind_exec_init_reserved(&async.exec,
					DRM_EXEC_IGNORE_DUPLICATES, saved, capacity);
				fail_alloc = false; forbid_alloc = true;
				assert(async.exec.objects == saved && !tickets);
				task++; /* Next workqueue invocation runs on another task. */
				assert(!loonggpu_vm_bind_relock(&req, &async.exec));
				assert(tickets == 1 && async.exec.ticket.owner == task);
			}
			loonggpu_vm_bind_relock_fini(&async);
			assert(!tickets && !allocations && allocation_calls == calls + 3);
			/* A consumed context cannot start a second ticket or allocate. */
			assert(loonggpu_vm_bind_relock(&req, &async.exec) == -EIO);
			loonggpu_vm_bind_relock_fini(&async);
			forbid_alloc = false;
			for (unsigned int i = 0; i < n; i++)
				assert(!resv[i].ctx && bos[i].refs == 1);
			free(owners);
			free(bos);
			free(resv);
		}
	}
	puts("PASS: actual drm_exec handles 0..4097 retained owners, modeled deadlock retry "
	     "and shared reservations with allocation-free locked phases and three task changes despite optional init OOM");
	struct loonggpu_vm_bind_async async = {0};
	struct loonggpu_vm_bind_request req = { .async = &async, .op_count = 1 };

	task = 1;
	fail_alloc = true;
	assert(loonggpu_vm_bind_relock_init(&req, 7) == -ENOMEM && !tickets);
	loonggpu_vm_bind_relock_fini(&async);
	assert(!allocations && !tickets);
	fail_alloc = false;
	assert(!loonggpu_vm_bind_relock_init(&req, 7) && !tickets);
	task = 3; /* Unstarted storage is safe to discard without a foreign ticket. */
	loonggpu_vm_bind_relock_fini(&async);
	assert(!allocations && !tickets);
	puts("PASS: storage failure is synchronous; init starts no task-owned ww ticket; "
	     "unused storage and active worker tickets each finalize exactly once");
	return 0;
}
