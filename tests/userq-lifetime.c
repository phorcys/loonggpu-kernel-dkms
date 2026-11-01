/* SPDX-License-Identifier: MIT
 * userq ring BO lifetime: the VM open path that checks the mapping is
 * exclusive to this file and not always-valid, the pin that retries when the
 * mapping's BO changed under it, the lease clear that needs the reservation,
 * and the asynchronous release that must not touch a freed drm_file.
 *
 * Run with tests/verify-userq-lifetime.py.
 */
#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>

typedef uint64_t u64;
typedef int lg_dma_resv_t;
#define LOONGGPU_GPU_PAGE_SHIFT 12
#define LOONGGPU_USERQ_INDEX_SIZE 64
#define LOONGGPU_GEM_CREATE_VM_ALWAYS_VALID 1
#define IS_ALIGNED(v, a) (!((v) & ((a) - 1)))
#define check_add_overflow __builtin_add_overflow
#define to_dma_resv(bo) ((bo)->resv)
#define kfree free
struct mm_struct { int unused; };
struct loonggpu_device { int unused; };
struct loonggpu_bo {
   struct { void *bdev; void *ttm; } tbo;
   unsigned flags, refs;
   void *resv;
};
struct loonggpu_vm;
struct loonggpu_bo_va {
   struct { struct loonggpu_bo *bo; } base;
   unsigned ref_count;
   bool userq_va_mapped;
   u64 userq_va_start, userq_va_end;
};
struct loonggpu_bo_va_mapping {
   u64 start, last;
   struct loonggpu_bo_va *bo_va;
};
struct loonggpu_vm {
   struct { struct { struct loonggpu_bo *bo; } base; } root;
   struct loonggpu_bo_va *bo_va;
   struct loonggpu_bo_va_mapping *mapping;
};
struct loonggpu_fpriv { struct loonggpu_vm vm; unsigned refs; };
struct loonggpu_drm_userq {
   struct loonggpu_fpriv *fpriv;
   struct loonggpu_bo *ring_bo;
};
static struct { struct mm_struct *mm; } current_data;
#define current (&current_data)
static int reserve_error, add_error, find_calls, closes;
static struct loonggpu_bo *replace_on_open;
static struct loonggpu_vm *active_vm;
static struct loonggpu_device *loonggpu_ttm_adev(void *dev) { return dev; }
static struct mm_struct *loonggpu_ttm_tt_get_usermm(void *ttm) { return ttm; }
static int loonggpu_bo_reserve(struct loonggpu_bo *bo, bool interruptible)
{ return reserve_error; }
static void loonggpu_bo_unreserve(struct loonggpu_bo *bo)
{
   if (replace_on_open && active_vm->bo_va && bo == active_vm->bo_va->base.bo) {
      active_vm->mapping->bo_va->base.bo = replace_on_open;
      replace_on_open = NULL;
   }
}
static struct loonggpu_bo_va *loonggpu_vm_bo_find(struct loonggpu_vm *vm,
                                                struct loonggpu_bo *bo)
{ find_calls++; return vm->bo_va; }
static struct loonggpu_bo_va *loonggpu_vm_bo_add(struct loonggpu_device *dev,
   struct loonggpu_vm *vm, struct loonggpu_bo *bo)
{ return add_error ? NULL : vm->bo_va; }
static struct loonggpu_bo_va_mapping *loonggpu_vm_bo_lookup_mapping(
   struct loonggpu_vm *vm, u64 page)
{ return vm->mapping; }
static struct loonggpu_bo *loonggpu_bo_ref(struct loonggpu_bo *bo)
{ bo->refs++; return bo; }
static void loonggpu_bo_unref(struct loonggpu_bo **bo)
{ assert((*bo)->refs); (*bo)->refs--; *bo = NULL; }
static void loonggpu_gem_vm_close(struct loonggpu_vm *vm, struct loonggpu_bo *bo)
{ assert(vm == active_vm && bo->refs); vm->bo_va->ref_count--; closes++; }
static void loonggpu_fpriv_put(struct loonggpu_fpriv *fpriv)
{ assert(fpriv->refs > 1); fpriv->refs--; }
#include "production.inc"

int main(void)
{
   int reservation;
   struct loonggpu_bo root = {.resv = &reservation, .refs = 1};
   struct loonggpu_bo ring = {.resv = &reservation, .refs = 1};
   struct loonggpu_bo other = {.refs = 1};
   struct loonggpu_bo_va bo_va = {.base.bo = &ring, .ref_count = 1};
   struct loonggpu_bo_va_mapping mapping = {.start = 1, .last = 4, .bo_va = &bo_va};
   struct loonggpu_fpriv fpriv = {.refs = 2,
      .vm = {.root.base.bo = &root, .bo_va = &bo_va, .mapping = &mapping}};
   active_vm = &fpriv.vm;
   struct loonggpu_bo *pinned = NULL;
   struct mm_struct foreign_mm;
   ring.tbo.ttm = &foreign_mm;
   assert(loonggpu_gem_vm_open(active_vm, &ring) == -EPERM);
   ring.tbo.ttm = NULL;
   ring.flags = LOONGGPU_GEM_CREATE_VM_ALWAYS_VALID;
   ring.resv = &other;
   assert(loonggpu_gem_vm_open(active_vm, &ring) == -EPERM);
   ring.resv = &reservation;
   reserve_error = -EINTR;
   assert(loonggpu_gem_vm_open(active_vm, &ring) == -EINTR);
   reserve_error = 0;
   fpriv.vm.bo_va = NULL; add_error = 1;
   assert(loonggpu_gem_vm_open(active_vm, &ring) == -ENOMEM);
   fpriv.vm.bo_va = &bo_va; add_error = 0;
   bo_va.ref_count = UINT_MAX;
   assert(loonggpu_gem_vm_open(active_vm, &ring) == -EOVERFLOW);
   bo_va.ref_count = 1;
   replace_on_open = &other;
   assert(lg_userq_pin_ring(active_vm, 4096 + 64, 4096, &pinned) == -EAGAIN);
   assert(!pinned && !bo_va.userq_va_mapped && ring.refs == 1 && bo_va.ref_count == 1);
   bo_va.base.bo = &ring;
   assert(!lg_userq_pin_ring(active_vm, 4096 + 64, 4096, &pinned));
   assert(pinned == &ring && ring.refs == 2 && bo_va.ref_count == 2);
   assert(bo_va.userq_va_mapped && bo_va.userq_va_start == 4096 &&
          bo_va.userq_va_end == 4096 + 4096 + 64);
   find_calls = 0; reserve_error = -EIO;
   lg_userq_va_lease_clear(active_vm, pinned);
   assert(!find_calls && bo_va.userq_va_mapped); /* no unlocked fallback */
   reserve_error = 0;
   struct loonggpu_drm_userq *q = calloc(1, sizeof(*q));
   q->ring_bo = pinned; q->fpriv = &fpriv;
   /* A freed drm_file is neither supplied nor accessed on async release. */
   lg_userq_release(q);
   assert(fpriv.refs == 1 && ring.refs == 1 && bo_va.ref_count == 1);
   assert(!bo_va.userq_va_mapped && closes == 2);
   puts("userq VM lease lifetime: PASS");
   return 0;
}
