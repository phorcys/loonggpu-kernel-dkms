// SPDX-License-Identifier: MIT
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../include/uapi/drm/loonggpu_drm.h"

typedef uint64_t u64;
typedef uint32_t u32;
#define INIT_LIST_HEAD(p) init_list(p)
#define kcalloc(n, size, flags) kzalloc((n) * (size), flags)
#define GFP_KERNEL 0
#define __GFP_NOFAIL 1
#define PAGE_SIZE 4096
#define BUILD_BUG_ON(x) _Static_assert(!(x), "allocation exceeds one page")
#define kzalloc_obj(p, flags) kzalloc(sizeof(p), flags)
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define WRITE_ONCE(v, x) ((v) = (x))
#define READ_ONCE(v) (v)
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
#define unlikely(x) (x)
static bool test_warn(bool value) { return value; }
#define WARN_ON_ONCE(x) test_warn(!!(x))
#define IS_ERR(p) ((uintptr_t)(p) >= (uintptr_t)-4095)
#define PTR_ERR(p) ((intptr_t)(p))
#define dev_info(...) ((void)0)
#define dev_err(...) ((void)0)
#define dev_warn_ratelimited(...) ((void)0)
struct list_head {
	struct list_head *next, *prev;
};
static void init_list(struct list_head *h)
{
	h->next = h->prev = h;
}
static void list_add_tail(struct list_head *n, struct list_head *h)
{
	n->prev = h->prev;
	n->next = h;
	h->prev->next = n;
	h->prev = n;
}
static void list_del(struct list_head *n)
{
	n->prev->next = n->next;
	n->next->prev = n->prev;
}
#define list_for_each_entry_safe(p, t, h, m)                                                       \
	for (struct list_head *n = (h)->next, *nn;                                                 \
	     n != (h) &&                                                                           \
	     ((nn = n->next), (p) = container_of(n, __typeof__(*(p)), m),                          \
			      (t) = nn == (h) ? NULL : container_of(nn, __typeof__(*(t)), m), 1);  \
	     n = nn)
#define list_for_each_entry(p, h, m) \
	for (struct list_head *n = (h)->next; \
	     n != (h) && ((p) = container_of(n, __typeof__(*(p)), m), 1); n = n->next)
static bool list_empty(struct list_head *h) { return h->next == h; }
#define list_last_entry(h, type, member) container_of((h)->prev, type, member)
static void list_splice_tail_init(struct list_head *src, struct list_head *dst)
{
	if (list_empty(src))
		return;
	src->next->prev = dst->prev;
	dst->prev->next = src->next;
	src->prev->next = dst;
	dst->prev = src->prev;
	init_list(src);
}
static int alloc_at, alloc_calls, nofail_calls, held_locks;
static int allocations, alloc_fail, obtain_fail, update_fail, clear_fail, pin_fail;
static size_t pin_alloc_size;
static int clears, clear_at, restores, waits;
static int updates, pin_calls, objects_freed, vm_bos, held_resvs;
static int prepare_error, wait_error, insert_error, restore_error;
static bool ban_on_update, teardown_guard, teardown_flushed;
/* Residency model switch: off keeps the historical pin-until-unmap model. */
static bool loonggpu_residency_evict;
static int reset_access, reset_error, reset_calls;
static bool final_withdrawal, hold_armed;
static int armed_error;
static inline int loonggpu_reset_read_lock(void *adev)
{
	assert(!held_resvs && !held_locks && !reset_access);
	reset_calls++;
	if (reset_error) return reset_error;
	reset_access = 1;
	return 0;
}
static inline void loonggpu_reset_read_unlock(void *adev)
{
	assert(reset_access && !held_locks && !held_resvs);
	reset_access = 0;
}
static void *live_objects[4096];
static void *kzalloc(size_t n, int flags)
{
	if (flags & __GFP_NOFAIL) {
		assert(n <= PAGE_SIZE && !held_resvs && !held_locks && !reset_access);
		nofail_calls++;
	}
	if (n == pin_alloc_size && ++pin_calls == pin_fail)
		return NULL;
	if ((++alloc_calls == alloc_at || alloc_fail) && !(flags & __GFP_NOFAIL))
		return NULL;
	void *p = calloc(1, n);

	assert(p);
	assert(allocations < (int)ARRAY_SIZE(live_objects));
	live_objects[allocations++] = p;
	return p;
}
static void kfree(void *p)
{
	if (p) {
		int i;
		for (i = 0; i < allocations && live_objects[i] != p; i++) {}
		assert(i < allocations); /* Reject interior, duplicate and foreign frees. */
		live_objects[i] = live_objects[--allocations];
		free(p);
	}
}
static void down_write(int *l)
{
	assert(!*l);
	*l = 1;
	held_locks++;
}
static void up_write(int *l)
{
	assert(*l);
	*l = 0;
	assert(held_locks-- > 0);
}
#define spin_lock_irqsave(l, flags) do { (flags) = 0; down_write(l); } while (0)
#define spin_unlock_irqrestore(l, flags) do { (void)(flags); up_write(l); } while (0)
#define lockdep_assert_held_write(l) assert(*(l))
#define lockdep_assert_held(l) assert(*(l))
#define mutex_lock(l) down_write(l)
#define mutex_unlock(l) up_write(l)
struct drm_gpuvm_bo;
struct drm_gem_object;
struct dma_resv {
	bool locked;
	struct drm_gem_object *obj;
};
struct drm_gem_object {
	struct dma_resv *resv;
	struct drm_gpuvm_bo *association;
	int refs;
};
struct ttm_buffer_object { struct drm_gem_object base; };
struct loonggpu_bo {
	union {
		struct drm_gem_object obj;
		struct ttm_buffer_object tbo;
	};
	struct dma_resv resv;
	int pins;
};
struct drm_gpuvm {
	struct list_head vas;
	int refs;
};
struct drm_gpuvm_bo {
	struct drm_gpuvm *vm;
	struct drm_gem_object *obj;
	int refs;
	bool ext;
};
struct va_range {
	u64 addr, range;
};
struct va_gem {
	struct drm_gem_object *obj;
	u64 offset;
};
struct drm_gpuva {
	struct drm_gpuvm *vm;
	struct drm_gpuvm_bo *vm_bo;
	struct va_range va;
	struct va_gem gem;
	struct list_head node;
};
struct drm_gpuva_op_map {
	struct va_range va;
	struct va_gem gem;
};
struct drm_gpuva_op_unmap {
	struct drm_gpuva *va;
};
struct drm_gpuva_op_remap {
	struct drm_gpuva_op_map *prev, *next;
	struct drm_gpuva_op_unmap *unmap;
};
struct drm_gpuva_op {
	struct drm_gpuva_op_map map;
	struct drm_gpuva_op_remap remap;
	struct drm_gpuva_op_unmap unmap;
};
struct loonggpu_vm_undo {
	struct list_head node;
	struct loonggpu_vm_gpuva *old_va, *new_va[2];
	u64 pte_addr, pte_range;
	bool pte_touched;
};
struct loonggpu_vm_pin {
	struct list_head node;
	struct loonggpu_bo *bo;
	struct drm_gem_object *obj;
};
typedef u64 atomic64_t;
static inline u64 atomic64_read(atomic64_t *p) { return *p; }
static inline void atomic64_inc(atomic64_t *p) { ++*p; }
struct loonggpu_device { atomic64_t bo_move_seq; };
struct loonggpu_vm_gpuva {
	struct drm_gpuva base;
	struct loonggpu_vm_pin *pin;
	u64 pte_flags;
	u32 access_flags;
	struct loonggpu_vm_undo unmap_undo;
};
struct loonggpu_vm {
	struct loonggpu_device *adev;
	struct drm_gpuvm gpuvm;
	struct loonggpu_vm_bind_reserve *bind_reserve;
	int lock, pt_lock, pins_lock, bind_reserve_lock;
	struct list_head pins;
	bool needs_flush, banned, rollback_failed;
	u64 pt_gen;
	struct list_head failed_bind;
};
struct loonggpu_vm_pt_plan;
struct loonggpu_vm_bind_ctx {
	struct loonggpu_vm *vm;
	struct loonggpu_vm_pt_plan *pt_plan;
	struct drm_gpuvm_bo *map_vm_bo;
	struct drm_gpuva_op_map prepared_map;
	struct loonggpu_vm_pin *map_pin;
	bool pte_started, withdrawal_cleared;
	struct loonggpu_vm_gpuva *new_va, *prev_va, *next_va;
	struct loonggpu_vm_undo *map_undo;
	struct loonggpu_vm_pin *prev_pin, *next_pin;
	bool slots_reserved;
	struct list_head undo;
	u64 pte_flags;
	u32 access_flags;
};
#define LOONGGPU_VM_BIND_FENCE_RESERVE 2
struct loonggpu_vm_bind_reserve {
	struct loonggpu_vm_bind_ctx *batch, *raw_slots;
	struct drm_gem_object **objs;
	struct loonggpu_fence *fences[LOONGGPU_VM_BIND_FENCE_RESERVE];
};
static u64 loonggpu_vm_bind_pte_flags(u32 flags) { return flags; }
#define drm_gpuvm_for_each_va(v, g) \
	for (struct list_head *n = (g)->vas.next; \
	     n != &(g)->vas && ((v) = container_of(n, struct drm_gpuva, node), (void)(v), 1); \
	     n = n->next)

static struct drm_gpuva *test_gpuva_first(struct drm_gpuvm *g, u64 start, u64 end)
{
	struct drm_gpuva *v;

	assert(end > start);
	drm_gpuvm_for_each_va(v, g) {
		if (v->va.addr < end && v->va.addr + v->va.range > start)
			return v;
	}
	return NULL;
}

static struct drm_gpuva *test_gpuva_next(struct drm_gpuva *v)
{
	if (v->node.next == &v->vm->vas)
		return NULL;
	return container_of(v->node.next, struct drm_gpuva, node);
}

#define drm_gpuvm_for_each_va_range(v, g, start, end) \
	for ((v) = test_gpuva_first(g, start, end); \
	     (v) && (v)->va.addr < (end); (v) = test_gpuva_next(v))
#define drm_gpuvm_for_each_va_safe(v, t, g) list_for_each_entry_safe(v, t, &(g)->vas, node)
static struct loonggpu_bo *loonggpu_bo_from_obj(struct drm_gem_object *o)
{
	return (struct loonggpu_bo *)o;
}
static void drm_gem_object_get(struct drm_gem_object *o)
{
	assert(o->refs > 0);
	o->refs++;
}
static void drm_gem_object_put(struct drm_gem_object *o)
{
	assert(o->refs > 0);
	if (!--o->refs) {
		assert(!o->resv->locked && !o->association);
		assert(!loonggpu_bo_from_obj(o)->pins);
		objects_freed++;
	}
}
static void dma_resv_lock(struct dma_resv *r, void *ctx)
{
	assert(!r->locked && r->obj->refs > 0 && !held_resvs);
	r->locked = true;
	held_resvs++;
}
static void dma_resv_unlock(struct dma_resv *r)
{
	assert(r->locked && r->obj->refs > 0 && held_resvs == 1);
	r->locked = false;
	held_resvs--;
}
static struct drm_gpuvm_bo *drm_gpuvm_bo_obtain_locked(struct drm_gpuvm *v,
						       struct drm_gem_object *o)
{
	assert(o->resv->locked);
	if (obtain_fail)
		return (void *)(intptr_t)-ENOMEM;
	if (!o->association) {
		o->association = kzalloc(sizeof(*o->association), 0);
		assert(o->association);
		o->association->vm = v;
		o->association->obj = o;
		drm_gem_object_get(o);
		v->refs++;
		vm_bos++;
	}
	assert(o->association->vm == v);
	o->association->refs++;
	return o->association;
}
static void drm_gpuvm_bo_put(struct drm_gpuvm_bo *b)
{
	assert(b && b->refs > 0 && b->obj->resv->locked);
	if (!--b->refs) {
		b->obj->association = NULL;
		b->vm->refs--;
		vm_bos--;
		drm_gem_object_put(b->obj);
		kfree(b);
	}
}
static void drm_gpuvm_bo_extobj_add(struct drm_gpuvm_bo *b)
{
	b->ext = true;
}
static void drm_gpuva_link(struct drm_gpuva *v, struct drm_gpuvm_bo *b)
{
	assert(b && b->refs > 0 && b->obj == v->gem.obj && b->ext);
	assert(b->obj->resv->locked && !v->vm_bo);
	v->vm_bo = b;
	b->refs++;
}
static void drm_gpuva_unlink(struct drm_gpuva *v)
{
	assert(v->vm_bo);
	drm_gpuvm_bo_put(v->vm_bo);
	v->vm_bo = NULL;
}
static int drm_gpuva_insert(struct drm_gpuvm *g, struct drm_gpuva *v);
static void drm_gpuva_map(struct drm_gpuvm *g, struct drm_gpuva *v, struct drm_gpuva_op_map *m)
{
	v->vm = g;
	v->va = m->va;
	v->gem = m->gem;
	assert(!drm_gpuva_insert(g, v));
}
static int drm_gpuva_insert(struct drm_gpuvm *g, struct drm_gpuva *v)
{
	struct drm_gpuva *cur;
	struct list_head *before = &g->vas;

	if (insert_error)
		return insert_error;
	drm_gpuvm_for_each_va(cur, g) {
		if (cur->va.addr >= v->va.addr + v->va.range) {
			before = &cur->node;
			break;
		}
		assert(cur->va.addr + cur->va.range <= v->va.addr);
	}
	v->vm = g;
	list_add_tail(&v->node, before);
	g->refs++;
	return 0;
}
static void drm_gpuva_remove(struct drm_gpuva *v)
{
	assert(!teardown_guard || (reset_access && teardown_flushed));
	list_del(&v->node);
	v->vm->refs--;
}
static void drm_gpuva_unmap(struct drm_gpuva_op_unmap *u)
{
	drm_gpuva_remove(u->va);
}
static void drm_gpuva_remap(struct drm_gpuva *p, struct drm_gpuva *n, struct drm_gpuva_op_remap *r)
{
	struct drm_gpuvm *g = r->unmap->va->vm;

	drm_gpuva_unmap(r->unmap);
	if (p)
		drm_gpuva_map(g, p, r->prev);
	if (n)
		drm_gpuva_map(g, n, r->next);
}
static void drm_gpuva_op_remap_to_unmap_range(struct drm_gpuva_op_remap *r, u64 *a, u64 *l)
{
	*a = r->prev ? r->prev->va.addr + r->prev->va.range : r->unmap->va->va.addr;
	*l = (r->next ? r->next->va.addr : r->unmap->va->va.addr + r->unmap->va->va.range) - *a;
}
#define dma_resv_assert_held(r) assert((r)->locked)
static void ttm_bo_pin(struct ttm_buffer_object *tbo)
{
	struct loonggpu_bo *bo = loonggpu_bo_from_obj(&tbo->base);

	assert(bo->resv.locked);
	bo->pins++;
}
static void ttm_bo_unpin(struct ttm_buffer_object *tbo)
{
	struct loonggpu_bo *bo = loonggpu_bo_from_obj(&tbo->base);

	assert(bo->resv.locked && bo->pins > 0);
	bo->pins--;
}
static int loonggpu_vm_pin_add(struct loonggpu_vm *vm, struct loonggpu_bo *bo,
			       struct loonggpu_vm_pin **out);
static u64 model_pt[64];

static int loonggpu_vm_pte_map(struct loonggpu_vm *v, u64 a, struct loonggpu_bo *b, u64 off,
				  u64 len, u64 flags)
{
	assert(v->lock && b->resv.locked);
	if (++updates == update_fail) {
		/* Model a failed operation that already changed its first PTE. */
		model_pt[a / 0x1000] = 0xbad;
		v->banned |= ban_on_update;
		return -EIO;
	}
	assert(b->pins > 0);
	assert((a + len) / 0x1000 <= 64);
	for (u64 i = 0; i < len / 0x1000; i++)
		model_pt[a / 0x1000 + i] = (0x100000 + off + i * 0x1000) | flags | 1;
	return 0;
}
static int loonggpu_vm_pte_clear(struct loonggpu_vm *v, u64 a, u64 len)
{
	assert(v->lock && held_resvs == 1);
	if (++clears == clear_at || clear_fail) {
		model_pt[a / 0x1000] = 0;
		return -EIO;
	}
	assert((a + len) / 0x1000 <= 64);
	for (u64 i = 0; i < len / 0x1000; i++)
		model_pt[a / 0x1000 + i] = 0;
	return 0;
}
static int loonggpu_vm_wait_last_use(struct loonggpu_vm *vm)
{
	assert(vm->lock && vm->pt_lock);
	waits++;
	return wait_error;
}
static int loonggpu_vm_pte_prepare_locked(struct loonggpu_vm *vm,
					struct loonggpu_vm_pt_plan *plan, u64 addr,
					struct loonggpu_bo *bo, u64 offset, u64 len,
					struct loonggpu_vm_pin **pin)
{
	assert(vm->lock && vm->pt_lock && bo->resv.locked);
	if (prepare_error)
		return prepare_error;
	return loonggpu_vm_pin_add(vm, bo, pin);
}
static int loonggpu_vm_pt_restore_pending(struct loonggpu_vm *vm)
{
	assert(vm->lock);
	restores++;
	return restore_error;
}
static int loonggpu_vm_pt_plan_install(struct loonggpu_vm *vm,
				      struct loonggpu_vm_pt_plan *plan)
{
	mutex_lock(&vm->pt_lock);
	int ret = loonggpu_vm_wait_last_use(vm);

	mutex_unlock(&vm->pt_lock);
	return ret;
}
struct dma_fence { int status; };
struct loonggpu_fence { bool armed; };
static struct loonggpu_fence *external_fence;
static struct loonggpu_fence *loonggpu_fence_alloc(void)
{
	return kzalloc(sizeof(struct loonggpu_fence), GFP_KERNEL);
}
static int discard_flush_error, discard_flushes;
static int loonggpu_vm_flush_retirement(struct loonggpu_vm *vm,
				       struct loonggpu_fence **prepared)
{
	assert(vm->lock && vm->banned);
	discard_flushes++;
	if (teardown_guard) {
		assert(reset_access && !held_resvs);
		struct drm_gpuva *va;
		unsigned count = 0;
		drm_gpuvm_for_each_va(va, &vm->gpuvm) {
			assert(va->vm_bo && loonggpu_bo_from_obj(va->gem.obj)->pins);
			count++;
		}
		assert(count == 3 && vm->gpuvm.refs == 6);
		for (unsigned i = 0; i < 12; i++) assert(!model_pt[i]);
		teardown_flushed = !discard_flush_error;
	}
	if (discard_flush_error)
		return discard_flush_error; /* Pre-arm service error preserves raw. */
	/* Teardown executes actual allocation/return helpers. Maintenance itself
	 * is a service model; other GPUVA tests model only journal retirement. */
	if (final_withdrawal) {
		struct loonggpu_fence *raw = prepared ? *prepared : loonggpu_fence_alloc();
		if (!raw) return -ENOMEM;
		assert(!raw->armed);
		raw->armed = true;
		if (prepared) *prepared = NULL;
		if (hold_armed) {
			assert(!external_fence);
			external_fence = raw;
		} else {
			kfree(raw); /* Model immediate independent completion/release. */
		}
		return armed_error;
	}
	return 0;
}

/* Service boundary of the real lock-yielding helper (covered by vm-use).
 * unmap_all must release its first runtime-lock scope before calling us. */
static int loonggpu_vm_lock_retirement(struct loonggpu_vm *vm,
		struct loonggpu_fence **prepared)
{
	assert(!vm->lock && !reset_access && !held_resvs && !held_locks);
	int ret=loonggpu_reset_read_lock(vm->adev);
	if (ret) return ret;
	down_write(&vm->lock);
	ret=loonggpu_vm_flush_retirement(vm, prepared);
	if (ret) {
		up_write(&vm->lock);
		loonggpu_reset_read_unlock(vm->adev);
	}
	return ret;
}

static int discard_user_status, discard_step_status;
static struct dma_fence discard_user, discard_completion;
enum { LOONGGPU_VM_UPDATE_WAIT = 1, LOONGGPU_VM_UPDATE_RETRY, LOONGGPU_VM_UPDATE_ALLOC };
static int loonggpu_vm_update_dependency(struct loonggpu_vm *vm,
		struct dma_fence *dependency, struct dma_fence **out)
{
	*out = NULL;
	if (dependency && dependency->status <= 0) {
		*out = dependency;
		return dependency->status ?: LOONGGPU_VM_UPDATE_WAIT;
	}
	return 0;
}
static int loonggpu_vm_pending_use(struct loonggpu_vm *vm, struct dma_fence **out)
{
	assert(vm->lock && vm->pt_lock);
	*out = discard_user_status > 0 ? &discard_user : NULL;
	return discard_user_status;
}
static int loonggpu_vm_flush_step(struct loonggpu_vm *vm,
		struct loonggpu_fence **prepared, struct dma_fence *dependency,
		struct dma_fence **out, bool retirement)
{
	assert(retirement);
	*out = discard_step_status == LOONGGPU_VM_UPDATE_WAIT ? &discard_completion : NULL;
	return discard_step_status ?: loonggpu_vm_flush_retirement(vm, prepared);
}

#include "production.inc"

static void clean_ctx(struct loonggpu_vm_bind_ctx *c)
{
	loonggpu_vm_bind_map_fini(c);
	if (!list_empty(&c->undo) && !c->pte_started)
		assert(!loonggpu_vm_bind_apply_ptes(c));
	loonggpu_vm_bind_commit(c);
	loonggpu_vm_bind_ctx_slots_free(c);
}
static struct loonggpu_vm_gpuva *map(struct loonggpu_vm_bind_ctx *c, struct loonggpu_bo *b, u64 a)
{
	struct drm_gpuva_op op = {.map = {.va = {a, 0x4000}, .gem = {&b->obj, 0}}};

	assert(!loonggpu_vm_bind_ctx_slots(c, true));
	struct loonggpu_vm_gpuva *v = c->new_va;

	assert(!loonggpu_vm_bind_prepare_map(c, &op.map));
	struct loonggpu_vm_pin *pin = c->map_pin;
	assert(pin && pin->bo == b);
	assert(!loonggpu_sm_step_map(&op, c));
	assert(v->pin == pin && !c->map_pin);
	clean_ctx(c);
	return v;
}
/* Aggregate pin counts cannot detect releasing a different alias's record. */
static void check_pin_owners(struct loonggpu_vm *vm,
			     struct loonggpu_vm_pin **expected, unsigned count)
{
	struct loonggpu_vm_pin *pin;
	unsigned found = 0;

	list_for_each_entry(pin, &vm->pins, node) {
		unsigned matches = 0;

		for (unsigned i = 0; i < count; i++)
			matches += expected[i] == pin;
		assert(matches == 1);
		assert(pin->obj == &pin->bo->tbo.base && pin->bo->pins > 0);
		found++;
	}
	for (unsigned i = 0; i < count; i++)
		found -= expected[i] != NULL;
	assert(!found);
}

static void exact_pin_ownership(void)
{
	const unsigned order[6][3] = {
		{0, 1, 2}, {0, 2, 1}, {1, 0, 2}, {1, 2, 0}, {2, 0, 1}, {2, 1, 0}
	};
	for (unsigned test = 0; test < ARRAY_SIZE(order); test++) {
		struct loonggpu_vm vm = {.gpuvm.refs = 1};
		struct loonggpu_bo bo = {.obj.refs = 1};
		struct loonggpu_vm_bind_ctx ctx = {.vm = &vm}, prep = {.vm = &vm};
		struct loonggpu_vm_gpuva *va[3];
		struct loonggpu_vm_pin *pins[4] = {};
		struct drm_gpuva_op op = {.map = {.va = {0x20000, 0x4000}, .gem = {&bo.obj, 0}}};

		assert(!allocations && !vm_bos && !held_locks && !held_resvs);
		init_list(&vm.gpuvm.vas); init_list(&vm.pins); init_list(&vm.failed_bind);
		init_list(&ctx.undo); init_list(&prep.undo);
		bo.obj.resv = &bo.resv; bo.resv.obj = &bo.obj;
		down_write(&vm.lock);
		dma_resv_lock(&bo.resv, NULL);
		for (unsigned i = 0; i < 3; i++) {
			va[i] = map(&ctx, &bo, i * 0x4000);
			pins[i] = va[i]->pin;
			assert(pins[i]);
			check_pin_owners(&vm, pins, 4);
		}
		/* Cancellation of a later preparation must not consume the first VA. */
		assert(!loonggpu_vm_bind_prepare_map(&prep, &op.map));
		pins[3] = prep.map_pin;
		check_pin_owners(&vm, pins, 4);
		loonggpu_vm_bind_map_fini(&prep);
		assert(!prep.map_pin && !prep.map_vm_bo);
		pins[3] = NULL;
		check_pin_owners(&vm, pins, 4);
		for (unsigned i = 0; i < 3; i++) {
			unsigned victim = order[test][i];

			op.unmap.va = &va[victim]->base;
			assert(!loonggpu_sm_step_unmap(&op, &ctx));
			/* A detached journal still owns exactly the original pin. */
			check_pin_owners(&vm, pins, 4);
			assert(va[victim]->pin == pins[victim]);
			clean_ctx(&ctx);
			pins[victim] = NULL;
			check_pin_owners(&vm, pins, 4);
			assert(bo.pins == 2 - (int)i);
		}
		assert(!allocations && !vm_bos && bo.obj.refs == 1 && vm.gpuvm.refs == 1);
		dma_resv_unlock(&bo.resv);
		up_write(&vm.lock);
	}
	puts("PASS: six alias removal orders preserve exact live/prepared/journal pin owners; cancellation releases only its own record");
}

static void teardown_retirement_cases(void)
{
	const int errors[] = {-EBUSY, -EINTR, -ENODEV, -EIO, -EIO, -EIO,
		-ENOMEM, -ETIMEDOUT, -EIO, -EAGAIN};
	for (unsigned failure = 0; failure < ARRAY_SIZE(errors); failure++) {
		struct loonggpu_vm vm = {.gpuvm.refs = 1, .banned = true};
		struct loonggpu_bo bo[2] = {{.obj.refs = 1}, {.obj.refs = 1}};
		struct loonggpu_vm_bind_ctx ctx = {.vm = &vm};
		assert(!allocations && !vm_bos && !reset_access);
		init_list(&vm.gpuvm.vas); init_list(&vm.pins); init_list(&vm.failed_bind);
		init_list(&ctx.undo);
		for (unsigned i = 0; i < 2; i++) {
			bo[i].obj.resv = &bo[i].resv;
			bo[i].resv.obj = &bo[i].obj;
		}
		down_write(&vm.lock);
		for (unsigned i = 0; i < 3; i++) {
			dma_resv_lock(&bo[i % 2].resv, NULL);
			map(&ctx, &bo[i % 2], i * 0x4000);
			dma_resv_unlock(&bo[i % 2].resv);
		}
		up_write(&vm.lock);
		int refs[2] = {bo[0].obj.refs, bo[1].obj.refs}, live = allocations;
		int old_clears = clears, old_flushes = discard_flushes;
		teardown_guard = true; teardown_flushed = false;
		if (failure < 3) reset_error = errors[failure];
		else if (failure < 6) clear_at = clears + failure - 2;
		else discard_flush_error = errors[failure];
		assert(test_unmap_all(&vm) == errors[failure]);
		assert(bo[0].pins == 2 && bo[1].pins == 1);
		assert(bo[0].obj.refs == refs[0] && bo[1].obj.refs == refs[1]);
		assert(allocations == live && vm.gpuvm.refs == 6 && !teardown_flushed);
		assert(!reset_access && !held_locks && !held_resvs);
		assert(discard_flushes == old_flushes + (failure >= 6));
		if (failure < 3) assert(clears == old_clears);
		reset_error = clear_at = discard_flush_error = 0;
		/* Model permits a later successful maintenance attempt. Native failed
		 * fences can remain terminal; this does not implement HW recovery. */
		assert(!test_unmap_all(&vm) && teardown_flushed);
		assert(!bo[0].pins && !bo[1].pins && vm.gpuvm.refs == 1);
		teardown_guard = false;
		for (unsigned i = 0; i < 2; i++) drm_gem_object_put(&bo[i].obj);
		assert(!allocations && !vm_bos && list_empty(&vm.gpuvm.vas));
	}
	puts("PASS: teardown reset/clear/maintenance failures retain all nodes, associations and pins; success clears all and completes maintenance before release");

	struct loonggpu_vm empty = {.gpuvm.refs = 1, .banned = true};
	init_list(&empty.gpuvm.vas); init_list(&empty.pins); init_list(&empty.failed_bind);
	reset_error = -ENODEV;
	int before = reset_calls, before_alloc = alloc_calls;
	assert(!test_unmap_all(&empty) && reset_calls == before);
	empty.rollback_failed = true;
	assert(test_unmap_all(&empty) == -EIO && reset_calls == before);
	empty.rollback_failed = false; empty.banned = false;
	assert(test_unmap_all(&empty) == -EINVAL && reset_calls == before);
	assert(alloc_calls == before_alloc);
	reset_error = 0;
	objects_freed = 0; /* Earlier main checks its own pair of objects. */
	puts("PASS: empty teardown needs no device access, quarantined or unbanned VM cannot enter release");
}

/* reserve mode: absent, present/empty, present/populated. Failure positions:
 * reset, first/middle/last clear, pre-arm maintenance, post-arm completion. */
static void teardown_oom_case(void)
{
	for (unsigned mode = 0; mode < 3; mode++)
	for (int oom = 1; oom >= 0; oom--)
	for (unsigned failure = 0; failure < 7; failure++) {
		struct loonggpu_vm_bind_reserve reserve = {0};
		struct loonggpu_vm vm = {.gpuvm.refs = 1, .banned = true,
			.bind_reserve = mode ? &reserve : NULL};
		struct loonggpu_bo bo = {.obj.refs = 1};
		struct loonggpu_vm_bind_ctx ctx = {.vm = &vm};
		assert(!allocations && !external_fence);
		init_list(&vm.gpuvm.vas); init_list(&vm.pins); init_list(&vm.failed_bind);
		init_list(&ctx.undo);
		bo.obj.resv = &bo.resv; bo.resv.obj = &bo.obj;
		down_write(&vm.lock); dma_resv_lock(&bo.resv, NULL);
		for (unsigned i = 0; i < 3; i++) map(&ctx, &bo, i * 0x4000);
		dma_resv_unlock(&bo.resv); up_write(&vm.lock);
		if (mode == 2) reserve.fences[0] = loonggpu_fence_alloc();
		struct loonggpu_fence *saved = reserve.fences[0];
		int before_nofail = nofail_calls, before_alloc = alloc_calls;
		alloc_fail = oom;
		if (failure == 1) reset_error = -EINTR;
		if (failure >= 2 && failure <= 4) clear_at = clears + failure - 1;
		if (failure == 5) discard_flush_error = -EAGAIN;
		if (failure == 6) armed_error = -EIO;
		hold_armed = true;
		int expected = failure == 1 ? -EINTR : failure == 5 ? -EAGAIN : failure ? -EIO : 0;
		assert(test_unmap_all(&vm) == expected);
		assert(nofail_calls == before_nofail + (oom && mode != 2));
		assert(alloc_calls == before_alloc + (mode == 2 ? 0 : oom ? 2 : 1));
		assert(!held_locks && !held_resvs && !reset_access);
		if (failure >= 1 && failure <= 5) {
			assert(!external_fence && bo.pins == 3);
			if (mode) {
				assert(reserve.fences[0] && !reserve.fences[0]->armed);
				if (saved) assert(reserve.fences[0] == saved);
			}
		} else {
			assert(external_fence && external_fence->armed);
			if (saved) assert(external_fence == saved);
			assert(!reserve.fences[0] && !reserve.fences[1]);
			assert(bo.pins == (failure ? 3 : 0));
		}
		/* Separate completion owner survives raw-reserve disposal, including
		 * failed completion. Failure does not authorize mapping release. */
		for (unsigned i = 0; i < LOONGGPU_VM_BIND_FENCE_RESERVE; i++) {
			assert(!reserve.fences[i] || !reserve.fences[i]->armed);
			kfree(reserve.fences[i]); reserve.fences[i] = NULL;
		}
		vm.bind_reserve = NULL;
		if (external_fence) {
			assert(external_fence->armed);
			kfree(external_fence); external_fence = NULL;
		}
		alloc_fail = reset_error = clear_at = discard_flush_error = armed_error = 0;
		hold_armed = false;
		/* Service recovery in this model is not hardware fence recovery. */
		assert(!test_unmap_all(&vm));
		assert(!bo.pins && !allocations && vm.gpuvm.refs == 1);
		drm_gem_object_put(&bo.obj);
	}
	objects_freed = 0;
	puts("PASS: teardown reserve/ordinary/NOFAIL allocation and raw return versus armed ownership across OOM and reset/clear/pre-arm/completion failures");
}

static void rollback_readiness(void)
{
	struct loonggpu_vm vm = {.lock = 1};
	struct loonggpu_vm_bind_ctx ctx = {.vm = &vm};
	struct dma_fence dependency = {.status = 0}, *pending = (void *)1;

	discard_user_status = 1;
	assert(!loonggpu_vm_bind_rollback_ready(&ctx, &dependency, &pending));
	assert(!pending); /* Logical-only undo needs no hardware retirement. */
	ctx.pte_started = true;
	assert(loonggpu_vm_bind_rollback_ready(&ctx, &dependency, &pending) == LOONGGPU_VM_UPDATE_WAIT);
	assert(pending == &dependency);
	dependency.status = -EIO;
	assert(loonggpu_vm_bind_rollback_ready(&ctx, &dependency, &pending) == -EIO);
	assert(pending == &dependency);
	dependency.status = 1;
	assert(loonggpu_vm_bind_rollback_ready(&ctx, &dependency, &pending) == LOONGGPU_VM_UPDATE_WAIT);
	assert(pending == &discard_user);
	discard_user_status = -ENXIO;
	assert(loonggpu_vm_bind_rollback_ready(&ctx, NULL, &pending) == -ENXIO);
	assert(!pending);
	discard_user_status = 0;
	assert(!loonggpu_vm_bind_rollback_ready(&ctx, &dependency, &pending));
	assert(!pending && !vm.pt_lock && ctx.pte_started);
	puts("PASS: rollback readiness polls exact dependency and all users before mutation; logical-only undo skips hardware");
}

static void rollback_cases(void)
{
	for (int action = 0; action < 6; action++) {
		struct loonggpu_vm vm = {.gpuvm.refs = 1};
		struct loonggpu_bo bo = {.obj.refs = 1};
		struct loonggpu_vm_bind_ctx c = {.vm = &vm, .pte_flags = 8,
			.access_flags = DRM_LOONGGPU_VM_BIND_EXEC};
		u64 before[8];

		bo.obj.resv = &bo.resv;
		bo.resv.obj = &bo.obj;
		init_list(&vm.gpuvm.vas);
		init_list(&vm.failed_bind);
		init_list(&vm.pins);
		init_list(&c.undo);
		down_write(&vm.lock);
		dma_resv_lock(&bo.resv, NULL);
		struct drm_gpuva_op original_map = {
			.map = {.va = {0, 0x4000}, .gem = {&bo.obj, 0x8000}},
		};

		assert(!loonggpu_vm_bind_ctx_slots(&c, true));
		struct loonggpu_vm_gpuva *original = c.new_va;

		assert(!loonggpu_vm_bind_prepare_map(&c, &original_map.map));
		assert(!loonggpu_sm_step_map(&original_map, &c));
		clean_ctx(&c);
		struct loonggpu_vm_gpuva *other = map(&c, &bo, 0x4000);

		for (unsigned int i = 0; i < 8; i++)
			before[i] = model_pt[i];
		struct drm_gpuva_op_unmap old = {.va = &original->base};
		struct drm_gpuva_op_map prev = {.va = {0, 0x1000}, .gem = {&bo.obj, 0x8000}};
		struct drm_gpuva_op_map next = {.va = {0x3000, 0x1000}, .gem = {&bo.obj, 0xb000}};
		struct drm_gpuva_op split = {.remap = {&prev, &next, &old}};

		assert(!loonggpu_vm_bind_ctx_slots(&c, false));
		assert(!c.new_va && !c.map_undo);
		struct loonggpu_vm_gpuva *left = c.prev_va;

		assert(!loonggpu_sm_step_remap(&split, &c));
		assert(left->access_flags == DRM_LOONGGPU_VM_BIND_EXEC);
		assert(bo.pins == 4 && original->base.vm_bo && left->base.vm_bo);
		/* Replace the hole using a different offset and flags. */
		struct drm_gpuva_op replacement = {
			.map = {.va = {0x1000, 0x2000}, .gem = {&bo.obj, 0x20000}},
		};

		assert(!loonggpu_vm_bind_ctx_slots(&c, true));
		c.pte_flags = 0;
		c.access_flags = DRM_LOONGGPU_VM_BIND_READ;
		assert(!loonggpu_vm_bind_prepare_map(&c, &replacement.map));
		assert(!loonggpu_sm_step_map(&replacement, &c));
		assert(!loonggpu_vm_range_has_access(&vm, 0x1000, 1,
			DRM_LOONGGPU_VM_BIND_EXEC));
		struct drm_gpuva_op remove = {.unmap.va = &left->base};

		assert(!loonggpu_sm_step_unmap(&remove, &c));
		remove.unmap.va = &other->base;
		assert(!loonggpu_sm_step_unmap(&remove, &c));
		assert(bo.pins == 5); /* Old mappings still own their pins. */
		/* Logical edits leave every original leaf intact; replay allocates nothing. */
		assert(!memcmp(before, model_pt, sizeof(before)));
		alloc_fail = obtain_fail = 1;
		prepare_error = -ENOMEM;
		pin_fail = pin_calls + 1;
		assert(!loonggpu_vm_bind_apply_ptes(&c));
		if (action == 1) {
			loonggpu_vm_bind_commit(&c);
			assert(bo.pins == 2 && !model_pt[0] && !model_pt[4]);
			assert(model_pt[1] == 0x120001 && model_pt[2] == 0x121001);
		} else {
			if (action == 2)
				update_fail = updates + 1;
			if (action == 3)
				clear_fail = 1;
			if (action == 4)
				insert_error = -EIO;
			if (action == 5)
				restore_error = -EIO;
			loonggpu_vm_bind_rollback(&c);
			if (!action) {
				assert(!vm.banned && !vm.rollback_failed && bo.pins == 2);
				assert(test_gpuva_first(&vm.gpuvm, 0, 1) == &original->base);
				assert(loonggpu_vm_range_has_access(&vm, 0, 0x8000,
					DRM_LOONGGPU_VM_BIND_EXEC));
				assert(test_gpuva_first(&vm.gpuvm, 0x4000, 0x4001) == &other->base);
				for (unsigned int i = 0; i < 8; i++)
					assert(model_pt[i] == before[i]);
			} else {
				assert(vm.banned && vm.rollback_failed && bo.pins == 5);
				assert(!list_empty(&vm.failed_bind));
			}
		}
		assert(list_empty(&c.undo));
		clean_ctx(&c);
		if (action >= 2)
			assert(bo.pins == 5); /* Ordinary cleanup cannot free quarantine. */
		alloc_fail = obtain_fail = prepare_error = pin_fail = 0;
		update_fail = clear_fail = insert_error = restore_error = 0;
		/* Host-only disposal after observing quarantine; not driver recovery. */
		list_splice_tail_init(&vm.failed_bind, &c.undo);
		loonggpu_vm_bind_commit(&c);
		dma_resv_unlock(&bo.resv);
		up_write(&vm.lock);
		vm.banned = true;
		vm.rollback_failed = false; /* Fixture disposal only, never driver recovery. */
		assert(!test_unmap_all(&vm));
		drm_gem_object_put(&bo.obj);
		assert(!allocations && !vm_bos && vm.gpuvm.refs == 1 && !bo.pins);
	}
	puts("PASS: reverse replay restores exact original nodes/PTEs with allocation disabled");
	puts("PASS: commit releases only removed nodes; failed replay retains journal and pins");
}

static void prepared_transaction_cases(void)
{
	/* Every prepared allocation can fail without publishing anything. */
	for (int failure = 1; failure <= 6; failure++) {
		struct loonggpu_vm_bind_ctx c = {0};

		alloc_calls = 0;
		alloc_at = failure;
		assert(loonggpu_vm_bind_ctx_slots(&c, true) == -ENOMEM);
		assert(!allocations && !c.new_va && !c.prev_va && !c.next_va);
		assert(!c.map_undo && !c.prev_pin && !c.next_pin);
		loonggpu_vm_bind_ctx_slots_free(&c);
	}
	/* Pure UNMAP owns only two survivors and their pins, never MAP storage. */
	for (int failure = 0; failure <= 4; failure++) {
		struct loonggpu_vm_bind_ctx c = {0};

		alloc_calls = 0;
		alloc_at = failure;
		assert(loonggpu_vm_bind_ctx_slots(&c, false) == (failure ? -ENOMEM : 0));
		assert(!c.new_va && !c.map_undo);
		if (!failure)
			assert(alloc_calls == 4 && c.prev_va && c.next_va &&
			       c.prev_pin && c.next_pin);
		loonggpu_vm_bind_ctx_slots_free(&c);
		assert(!allocations);
	}
	puts("PASS: pure UNMAP has four raw slots; every allocation failure unwinds");
	alloc_at = 0;
	for (int commit = 0; commit < 2; commit++) {
		struct loonggpu_vm vm = {.gpuvm.refs = 1};
		struct loonggpu_bo bo = {.obj.refs = 1};
		struct loonggpu_vm_bind_ctx c[3] = {0};
		struct drm_gpuva_op add = {.map = {.va = {0, 0x4000}, .gem = {&bo.obj, 0}}};

		bo.obj.resv = &bo.resv;
		bo.resv.obj = &bo.obj;
		init_list(&vm.gpuvm.vas);
		init_list(&vm.failed_bind);
		init_list(&vm.pins);
		down_write(&vm.lock);
		dma_resv_lock(&bo.resv, NULL);
		for (unsigned int i = 0; i < ARRAY_SIZE(c); i++) {
			c[i].vm = &vm;
			init_list(&c[i].undo);
			assert(!loonggpu_vm_bind_ctx_slots(&c[i], true));
		}
		assert(!loonggpu_vm_bind_prepare_map(&c[0], &add.map));
		struct loonggpu_vm_gpuva *whole = c[0].new_va;
		struct loonggpu_vm_gpuva *left = c[1].prev_va, *right = c[1].next_va;
		struct drm_gpuva_op_unmap old = {.va = &whole->base};
		struct drm_gpuva_op_map prev = {.va = {0, 0x1000}, .gem = {&bo.obj, 0}};
		struct drm_gpuva_op_map next = {.va = {0x3000, 0x1000}, .gem = {&bo.obj, 0x3000}};
		struct drm_gpuva_op split = {.remap = {&prev, &next, &old}};
		struct drm_gpuva_op remove = {.unmap.va = &left->base};
		int before = alloc_calls;

		alloc_fail = 1;
		pin_fail = pin_calls + 1;
		assert(!loonggpu_sm_step_map(&add, &c[0]));
		assert(!loonggpu_sm_step_remap(&split, &c[1]));
		assert(!loonggpu_sm_step_unmap(&remove, &c[2]));
		remove.unmap.va = &right->base;
		assert(!loonggpu_sm_step_unmap(&remove, &c[2]));
		list_splice_tail_init(&c[1].undo, &c[0].undo);
		list_splice_tail_init(&c[2].undo, &c[0].undo);
		assert(list_empty(&vm.gpuvm.vas) && bo.pins == 3);
		int writes = updates + clears, restore_calls = restores;

		if (commit) {
			assert(!loonggpu_vm_bind_apply_ptes(&c[0]));
			assert(updates + clears == writes + 4);
			for (unsigned int i = 0; i < 4; i++)
				assert(!model_pt[i]);
			loonggpu_vm_bind_commit(&c[0]);
		} else {
			restore_error = -EIO; /* Logical rollback must not wait for PT restore. */
			loonggpu_vm_bind_rollback(&c[0]);
			restore_error = 0;
			assert(updates + clears == writes && restores == restore_calls);
		}
		assert(!vm.banned && !bo.pins && list_empty(&vm.gpuvm.vas));
		for (unsigned int i = 0; i < ARRAY_SIZE(c); i++)
			clean_ctx(&c[i]);
		assert(alloc_calls == before && !allocations && list_empty(&vm.pins));
		assert(!vm_bos && bo.obj.refs == 1 && vm.gpuvm.refs == 1);
		alloc_fail = pin_fail = 0;
		dma_resv_unlock(&bo.resv);
		up_write(&vm.lock);
		drm_gem_object_put(&bo.obj);
	}
	puts("PASS: prepare failure cleanup; MAP/split/UNMAP commit and rollback allocate nothing");
}

static void many_unmaps(void)
{
	struct loonggpu_vm vm = {.gpuvm.refs = 1};
	struct loonggpu_bo bo = {.obj.refs = 1};
	struct loonggpu_vm_bind_ctx c = {.vm = &vm};
	struct loonggpu_vm_gpuva *vas[8];
	u64 before[64];

	bo.obj.resv = &bo.resv;
	bo.resv.obj = &bo.obj;
	init_list(&vm.gpuvm.vas);
	init_list(&vm.failed_bind);
	init_list(&vm.pins);
	init_list(&c.undo);
	down_write(&vm.lock);
	dma_resv_lock(&bo.resv, NULL);
	for (unsigned int i = 0; i < ARRAY_SIZE(vas); i++)
		vas[i] = map(&c, &bo, i * 0x4000);
	memcpy(before, model_pt, sizeof(before));
	int calls = alloc_calls;

	alloc_fail = 1;
	for (unsigned int pass = 0; pass < 3; pass++) {
		for (unsigned int i = 0; i < ARRAY_SIZE(vas); i++) {
			struct drm_gpuva_op op = {.unmap.va = &vas[i]->base};

			assert(!loonggpu_sm_step_unmap(&op, &c));
		}
		assert(list_empty(&vm.gpuvm.vas));
		assert(!memcmp(before, model_pt, sizeof(before)));
		int writes = updates + clears, restore_calls = restores;

		if (pass == 1)
			assert(!loonggpu_vm_bind_apply_ptes(&c));
		if (pass == 2) {
			clear_at = clears + 4;
			assert(loonggpu_vm_bind_apply_ptes(&c) == -EIO);
			clear_at = 0;
		}
		loonggpu_vm_bind_rollback(&c);
		assert(updates + clears == writes + (pass == 1 ? 16 : pass == 2 ? 8 : 0));
		assert(restores == restore_calls + (pass != 0));
		assert(!vm.banned && bo.pins == 8 && alloc_calls == calls);
		assert(!memcmp(before, model_pt, sizeof(before)));
		for (unsigned int i = 0; i < ARRAY_SIZE(vas); i++)
			assert(test_gpuva_first(&vm.gpuvm, i * 0x4000, i * 0x4000 + 1) ==
			       &vas[i]->base);
	}
	alloc_fail = 0;
	assert(!loonggpu_vm_bind_ctx_slots(&c, true));
	calls = alloc_calls;
	alloc_fail = 1;
	/* One range can split two different boundary VAs, with full removals between. */
	struct drm_gpuva_op_unmap first = {.va = &vas[0]->base};
	struct drm_gpuva_op_unmap last = {.va = &vas[7]->base};
	struct drm_gpuva_op_map prev = {.va = {0, 0x1000}, .gem = {&bo.obj, 0}};
	struct drm_gpuva_op_map next = {.va = {0x1f000, 0x1000}, .gem = {&bo.obj, 0x3000}};
	struct drm_gpuva_op edge = {.remap = {&prev, NULL, &first}};

	assert(!loonggpu_sm_step_remap(&edge, &c));
	for (unsigned int i = 1; i < 7; i++) {
		struct drm_gpuva_op op = {.unmap.va = &vas[i]->base};

		assert(!loonggpu_sm_step_unmap(&op, &c));
	}
	edge.remap = (struct drm_gpuva_op_remap){NULL, &next, &last};
	assert(!loonggpu_sm_step_remap(&edge, &c));
	assert(!c.prev_pin && !c.next_pin && bo.pins == 10);
	assert(!loonggpu_vm_bind_apply_ptes(&c));
	loonggpu_vm_bind_rollback(&c);
	assert(!vm.banned && bo.pins == 8 && alloc_calls == calls);
	assert(!memcmp(before, model_pt, sizeof(before)));
	clean_ctx(&c);
	alloc_fail = 0;
	dma_resv_unlock(&bo.resv);
	up_write(&vm.lock);
	vm.banned = true;
	vm.rollback_failed = false; /* Fixture disposal only, never driver recovery. */
	assert(!test_unmap_all(&vm));
	drm_gem_object_put(&bo.obj);
	assert(!allocations && !vm_bos && list_empty(&vm.pins));
	puts("PASS: multi-VA unmap and repeated rollback reuse records without allocation");
}

/* Three separately owned published journals may refer to the same VA node. */
static void published_retirement_steps(void)
{
	for (unsigned mode = 0; mode < 6; mode++) {
		struct loonggpu_vm vm = {.gpuvm.refs = 1};
		struct loonggpu_bo bo = {.obj.refs = 1};
		struct loonggpu_vm_bind_ctx ctx = {.vm = &vm};
		struct loonggpu_fence *raw = NULL;
		struct dma_fence *out = NULL;

		bo.obj.resv = &bo.resv; bo.resv.obj = &bo.obj;
		init_list(&vm.gpuvm.vas); init_list(&vm.failed_bind); init_list(&vm.pins);
		init_list(&ctx.undo);
		down_write(&vm.lock); dma_resv_lock(&bo.resv, NULL);
		struct loonggpu_vm_gpuva *va = map(&ctx, &bo, 0);
		struct drm_gpuva_op op = {.unmap.va = &va->base};
		assert(!loonggpu_vm_bind_ctx_slots(&ctx, true));
		assert(!loonggpu_sm_step_unmap(&op, &ctx));
		assert(bo.pins == 1 && list_empty(&vm.gpuvm.vas));
		vm.banned = true;
		int before = clears, old_allocs = alloc_calls;
		alloc_fail = 1;
		discard_user_status = 1; discard_user.status = 0;
		assert(loonggpu_vm_bind_discard(&ctx, &raw, true, NULL, &out) == LOONGGPU_VM_UPDATE_WAIT);
		assert(out == &discard_user && clears == before && bo.pins == 1);
		assert(!list_empty(&ctx.undo) && !ctx.withdrawal_cleared);
		/* Exact dependency pending/failed must precede any edit, even after slot replacement. */
		discard_user_status = 0;
		assert(loonggpu_vm_bind_discard(&ctx, &raw, true, out, &out) == LOONGGPU_VM_UPDATE_WAIT);
		assert(clears == before && !vm.rollback_failed);
		discard_user.status = mode == 1 ? -EIO : 1;
		if (mode != 1) {
			discard_step_status = LOONGGPU_VM_UPDATE_WAIT; discard_completion.status = 0;
			assert(loonggpu_vm_bind_discard(&ctx, &raw, true, out, &out) == LOONGGPU_VM_UPDATE_WAIT);
			assert(out == &discard_completion && ctx.withdrawal_cleared);
			assert(clears == before + 1 && bo.pins == 1 && !list_empty(&ctx.undo));
			assert(loonggpu_vm_bind_discard(&ctx, &raw, true, out, &out) == LOONGGPU_VM_UPDATE_WAIT);
			assert(clears == before + 1 && bo.pins == 1);
			discard_completion.status = mode == 2 ? -ENOBUFS : 1;
			discard_step_status = mode == 3 ? -ETIMEDOUT : mode == 5 ? LOONGGPU_VM_UPDATE_ALLOC : 0;
		}
		int ret = loonggpu_vm_bind_discard(&ctx, &raw, mode != 4, out, &out);
		if (mode == 5) {
			assert(ret == LOONGGPU_VM_UPDATE_ALLOC && !out && bo.pins == 1);
			assert(ctx.withdrawal_cleared && clears == before + 1);
			discard_step_status = 0;
			ret = loonggpu_vm_bind_discard(&ctx, &raw, true, NULL, &out);
		}
		assert((ret < 0) == (mode > 0 && mode < 5));
		assert(alloc_calls == old_allocs && list_empty(&ctx.undo));
		if (ret) {
			assert(vm.rollback_failed && bo.pins == 1 && !list_empty(&vm.failed_bind));
			/* Host-only disposal after asserting quarantine; never real recovery. */
			list_splice_tail_init(&vm.failed_bind, &ctx.undo);
			loonggpu_vm_bind_commit(&ctx);
		} else {
			assert(!vm.rollback_failed && !bo.pins && !ctx.withdrawal_cleared);
		}
		assert(!bo.pins);
		discard_user_status = discard_step_status = alloc_fail = 0;
		clean_ctx(&ctx); dma_resv_unlock(&bo.resv); up_write(&vm.lock);
		assert(!allocations && !vm_bos && bo.obj.refs == 1 && vm.gpuvm.refs == 1);
		drm_gem_object_put(&bo.obj);
	}
	puts("PASS: actual GPUVM withdrawal retains journals before old-use/maintenance completion, clears once, preserves exact errors and quarantines timeout/access failure");
}

static void published_retirement(void)
{
	for (int failure = 0; failure < 4; failure++) {
		struct loonggpu_vm vm = {.gpuvm.refs = 1};
		struct loonggpu_bo bo = {.obj.refs = 1};
		struct loonggpu_vm_bind_ctx c[3] = {0};
		struct drm_gpuva_op add = {.map = {.va = {0, 0x4000}, .gem = {&bo.obj, 0}}};
		struct drm_gpuva_op remove = {0};
		struct loonggpu_fence *raw = NULL;

		bo.obj.resv = &bo.resv;
		bo.resv.obj = &bo.obj;
		init_list(&vm.gpuvm.vas);
		init_list(&vm.failed_bind);
		init_list(&vm.pins);
		down_write(&vm.lock);
		dma_resv_lock(&bo.resv, NULL);
		for (unsigned int i = 0; i < ARRAY_SIZE(c); i++) {
			c[i].vm = &vm;
			init_list(&c[i].undo);
			assert(!loonggpu_vm_bind_ctx_slots(&c[i], true));
		}
		assert(!loonggpu_vm_bind_prepare_map(&c[0], &add.map));
		remove.unmap.va = &c[0].new_va->base;
		assert(!loonggpu_sm_step_map(&add, &c[0]));
		assert(!loonggpu_vm_bind_apply_ptes(&c[0]));
		assert(!loonggpu_sm_step_unmap(&remove, &c[1]));
		add.map.gem.offset = 0x8000;
		assert(!loonggpu_vm_bind_prepare_map(&c[2], &add.map));
		struct loonggpu_vm_gpuva *latest = c[2].new_va;

		assert(!loonggpu_sm_step_map(&add, &c[2]));
		assert(bo.pins == 2);
		vm.banned = true;
		clear_fail = failure == 2;
		discard_flush_error = failure == 3 ? -ETIMEDOUT : 0;
		discard_flushes = 0;
		int before = alloc_calls;
		int old_restores = restores;

		alloc_fail = 1; /* No allocation in withdrawal or journal retirement. */
		for (unsigned int i = 0; i < ARRAY_SIZE(c); i++) {
			struct dma_fence *completion = NULL;
			int ret = loonggpu_vm_bind_discard(&c[i], &raw, failure != 1, NULL, &completion);
			assert(!completion);

			assert((ret != 0) == (failure != 0));
			assert(list_empty(&c[i].undo));
			/* Withdrawal must not touch the latest logical view. */
			assert(vm.gpuvm.vas.next == &latest->base.node &&
			       vm.gpuvm.vas.prev == &latest->base.node);
		}
		assert(alloc_calls == before && restores == old_restores);
		if (failure) {
			assert(vm.rollback_failed && bo.pins == 2 && !list_empty(&vm.failed_bind));
			if (failure == 1)
				assert(!discard_flushes);
			/* Fixture-only recovery, after proving all retained records survived. */
			list_splice_tail_init(&vm.failed_bind, &c[0].undo);
			loonggpu_vm_bind_commit(&c[0]);
			vm.rollback_failed = false;
		} else {
			assert(discard_flushes == 3 && bo.pins == 1);
			for (unsigned int i = 0; i < 4; i++)
				assert(!model_pt[i]);
		}
		clear_fail = discard_flush_error = alloc_fail = 0;
		for (unsigned int i = 0; i < ARRAY_SIZE(c); i++)
			clean_ctx(&c[i]);
		dma_resv_unlock(&bo.resv);
		up_write(&vm.lock);
		vm.banned = true;
		vm.rollback_failed = false; /* Fixture disposal only, never driver recovery. */
		assert(!test_unmap_all(&vm));
		assert(!allocations && !bo.pins && bo.obj.refs == 1 && vm.gpuvm.refs == 1);
		drm_gem_object_put(&bo.obj);
	}
	puts("PASS: published journals withdraw in order without reversing successor GPUVAs");
	puts("PASS: no access, partial clear or failed invalidate retains journals and pins");
}

static struct loonggpu_vm_bind_ctx *reserved_capture(struct loonggpu_vm *vm,
						    unsigned int count, bool map)
{
	struct drm_loonggpu_vm_bind_op ops[2] = {
		{.op = map ? DRM_LOONGGPU_VM_BIND_OP_MAP : DRM_LOONGGPU_VM_BIND_OP_UNMAP, .flags = 8},
		{.op = map ? DRM_LOONGGPU_VM_BIND_OP_MAP : DRM_LOONGGPU_VM_BIND_OP_UNMAP, .flags = 8},
	};
	struct loonggpu_vm_bind_ctx *batch;

	assert(!vm->lock && !held_resvs && count <= ARRAY_SIZE(ops));
	assert(!loonggpu_vm_bind_storage_alloc(vm, NULL, ops, count,
					     vm->bind_reserve, &batch));
	assert(batch == vm->bind_reserve->batch);
	for (unsigned int i = 0; i < count; i++)
		assert(batch[i].access_flags == ops[i].flags);
	return batch;
}

static void reserved_retire(struct loonggpu_vm_bind_ctx *batch,
			    unsigned int count, bool rollback)
{
	for (unsigned int i = 0; i < count; i++) {
		loonggpu_vm_bind_map_fini(&batch[i]);
		if (rollback)
			loonggpu_vm_bind_rollback(&batch[i]);
		else {
			assert(!loonggpu_vm_bind_apply_ptes(&batch[i]));
			loonggpu_vm_bind_commit(&batch[i]);
		}
	}
	loonggpu_vm_bind_storage_free(batch, count);
}

static void reserved_callback_lifetimes(void)
{
	for (int rollback_split = 0; rollback_split < 2; rollback_split++) {
		struct loonggpu_vm_bind_ctx raw[2] = {}, storage[2] = {}, *batch;
		struct drm_gem_object *objects[2] = {};
		struct loonggpu_vm_bind_reserve reserve = {.batch = storage, .raw_slots = raw, .objs = objects};
		struct loonggpu_vm vm = {.gpuvm.refs = 1, .bind_reserve = &reserve};
		struct loonggpu_bo bo = {.obj.refs = 1};
		struct loonggpu_vm_gpuva *mapped[2], *left, *right;

		assert(!allocations && !held_resvs);
		memset(model_pt, 0, sizeof(model_pt));
		bo.obj.resv = &bo.resv;
		bo.resv.obj = &bo.obj;
		init_list(&vm.gpuvm.vas);
		init_list(&vm.failed_bind);
		init_list(&vm.pins);
		for (unsigned int i = 0; i < ARRAY_SIZE(raw); i++)
			assert(!loonggpu_vm_bind_ctx_slots(&raw[i], true));
		int calls = alloc_calls;
		alloc_fail = 1; /* A full reserve requires no allocation during capture. */
		batch = reserved_capture(&vm, 2, true);
		assert(alloc_calls == calls);
		alloc_fail = 0;
		down_write(&vm.lock);
		dma_resv_lock(&bo.resv, NULL);
		for (unsigned int i = 0; i < 2; i++) {
			struct drm_gpuva_op add = {
				.map = {.va = {i * 0x8000, 0x4000}, .gem = {&bo.obj, i * 0x8000}},
			};
			mapped[i] = batch[i].new_va;
			assert(!loonggpu_vm_bind_prepare_map(&batch[i], &add.map));
			assert(!loonggpu_sm_step_map(&add, &batch[i]));
		}
		alloc_fail = 1;
		reserved_retire(batch, 2, false);
		alloc_fail = 0;
		dma_resv_unlock(&bo.resv);
		up_write(&vm.lock);
		assert(bo.pins == 2 && mapped[0] != mapped[1]);

		/* A later MAP reuses context 0, never its live GPUVA or freed undo. */
		batch = reserved_capture(&vm, 1, true);
		assert(batch->new_va != mapped[0] && batch->new_va != mapped[1]);
		assert(mapped[0]->base.vm == &vm.gpuvm && mapped[0]->base.va.range == 0x4000);
		assert(mapped[1]->base.va.addr == 0x8000 && mapped[1]->pte_flags == 8);
		struct drm_gpuva_op transient = {
			.map = {.va = {0x10000, 0x1000}, .gem = {&bo.obj, 0x10000}},
		};
		down_write(&vm.lock);
		dma_resv_lock(&bo.resv, NULL);
		assert(!loonggpu_vm_bind_prepare_map(batch, &transient.map));
		assert(!loonggpu_sm_step_map(&transient, batch));
		alloc_fail = 1;
		reserved_retire(batch, 1, true);
		alloc_fail = 0;
		assert(bo.pins == 2 && !model_pt[16]);
		dma_resv_unlock(&bo.resv);
		up_write(&vm.lock);

		/* UNMAP borrows survivor slots, leaving MAP-only slots untouched. */
		struct loonggpu_vm_gpuva *spare_map = raw[0].new_va;
		batch = reserved_capture(&vm, 1, false);
		assert(raw[0].new_va == spare_map && !batch->new_va && !batch->map_undo);
		left = batch->prev_va;
		right = batch->next_va;
		struct drm_gpuva_op_unmap old = {.va = &mapped[0]->base};
		struct drm_gpuva_op_map prev = {.va = {0, 0x1000}, .gem = {&bo.obj, 0}};
		struct drm_gpuva_op_map next = {.va = {0x3000, 0x1000}, .gem = {&bo.obj, 0x3000}};
		struct drm_gpuva_op split = {.remap = {&prev, &next, &old}};
		down_write(&vm.lock);
		dma_resv_lock(&bo.resv, NULL);
		alloc_fail = 1;
		assert(!loonggpu_sm_step_remap(&split, batch));
		reserved_retire(batch, 1, rollback_split);
		alloc_fail = 0;
		dma_resv_unlock(&bo.resv);
		up_write(&vm.lock);
		assert(bo.pins == (rollback_split ? 2 : 3));

		batch = reserved_capture(&vm, 1, false);
		if (!rollback_split) {
			assert(batch->prev_va != left && batch->next_va != right);
			assert(left->base.vm == &vm.gpuvm && left->base.va.range == 0x1000);
			assert(right->base.va.addr == 0x3000 && right->pte_flags == 8);
			assert(model_pt[0] == 0x100009 && model_pt[3] == 0x103009);
			assert(!model_pt[1] && !model_pt[2]);
		} else {
			assert(mapped[0]->base.vm == &vm.gpuvm && mapped[0]->base.va.range == 0x4000);
			assert(model_pt[1] == 0x101009 && model_pt[2] == 0x102009);
		}
		struct drm_gpuva_op remove = {.unmap.va = &mapped[1]->base};
		down_write(&vm.lock);
		dma_resv_lock(&bo.resv, NULL);
		alloc_fail = 1;
		assert(!loonggpu_sm_step_unmap(&remove, batch));
		reserved_retire(batch, 1, false);
		alloc_fail = 0;
		dma_resv_unlock(&bo.resv);
		up_write(&vm.lock);
		/* Destroy the spare pool first to prove the live tree owns its nodes. */
		for (unsigned int i = 0; i < ARRAY_SIZE(raw); i++)
			loonggpu_vm_bind_ctx_slots_free(&raw[i]);
		vm.bind_reserve = NULL;
		vm.banned = true;
		vm.rollback_failed = false; /* Fixture disposal only, never driver recovery. */
		assert(!test_unmap_all(&vm));
		assert(!allocations && !bo.pins && bo.obj.refs == 1 && !vm_bos);
		assert(vm.gpuvm.refs == 1 && list_empty(&vm.pins) && list_empty(&vm.gpuvm.vas));
	}
	puts("PASS: actual reserve capture plus GPUVA callbacks preserve live MAP/split nodes across reuse, rollback and pool/VM teardown");
}

/* Keep every earlier survivor live while repeatedly consuming the same slot.
 * Ordinary allocation fails throughout; NOFAIL is modeled as eventual success,
 * not as a real allocator/reclaim or scheduling experiment. */
static void sustained_unmap_splits(void)
{
	struct loonggpu_vm_bind_ctx raw = {}, storage = {}, *batch;
	struct drm_gem_object *objects[1] = {};
	struct loonggpu_vm_bind_reserve reserve = {.batch = &storage, .raw_slots = &raw, .objs = objects};
	struct loonggpu_vm vm = {.gpuvm.refs = 1, .bind_reserve = &reserve};
	struct loonggpu_bo bo = {.obj.refs = 1};
	struct loonggpu_vm_gpuva *right, *survivors[24];

	assert(!allocations && !held_resvs && !held_locks);
	memset(model_pt, 0, sizeof(model_pt));
	bo.obj.resv = &bo.resv;
	bo.resv.obj = &bo.obj;
	init_list(&vm.gpuvm.vas);
	init_list(&vm.failed_bind);
	init_list(&vm.pins);
	batch = reserved_capture(&vm, 1, true);
	struct drm_gpuva_op add = {.map = {.va = {0, sizeof(model_pt) / sizeof(*model_pt) * 0x1000},
		.gem = {&bo.obj, 0}}};
	right = batch->new_va;
	down_write(&vm.lock);
	dma_resv_lock(&bo.resv, NULL);
	assert(!loonggpu_vm_bind_prepare_map(batch, &add.map));
	assert(!loonggpu_sm_step_map(&add, batch));
	reserved_retire(batch, 1, false);
	dma_resv_unlock(&bo.resv);
	up_write(&vm.lock);

	alloc_fail = 1;
	int blocked_before = nofail_calls;
	for (unsigned int i = 0; i < ARRAY_SIZE(survivors); i++) {
		/* Occasionally roll back a split, then perform the same operation. */
		for (unsigned int attempt = (i % 4 ? 1 : 0); attempt < 2; attempt++) {
			batch = reserved_capture(&vm, 1, false);
			struct loonggpu_vm_gpuva *next_va = batch->next_va;
			struct loonggpu_vm_gpuva *left_va = batch->prev_va;
			u64 start = 2 * i * 0x1000, end = 0x40000;
			struct drm_gpuva_op_unmap old = {.va = &right->base};
			struct drm_gpuva_op_map prev = {.va = {start, 0x1000}, .gem = {&bo.obj, start}};
			struct drm_gpuva_op_map next = {.va = {start + 0x2000, end - start - 0x2000},
				.gem = {&bo.obj, start + 0x2000}};
			struct drm_gpuva_op split = {.remap = {&prev, &next, &old}};
			int before_apply = alloc_calls;
			down_write(&vm.lock);
			dma_resv_lock(&bo.resv, NULL);
			assert(!loonggpu_sm_step_remap(&split, batch));
			reserved_retire(batch, 1, !attempt);
			dma_resv_unlock(&bo.resv);
			up_write(&vm.lock);
			assert(alloc_calls == before_apply);
			if (attempt) {
				right = next_va;
				survivors[i] = left_va;
			} else {
				assert(right->base.va.addr == start && model_pt[2 * i + 1]);
			}
		}
		assert(bo.pins == (int)i + 2);
		for (unsigned int j = 0; j <= i; j++) {
			assert(survivors[j]->base.vm == &vm.gpuvm);
			assert(survivors[j]->base.va.addr == 2 * j * 0x1000);
			assert(survivors[j]->base.va.range == 0x1000);
			assert(model_pt[2 * j] == ((0x100000 + 2 * j * 0x1000) | 9));
			assert(!model_pt[2 * j + 1]);
		}
	}
	assert(nofail_calls - blocked_before == 4 * (24 + 6 - 1));
	loonggpu_vm_bind_ctx_slots_free(&raw);
	vm.bind_reserve = NULL;
	vm.banned = true;
	vm.rollback_failed = false; /* Fixture disposal only, never driver recovery. */
	assert(!test_unmap_all(&vm));
	alloc_fail = 0;
	assert(!allocations && !vm_bos && !bo.pins && bo.obj.refs == 1);
	assert(vm.gpuvm.refs == 1 && !held_locks && !held_resvs);
	puts("PASS: 24 UNMAP splits plus 6 rollbacks replenish consumed slots under ordinary OOM, preserve earlier survivors and allocate only before locks");
}

static void reserved_refill_failures(void)
{
	/* Empty two-operation pool: each of twelve refill allocations can fail.
	 * Earlier successful slots stay available; no batch pointer transfers. */
	for (int failure = 1; failure <= 12; failure++) {
		struct loonggpu_vm_bind_ctx raw[2] = {}, storage[2], *batch = (void *)1;
		struct drm_gem_object *objects[2] = {};
		struct loonggpu_vm_bind_reserve reserve = {.batch = storage, .raw_slots = raw, .objs = objects};
		struct loonggpu_vm vm = {.bind_reserve = &reserve};
		struct drm_loonggpu_vm_bind_op ops[2] = {{.flags = 8}, {.flags = 8}};

		memset(storage, 0xa5, sizeof(storage));
		alloc_at = alloc_calls + failure;
		assert(loonggpu_vm_bind_storage_alloc(&vm, NULL, ops, 2, &reserve, &batch) == -ENOMEM);
		assert(!batch);
		for (unsigned int i = 0; i < sizeof(storage); i++)
			assert(((unsigned char *)storage)[i] == 0xa5);
		if (failure > 6)
			assert(raw[0].new_va && raw[0].map_undo && raw[0].prev_pin);
		alloc_at = 0;
		batch = reserved_capture(&vm, 2, true);
		loonggpu_vm_bind_storage_free(batch, 2);
		for (unsigned int i = 0; i < ARRAY_SIZE(raw); i++)
			loonggpu_vm_bind_ctx_slots_free(&raw[i]);
		assert(!allocations);
	}
	/* A mixed batch must never obtain a mandatory UNMAP allocation policy. */
	{
		struct loonggpu_vm_bind_ctx raw[2] = {}, storage[2] = {}, *batch;
		struct drm_gem_object *objects[2] = {};
		struct loonggpu_vm_bind_reserve reserve = {.batch = storage, .raw_slots = raw, .objs = objects};
		struct loonggpu_vm vm = {.bind_reserve = &reserve};
		struct drm_loonggpu_vm_bind_op ops[2] = {
			{.op = DRM_LOONGGPU_VM_BIND_OP_UNMAP, .flags = 8},
			{.op = DRM_LOONGGPU_VM_BIND_OP_MAP, .flags = 8}};
		int before = nofail_calls;
		alloc_fail = 1;
		assert(loonggpu_vm_bind_storage_alloc(&vm, NULL, ops, 2, &reserve, &batch) == -ENOMEM);
		assert(!batch && !allocations && nofail_calls == before);
		alloc_fail = 0;
	}
	/* A partial existing slot must survive failure to refill another field. */
	struct loonggpu_vm_bind_ctx raw = {};
	assert(!loonggpu_vm_bind_ctx_slots(&raw, true));
	kfree(raw.new_va);
	raw.new_va = NULL;
	struct loonggpu_vm_bind_ctx saved = raw;
	alloc_fail = 1;
	assert(loonggpu_vm_bind_ctx_slots(&raw, true) == -ENOMEM);
	assert(!memcmp(&raw, &saved, sizeof(raw)));
	alloc_fail = 0;
	loonggpu_vm_bind_ctx_slots_free(&raw);
	assert(!allocations);
	puts("PASS: each raw refill failure preserves existing spares and rejects the whole batch before transfer; retry and cancellation release ownership");
}

int main(void)
{
	pin_alloc_size = sizeof(struct loonggpu_vm_pin);
	teardown_oom_case();
	teardown_retirement_cases();
	struct loonggpu_vm vm = {.gpuvm.refs = 1};
	struct loonggpu_bo b = {.obj.refs = 1}, second = {.obj.refs = 1};
	struct loonggpu_vm_bind_ctx c = {.vm = &vm, .pte_flags = 8,
		.access_flags = DRM_LOONGGPU_VM_BIND_EXEC};

	b.obj.resv = &b.resv;
	b.resv.obj = &b.obj;
	second.obj.resv = &second.resv;
	second.resv.obj = &second.obj;
	init_list(&vm.gpuvm.vas);
	init_list(&vm.failed_bind);
	init_list(&vm.pins);
	init_list(&c.undo);
	down_write(&vm.lock);
	dma_resv_lock(&b.resv, NULL);
	for (int fail = 0; fail < 5; fail++) {
		struct drm_gpuva_op op = {.map = {.va = {0, 0x4000}, .gem = {&b.obj, 0}}};

		assert(!loonggpu_vm_bind_ctx_slots(&c, true));
		obtain_fail = fail == 1;
		prepare_error = fail == 2 ? -ENOMEM : 0;
		wait_error = fail == 3 ? -EIO : 0;
		updates = 0;
		int old_waits = waits;
		int ret = loonggpu_vm_bind_prepare_map(&c, &op.map);

		assert(waits == old_waits);
		if (fail >= 1 && fail <= 2) {
			assert(ret < 0 && !c.map_vm_bo && !c.map_pin);
			assert(b.obj.refs == 1 && !b.pins && !vm_bos && vm.gpuvm.refs == 1);
		} else {
			assert(!ret && c.map_vm_bo && c.map_pin && b.pins == 1);
			if (!fail) {
				kfree(c.map_undo);
				c.map_undo = NULL;
			}
			update_fail = fail == 4 ? 1 : 0;
			if (!fail) {
				assert(loonggpu_sm_step_map(&op, &c) < 0);
				assert(c.map_pin && b.pins == 1 && b.obj.association->refs == 1);
			} else {
				assert(!loonggpu_sm_step_map(&op, &c) && !updates);
				assert(!c.map_pin && b.obj.association->refs == 2);
				assert(loonggpu_vm_bind_apply_ptes(&c) == -EIO);
				loonggpu_vm_bind_rollback(&c);
				assert(!model_pt[0] && !b.pins);
			}
		}
		alloc_fail = obtain_fail = update_fail = prepare_error = wait_error = 0;
		clean_ctx(&c);
		assert(!allocations && b.obj.refs == 1 && !b.pins && !vm_bos);
		assert(vm.gpuvm.refs == 1);
	}
	puts("PASS: prepare/wait/missing-resource/PTE failures balance pins and VM_BO ownership");
	/* A map whose own withdrawal failed must not drop its prepared BO pin. */
	struct drm_gpuva_op bad_map = {.map = {.va = {0, 0x4000}, .gem = {&b.obj, 0}}};

	assert(!loonggpu_vm_bind_ctx_slots(&c, true));
	assert(!loonggpu_vm_bind_prepare_map(&c, &bad_map.map));
	update_fail = updates + 1;
	ban_on_update = true;
	assert(!loonggpu_sm_step_map(&bad_map, &c));
	assert(loonggpu_vm_bind_apply_ptes(&c) == -EIO);
	restore_error = -EIO;
	loonggpu_vm_bind_rollback(&c);
	clean_ctx(&c);
	assert(vm.banned && vm.rollback_failed && b.pins == 1 && b.obj.refs == 3);
	assert(vm_bos == 1 && !c.map_pin && !c.map_vm_bo);
	assert(!list_empty(&vm.failed_bind));
	/* Host-only restore after observing quarantine; not a driver recovery path. */
	restore_error = 0;
	list_splice_tail_init(&vm.failed_bind, &c.undo);
	c.pte_started = true;
	loonggpu_vm_bind_rollback(&c);
	assert(!b.pins && !vm_bos && b.obj.refs == 1);
	vm.banned = vm.rollback_failed = ban_on_update = false;
	update_fail = 0;
	struct loonggpu_vm_gpuva *first = map(&c, &b, 0);
	struct loonggpu_vm_bind_ctx later = {.vm = &vm, .pte_flags = 8,
		.access_flags = DRM_LOONGGPU_VM_BIND_EXEC};
	struct drm_gpuva_op replacement = {.map = {.va = {0, 0x4000}, .gem = {&b.obj, 0}}};
	struct drm_gpuva_op remove_first = {.unmap.va = &first->base};
	struct drm_gpuvm_bo *association = first->base.vm_bo;

	init_list(&later.undo);
	assert(!loonggpu_vm_bind_ctx_slots(&later, true));
	assert(!loonggpu_vm_bind_prepare_map(&later, &replacement.map));
	assert(b.pins == 2 && later.map_vm_bo == association);
	assert(!loonggpu_sm_step_unmap(&remove_first, &c));
	clean_ctx(&c);
	assert(b.pins == 1 && b.obj.association == association && association->refs == 1);
	first = later.new_va;
	/* The prepared operation cannot consume a different tuple or reacquire resources. */
	replacement.map.gem.offset = 0x1000;
	assert(loonggpu_sm_step_map(&replacement, &later) == -EINVAL);
	assert(later.map_pin && b.pins == 1);
	replacement.map.gem.offset = 0;
	obtain_fail = 1;
	pin_fail = pin_calls + 1;
	alloc_fail = 1;
	assert(!loonggpu_sm_step_map(&replacement, &later));
	assert(!later.map_pin && b.pins == 1 && first->base.vm_bo == association);
	alloc_fail = obtain_fail = pin_fail = 0;
	clean_ctx(&later);
	assert(b.obj.refs == 3 && b.pins == 1 && association->refs == 1);
	puts("PASS: prepared VM_BO/pin survive old unmap and transfer without reacquisition");
	struct loonggpu_vm_gpuva *other = map(&c, &b, 0x10000);
	struct drm_gpuva_op op = {.unmap.va = &other->base};

	assert(vm_bos == 1 && first->base.vm_bo == other->base.vm_bo);
	assert(b.pins == 2 && b.obj.refs == 4 && b.obj.association->refs == 2);
	clear_fail = 1;
	assert(!loonggpu_sm_step_unmap(&op, &c));
	assert(loonggpu_vm_bind_apply_ptes(&c) == -EIO);
	clear_fail = 0;
	loonggpu_vm_bind_rollback(&c);
	assert(test_gpuva_first(&vm.gpuvm, 0x10000, 0x10001) == &other->base);
	assert(b.obj.refs == 4 && b.pins == 2 && b.obj.association->refs == 2);
	clear_fail = 0;
	assert(!loonggpu_sm_step_unmap(&op, &c));
	clean_ctx(&c);
	assert(vm_bos == 1 && b.pins == 1 && b.obj.refs == 3);
	struct drm_gpuva_op_unmap old = {.va = &first->base};
	struct drm_gpuva_op_map prev = {.va = {0, 0x1000}, .gem = {&b.obj, 0}};
	struct drm_gpuva_op_map next = {.va = {0x3000, 0x1000}, .gem = {&b.obj, 0x3000}};

	op.remap = (struct drm_gpuva_op_remap){&prev, &next, &old};
	struct loonggpu_vm_pin *original_pin = first->pin;
	for (int fail = 0; fail < 3; fail++) {
		assert(!loonggpu_vm_bind_ctx_slots(&c, false));
		assert(!c.new_va && !c.map_undo);
		if (fail < 2) {
			struct loonggpu_vm_pin **pin = fail ? &c.next_pin : &c.prev_pin;

			kfree(*pin);
			*pin = NULL;
		}
		alloc_fail = 1;
		updates = 0;
		clear_fail = fail == 2;
		if (fail < 2) {
			assert(loonggpu_sm_step_remap(&op, &c) < 0);
			assert(!updates);
		} else {
			assert(!loonggpu_sm_step_remap(&op, &c) && !updates);
			assert(loonggpu_vm_bind_apply_ptes(&c) == -EIO);
			clear_fail = 0;
			loonggpu_vm_bind_rollback(&c);
			assert(test_gpuva_first(&vm.gpuvm, 0, 1) == &first->base);
		}
		for (unsigned int i = 0; i < 4; i++)
			assert(model_pt[i] == (0x100000 + i * 0x1000 + 9));
		assert(b.obj.refs == 3 && b.pins == 1 && b.obj.association->refs == 1);
		assert(first->pin == original_pin);
		check_pin_owners(&vm, &original_pin, 1);
		alloc_fail = update_fail = clear_fail = 0;
		clean_ctx(&c);
	}
	assert(!loonggpu_vm_bind_ctx_slots(&c, false));
	assert(!c.new_va && !c.map_undo);
	struct loonggpu_vm_gpuva *left = c.prev_va, *right = c.next_va;

	updates = 0;
	update_fail = 1; /* The split must not enter the fallible map path. */
	c.pte_flags = 0; /* Operation flags must not replace survivor flags. */
	c.access_flags = DRM_LOONGGPU_VM_BIND_READ;
	alloc_fail = 1;
	pin_fail = pin_calls + 1;
	assert(!loonggpu_sm_step_remap(&op, &c));
	assert(!updates && left->pte_flags == 8 && right->pte_flags == 8);
	assert(left->access_flags == DRM_LOONGGPU_VM_BIND_EXEC &&
	       right->access_flags == DRM_LOONGGPU_VM_BIND_EXEC);
	assert(!loonggpu_vm_bind_apply_ptes(&c) && !updates);
	assert(model_pt[0] == 0x100009 && model_pt[3] == 0x103009);
	assert(!model_pt[1] && !model_pt[2]);
	alloc_fail = pin_fail = update_fail = 0;
	clean_ctx(&c);
	assert(vm_bos == 1 && b.pins == 2 && b.obj.refs == 4 && b.obj.association->refs == 2);
	puts("PASS: shared VM_BO, remap survivor references and all failure unwinds");
	/* Query one authoritative tree, including a reserved (non-BO) interval. */
	struct drm_gpuva reserved = {0};
	struct drm_gpuva_op_map reserve = {.va = {0x5000, 0x1000}};

	drm_gpuva_map(&vm.gpuvm, &reserved, &reserve);
	alloc_fail = 1;
	for (unsigned int begin = 0; begin < 24; begin++) {
		for (unsigned int end = begin + 1; end <= 24; end++) {
			/* Independent bitmap oracle: 1 KiB units; the two survivors. */
			u64 mask = ((1ull << end) - 1) ^ ((1ull << begin) - 1);
			u64 covered = mask & 0xf00f;

			assert(loonggpu_vm_range_any_mapped(&vm, begin * 1024,
							 (end - begin) * 1024) == !!covered);
			assert(loonggpu_vm_range_mapped(&vm, begin * 1024,
						     (end - begin) * 1024) == (covered == mask));
		}
	}
	assert(loonggpu_vm_range_mapped(&vm, 0xfff, 1));
	assert(!loonggpu_vm_range_mapped(&vm, 0xfff, 2));
	assert(!loonggpu_vm_range_mapped(&vm, 0, 0));
	assert(!loonggpu_vm_range_any_mapped(&vm, UINT64_MAX, 2));
	assert(!loonggpu_vm_range_mapped(&vm, UINT64_MAX, 2));
	alloc_fail = 0;
	drm_gpuva_remove(&reserved);
	/* Adjacent VAs jointly cover a range even when they have separate pins. */
	other = map(&c, &b, 0x4000);
	assert(loonggpu_vm_range_mapped(&vm, 0x3000, 0x5000));
	assert(!loonggpu_vm_range_mapped(&vm, 0x2fff, 0x5001));
	for (u32 a = 0; a < 8; a++) {
		for (u32 bflags = 0; bflags < 8; bflags++) {
			right->access_flags = a;
			other->access_flags = bflags;
			assert(loonggpu_vm_range_has_access(&vm, 0x3000, 0x5000,
				DRM_LOONGGPU_VM_BIND_EXEC) == !!(a & bflags & DRM_LOONGGPU_VM_BIND_EXEC));
			assert(loonggpu_vm_range_mapped(&vm, 0x3000, 0x5000));
			assert(loonggpu_vm_range_has_access(&vm, 0x3000, 0x1000,
				DRM_LOONGGPU_VM_BIND_EXEC) == !!(a & DRM_LOONGGPU_VM_BIND_EXEC));
		}
	}
	assert(!loonggpu_vm_range_has_access(&vm, 0x2fff, 0x5001, DRM_LOONGGPU_VM_BIND_EXEC));
	assert(!loonggpu_vm_range_has_access(&vm, UINT64_MAX, 2, DRM_LOONGGPU_VM_BIND_EXEC));
	assert(!loonggpu_vm_range_has_access(&vm, 0, 0, DRM_LOONGGPU_VM_BIND_EXEC));
	puts("PASS: all 64 adjacent access pairs, EXEC on every covered mapping, split and rollback intent");

	op.unmap.va = &other->base;
	assert(!loonggpu_sm_step_unmap(&op, &c));
	clean_ctx(&c);
	assert(!loonggpu_vm_range_any_mapped(&vm, 0x4000, 0x4000));
	puts("PASS: allocation-free GPUVA coverage, holes, adjacency, reserved VA and bounds");
	/* Last userspace handles disappear before teardown. Only mapping refs remain. */
	dma_resv_unlock(&b.resv);
	dma_resv_lock(&second.resv, NULL);
	for (int side = 0; side < 2; side++) {
		struct loonggpu_vm_gpuva *whole = map(&c, &second, 0x20000);
		struct drm_gpuva_op_unmap remove = {.va = &whole->base};
		struct drm_gpuva_op_map piece = {
			.va = {0x20000 + side * 0x2000, 0x2000},
			.gem = {&second.obj, side * 0x2000},
		};
		struct drm_gpuva_op split = {.remap.unmap = &remove};
		assert(!loonggpu_vm_bind_ctx_slots(&c, true));
		struct loonggpu_vm_gpuva *survivor = side ? c.next_va : c.prev_va;

		if (side)
			split.remap.next = &piece;
		else
			split.remap.prev = &piece;
		updates = 0;
		assert(!loonggpu_sm_step_remap(&split, &c) && !updates);
		clean_ctx(&c);
		assert(second.pins == 1 && second.obj.association->refs == 1);
		for (int i = 0; i < 4; i++) {
			u64 expected = i / 2 == side ? 0x100001 + i * 0x1000 : 0;

			assert(model_pt[0x20 + i] == expected);
		}
		split.unmap.va = &survivor->base;
		assert(!loonggpu_sm_step_unmap(&split, &c));
		clean_ctx(&c);
		assert(!second.pins && !second.obj.association && second.obj.refs == 1);
	}
	puts("PASS: left-only/right-only splits preserve exact PTEs without map calls");
	map(&c, &second, 0x20000);
	dma_resv_unlock(&second.resv);
	up_write(&vm.lock);
	drm_gem_object_put(&b.obj);
	drm_gem_object_put(&second.obj);
	vm.banned = true;
	vm.rollback_failed = false; /* Fixture disposal only, never driver recovery. */
	assert(!test_unmap_all(&vm));
	assert(objects_freed == 2 && !vm_bos && vm.gpuvm.refs == 1);
	assert(!allocations && !held_resvs && !vm.lock);
	puts("PASS: teardown holds each BO alive through unlock, releases every mapping");
	published_retirement_steps();
	published_retirement();
	rollback_readiness();
	rollback_cases();
	prepared_transaction_cases();
	many_unmaps();
	reserved_callback_lifetimes();
	reserved_refill_failures();
	sustained_unmap_splits();
	exact_pin_ownership();
	return 0;
}
