// SPDX-License-Identifier: MIT
/* Real reclaim/restore/flush functions; no GPU or actual TTM allocation. */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint64_t u64;
#define LOONGGPU_PTE_COUNT 2048
#define LOONGGPU_PAGE_SIZE (1ull << 14)
#define LOONGGPU_DIR0_BITS 4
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
struct loonggpu_bo {
	u64 addr, words[LOONGGPU_PTE_COUNT];
	bool freed;
};
struct loonggpu_vm_pt_bo {
	struct list_head list;
	struct loonggpu_bo *bo;
	unsigned int level;
	struct loonggpu_bo *parent;
	unsigned int parent_index;
	u64 parent_entry, reclaim_va;
	unsigned int plan_users;
	bool installed, retiring, reclaim_deferred;
	bool freed;
};
struct dma_fence { int refs; };
struct loonggpu_fence;
struct loonggpu_vm {
	int lock, pt_lock;
	bool gart_identity, needs_flush;
	u64 pt_gen;
	struct loonggpu_bo *root_bo;
	struct list_head pt_list, pt_reserved, pt_free_pending;
	unsigned int pt_leaves_live, pt_leaves_freed;
	struct dma_fence *update_fence;
};
static const unsigned int loonggpu_level_shift[] = {36, 25, 14};
static bool loonggpu_vm_pt_reclaim_enable = true;
static struct loonggpu_vm vm;
static struct loonggpu_bo root, mid, leaves[3];
static struct loonggpu_vm_pt_bo nodes[4];
static struct dma_fence completed;
static int wait_error, prepare_error, waits, writes, flushes, freed_bos, freed_nodes;
static bool restoring, waited, retired;
static u64 original[3];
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
static u64 loonggpu_bo_gpu_offset(struct loonggpu_bo *bo) { return bo->addr; }
static u64 loonggpu_pte_addr(u64 pte) { return pte & ~(LOONGGPU_PAGE_SIZE - 1); }
static u64 loonggpu_bo_read64(struct loonggpu_bo *bo, unsigned int i)
{
	assert(vm.pt_lock && !bo->freed && i < LOONGGPU_PTE_COUNT);
	return bo->words[i];
}
static void loonggpu_bo_write64(struct loonggpu_bo *bo, unsigned int i, u64 v)
{
	assert(vm.pt_lock && !bo->freed && i < LOONGGPU_PTE_COUNT);
	assert(!restoring || (waited && !wait_error));
	assert(writes == flushes);
	writes++;
	bo->words[i] = v;
}
static void loonggpu_bo_flush_writes(struct loonggpu_bo *bo, unsigned int i)
{
	assert(vm.pt_lock && !bo->freed && writes == flushes + 1);
	flushes++;
}
static bool loonggpu_vm_range_any_mapped(struct loonggpu_vm *v, u64 a, u64 n)
{
	/* One live mapping in the third leaf; first two leaves are empty. */
	assert(v->lock && v->pt_lock);
	return a < BASE + 2 * WINDOW + LOONGGPU_PAGE_SIZE && a + n > BASE + 2 * WINDOW;
}
static int loonggpu_vm_wait_last_use(struct loonggpu_vm *v)
{
	assert(v->lock && v->pt_lock);
	waited = true;
	waits++;
	return wait_error;
}
static int loonggpu_vm_prepare_locked(struct loonggpu_vm *v, struct loonggpu_fence **prepared)
{
	assert(v->lock && v->pt_lock);
	if (!prepare_error) {
		retired = true;
		v->needs_flush = false;
	}
	return prepare_error;
}
static struct dma_fence *dma_fence_get(struct dma_fence *f)
{
	assert(retired);
	f->refs++;
	return f;
}
static void loonggpu_vm_pt_bo_free(struct loonggpu_bo *bo)
{
	assert(vm.pt_lock && retired && !bo->freed);
	bo->freed = true;
	freed_bos++;
}
static void kfree(struct loonggpu_vm_pt_bo *node)
{
	assert(node->bo->freed && !node->freed);
	node->freed = true;
	freed_nodes++;
}
#include "production.inc"

static unsigned int count(struct list_head *h)
{
	unsigned int n = 0;

	for (struct list_head *p = h->next; p != h; p = p->next) {
		assert(p->next->prev == p && p->prev->next == p);
		assert(++n <= 4);
	}
	return n;
}
static void reset(void)
{
	memset(&vm, 0, sizeof(vm));
	memset(&root, 0, sizeof(root));
	memset(&mid, 0, sizeof(mid));
	memset(leaves, 0, sizeof(leaves));
	memset(nodes, 0, sizeof(nodes));
	vm.lock = 1;
	vm.root_bo = &root;
	vm.pt_leaves_live = 3;
	vm.update_fence = &completed;
	completed.refs = 1;
	init_list(&vm.pt_list);
	init_list(&vm.pt_reserved);
	init_list(&vm.pt_free_pending);
	mid.addr = 0x4030004000ull;
	root.words[5] = mid.addr | 9;
	nodes[0].bo = &mid;
	nodes[0].level = 1;
	list_add_tail(&nodes[0].list, &vm.pt_list);
	for (unsigned int i = 0; i < 3; i++) {
		leaves[i].addr = mid.addr + (i + 1) * LOONGGPU_PAGE_SIZE;
		original[i] = leaves[i].addr | (0x101 + i * 0x20);
		mid.words[13 + i] = original[i];
		leaves[i].words[0] = i == 2 ? 0x12340009 : 0;
		nodes[i + 1].bo = &leaves[i];
		nodes[i + 1].level = 2;
		nodes[i + 1].installed = true;
		nodes[i + 1].parent = &mid;
		nodes[i + 1].parent_index = 13 + i;
		nodes[i + 1].parent_entry = original[i];
		list_add_tail(&nodes[i + 1].list, &vm.pt_list);
	}
	wait_error = prepare_error = waits = writes = flushes = freed_bos = freed_nodes = 0;
	restoring = waited = retired = false;
	loonggpu_vm_pt_reclaim_enable = true;
}
static void detach(void)
{
	/* Unaligned range intersects two empty leaves and one live leaf. */
	loonggpu_vm_pt_reclaim(&vm, BASE + 7, 2 * WINDOW);
	assert(vm.needs_flush && vm.pt_leaves_live == 1 && !vm.pt_lock);
	assert(!mid.words[13] && !mid.words[14] && mid.words[15] == original[2]);
	assert(leaves[2].words[0] == 0x12340009 && root.words[5] == (mid.addr | 9));
	assert(count(&vm.pt_list) == 2 && count(&vm.pt_free_pending) == 2);
	assert(!freed_bos && !freed_nodes && writes == 2 && flushes == 2);
	for (unsigned int i = 0; i < 2; i++) {
		assert(nodes[i + 1].parent == &mid && nodes[i + 1].parent_index == 13 + i);
		assert(nodes[i + 1].parent_entry == original[i]);
	}
}
int main(void)
{
	/* A later UNMAP has emptied the logical tree, not the installed view. */
	for (unsigned int index = 0; index < LOONGGPU_PTE_COUNT; index++) {
		reset();
		leaves[0].words[index] = index & 1 ? 0x12340009 : 8;
		loonggpu_vm_pt_reclaim(&vm, BASE, LOONGGPU_PAGE_SIZE);
		assert(!writes && !freed_bos && !freed_nodes && !vm.needs_flush);
		assert(mid.words[13] == original[0] && nodes[1].installed);
		assert(vm.pt_leaves_live == 3 && !count(&vm.pt_free_pending));
		/* Only actual removal allows detach; completion still gates free. */
		leaves[0].words[index] = 0;
		loonggpu_vm_pt_reclaim(&vm, BASE, LOONGGPU_PAGE_SIZE);
		assert(writes == 1 && !freed_bos && count(&vm.pt_free_pending) == 1);
		assert(!mid.words[13] && !nodes[1].installed);
		struct dma_fence *out;

		prepare_error = -ETIMEDOUT;
		assert(loonggpu_vm_flush_sync(&vm, NULL, &out) == -ETIMEDOUT);
		assert(!out && !freed_bos && !freed_nodes);
	}
	puts("PASS: every installed slot survives a newer logical UNMAP; "
	     "empty leaf still requires successful maintenance");
	for (int mode = 0; mode < 3; mode++) {
		reset();
		vm.gart_identity = mode == 0;
		loonggpu_vm_pt_reclaim_enable = mode != 1;
		loonggpu_vm_pt_reclaim(&vm, BASE, mode == 2 ? 0 : 3 * WINDOW);
		assert(!writes && count(&vm.pt_list) == 4 && vm.pt_leaves_live == 3);
	}
	reset();
	detach();
	loonggpu_vm_pt_reclaim(&vm, BASE, 3 * WINDOW);
	assert(writes == 2 && count(&vm.pt_free_pending) == 2);
	restoring = true;
	assert(!loonggpu_vm_pt_restore_pending(&vm) && waits == 1);
	assert(vm.needs_flush && vm.pt_leaves_live == 3 && !vm.pt_lock);
	assert(count(&vm.pt_list) == 4 && !count(&vm.pt_free_pending));
	assert(!freed_bos && !freed_nodes && writes == 4 && flushes == 4);
	for (unsigned int i = 0; i < 3; i++)
		assert(mid.words[13 + i] == original[i] &&
		       nodes[i + 1].parent == &mid && nodes[i + 1].installed);
	assert(!loonggpu_vm_pt_restore_pending(&vm) && writes == 4 && vm.pt_leaves_live == 3);
	assert(nodes[1].reclaim_deferred && nodes[1].reclaim_va == BASE);
	assert(nodes[2].reclaim_deferred && nodes[2].reclaim_va == BASE + WINDOW);
	loonggpu_vm_pt_reclaim_deferred(&vm);
	assert(writes == 6 && count(&vm.pt_free_pending) == 2 && vm.pt_leaves_live == 1);
	puts("PASS: exact PDE restoration, live-leaf exclusion and deferred reclaim after rollback");

	for (int error = 0; error < 2; error++) {
		reset();
		detach();
		restoring = true;
		wait_error = error ? -ETIMEDOUT : -EIO;
		assert(loonggpu_vm_pt_restore_pending(&vm) == wait_error && waits == 1);
		assert(writes == 2 && flushes == 2 && !freed_bos && !freed_nodes);
		assert(!mid.words[13] && !mid.words[14] && vm.pt_leaves_live == 1);
		assert(count(&vm.pt_list) == 2 && count(&vm.pt_free_pending) == 2 && !vm.pt_lock);
	}
	puts("PASS: unfinished/failed hardware use retains every detached table");

	for (int conflict = 0; conflict < 2; conflict++) {
		reset();
		detach();
		restoring = true;
		if (conflict)
			mid.words[14] = 0x87654009;
		else
			nodes[2].parent = NULL;
		assert(loonggpu_vm_pt_restore_pending(&vm) == -EINVAL && waits == 1);
		assert(mid.words[13] == original[0] &&
		       nodes[1].parent == &mid && nodes[1].installed);
		assert(mid.words[14] == (conflict ? 0x87654009ull : 0));
		assert(vm.pt_leaves_live == 2 && count(&vm.pt_list) == 3);
		assert(count(&vm.pt_free_pending) == 1 && !freed_bos && !freed_nodes);
		assert(!vm.pt_lock);
	}
	puts("PASS: inconsistent saved links cannot overwrite a replacement PDE");

	for (int failure = 0; failure < 2; failure++) {
		struct dma_fence *out = &completed;

		reset();
		detach();
		prepare_error = failure ? -ENOMEM : 0;
		assert(loonggpu_vm_flush_sync(&vm, NULL, &out) == prepare_error && !vm.pt_lock);
		if (failure) {
			assert(!out && !freed_bos && !freed_nodes);
			assert(count(&vm.pt_free_pending) == 2);
			restoring = true;
			assert(!loonggpu_vm_pt_restore_pending(&vm));
			assert(mid.words[13] == original[0] && mid.words[14] == original[1]);
			assert(count(&vm.pt_list) == 4 && vm.pt_leaves_live == 3);
		} else {
			assert(out == &completed && completed.refs == 2);
			assert(freed_bos == 2 && freed_nodes == 2 && vm.pt_leaves_freed == 2);
			assert(count(&vm.pt_list) == 2 && !count(&vm.pt_free_pending));
			assert(!mid.freed && !leaves[2].freed && !vm.needs_flush);
		}
	}
	puts("PASS: maintenance success retires leaves; allocation failure preserves tables");
	/* Real flush entry: only successful maintenance hands a retained leaf over. */
	const int errors[] = {-ENOMEM, -EIO, -ETIMEDOUT, 0};

	for (unsigned int i = 0; i < sizeof(errors) / sizeof(errors[0]); i++) {
		struct dma_fence *out = NULL;

		reset();
		detach();
		nodes[1].plan_users = 2;
		prepare_error = errors[i];
		assert(loonggpu_vm_flush_sync(&vm, NULL, &out) == errors[i]);
		assert(!nodes[1].freed && !leaves[0].freed && !nodes[1].installed);
		assert(nodes[1].plan_users == 2 && !mid.words[13]);
		if (errors[i]) {
			assert(!out && !freed_bos && !freed_nodes && nodes[1].retiring);
			assert(count(&vm.pt_free_pending) == 2 && !count(&vm.pt_reserved));
		} else {
			assert(out == &completed && !nodes[1].retiring);
			assert(count(&vm.pt_reserved) == 1 && !count(&vm.pt_free_pending));
			assert(freed_bos == 1 && freed_nodes == 1 && vm.pt_leaves_freed == 1);
		}
	}
	puts("PASS: actual flush hands retained leaves to plans only on successful maintenance");
	return 0;
}
