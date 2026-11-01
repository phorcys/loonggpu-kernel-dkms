/* SPDX-License-Identifier: MIT
 * Kernel API shim for the access gate's lifetime: the gate a job publishes at
 * submission, what a cancel, a checked commit and a normal or failed
 * completion do to it, the epoch that stops a stale result reclaiming it, and
 * the storage ticket that has to be the same object as the migration gate.
 * All ownership transitions are from production.inc; the unlock hook forces
 * the HW callback at quiesce's detach boundary.
 *
 * Run with tests/verify-access-lifetime.py.
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
typedef uint64_t u64;
typedef uint32_t u32;
typedef int32_t s32;
struct list_head { struct list_head *next, *prev; };
#define LIST_HEAD(n) struct list_head n = { &(n), &(n) }
#define INIT_LIST_HEAD(n) (*(n) = (struct list_head){(n), (n)})
static bool list_empty(struct list_head *h) { return h->next == h; }
static void list_add_tail(struct list_head *n, struct list_head *h)
{ n->prev = h->prev; n->next = h; h->prev->next = n; h->prev = n; }
static void list_del_init(struct list_head *n)
{ n->prev->next = n->next; n->next->prev = n->prev; INIT_LIST_HEAD(n); }
static void list_move_tail(struct list_head *n, struct list_head *h)
{ list_del_init(n); list_add_tail(n, h); }
#define list_for_each_entry_safe(p, n, h, member) \
  for (p = container_of((h)->next, __typeof__(*p), member), \
       n = container_of(p->member.next, __typeof__(*p), member); \
       &p->member != (h); p = n, \
       n = container_of(n->member.next, __typeof__(*n), member))
typedef struct { unsigned held; } spinlock_t;
#define spin_lock_init(l) ((l)->held = 0)
static void (*unlock_hook)(void);
static void lock(spinlock_t *l) { assert(!l->held); l->held = 1; }
static void unlock(spinlock_t *l)
{
    assert(l->held); l->held = 0;
    if (unlock_hook) { void (*hook)(void) = unlock_hook; unlock_hook = NULL; hook(); }
}
#define spin_lock_irqsave(l, f) ((f) = 0, lock(l))
#define spin_unlock_irqrestore(l, f) ((void)(f), unlock(l))
struct kref { unsigned refs; };
static void kref_init(struct kref *r) { r->refs = 1; }
static void kref_get(struct kref *r) { assert(r->refs); r->refs++; }
static void kref_put(struct kref *r, void (*release)(struct kref *))
{ assert(r->refs); if (!--r->refs) release(r); }
struct work_struct { void (*fn)(struct work_struct *); struct work_struct *next; };
static struct work_struct *works;
#define INIT_WORK(w, f) (*(w) = (struct work_struct){.fn = (f)})
static void schedule_work(struct work_struct *w)
{ w->next = works; works = w; }
static void flush_works(void)
{ while (works) { struct work_struct *w = works; works = w->next; w->fn(w); } }
static int fail_alloc = -1;
static unsigned allocations;
#define GFP_KERNEL 0
static void *kzalloc(size_t size, int flags)
{ (void)flags; if (fail_alloc == 0) return NULL; if (fail_alloc > 0) --fail_alloc;
  void *p = calloc(1, size); assert(p); allocations++; return p; }
static void kfree(void *p) { if (p) { assert(allocations); --allocations; free(p); } }
#define WARN_ON_ONCE(x) (assert(!(x)), 0)
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, v) ((x) = (v))
#define LOONGGPU_FENCE_OWNER_UNDEFINED NULL
struct dma_fence;
struct dma_fence_cb { void (*fn)(struct dma_fence *, struct dma_fence_cb *); };
struct dma_fence_ops {
    const char *(*get_driver_name)(struct dma_fence *);
    const char *(*get_timeline_name)(struct dma_fence *);
    void (*release)(struct dma_fence *);
};
struct dma_fence {
    struct kref ref; const struct dma_fence_ops *ops; spinlock_t *lock;
    struct dma_fence_cb *cb; int error; bool signaled; u64 context;
};
static void dma_fence_free(struct dma_fence *f) { kfree(f); }
static void fence_release(struct kref *ref)
{ struct dma_fence *f = container_of(ref, struct dma_fence, ref); f->ops->release(f); }
static struct dma_fence *dma_fence_get(struct dma_fence *f)
{ if (f) kref_get(&f->ref); return f; }
static void dma_fence_put(struct dma_fence *f) { if (f) kref_put(&f->ref, fence_release); }
static u64 dma_fence_context_alloc(unsigned n) { static u64 next = 3; return next += n; }
static void dma_fence_init(struct dma_fence *f, const struct dma_fence_ops *ops,
                          spinlock_t *lock, u64 context, unsigned seq)
{ (void)seq; kref_init(&f->ref); f->ops = ops; f->lock = lock; f->context = context; }
static void dma_fence_set_error(struct dma_fence *f, int error)
{ assert(!f->signaled); f->error = error; }
static bool dma_fence_is_signaled_locked(struct dma_fence *f)
{ assert(f->lock->held); return f->signaled; }
static void dma_fence_signal_locked(struct dma_fence *f)
{ assert(f->lock->held && !f->signaled); f->signaled = true;
  struct dma_fence_cb *cb = f->cb; f->cb = NULL; if (cb) cb->fn(f, cb); }
static void dma_fence_signal(struct dma_fence *f)
{ lock(f->lock); dma_fence_signal_locked(f); unlock(f->lock); }
static int dma_fence_add_callback(struct dma_fence *f, struct dma_fence_cb *cb,
                                 void (*fn)(struct dma_fence *, struct dma_fence_cb *))
{ if (f->signaled) return -ENOENT; assert(!f->cb); cb->fn = fn; f->cb = cb; return 0; }
static bool dma_fence_remove_callback(struct dma_fence *f, struct dma_fence_cb *cb)
{ if (f->cb != cb) return false; f->cb = NULL; return true; }
struct loonggpu_device { unsigned id; };
struct loonggpu_ring { struct loonggpu_device *adev; spinlock_t access_lock;
                      struct list_head access_resources; };
/* A BO's migration gate lives in its reservation, so two BOs that share one
 * reservation must be gated once.  The shim models a reservation as a cell the
 * test points at, which is what makes the duplicate check observable. */
struct loonggpu_bo { unsigned refs; struct dma_fence *gate; unsigned *resv; };
#define to_dma_resv(bo) ((bo)->resv)
static unsigned released_bos;
static unsigned gate_calls;
static void loonggpu_bo_fence(struct loonggpu_bo *bo, struct dma_fence *f,
                              bool shared)
{ (void)shared; assert(bo && f); gate_calls++;
  dma_fence_put(bo->gate); bo->gate = dma_fence_get(f); }
static struct loonggpu_bo *loonggpu_bo_ref(struct loonggpu_bo *bo)
{ assert(bo->refs); bo->refs++; return bo; }
static void loonggpu_bo_unref(struct loonggpu_bo **ptr)
{ struct loonggpu_bo *bo = *ptr; *ptr = NULL; assert(bo->refs);
  if (!--bo->refs) { released_bos++; dma_fence_put(bo->gate); } }
struct loonggpu_fpriv { unsigned refs; };
static void loonggpu_fpriv_get(struct loonggpu_fpriv *f) { assert(f->refs); f->refs++; }
static void loonggpu_fpriv_put(struct loonggpu_fpriv *f) { assert(f->refs); f->refs--; }
struct loonggpu_vm { struct { struct { struct loonggpu_bo *bo; } base; } root;
                     struct loonggpu_fpriv *fpriv; u64 pt_gen; };
struct loonggpu_job_resources {
    struct kref ref; struct work_struct release_work; struct dma_fence_cb access_cb;
    struct list_head access_link; struct loonggpu_ring *access_ring;
    struct dma_fence *hw_fence;
    struct loonggpu_vm *vm_identity; struct loonggpu_fpriv *fpriv;
    struct loonggpu_bo *vm_root;
    struct loonggpu_bo **bos; unsigned num_bos, bos_capacity;
    struct dma_fence *access_fence; u64 admission_epoch;
    bool ever_published, access_pending, gates_installed, vm_root_reserved;
};
struct sched_fence { void *owner; };
struct loonggpu_ib { void *sa_bo; };
struct loonggpu_job { struct { struct loonggpu_ring *sched;
                     struct sched_fence *s_fence; } base;
                     struct loonggpu_job_resources *resources; u64 admission_epoch;
                     struct loonggpu_vm *vm; u64 vm_required_gen;
                     struct loonggpu_ring *ring; /* free path owns the ring */
                     struct loonggpu_ib *ibs; unsigned num_ibs;
                     struct dma_fence *fence; };
/* The SA sub-range allocator is not part of this package: what matters is which
 * fence the free path names and whether that fence has retired. */
static unsigned ib_freed;
static struct dma_fence *ib_free_fence;
static void loonggpu_ib_free(struct loonggpu_device *adev, struct loonggpu_ib *ib,
                            struct dma_fence *f)
{ (void)adev; (void)ib; ib_freed++; ib_free_fence = f; }
static unsigned warn_once_calls;
#define pr_warn_once(fmt, ...) (warn_once_calls++)
#define to_loonggpu_ring(s) (s)
void loonggpu_job_resources_set_vm(struct loonggpu_job *, struct loonggpu_vm *);
#include "production.inc"
static struct dma_fence *new_hw(void)
{
    struct loonggpu_access_fence *f = kzalloc(sizeof(*f), 0);
    spin_lock_init(&f->lock);
    dma_fence_init(&f->base, &loonggpu_access_ops, &f->lock,
                   dma_fence_context_alloc(1), 1);
    return &f->base;
}
static struct dma_fence *callback_fence;
static void force_callback(void)
{ callback_fence->error = -ECANCELED; dma_fence_signal(callback_fence); }
int main(void)
{
    assert(loonggpu_fence_seq_valid(9, 10, 11));
    assert(!loonggpu_fence_seq_valid(9, 8, 11));
    assert(!loonggpu_fence_seq_valid(9, 12, 11));
    assert(loonggpu_fence_seq_valid(UINT32_MAX - 1, 0, 1));
    assert(!loonggpu_fence_seq_valid(0, UINT32_MAX, 1));
    assert(!loonggpu_fence_seq_valid(UINT32_MAX - 1, 2, 1));
    struct loonggpu_device adev = {.id = 1};
    struct loonggpu_ring ring = {.adev = &adev};
    INIT_LIST_HEAD(&ring.access_resources);
    struct sched_fence sf = {.owner = (void *)123};
    struct loonggpu_job job = {.base = {&ring, &sf}, .admission_epoch = 7};
    for (int failure = 0; failure < 2; ++failure) {
        fail_alloc = failure;
        assert(loonggpu_job_resources_init(&job, NULL) == -ENOMEM);
        assert(!allocations && !job.resources);
    }
    fail_alloc = -1;
    /* Never published: cancellation releases the access gate immediately. */
    assert(!loonggpu_job_resources_init(&job, NULL));
    struct dma_fence *access = dma_fence_get(job.resources->access_fence);
    loonggpu_job_resources_cancel(&job, -EIO);
    assert(access->signaled && access->error == -EIO);
    loonggpu_job_resources_put(job.resources); flush_works();
    dma_fence_put(access); assert(!allocations);

    for (unsigned scenario = 0; scenario < 5; ++scenario) {
        struct loonggpu_bo bo = {.refs = 1};
        struct loonggpu_fpriv file_lifetime = {.refs = 1};
        struct loonggpu_vm vm = {.root.base.bo = &bo, .fpriv = &file_lifetime};
        job.vm = &vm; vm.pt_gen = 19;
        assert(!loonggpu_job_resources_init(&job, &vm));
        assert(file_lifetime.refs == 2);
        loonggpu_fpriv_put(&file_lifetime); /* Public file can close first. */
        assert(!loonggpu_job_resources_arm(&job));
        vm.pt_gen = 23;
        assert(job.vm_required_gen == 19); /* Immutable prepare snapshot. */
        struct loonggpu_job_resources *res = job.resources;
        access = dma_fence_get(res->access_fence);
        bo.gate = dma_fence_get(access); /* resv -> gate, with no reverse edge */
        struct loonggpu_bo *external_bo = &bo;
        loonggpu_bo_unref(&external_bo); /* Bundle is the only BO owner. */
        struct dma_fence *hw = new_hw();
        loonggpu_job_resources_publish(&job, &ring, hw);
        assert(res->ref.refs == 3 && res->access_pending);
        assert(access != hw && !access->signaled);
        assert(loonggpu_access_fence_owner(access) == (void *)123);
        assert(loonggpu_access_fence_same_dev(access, &adev));
        if (scenario == 0) {
            /* Normal HW completion; no BO release from the callback. */
            unsigned before = released_bos;
            dma_fence_signal(hw);
            assert(access->signaled && !access->error);
            assert(released_bos == before && res->ref.refs == 1);
        } else if (scenario == 1) {
            /* Failed checked commit, no set_wptr: callback is retracted. */
            loonggpu_job_resources_abort(&job, -ENOSPC);
            assert(access->signaled && access->error == -ENOSPC && !hw->cb);
            assert(!res->ever_published && res->ref.refs == 1);
        } else {
            /* A failed HW/result completion never authorizes migration - but
             * the gate itself must signal: a fence in a reservation is a
             * promise that every waiter wakes, and one that can never be
             * signalled makes the buffer permanently unmappable for the CPU.
             * The verdict is the fence's error, and the list entry stays -
             * that is the fail-closed policy. */
            if (scenario != 4) {
                hw->error = -ECANCELED; dma_fence_signal(hw);
                assert(access->signaled && access->error == -ECANCELED);
                assert(res->access_pending);
                assert(res->ref.refs == 2);
            }
            loonggpu_job_resources_cancel(&job, -EIO);
            /* Cancel is a no-op once published: only a checked commit may
             * retract the gate. */
            if (scenario != 4)
                assert(access->signaled && access->error == -ECANCELED);
            assert(bo.refs == 1);
            loonggpu_job_resources_quiesce(&ring, 6);
            /* Wrong epoch cannot reclaim, whatever the gate says. */
            assert(res->access_pending && !list_empty(&ring.access_resources));
            if (scenario == 4) {
                /* A clean completion arriving while recovery signals the same
                 * gate: exactly one of them owns the list reference. */
                callback_fence = hw;
                unlock_hook = force_callback; /* Between signal and list put. */
            }
            if (scenario == 3) {
                loonggpu_job_resources_put(res); /* Scheduler already freed job. */
                job.resources = NULL;
            }
            loonggpu_job_resources_quiesce(&ring, 7);
            assert(access->signaled && access->error == -ECANCELED);
            if (job.resources) assert(res->ref.refs == 1);
        }
        assert(list_empty(&ring.access_resources));
        if (job.resources) loonggpu_job_resources_put(job.resources);
        flush_works();
        assert(!bo.refs);
        assert(!file_lifetime.refs);
        dma_fence_put(access); dma_fence_put(hw);
        assert(!allocations);
    }
    /* ---- Owner 4: the SA storage ticket is the same object as the migration
     * gate.  Two different fences would let "the buffer is reusable" and "the
     * commands are reusable" disagree by one completion, which is precisely how
     * a submission ends up reading memory the allocator handed out again. */
    {
        struct loonggpu_bo root = {.refs = 1};
        struct loonggpu_ib ibs[1] = {{0}};
        struct dma_fence *hw = new_hw();
        struct loonggpu_vm vm2 = {.root.base.bo = &root, .pt_gen = 31};
        struct loonggpu_job j = {.base = {&ring, &sf}, .ring = &ring, .vm = &vm2,
                                 .ibs = ibs, .num_ibs = 1, .fence = hw,
                                 .admission_epoch = 7};

        assert(!loonggpu_job_resources_init(&j, &vm2));
        assert(!loonggpu_job_resources_arm(&j));
        loonggpu_job_resources_publish(&j, &ring, hw);
        gate_calls = 0;
        loonggpu_job_resources_install(&j);
        assert(gate_calls == 1);                    /* root only: no bos[] yet */
        struct dma_fence *access = dma_fence_get(j.resources->access_fence);
        assert(root.gate == access);                /* the migration gate */
        ib_freed = 0;
        loonggpu_job_free_resources(&j);
        assert(ib_freed == 1 && ib_free_fence == access); /* the storage ticket */
        assert(!ib_free_fence->signaled);           /* DMA may still be running */
        assert(loonggpu_job_resources_pending(&ring));
        dma_fence_signal(hw);                        /* clean completion */
        assert(access->signaled && !access->error);
        assert(ib_free_fence->signaled);             /* now the allocator may reuse it */
        assert(!loonggpu_job_resources_pending(&ring));
        loonggpu_job_resources_put(j.resources);
        flush_works();
        struct loonggpu_bo *one = &root;
        loonggpu_bo_unref(&one);
        dma_fence_put(access); dma_fence_put(hw);
        assert(!allocations);
    }

    /* ---- A kernel job has no bundle, so its storage follows its own fence; a
     * job whose ring was already cleared must leak rather than guess. */
    {
        struct loonggpu_ib ibs[1] = {{0}};
        struct dma_fence *hw = new_hw();
        struct loonggpu_job j = {.ring = &ring, .ibs = ibs, .num_ibs = 1,
                                 .fence = hw};
        struct loonggpu_job orphan = {.ring = NULL, .ibs = ibs, .num_ibs = 1,
                                      .fence = hw};

        ib_freed = 0;
        loonggpu_job_free_resources(&j);
        assert(ib_freed == 1 && ib_free_fence == hw);
        ib_freed = 0;
        warn_once_calls = 0;
        loonggpu_job_free_resources(&orphan);
        assert(ib_freed == 0 && warn_once_calls == 1);
        dma_fence_put(hw);
        assert(!allocations);
    }

    /* ---- Owner 3: one gate per reservation.  The page directory and a BO that
     * maps it share a reservation; gating it twice would install the same fence
     * as two entries and make every eviction wait twice for one access. */
    {
        unsigned resv_root = 1, resv_other = 2;
        struct loonggpu_bo root = {.refs = 1, .resv = &resv_root};
        struct loonggpu_bo alias = {.refs = 1, .resv = &resv_root};
        struct loonggpu_bo distinct = {.refs = 1, .resv = &resv_other};
        struct dma_fence *hw = new_hw();
        struct loonggpu_vm vm3 = {.root.base.bo = &root};
        struct loonggpu_job j = {.base = {&ring, &sf}, .ring = &ring, .vm = &vm3,
                                 .fence = hw, .admission_epoch = 7};

        assert(!loonggpu_job_resources_init(&j, &vm3));
        j.resources->bos = kzalloc(2 * sizeof(*j.resources->bos), 0);
        j.resources->bos[0] = loonggpu_bo_ref(&alias);
        j.resources->bos[1] = loonggpu_bo_ref(&distinct);
        j.resources->num_bos = 2;
        assert(!loonggpu_job_resources_arm(&j));
        gate_calls = 0;
        loonggpu_job_resources_install(&j);
        assert(gate_calls == 2);
        assert(root.gate == distinct.gate && !alias.gate);
        loonggpu_job_resources_install(&j);
        assert(gate_calls == 2);                    /* installed exactly once */
        loonggpu_job_resources_put(j.resources);
        flush_works();
        struct loonggpu_bo *p;
        p = &root; loonggpu_bo_unref(&p);
        p = &alias; loonggpu_bo_unref(&p);
        p = &distinct; loonggpu_bo_unref(&p);
        dma_fence_put(hw);
        assert(!allocations);
    }

    puts("access lifetime: allocation/cancel/commit/normal/error/epoch/callback race, "
         "storage ticket, fallback and one gate per reservation passed");
    return 0;
}
