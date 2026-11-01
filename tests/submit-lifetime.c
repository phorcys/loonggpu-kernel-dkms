/* SPDX-License-Identifier: MIT
 * Minimal deterministic kernel API shim for the real generic submit path.
 * The scheduler deliberately destroys job inside push(), its earliest legal
 * free point.  No implementation logic from job_submit is duplicated here.
 *
 * Run with tests/verify-submit-lifetime.py.
 */
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <errno.h>
#include <sys/mman.h>
#include <unistd.h>
typedef uint64_t u64;
enum drm_sched_priority { NORMAL };
struct dma_fence { int refs, error; bool signaled; };
struct sched_fence { struct dma_fence finished; };
typedef struct { long long counter; } atomic64_t;
#define atomic64_read(v) ((v)->counter)
struct loonggpu_device { unsigned gate; bool in_gpu_reset; atomic64_t admission_epoch;
                        int vram_lost_counter; };
struct drm_gpu_scheduler { struct loonggpu_device *adev; };
struct drm_sched_rq { struct drm_gpu_scheduler *sched; };
struct drm_sched_entity { struct drm_sched_rq *rq; };
struct drm_sched_job {
    struct drm_gpu_scheduler *sched;
    struct sched_fence *s_fence;
    enum drm_sched_priority s_priority;
};
struct loonggpu_ring { struct drm_gpu_scheduler sched; struct loonggpu_device *adev;
                      void *direct_owner; };
static int task;
#define current (&task)
struct reservation { unsigned held, slots; };
typedef struct reservation lg_dma_resv_t;
struct loonggpu_bo { struct reservation resv; };
struct loonggpu_vm { bool closing; };
struct loonggpu_job_resources {
    struct loonggpu_bo *vm_root;
    struct dma_fence *access_fence;
    bool vm_root_reserved;
    u64 admission_epoch;
};
struct loonggpu_job {
    struct drm_sched_job base;
    struct loonggpu_ring *ring;   /* the free path owns its ring */
    struct loonggpu_vm *vm;
    struct loonggpu_job_resources *resources;
    u64 admission_epoch;
    bool admission_locked;
    void *owner;
    unsigned num_ibs;
    void *ibs;
    struct dma_fence *fence;
    struct dma_fence *last_dependency;
    struct { int error; } sync;
    unsigned vram_lost_counter;
};
static int gate_error, init_error, reserve_error, slot_error, arm_error, emit_error;
static unsigned pushes, frees, cleanups, priority_refs, root_fences, emits;
static struct dma_fence hardware;
static struct loonggpu_ring *to_loonggpu_ring(struct drm_gpu_scheduler *s)
{
    return (struct loonggpu_ring *)((char *)s - offsetof(struct loonggpu_ring, sched));
}
static int loonggpu_admission_read_lock(struct loonggpu_device *d, u64 *epoch)
{
    if (gate_error) return gate_error;
    d->gate++; *epoch = 17; return 0;
}
static void loonggpu_admission_read_unlock(struct loonggpu_device *d)
{
    assert(d->gate); d->gate--;
}
static int lg_drm_sched_job_init(struct drm_sched_job *j, struct drm_sched_entity *e,
                               int credits, void *owner, int client)
{
    (void)credits; (void)owner; (void)client;
    if (init_error) return init_error;
    j->sched = e->rq->sched;
    j->s_fence = calloc(1, sizeof(*j->s_fence));
    assert(j->s_fence);
    j->s_fence->finished.refs = 1;
    return 0;
}
static void lg_drm_sched_job_cleanup(struct drm_sched_job *j)
{
    assert(j->s_fence && j->s_fence->finished.refs == 1);
    free(j->s_fence); j->s_fence = NULL; cleanups++;
}
static int loonggpu_bo_reserve(struct loonggpu_bo *bo, bool intr)
{
    (void)intr;
    if (reserve_error) return reserve_error;
    assert(!bo->resv.held); bo->resv.held = 1; return 0;
}
static void loonggpu_bo_unreserve(struct loonggpu_bo *bo)
{
    assert(bo->resv.held); bo->resv.held = 0;
}
static lg_dma_resv_t *to_dma_resv(struct loonggpu_bo *bo) { return &bo->resv; }
static int lg_dma_resv_reserve_shared(lg_dma_resv_t *r, unsigned count)
{
    assert(r->held);
    if (slot_error) return slot_error;
    r->slots = count; return 0;
}
static void lg_drm_sched_job_arm(struct drm_sched_job *j) { assert(j->s_fence); }
static int loonggpu_job_resources_arm(struct loonggpu_job *j)
{
    (void)j;
    return arm_error;
}
static void loonggpu_job_resources_cancel(struct loonggpu_job *j, int error)
{
    if (j->resources) {
        j->resources->access_fence->error = error;
        j->resources->access_fence->signaled = true;
    }
}
static void dma_fence_set_error(struct dma_fence *f, int error) { f->error = error; }
static struct dma_fence *dma_fence_get(struct dma_fence *f) { if (f) f->refs++; return f; }
static void dma_fence_put(struct dma_fence *f) { if (f) { assert(f->refs); f->refs--; } }
static int dma_fence_get_status(struct dma_fence *f) { return f->signaled ? (f->error ?: 1) : 0; }
#define BUG_ON(x) assert(!(x))
#define atomic_read(x) (*(x))
#define READ_ONCE(x) (x)
#define to_loonggpu_job(x) ((struct loonggpu_job *)(x))
#define trace_loonggpu_sched_run_job(x) ((void)(x))
#define DRM_INFO(...) ((void)0)
#define DRM_ERROR(...) ((void)0)
#define loonggpu_sync_peek_fence(x, y) ((void)(x), (void)(y), (struct dma_fence *)NULL)
static void loonggpu_job_free_resources(struct loonggpu_job *j) { (void)j; }
static void loonggpu_bo_fence(struct loonggpu_bo *bo, struct dma_fence *f, bool shared)
{
    (void)f; (void)shared;
    assert(bo->resv.held && bo->resv.slots); bo->resv.slots--; root_fences++;
}
static void loonggpu_job_resources_install(struct loonggpu_job *j)
{
    if (j->resources->vm_root)
        loonggpu_bo_fence(j->resources->vm_root, j->resources->access_fence, true);
}
static void loonggpu_ring_priority_get(struct loonggpu_ring *ring, enum drm_sched_priority p)
{ (void)ring; (void)p; priority_refs++; }
static void loonggpu_job_free(struct loonggpu_job *j)
{
    dma_fence_put(j->resources->access_fence);
    if (!j->resources->access_fence->refs) free(j->resources->access_fence);
    frees++; free(j->resources);
    /* Unmapping makes every post-push dereference fail deterministically,
     * including on LoongArch hosts without an ASan shadow-address layout. */
    assert(!munmap(j, (size_t)sysconf(_SC_PAGESIZE)));
}
static void lg_drm_sched_entity_push_job(struct drm_sched_job *j, struct drm_sched_entity *e)
{
    (void)e;
    assert(priority_refs == pushes + 1); /* Get before earliest free_job. */
    pushes++;
    assert(j->s_fence->finished.refs == 1); /* result is scheduler-owned */
    if (j->s_fence->finished.error)
        loonggpu_job_resources_cancel((struct loonggpu_job *)j,
                                      j->s_fence->finished.error);
    free(j->s_fence);
    loonggpu_job_free((struct loonggpu_job *)j);
}
static int loonggpu_ib_schedule(struct loonggpu_ring *r, unsigned count, void *ibs,
                               struct loonggpu_job *job, struct dma_fence **out)
{
    (void)count; (void)ibs; (void)job;
    assert(r->adev->gate);
    if (emit_error) return emit_error;
    emits++;
    *out = &hardware; return 0;
}
#include "production.inc"
static struct loonggpu_job *new_job(struct loonggpu_bo *root, bool held)
{
    struct loonggpu_job *j = mmap(NULL, (size_t)sysconf(_SC_PAGESIZE),
        PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
    assert(j != MAP_FAILED);
    j->resources = calloc(1, sizeof(*j->resources)); assert(j->resources);
    j->resources->vm_root = root;
    j->resources->access_fence = calloc(1, sizeof(struct dma_fence));
    assert(j->resources->access_fence);
    j->resources->access_fence->refs = 1;
    j->resources->vm_root_reserved = held;
    return j;
}
static void release_output(struct dma_fence *out)
{
    assert(out && out->refs == 1);
    free((struct sched_fence *)out);
}
int main(void)
{
    struct loonggpu_device dev = {0};
    struct loonggpu_ring ring = {.adev = &dev};
    struct drm_sched_rq rq = {.sched = &ring.sched};
    struct drm_sched_entity entity = {.rq = &rq};
    struct loonggpu_bo root = {0};
    for (unsigned failure = 0; failure < 4; ++failure) {
        gate_error = failure == 0 ? -EAGAIN : 0;
        init_error = failure == 1 ? -ENOMEM : 0;
        reserve_error = failure == 2 ? -EINTR : 0;
        slot_error = failure == 3 ? -ENOMEM : 0;
        struct loonggpu_job *job = new_job(&root, false);
        struct dma_fence *out = NULL;
        unsigned before = frees;
        assert(loonggpu_job_submit(job, &entity, NULL, &out) < 0);
        assert(!out && frees == before && !dev.gate && !root.resv.held);
        loonggpu_job_free(job); /* Failed submit leaves caller as sole owner. */
    }
    gate_error = init_error = reserve_error = slot_error = 0;
    for (unsigned held = 0; held < 2; ++held) {
        struct loonggpu_job *job = new_job(&root, held);
        struct dma_fence *out = NULL;
        if (held) {
            root.resv.held = 1; dev.gate = 1;
            job->admission_epoch = 17; job->admission_locked = true;
        }
        assert(!loonggpu_job_submit(job, &entity, NULL, &out));
        assert(root.resv.held == held && dev.gate == held);
        if (held) { loonggpu_bo_unreserve(&root); loonggpu_admission_read_unlock(&dev); }
        release_output(out);
    }
    arm_error = -EIO;
    struct dma_fence *out = NULL;
    assert(!loonggpu_job_submit(new_job(&root, false), &entity, NULL, &out));
    assert(out->error == -EIO); /* Armed error still pushed. */
    release_output(out); arm_error = 0;
    struct loonggpu_job *direct = new_job(NULL, false);
	assert(loonggpu_job_submit_direct(direct, &ring, &out) == -EBUSY);
	assert(!out && !dev.gate);
	ring.direct_owner = current;
    emit_error = -ENOSPC;
    unsigned before = frees;
    assert(loonggpu_job_submit_direct(direct, &ring, &out) == -ENOSPC);
    assert(frees == before && !dev.gate && !out);
    loonggpu_job_free(direct);
    assert(pushes == 3 && root_fences == 3);
    emit_error = 0;
    for (unsigned case_id = 0; case_id < 5; ++case_id) {
        struct loonggpu_job *job = new_job(NULL, false);
        struct dma_fence dependency = {.refs = 1, .error = -EIO, .signaled = true};
        struct sched_fence sf = {.finished.refs = 1};
        job->base.sched = &ring.sched;
        job->base.s_fence = &sf;
        job->admission_epoch = case_id == 2 ? 16 : 17;
        if (case_id == 3) job->last_dependency = &dependency;
        if (case_id == 4) job->sync.error = -EIO;
        gate_error = case_id == 1 ? -EAGAIN : 0;
        unsigned before_emits = emits;
        struct dma_fence *parent = loonggpu_job_run(&job->base);
        assert(!dev.gate);
        if (case_id == 0) assert(parent && emits == before_emits + 1);
        else assert(!parent && emits == before_emits && sf.finished.error < 0);
        loonggpu_job_free(job);
    }
    puts("generic submit ownership/failpoint/earliest-free checks passed");
    return 0;
}
