// SPDX-License-Identifier: MIT
/* Actual detached preparation/install functions; no hardware access. */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint64_t u64;
#define GFP_KERNEL 0
#define U32_MAX UINT32_MAX
#define LOONGGPU_PTE_COUNT 2048
#define LOONGGPU_PAGE_SIZE (1ull << 14)
#define LOONGGPU_DIR0_BITS 4
#define LOONGGPU_LEVELS 3
#define LOONGGPU_PTE_VALID 1
#define WINDOW (LOONGGPU_PAGE_SIZE * LOONGGPU_PTE_COUNT)
#define BASE ((5ull << 36) + 13 * WINDOW)
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
#define WARN_ON_ONCE(x) (x)
#define lockdep_assert_held(l) assert(*(l))
#define lockdep_assert_held_write(l) assert(*(l))
struct list_head { struct list_head *next, *prev; };
static void init_list(struct list_head *h) { h->next = h->prev = h; }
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
static void list_move_tail(struct list_head *n, struct list_head *h)
{
	list_del(n);
	list_add_tail(n, h);
}
#define list_for_each_entry(p, h, m) \
	for (struct list_head *n = (h)->next; \
	     n != (h) && ((p) = container_of(n, __typeof__(*(p)), m), 1); n = n->next)
#define list_for_each_entry_safe(p, t, h, m) \
	for (struct list_head *n = (h)->next, *nn; \
	     n != (h) && ((nn = n->next), \
		(p) = container_of(n, __typeof__(*(p)), m), \
		(t) = nn == (h) ? NULL : container_of(nn, __typeof__(*(t)), m), 1); n = nn)

#define list_for_each_entry_safe_reverse(p, t, h, m) \
	for (struct list_head *n = (h)->prev, *nn; \
	     n != (h) && ((nn = n->prev), \
		(p) = container_of(n, __typeof__(*(p)), m), \
		(t) = nn == (h) ? NULL : container_of(nn, __typeof__(*(t)), m), 1); n = nn)

struct loonggpu_bo {
	u64 addr, words[LOONGGPU_PTE_COUNT];
};
#include "pt-types.inc"
struct loonggpu_vm {
	int lock, pt_lock;
	bool needs_flush, gart_identity;
	u64 pt_gen;
	struct loonggpu_bo *root_bo;
	struct list_head pt_list, pt_reserved, pt_free_pending;
	unsigned int pt_leaves_live, pt_leaves_freed;
};
static const unsigned int loonggpu_level_shift[] = {36, 25, 14};
static struct loonggpu_vm vm;
static struct loonggpu_bo root;
static int calls, fail_at, live_nodes, live_bos, waits, wait_error, writes, flushes;
static bool forbid_alloc, installing;
static bool loonggpu_vm_pt_reclaim_enable = true;
static bool mapping_live;
static u64 next_addr;
static struct loonggpu_bo *live_tables[32];
static bool table_alive(struct loonggpu_bo *bo)
{
	if (bo == &root)
		return true;
	for (unsigned int i = 0; i < 32; i++)
		if (live_tables[i] == bo)
			return true;
	return false;
}
static bool list_empty(struct list_head *h) { return h->next == h; }
static void mutex_lock(int *l)
{
	assert(!*l);
	*l = 1;
}
static void mutex_unlock(int *l)
{
	assert(*l);
	*l = 0;
}
static void *kzalloc(size_t size, int flags)
{
	assert(vm.lock && vm.pt_lock && !forbid_alloc);
	if (++calls == fail_at)
		return NULL;
	void *p = calloc(1, size);

	assert(p);
	live_nodes++;
	return p;
}
static void kfree(void *ptr) { assert(live_nodes > 0); live_nodes--; free(ptr); }
static int loonggpu_vm_pt_bo_alloc(struct loonggpu_vm *v, struct loonggpu_bo **out)
{
	assert(v->lock && v->pt_lock && !forbid_alloc);
	if (++calls == fail_at)
		return -ENOMEM;
	*out = calloc(1, sizeof(**out));
	assert(*out);
	(*out)->addr = next_addr;
	next_addr += LOONGGPU_PAGE_SIZE;
	for (unsigned int i = 0; i < 32; i++) {
		if (!live_tables[i]) {
			live_tables[i] = *out;
			live_bos++;
			return 0;
		}
	}
	assert(false);
	return -ENOMEM;
}
static void loonggpu_vm_pt_bo_free(struct loonggpu_bo *bo)
{
	/* The caller must not free a table that an installed PDE can reach. */
	struct loonggpu_vm_pt_bo *node;

	for (unsigned int i = 0; i < LOONGGPU_PTE_COUNT; i++)
		assert(root.words[i] != (bo->addr | 1));
	list_for_each_entry(node, &vm.pt_list, list)
		for (unsigned int i = 0; i < LOONGGPU_PTE_COUNT; i++)
			assert(node->bo->words[i] != (bo->addr | 1));
	assert(live_bos > 0 && table_alive(bo));
	for (unsigned int i = 0; i < 32; i++)
		if (live_tables[i] == bo)
			live_tables[i] = NULL;
	live_bos--;
	free(bo);
}
static u64 loonggpu_bo_gpu_offset(struct loonggpu_bo *bo)
{
	assert(table_alive(bo));
	return bo->addr;
}
static u64 loonggpu_pte_addr(u64 pte) { return pte & ~(LOONGGPU_PAGE_SIZE - 1); }
static u64 loonggpu_pte_encode(u64 addr, u64 flags) { return addr | flags; }
static u64 loonggpu_bo_read64(struct loonggpu_bo *bo, unsigned int i)
{
	assert(vm.pt_lock && table_alive(bo) && i < LOONGGPU_PTE_COUNT);
	return bo->words[i];
}
static void loonggpu_bo_write64(struct loonggpu_bo *bo, unsigned int i, u64 value)
{
	assert(vm.pt_lock && table_alive(bo) && installing && waits && !wait_error);
	assert(i < LOONGGPU_PTE_COUNT && writes == flushes);
	bo->words[i] = value;
	writes++;
}
static void loonggpu_bo_flush_writes(struct loonggpu_bo *bo, unsigned int i)
{
	assert(vm.pt_lock && writes == flushes + 1);
	flushes++;
}
static int loonggpu_vm_wait_last_use(struct loonggpu_vm *v)
{
	assert(v->lock && v->pt_lock && installing);
	waits++;
	return wait_error;
}
static bool loonggpu_vm_range_any_mapped(struct loonggpu_vm *v, u64 va, u64 size)
{
	assert(v->lock && v->pt_lock && size == WINDOW);
	return mapping_live;
}
#include "production.inc"

static unsigned int count(struct list_head *h)
{
	unsigned int count = 0;

	for (struct list_head *p = h->next; p != h; p = p->next) {
		assert(p->prev->next == p && p->next->prev == p);
		assert(++count < 32);
	}
	return count;
}
static void reset(struct loonggpu_vm_pt_plan *plan)
{
	assert(!live_nodes && !live_bos);
	memset(&vm, 0, sizeof(vm));
	memset(&root, 0, sizeof(root));
	vm.lock = 1;
	vm.root_bo = &root;
	init_list(&vm.pt_list);
	init_list(&vm.pt_reserved);
	init_list(&vm.pt_free_pending);
	init_list(&plan->tables);
	calls = fail_at = waits = wait_error = writes = flushes = 0;
	forbid_alloc = installing = mapping_live = false;
	next_addr = 0x4030004000ull;
}
static int prepare(struct loonggpu_vm_pt_plan *plan, u64 va)
{
	struct loonggpu_bo *leaf = NULL;
	int ret;

	mutex_lock(&vm.pt_lock);
	ret = loonggpu_vm_pt_prepare_leaf(&vm, plan, va);
	if (!vm.pt_leaves_live)
		assert(loonggpu_vm_get_leaf(&vm, va, &leaf) == -ENOENT && !leaf);
	mutex_unlock(&vm.pt_lock);
	return ret;
}
static void unexposed(struct loonggpu_vm_pt_plan *plan, unsigned int expected)
{
	struct loonggpu_vm_pt_bo *node;

	assert(count(&plan->tables) == expected && live_nodes == (int)expected * 2);
	assert(live_bos == (int)expected && !count(&vm.pt_list) && !vm.pt_leaves_live);
	assert(count(&vm.pt_reserved) == expected);
	assert(!writes && !flushes && !vm.needs_flush);
	for (unsigned int i = 0; i < LOONGGPU_PTE_COUNT; i++)
		assert(!root.words[i]);
	list_for_each_entry(node, &vm.pt_reserved, list) {
		assert(node->plan_users == 1 && !node->installed);
		for (unsigned int i = 0; i < LOONGGPU_PTE_COUNT; i++)
			assert(!node->bo->words[i]);
	}
}
static void reserve_five(struct loonggpu_vm_pt_plan *plan)
{
	assert(!prepare(plan, BASE));
	assert(!prepare(plan, BASE + LOONGGPU_PAGE_SIZE));
	assert(!prepare(plan, BASE + WINDOW));
	assert(!prepare(plan, BASE + (1ull << 36)));
	assert(!waits);
	unexposed(plan, 5);
}
static void dispose_installed(void)
{
	struct loonggpu_vm_pt_bo *node, *tmp;

	/* Host-only retired VM disposal, never a simulated live hardware recovery. */
	memset(root.words, 0, sizeof(root.words));
	list_for_each_entry(node, &vm.pt_list, list)
		memset(node->bo->words, 0, sizeof(node->bo->words));
	list_for_each_entry_safe(node, tmp, &vm.pt_list, list) {
		list_del(&node->list);
		loonggpu_vm_pt_bo_free(node->bo);
		kfree(node);
	}
	assert(!live_nodes && !live_bos && list_empty(&vm.pt_reserved));
}
/* Model releasing the preparation writer before another request prepares. */
static void writer_gap(void)
{
	assert(vm.lock && !vm.pt_lock);
	vm.lock = 0;
	assert(!vm.pt_lock);
	vm.lock = 1;
}

static void shared_plans(void)
{
	struct loonggpu_vm_pt_plan a, b;
	struct loonggpu_vm_pt_bo *node;

	/* Both cancellation orders, same path and shared-parent/different leaf. */
	for (unsigned int mode = 0; mode < 4; mode++) {
		reset(&a);
		init_list(&b.tables);
		assert(!prepare(&a, BASE));
		writer_gap();
		assert(!prepare(&b, BASE + (mode & 2 ? WINDOW : 0)));
		assert(live_bos == (mode & 2 ? 3 : 2));
		assert(count(&a.tables) == 2 && count(&b.tables) == 2);
		assert(count(&vm.pt_reserved) == (unsigned int)live_bos);
		assert(!writes && !waits && list_empty(&vm.pt_list));
		loonggpu_vm_pt_plan_fini(&vm, mode & 1 ? &b : &a);
		assert(live_bos == 2 && count(&vm.pt_reserved) == 2);
		list_for_each_entry(node, &vm.pt_reserved, list)
			assert(node->plan_users == 1 && !node->installed);
		loonggpu_vm_pt_plan_fini(&vm, mode & 1 ? &a : &b);
		assert(!live_nodes && !live_bos && list_empty(&vm.pt_reserved));
		assert(!writes && !waits);
	}
	/* Cancelling the creator cannot invalidate a later shared installation. */
	reset(&a);
	init_list(&b.tables);
	assert(!prepare(&a, BASE));
	writer_gap();
	assert(!prepare(&b, BASE));
	loonggpu_vm_pt_plan_fini(&vm, &a);
	installing = forbid_alloc = true;
	assert(!loonggpu_vm_pt_plan_install(&vm, &b) && writes == 2);
	loonggpu_vm_pt_plan_fini(&vm, &b);
	dispose_installed();
	puts("PASS: two queued plans share topology across writer gaps; either cancellation order");

	/* Either request may install first; shared tables must be written once. */
	for (unsigned int first = 0; first < 2; first++) {
		struct loonggpu_bo *leaf;

		reset(&a);
		init_list(&b.tables);
		assert(!prepare(&a, BASE));
		writer_gap();
		assert(!prepare(&b, BASE));
		assert(!prepare(&b, BASE + WINDOW));
		assert(live_bos == 3 && count(&a.tables) == 2 && count(&b.tables) == 3);
		installing = forbid_alloc = true;
		assert(!loonggpu_vm_pt_plan_install(&vm, first ? &b : &a));
		assert(writes == (first ? 3 : 2));
		loonggpu_vm_pt_plan_fini(&vm, first ? &b : &a);
		writer_gap();
		assert(!loonggpu_vm_pt_plan_install(&vm, first ? &a : &b));
		assert(writes == 3 && count(&vm.pt_list) == 3 && vm.pt_leaves_live == 2);
		assert(list_empty(&vm.pt_reserved));
		mutex_lock(&vm.pt_lock);
		assert(!loonggpu_vm_get_leaf(&vm, BASE, &leaf));
		leaf->words[7] = 0x12340009;
		mutex_unlock(&vm.pt_lock);
		/* A second install only validates its links; it cannot zero live PTEs. */
		assert(!loonggpu_vm_pt_plan_install(&vm, first ? &a : &b));
		assert(writes == 3 && leaf->words[7] == 0x12340009);
		loonggpu_vm_pt_plan_fini(&vm, first ? &a : &b);
		dispose_installed();
	}
	puts("PASS: either installation order publishes shared links once, preserves live PTEs");

	/* Failure joining an existing path cannot cancel its other owner. */
	for (int failure = 1; failure <= 4; failure++) {
		reset(&a);
		init_list(&b.tables);
		assert(!prepare(&a, BASE));
		writer_gap();
		fail_at = calls + failure;
		assert(prepare(&b, BASE + WINDOW) == -ENOMEM);
		loonggpu_vm_pt_plan_fini(&vm, &b);
		assert(live_bos == 2 && count(&a.tables) == 2 && count(&vm.pt_reserved) == 2);
		list_for_each_entry(node, &vm.pt_reserved, list)
			assert(node->plan_users == 1);
		installing = forbid_alloc = true;
		assert(!loonggpu_vm_pt_plan_install(&vm, &a) && writes == 2);
		loonggpu_vm_pt_plan_fini(&vm, &a);
		dispose_installed();
	}
	puts("PASS: shared-path reference/node/BO failures preserve another queued plan");

	reset(&a);
	init_list(&b.tables);
	assert(!prepare(&a, BASE));
	node = container_of(vm.pt_reserved.next, struct loonggpu_vm_pt_bo, list);
	node->plan_users = U32_MAX;
	int before = calls;

	assert(prepare(&b, BASE) == -EOVERFLOW && calls == before);
	assert(list_empty(&b.tables) && !writes);
	node->plan_users = 1;
	loonggpu_vm_pt_plan_fini(&vm, &a);
	assert(!live_nodes && !live_bos);
	puts("PASS: reservation user count cannot wrap");

	/* A valid-looking PDE must still belong to this exact parent/index. */
	reset(&a);
	init_list(&b.tables);
	assert(!prepare(&a, BASE));
	installing = true;
	assert(!loonggpu_vm_pt_plan_install(&vm, &a));
	loonggpu_vm_pt_plan_fini(&vm, &a);
	root.words[6] = root.words[5];
	assert(prepare(&b, BASE + (1ull << 36)) == -EINVAL);
	assert(list_empty(&b.tables) && writes == 2);
	root.words[6] = 0;
	root.words[5] ^= 8; /* Valid, but different from the saved link. */
	assert(prepare(&b, BASE) == -EINVAL && list_empty(&b.tables));
	root.words[5] ^= 8;
	dispose_installed();
	puts("PASS: preparation rejects installed aliases and modified directory attributes");
}

static void retained_reclaim(void)
{
	struct loonggpu_vm_pt_plan a, b;
	struct loonggpu_vm_pt_bo *leaf;

	reset(&a);
	init_list(&b.tables);
	assert(!prepare(&a, BASE));
	installing = true;
	assert(!loonggpu_vm_pt_plan_install(&vm, &a));
	loonggpu_vm_pt_plan_fini(&vm, &a);
	writer_gap();
	assert(!prepare(&b, BASE));
	leaf = container_of(vm.pt_list.prev, struct loonggpu_vm_pt_bo, list);
	assert(leaf->level == 2 && leaf->installed && leaf->plan_users == 1);
	loonggpu_vm_pt_reclaim(&vm, BASE, WINDOW);
	assert(writes == 2 && live_bos == 2 && leaf->installed && leaf->reclaim_deferred);
	assert(vm.pt_leaves_live == 1 && list_empty(&vm.pt_free_pending));
	loonggpu_vm_pt_reclaim_deferred(&vm);
	assert(writes == 2); /* Still retained by B. */
	loonggpu_vm_pt_plan_fini(&vm, &b);
	assert(live_bos == 2 && writes == 2 && leaf->installed && !leaf->plan_users);
	/* A newly published mapping must prevent deferred reclaim after release. */
	mapping_live = true;
	loonggpu_vm_pt_reclaim_deferred(&vm);
	assert(writes == 2 && leaf->installed && !leaf->reclaim_deferred);
	mapping_live = false;
	assert(!prepare(&a, BASE));
	loonggpu_vm_pt_reclaim(&vm, BASE, WINDOW);
	assert(leaf->reclaim_deferred && writes == 2);
	loonggpu_vm_pt_plan_fini(&vm, &a);
	/* Next maintenance transaction can now detach the empty leaf. */
	loonggpu_vm_pt_reclaim_deferred(&vm);
	assert(writes == 3 && vm.pt_leaves_live == 0 && count(&vm.pt_free_pending) == 1);
	assert(!leaf->installed && live_bos == 2);
	/* Preparation may hold the same unretired leaf without installing it. */
	assert(!prepare(&b, BASE));
	assert(count(&b.tables) == 2 && count(&vm.pt_reserved) == 0);
	assert(leaf->retiring && leaf->plan_users == 1 && !leaf->installed);
	loonggpu_vm_pt_plan_fini(&vm, &b);
	mutex_lock(&vm.pt_lock);
	loonggpu_vm_pt_free_pending_locked(&vm); /* Modeled successful invalidate. */
	mutex_unlock(&vm.pt_lock);
	assert(live_bos == 1 && vm.pt_leaves_freed == 1);
	dispose_installed();
	puts("PASS: installed path survives queued reservation; "
	     "deferred reclaim waits for release");
	puts("PASS: detached unretired slot shares one table; cancelling the new plan cannot free it before completion");
}


static void retire_pending(void)
{
	mutex_lock(&vm.pt_lock);
	loonggpu_vm_pt_free_pending_locked(&vm);
	mutex_unlock(&vm.pt_lock);
}

static struct loonggpu_vm_pt_bo *detach_initial(struct loonggpu_vm_pt_plan *initial)
{
	struct loonggpu_vm_pt_bo *leaf;

	reset(initial);
	assert(!prepare(initial, BASE));
	installing = true;
	assert(!loonggpu_vm_pt_plan_install(&vm, initial));
	loonggpu_vm_pt_plan_fini(&vm, initial);
	leaf = container_of(vm.pt_list.prev, struct loonggpu_vm_pt_bo, list);
	loonggpu_vm_pt_reclaim(&vm, BASE, WINDOW);
	assert(count(&vm.pt_free_pending) == 1 && !vm.pt_leaves_live);
	assert(leaf->retiring && !leaf->installed && !leaf->plan_users);
	return leaf;
}

static void reuse_detached_leaf(void)
{
	struct loonggpu_vm_pt_plan initial, a, b;
	struct loonggpu_vm_pt_bo *leaf;

	/* Both cancellation orders, before/after maintenance and installation. */
	for (unsigned int mode = 0; mode < 6; mode++) {
		leaf = detach_initial(&initial);
		init_list(&a.tables);
		init_list(&b.tables);
		int old_writes = writes, old_waits = waits;

		assert(!prepare(&a, BASE));
		writer_gap();
		assert(!prepare(&b, BASE));
		assert(live_bos == 2 && leaf->plan_users == 2);
		assert(writes == old_writes && waits == old_waits);
		struct loonggpu_vm_pt_plan *first = mode & 1 ? &b : &a;
		struct loonggpu_vm_pt_plan *second = mode & 1 ? &a : &b;

		loonggpu_vm_pt_plan_fini(&vm, first);
		assert(leaf->retiring && leaf->plan_users == 1 && live_bos == 2);
		if (mode < 2) {
			loonggpu_vm_pt_plan_fini(&vm, second);
			assert(leaf->retiring && !leaf->plan_users && live_bos == 2);
			retire_pending();
			assert(live_bos == 1 && vm.pt_leaves_freed == 1);
		} else {
			retire_pending();
			assert(!leaf->retiring && !leaf->installed && leaf->plan_users == 1);
			assert(count(&vm.pt_reserved) == 1 && live_bos == 2);
			assert(list_empty(&vm.pt_free_pending) && !vm.pt_leaves_freed);
			if (mode >= 4) {
				forbid_alloc = true;
				assert(!loonggpu_vm_pt_plan_install(&vm, second));
				assert(writes == old_writes + 1 && vm.pt_leaves_live == 1);
				leaf->bo->words[7] = 0x12340009;
				assert(!loonggpu_vm_pt_plan_install(&vm, second));
				assert(writes == old_writes + 1 && leaf->bo->words[7] == 0x12340009);
			}
			loonggpu_vm_pt_plan_fini(&vm, second);
			assert(live_bos == (mode >= 4 ? 2 : 1));
		}
		dispose_installed();
	}
	puts("PASS: pending leaf shared without writes/waits; cancellation and retirement ownership matrix");

	/* A later retiring ref must prevent publishing even an earlier new path. */
	leaf = detach_initial(&initial);
	init_list(&a.tables);
	assert(!prepare(&a, BASE + (1ull << 36)));
	assert(!prepare(&a, BASE));
	int old_writes = writes;
	forbid_alloc = true;
	assert(loonggpu_vm_pt_plan_install(&vm, &a) == -EAGAIN);
	assert(writes == old_writes && !root.words[6] && leaf->retiring);
	/* Failed old DMA is not permission to install or restore the table. */
	wait_error = -EIO;
	assert(loonggpu_vm_pt_plan_install(&vm, &a) == -EIO);
	assert(loonggpu_vm_pt_restore_pending(&vm) == -EIO);
	assert(writes == old_writes && leaf->retiring && live_bos == 4);
	wait_error = 0; /* Host model of a separate successful completion. */
	assert(!loonggpu_vm_pt_restore_pending(&vm));
	assert(!leaf->retiring && leaf->installed && leaf->plan_users == 1);
	assert(vm.pt_leaves_live == 1 && list_empty(&vm.pt_free_pending));
	assert(!loonggpu_vm_pt_plan_install(&vm, &a));
	assert(writes == old_writes + 3 && vm.pt_leaves_live == 2);
	loonggpu_vm_pt_plan_fini(&vm, &a);
	dispose_installed();
	puts("PASS: no partial publication before retirement; failed DMA retained; rollback shares exact leaf");

	/* Allocation failure while joining a pending path preserves its owners. */
	for (int failure = 1; failure <= 2; failure++) {
		leaf = detach_initial(&initial);
		init_list(&a.tables);
		init_list(&b.tables);
		assert(!prepare(&a, BASE));
		fail_at = calls + failure;
		assert(prepare(&b, BASE) == -ENOMEM);
		loonggpu_vm_pt_plan_fini(&vm, &b);
		assert(leaf->retiring && leaf->plan_users == 1 && live_bos == 2);
		retire_pending();
		assert(!loonggpu_vm_pt_plan_install(&vm, &a));
		loonggpu_vm_pt_plan_fini(&vm, &a);
		dispose_installed();
	}
	puts("PASS: either plan-reference allocation failure preserves pending table and other plan");

	/* Repeated handoff, with two owners present at successful maintenance. */
	leaf = detach_initial(&initial);
	for (unsigned int cycle = 0; cycle < 8; cycle++) {
		init_list(&a.tables);
		init_list(&b.tables);
		assert(!prepare(&a, BASE) && !prepare(&b, BASE));
		retire_pending();
		assert(leaf->plan_users == 2 && !leaf->retiring && live_bos == 2);
		assert(!loonggpu_vm_pt_plan_install(&vm, &a));
		loonggpu_vm_pt_plan_fini(&vm, &a);
		loonggpu_vm_pt_plan_fini(&vm, &b);
		assert(vm.pt_leaves_live == 1 && !vm.pt_leaves_freed);
		loonggpu_vm_pt_reclaim(&vm, BASE, WINDOW);
		assert(leaf->retiring && !vm.pt_leaves_live && live_bos == 2);
	}
	retire_pending();
	assert(vm.pt_leaves_freed == 1 && live_bos == 1);
	dispose_installed();
	puts("PASS: repeated detach/reserve/install cycles preserve one physical leaf and exact live/free counts");
}

int main(void)
{
	reuse_detached_leaf();

	struct loonggpu_vm_pt_plan plan;

	shared_plans();
	retained_reclaim();
	for (int failure = 1; failure <= 6; failure++) {
		reset(&plan);
		fail_at = failure;
		assert(prepare(&plan, BASE) == -ENOMEM);
		unexposed(&plan, failure > 3 ? 1 : 0);
		loonggpu_vm_pt_plan_fini(&vm, &plan);
		assert(!live_nodes && !live_bos && !waits && list_empty(&plan.tables));
	}
	puts("PASS: every node/BO allocation failure frees only detached resources");
	reset(&plan);
	reserve_five(&plan);
	loonggpu_vm_pt_plan_fini(&vm, &plan);
	assert(!live_nodes && !live_bos && !waits);
	puts("PASS: shared paths reserved once, cancellation never installs a directory");
	for (int failure = 0; failure < 2; failure++) {
		reset(&plan);
		reserve_five(&plan);
		installing = forbid_alloc = true;
		if (!failure)
			wait_error = -EIO;
		else
			root.words[6] = 0xdead0001; /* Last root slot conflict, not first. */
		assert(loonggpu_vm_pt_plan_install(&vm, &plan) == (failure ? -EINVAL : -EIO));
		assert(!writes && !vm.needs_flush && waits == 1);
		assert(root.words[6] == (failure ? 0xdead0001 : 0));
		root.words[6] = 0;
		unexposed(&plan, 5);
		loonggpu_vm_pt_plan_fini(&vm, &plan);
	}
	puts("PASS: prior-use error and late parent conflict publish no prefix");
	reset(&plan);
	reserve_five(&plan);
	int allocations = calls;

	installing = forbid_alloc = true;
	assert(!loonggpu_vm_pt_plan_install(&vm, &plan));
	assert(calls == allocations && count(&plan.tables) == 5);
	assert(list_empty(&vm.pt_reserved));
	assert(count(&vm.pt_list) == 5 && vm.pt_leaves_live == 3 && vm.needs_flush);
	assert(writes == 5 && flushes == 5 && waits == 1);
	loonggpu_vm_pt_plan_fini(&vm, &plan);
	assert(live_nodes == 5 && live_bos == 5);
	mutex_lock(&vm.pt_lock);
	const u64 addresses[] = {BASE, BASE + LOONGGPU_PAGE_SIZE, BASE + WINDOW,
				 BASE + (1ull << 36)};
	struct loonggpu_bo *leaves[4];

	for (unsigned int i = 0; i < 4; i++)
		assert(!loonggpu_vm_get_leaf(&vm, addresses[i], &leaves[i]));
	assert(leaves[0] == leaves[1] && leaves[0] != leaves[2] && leaves[2] != leaves[3]);
	leaves[0]->words[17] = 0xbeef0009;
	mutex_unlock(&vm.pt_lock);
	installing = false;
	forbid_alloc = false;
	assert(!prepare(&plan, BASE) && count(&plan.tables) == 2);
	assert(calls == allocations + 2 && writes == 5 && waits == 1);
	assert(leaves[0]->words[17] == 0xbeef0009);
	forbid_alloc = false;
	assert(!prepare(&plan, BASE + 2 * WINDOW) && count(&plan.tables) == 3);
	assert(live_bos == 6 && writes == 5 && waits == 1);
	mutex_lock(&vm.pt_lock);
	struct loonggpu_bo *hidden = NULL;

	assert(loonggpu_vm_get_leaf(&vm, BASE + 2 * WINDOW, &hidden) == -ENOENT && !hidden);
	mutex_unlock(&vm.pt_lock);
	loonggpu_vm_pt_plan_fini(&vm, &plan);
	assert(live_bos == 5 && writes == 5 && leaves[0]->words[17] == 0xbeef0009);
	dispose_installed();
	puts("PASS: allocation-free install, installed-only walks, "
	     "reuse/cancel preserves live PTEs");
	reset(&plan);
	root.words[5] = 2;
	assert(prepare(&plan, BASE) == -EINVAL);
	root.words[5] = 0xf0000001;
	assert(prepare(&plan, BASE) == -ENOENT);
	assert(!calls && !waits && !writes && list_empty(&plan.tables));
	root.words[5] = 0;
	puts("PASS: invalid and unowned directory entries are rejected without replacement");
	return 0;
}
