/* SPDX-License-Identifier: MIT
 * VM flush tickets: prepare, commit and abort around a page-table
 * invalidation, the per-engine and per-VMID prefix that decides whether a
 * flush is still required, and the ticket range the flush finishes once it
 * settles.
 *
 * Run with tests/verify-vm-flush.py.
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <errno.h>
typedef uint64_t u64;
typedef struct { unsigned held; } lock_t;
static void lock(lock_t *l) { assert(!l->held); l->held = 1; }
static void unlock(lock_t *l) { assert(l->held); l->held = 0; }
#define spin_lock_irqsave(l, f) ((f) = 0, lock(l))
#define spin_unlock_irqrestore(l, f) ((void)(f), unlock(l))
#define mutex_lock(l) lock(l)
#define mutex_unlock(l) unlock(l)
#define atomic64_read(p) (*(p))
#define atomic_read(p) (*(p))
#define WRITE_ONCE(x, y) ((x) = (y))
struct dma_fence { unsigned refs; bool signaled; int error; };
static struct dma_fence *dma_fence_get(struct dma_fence *f)
{ if (f) { assert(f->refs); f->refs++; } return f; }
static void dma_fence_put(struct dma_fence *f)
{ if (f) { assert(f->refs); f->refs--; } }
static int dma_fence_get_status(struct dma_fence *f)
{ return f->signaled ? (f->error ?: 1) : 0; }
struct loonggpu_vm_flush_state {
    u64 submitted_gen, completed_gen, epoch;
    unsigned vmid; struct dma_fence *fence;
};
struct loonggpu_vm {
    lock_t flush_lock;
    struct loonggpu_vm_flush_state ring_flush[2];
    u64 flushed_gen;
};
struct loonggpu_vmid {
    struct dma_fence *last_flush, *pasid_mapping;
    unsigned current_gpu_reset_count, pasid;
};
struct loonggpu_device {
    u64 admission_epoch; unsigned gpu_reset_counter;
    struct { struct { lock_t lock; struct loonggpu_vmid ids[16]; } id_mgr; } vm_manager;
};
struct loonggpu_ring { unsigned idx; struct loonggpu_device *adev; };
struct loonggpu_job {
    struct { struct loonggpu_ring *sched; } base;
    struct loonggpu_ring *ring;   /* the free path owns its ring */
    struct loonggpu_vm *vm;
    unsigned vmid, pasid;
    u64 vm_flush_gen, vm_flush_epoch;
    struct dma_fence *vm_flush_fence;
    bool vm_flush_pending, pasid_mapping_pending;
};
/*
 * The flush path reports what its invalidation did to the tickets it covered.
 * The ticketing itself is exercised by tests/verify-pt-tickets.py; here the
 * finisher is a recorder, so the shim can assert which range was finished and
 * with which outcome.
 */
static unsigned finish_calls;
static u64 last_finish_upto;
static bool last_finish_ok;
static void loonggpu_vm_pt_finish_locked(struct loonggpu_vm *vm, u64 upto, bool ok)
{
    (void)vm;
    finish_calls++;
    last_finish_upto = upto;
    last_finish_ok = ok;
}

#define to_loonggpu_ring(s) (s)
#include "production.inc"
static void prepare(struct loonggpu_job *job, struct dma_fence *f, u64 gen, u64 epoch)
{
    assert(!job->vm_flush_fence);
    job->vm_flush_fence = dma_fence_get(f);
    job->vm_flush_gen = gen;
    job->vm_flush_epoch = epoch;
    job->vm_flush_pending = true;
}
int main(void)
{
    struct loonggpu_device adev = {.admission_epoch = 7, .gpu_reset_counter = 5};
    struct loonggpu_ring rings[2] = {{.adev = &adev}, {.adev = &adev, .idx = 1}};
    struct loonggpu_vm vm = {0};
    struct loonggpu_job job = {.base.sched = &rings[0], .vm = &vm, .vmid = 3,
                               .pasid = 91, .pasid_mapping_pending = true};
    struct dma_fence a = {.refs = 1}, b = {.refs = 1}, canceled = {.refs = 1};
    assert(loonggpu_vm_flush_required(&vm, 0, 3, 7, 10));
    prepare(&job, &a, 10, 7);
    loonggpu_vm_flush_commit(&job);
    assert(!job.vm_flush_fence && !job.vm_flush_pending && !job.pasid_mapping_pending);
    assert(vm.ring_flush[0].submitted_gen == 10 && !vm.ring_flush[0].completed_gen);
    assert(adev.vm_manager.id_mgr.ids[3].pasid == 91);
    assert(!loonggpu_vm_flush_required(&vm, 0, 3, 7, 10));
    /* An unfinished flush finishes no ticket. */
    assert(finish_calls == 0);
    assert(loonggpu_vm_flush_required(&vm, 1, 3, 7, 10)); /* Other engine has no prefix. */
    assert(loonggpu_vm_flush_required(&vm, 0, 4, 7, 10)); /* VMID identity matters. */
    assert(loonggpu_vm_flush_required(&vm, 0, 3, 8, 10)); /* Reset invalidates it. */
    assert(loonggpu_vm_flush_required(&vm, 0, 3, 7, 11));
    a.error = -ECANCELED; a.signaled = true;
    assert(loonggpu_vm_flush_required(&vm, 0, 3, 7, 10));
    assert(!vm.ring_flush[0].completed_gen); /* Error isn't completed generation. */
    /* A failed flush fails the range it covered, at the same generation. */
    assert(finish_calls == 1 && last_finish_ok == false && last_finish_upto == 10);
    prepare(&job, &b, 11, 7);
    loonggpu_vm_flush_commit(&job);
    b.signaled = true;
    assert(!loonggpu_vm_flush_required(&vm, 0, 3, 7, 11));
    assert(vm.ring_flush[0].completed_gen == 11);
    /* A successful flush completes the range it covered. */
    assert(finish_calls == 2 && last_finish_ok == true && last_finish_upto == 11);
    prepare(&job, &canceled, 12, 7);
    loonggpu_vm_flush_abort(&job);
    assert(vm.ring_flush[0].submitted_gen == 11 && canceled.refs == 1);
    prepare(&job, &canceled, 12, 7);
    adev.admission_epoch = 8;
    loonggpu_vm_flush_commit(&job); /* Delayed old commit can't alter VMID or gen. */
    assert(vm.ring_flush[0].submitted_gen == 11 && canceled.refs == 1);
    assert(adev.vm_manager.id_mgr.ids[3].last_flush == &b);
    job.base.sched = &rings[1]; job.vmid = 4;
    prepare(&job, &canceled, 9, 8);
    loonggpu_vm_flush_commit(&job);
    assert(vm.ring_flush[1].submitted_gen == 9 && vm.ring_flush[0].submitted_gen == 11);
    assert(vm.ring_flush[1].epoch == 8 && vm.ring_flush[0].epoch == 7);
    for (unsigned i = 0; i < 2; ++i) dma_fence_put(vm.ring_flush[i].fence);
    for (unsigned i = 0; i < 16; ++i) {
        dma_fence_put(adev.vm_manager.id_mgr.ids[i].last_flush);
        dma_fence_put(adev.vm_manager.id_mgr.ids[i].pasid_mapping);
    }
    assert(a.refs == 1 && b.refs == 1 && canceled.refs == 1);
    puts("VM flush: prepare/abort/error/ordered prefix/engine/VMID/epoch passed");
    return 0;
}
