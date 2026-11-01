/* SPDX-License-Identifier: MIT
 * SA manager admission: argument validation, the allocation failure path, an
 * exhausted pool that reports -ENOSPC instead of waiting, and the hole retry
 * that frees settled BOs before trying again.
 *
 * Run with tests/verify-sa-budget.py.
 */
#include <assert.h>
#include <stdbool.h>
#include <stdlib.h>
#include <stdio.h>
#include <errno.h>
#define LOONGGPU_SA_NUM_FENCE_LISTS 4
#define GFP_KERNEL 0
#define WARN_ON_ONCE(x) (x)
#define INIT_LIST_HEAD(x) ((void)(x))
struct dma_fence { bool signaled; int error; };
struct loonggpu_sa_manager { unsigned size, align; struct { unsigned lock; } wq; };
struct loonggpu_sa_bo {
    struct loonggpu_sa_manager *manager;
    struct dma_fence *fence;
    unsigned olist, flist;
};
static bool fail_alloc;
static unsigned allocations, attempts, holes, free_calls;
static unsigned succeed_at, skip_holes;
static void *kmalloc(size_t bytes, int flags)
{ (void)flags; if (fail_alloc) return NULL; allocations++; return malloc(bytes); }
static void kfree(void *p) { assert(allocations); allocations--; free(p); }
static bool is_power_of_2(unsigned n) { return n && !(n & (n - 1)); }
static void spin_lock(unsigned *p) { assert(!*p); *p = 1; }
static void spin_unlock(unsigned *p) { assert(*p); *p = 0; }
static void loonggpu_sa_bo_try_free(struct loonggpu_sa_manager *m)
{ assert(m->wq.lock); free_calls++; }
static bool loonggpu_sa_bo_try_alloc(struct loonggpu_sa_manager *m,
    struct loonggpu_sa_bo *bo, unsigned size, unsigned align)
{ assert(m->wq.lock && bo->manager == m && size && align); return ++attempts == succeed_at; }
static bool loonggpu_sa_bo_next_hole(struct loonggpu_sa_manager *m,
    struct dma_fence **fences, unsigned *tries)
{ (void)fences; (void)tries; assert(m->wq.lock); return holes++ < skip_holes; }
/*
 * No fence-wait or sleep primitive is defined here, so a change that made the
 * allocation wait under the manager lock would fail to build.
 */
#include "production.inc"
int main(void)
{
    struct loonggpu_sa_manager m = {.size = 4096, .align = 256};
    struct loonggpu_sa_bo *bo = (void *)1;
    assert(loonggpu_sa_bo_new(&m, &bo, 0, 256) == -EINVAL && !bo);
    assert(loonggpu_sa_bo_new(&m, &bo, 4097, 256) == -EINVAL && !bo);
    assert(loonggpu_sa_bo_new(&m, &bo, 16, 3) == -EINVAL && !bo);
    fail_alloc = true;
    assert(loonggpu_sa_bo_new(&m, &bo, 256, 256) == -ENOMEM && !bo);
    fail_alloc = false;
    succeed_at = 1;
    assert(!loonggpu_sa_bo_new(&m, &bo, 256, 256));
    assert(bo && allocations == 1 && !m.wq.lock);
    kfree(bo); bo = NULL;
    attempts = holes = 0; succeed_at = 0; skip_holes = 2;
    assert(loonggpu_sa_bo_new(&m, &bo, 256, 256) == -ENOSPC);
    assert(!bo && !allocations && !m.wq.lock && attempts == 3);
    attempts = holes = 0; succeed_at = 3; skip_holes = 2;
    assert(!loonggpu_sa_bo_new(&m, &bo, 256, 256));
    assert(attempts == 3 && !m.wq.lock && free_calls >= 3);
    kfree(bo);
    assert(!allocations);
    puts("SA admission: validation/OOM/bounded exhausted pool/hole retry passed");
    return 0;
}
