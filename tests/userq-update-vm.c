/* SPDX-License-Identifier: MIT
 * Host shim for what lg_userq_update_vm() does before the doorbell.
 *
 * The cases pin decisions, not DMA:
 *
 *   - a doorbell that moves or frees nothing must not pay for a wait;
 *   - a clear that was postponed must stop the doorbell (-EAGAIN), not be
 *     reported as done;
 *   - a clear that was published must be waited for, and so must the moved /
 *     directory update, because they are submitted to different entities;
 *   - a fence that times out, is cancelled or carries an error must stop the
 *     doorbell, and the status has to be read after the wait.
 *
 * Run with tests/verify-userq-update-vm.py.
 */
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t u8;
typedef uint32_t u32;
typedef uint64_t u64;

#define BIT(n) (1u << (n))
#define unlikely(x) (x)
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, v) ((x) = (v))
#define ERESTARTSYS 512
#define ETIME 62
#define msecs_to_jiffies(x) ((unsigned long)(x))

#define LOONGGPU_FENCE_OWNER_VM 2
#define LOONGGPU_FENCE_OWNER_UNDEFINED 0

struct dma_fence {
	int scripted;
	int status;
	int refs;
	int waits;
};

static struct dma_fence *waited[8];
static unsigned wait_count;

static inline int dma_fence_get_status(struct dma_fence *f)
{
	return f ? f->status : 1;
}

static inline long dma_fence_wait_timeout(struct dma_fence *f, bool intr, long timeout)
{
	(void)intr;
	(void)timeout;
	if (!f)
		return 1;
	f->waits++;
	if (wait_count < 8)
		waited[wait_count] = f;
	wait_count++;
	return f->scripted;
}

static inline struct dma_fence *dma_fence_get(struct dma_fence *f)
{
	if (f)
		f->refs++;
	return f;
}

static inline void dma_fence_put(struct dma_fence *f)
{
	if (f && --f->refs == 0)
		free(f);
}

typedef struct { int held; } spinlock_t;
#define spin_lock(l) ((void)(l))
#define spin_unlock(l) ((void)(l))

struct list_head { int empty; };
#define list_empty(l) ((l)->empty)

struct loonggpu_bo { int dummy; };
struct loonggpu_device { int dummy; };
struct loonggpu_vm_root { struct { struct loonggpu_bo *bo; } base; };
struct loonggpu_vm {
	struct loonggpu_vm_root root;
	struct dma_fence *last_update;
	spinlock_t moved_lock;
	struct list_head moved;
	struct list_head freed;
	struct list_head relocated;
};

int loonggpu_lockup_timeout = 30000;

/* --- scripted production dependencies ----------------------------- */
static int reserve_result;
static int clear_result;
static int moved_result;
static int dirs_result;
static unsigned clear_calls, moved_calls, dirs_calls;
static struct dma_fence *clear_fence_out;

static int loonggpu_bo_reserve(struct loonggpu_bo *bo, bool intr)
{
	(void)bo;
	(void)intr;
	return reserve_result;
}

static void loonggpu_bo_unreserve(struct loonggpu_bo *bo) { (void)bo; }

static int loonggpu_vm_clear_freed_published(struct loonggpu_device *adev,
					     struct loonggpu_vm *vm,
					     struct dma_fence **fence)
{
	(void)adev;
	(void)vm;
	clear_calls++;
	*fence = clear_fence_out ? dma_fence_get(clear_fence_out) : NULL;
	return clear_result;
}

static int loonggpu_vm_handle_moved(struct loonggpu_device *adev, struct loonggpu_vm *vm)
{
	(void)adev;
	(void)vm;
	moved_calls++;
	return moved_result;
}

static int loonggpu_vm_update_directories(struct loonggpu_device *adev,
					  struct loonggpu_vm *vm)
{
	(void)adev;
	(void)vm;
	dirs_calls++;
	return dirs_result;
}

#include "production.inc"

static int failures;

static void check(bool ok, const char *name, const char *detail)
{
	printf("{\"case\":\"%s\",\"result\":\"%s\"}\n", name, ok ? "pass" : "fail");
	if (!ok) {
		printf("  %s\n", detail ? detail : "");
		failures++;
	}
}

static struct dma_fence *fence(int scripted, int status)
{
	struct dma_fence *f = calloc(1, sizeof(*f));

	if (!f)
		abort();
	f->scripted = scripted;
	f->status = status;
	f->refs = 1;
	return f;
}

static struct loonggpu_bo root;
static struct loonggpu_device adev;
static struct loonggpu_vm vm;

static void reset(unsigned pending_kind)
{
	if (vm.last_update)
		dma_fence_put(vm.last_update);
	memset(&vm, 0, sizeof(vm));
	vm.root.base.bo = &root;
	/* A list being "empty" is all this shim needs from it. */
	vm.moved.empty = 1;
	vm.freed.empty = 1;
	vm.relocated.empty = 1;
	switch (pending_kind) {
	case 1: vm.freed.empty = 0; break;      /* clear pending */
	case 2: vm.moved.empty = 0; break;      /* moved BOs pending */
	case 3: vm.relocated.empty = 0; break;  /* PDE relocation pending */
	default: break;
	}
	wait_count = 0;
	clear_calls = moved_calls = dirs_calls = 0;
	reserve_result = clear_result = moved_result = dirs_result = 0;
	clear_fence_out = NULL;
}

int main(void)
{
	struct dma_fence *f;

	/* U1: nothing moved, nothing freed, no update in flight -> no wait at all. */
	reset(0);
	check(lg_userq_update_vm(&adev, &vm) == 0 && wait_count == 0 &&
	      clear_calls == 0 && moved_calls == 0 && dirs_calls == 0,
	      "fastpath", "an idle doorbell does not touch the VM path");

	/* U2: clear-only pending: the clear is published and its fence is waited. */
	reset(1);
	f = fence(1, 1);
	clear_fence_out = f;
	check(lg_userq_update_vm(&adev, &vm) == 0 && clear_calls == 1 &&
	      wait_count == 1 && waited[0] == f,
	      "clear-only", "the clear's own fence is what gets waited for");
	dma_fence_put(f);

	/* U3: clear postponed -> -EAGAIN, nothing waited, doorbell blocked. */
	reset(1);
	clear_result = -11; /* -EAGAIN */
	check(lg_userq_update_vm(&adev, &vm) == -11 && wait_count == 0,
	      "clear-postponed",
	      "a postponed clear blocks the doorbell instead of being reported done");

	/* U4: the clear's fence times out -> not success. */
	reset(1);
	f = fence(0, 1);
	clear_fence_out = f;
	check(lg_userq_update_vm(&adev, &vm) == -ETIME,
	      "clear-timeout", "a clear that does not drain stops the doorbell");
	dma_fence_put(f);

	/* U5: moved-only: handle_moved runs and last_update is waited. */
	reset(2);
	f = fence(1, 1);
	vm.last_update = dma_fence_get(f);
	check(lg_userq_update_vm(&adev, &vm) == 0 && moved_calls == 1 &&
	      wait_count == 1 && waited[0] == f,
	      "moved-only", "a moved BO makes the doorbell wait for its update");
	dma_fence_put(f);

	/* U6: PDE-only: directories are updated and its fence is waited. */
	reset(3);
	f = fence(1, 1);
	vm.last_update = dma_fence_get(f);
	check(lg_userq_update_vm(&adev, &vm) == 0 && dirs_calls == 1 &&
	      wait_count == 1 && waited[0] == f,
	      "pde-only", "a directory change makes the doorbell wait too");
	dma_fence_put(f);

	/* U7: last_update carries an error -> the error is the doorbell's answer. */
	reset(2);
	f = fence(1, -5);
	vm.last_update = dma_fence_get(f);
	check(lg_userq_update_vm(&adev, &vm) == -5,
	      "last-update-error", "an errored update stops the doorbell");
	dma_fence_put(f);

	/* U8: clear and moved together -> BOTH fences are waited, clear first:
	 * they are submitted to different entities, so neither covers the other. */
	reset(1);
	{
		struct dma_fence *clear = fence(1, 1);
		struct dma_fence *update = fence(1, 1);

		clear_fence_out = clear;
		vm.last_update = dma_fence_get(update);
		vm.moved.empty = 0;
		check(lg_userq_update_vm(&adev, &vm) == 0 && wait_count == 2 &&
		      waited[0] == clear && waited[1] == update,
		      "joins-both",
		      "the clear fence and the update fence are both waited, clear first");
		dma_fence_put(clear);
		dma_fence_put(update);
	}

	/* U9: the update is signalled but the clear is not -> still not success. */
	reset(1);
	{
		struct dma_fence *clear = fence(0, 1);
		struct dma_fence *update = fence(1, 1);

		clear_fence_out = clear;
		vm.last_update = dma_fence_get(update);
		vm.moved.empty = 0;
		check(lg_userq_update_vm(&adev, &vm) == -ETIME,
		      "clear-late-map-early",
		      "a signalled update does not cover a clear that is still in flight");
		dma_fence_put(clear);
		dma_fence_put(update);
	}

	/* U10: reservation failure is reported, not ignored. */
	reset(1);
	reserve_result = -12; /* -ENOMEM */
	check(lg_userq_update_vm(&adev, &vm) == -12 && wait_count == 0,
	      "reserve-fails", "a reservation failure stops before any wait");

	printf("{\"case\":\"update-vm\",\"result\":\"%s\",\"failures\":%d}\n",
	       failures ? "fail" : "pass", failures);
	return failures ? 1 : 0;
}
