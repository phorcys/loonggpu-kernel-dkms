/* SPDX-License-Identifier: MIT
 * Job resource bundle: capture (a reference and a reservation slot per BO,
 * taken before the submission can fail), the unwind when the allocation or the
 * slot reservation fails, and the access gates installed once per unique
 * reservation.
 *
 * Run with tests/verify-resource-bundle.py.
 */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#define GFP_KERNEL 0
#define WRITE_ONCE(field, value) ((field) = (value))
struct dma_fence { int unused; };
struct reservation { unsigned held, slots, fences; };
struct loonggpu_bo { unsigned refs; struct reservation *resv; };
struct loonggpu_job_resources {
   struct loonggpu_bo *vm_root;
   struct loonggpu_bo **bos;
   unsigned bos_capacity, num_bos;
   struct dma_fence *access_fence;
   bool gates_installed;
};
struct loonggpu_job { struct loonggpu_job_resources *resources; };
static int allocation_error, slot_error;
static void *krealloc_array(void *old, size_t count, size_t size, int flags)
{
   (void)flags;
   return allocation_error ? NULL : realloc(old, count * size);
}
static struct reservation *to_dma_resv(struct loonggpu_bo *bo) { return bo->resv; }
static struct loonggpu_bo *loonggpu_bo_ref(struct loonggpu_bo *bo)
{ assert(bo->refs); bo->refs++; return bo; }
static int lg_dma_resv_reserve_shared(struct reservation *resv, unsigned slots)
{
   assert(resv->held);
   if (slot_error) return slot_error;
   resv->slots = slots;
   return 0;
}
static void loonggpu_bo_fence(struct loonggpu_bo *bo, struct dma_fence *fence, bool shared)
{
   assert(bo->resv->held && fence && shared && bo->resv->slots);
   bo->resv->fences++;
}
#include "production.inc"

int main(void)
{
   struct reservation a = {.held = 1, .slots = 2}, b = {.held = 1};
   struct loonggpu_bo root = {.refs = 1, .resv = &a};
   struct loonggpu_bo alias = {.refs = 1, .resv = &a};
   struct loonggpu_bo target = {.refs = 1, .resv = &b};
   struct dma_fence access;
   struct loonggpu_job_resources res = {.vm_root = &root, .access_fence = &access};
   struct loonggpu_job job = {.resources = &res};
   assert(loonggpu_job_resources_add_reserved_bo(NULL, &target) == -EINVAL);
   allocation_error = 1;
   assert(loonggpu_job_resources_add_reserved_bo(&job, &target) == -ENOMEM);
   assert(!res.bos && !res.num_bos && target.refs == 1);
   allocation_error = 0; slot_error = -ENOSPC;
   assert(loonggpu_job_resources_add_reserved_bo(&job, &target) == -ENOSPC);
   assert(!res.num_bos && target.refs == 1 && !b.fences);
   slot_error = 0;
   assert(!loonggpu_job_resources_add_reserved_bo(&job, &target));
   assert(target.refs == 2 && res.num_bos == 1 && b.slots == 2);
   struct loonggpu_bo **old = res.bos;
   allocation_error = 1;
   assert(loonggpu_job_resources_reserve(&job, 16) == -ENOMEM);
   assert(res.bos == old && target.refs == 2 && res.bos[0] == &target);
   allocation_error = 0;
   assert(!loonggpu_job_resources_add_reserved_bo(&job, &target));
   assert(target.refs == 2 && res.num_bos == 1); /* same BO captured once */
   assert(!loonggpu_job_resources_add_reserved_bo(&job, &alias));
   assert(!loonggpu_job_resources_add_reserved_bo(&job, &root));
   assert(res.num_bos == 3 && alias.refs == 2 && root.refs == 2);
   assert(!a.fences && !b.fences && !res.gates_installed);
   loonggpu_job_resources_install(&job);
   assert(res.gates_installed && a.fences == 1 && b.fences == 1);
   loonggpu_job_resources_install(&job);
   assert(a.fences == 1 && b.fences == 1); /* idempotent install, unique resv */
   for (unsigned i = 0; i < res.num_bos; ++i) res.bos[i]->refs--;
   free(res.bos);
   assert(root.refs == 1 && alias.refs == 1 && target.refs == 1);
   puts("resource capture/reservation/access gates: PASS");
   return 0;
}
