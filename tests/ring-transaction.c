/* SPDX-License-Identifier: MIT
 * Ring write transactions: the exclusive lease a writer takes, interleaved
 * writers, rollback with loonggpu_ring_undo(), padding, wrap and credit
 * accounting.
 *
 * Run with tests/verify-ring-transaction.py.
 */
#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

typedef uint32_t u32;
typedef uint64_t u64;
typedef int32_t s32;
struct task_struct { unsigned id; };
static _Thread_local struct task_struct task;
#define current (&task)
struct mutex { pthread_mutex_t lock; _Atomic(struct task_struct *) owner; };
static void mutex_init(struct mutex *m)
{ assert(!pthread_mutex_init(&m->lock, NULL)); atomic_store(&m->owner, NULL); }
static void mutex_lock(struct mutex *m)
{ assert(!pthread_mutex_lock(&m->lock)); atomic_store(&m->owner, current); }
static void mutex_unlock(struct mutex *m)
{ assert(atomic_load(&m->owner) == current); atomic_store(&m->owner, NULL);
  assert(!pthread_mutex_unlock(&m->lock)); }
static bool mutex_trylock(struct mutex *m)
{ int r = pthread_mutex_trylock(&m->lock); assert(!r || r == EBUSY);
  if (!r) atomic_store(&m->owner, current);
  return !r; }
#define lockdep_assert_held(m) assert(atomic_load(&(m)->owner) == current)
#define READ_ONCE(x) __atomic_load_n(&(x), __ATOMIC_RELAXED)
#define WRITE_ONCE(x, y) __atomic_store_n(&(x), (y), __ATOMIC_RELAXED)
#define WARN_ON_ONCE(x) (!!(x))
#define unlikely(x) (x)
#define atomic_read(p) atomic_load(p)
#define DRM_ERROR(...) ((void)0)
#define mb() atomic_thread_fence(memory_order_seq_cst)
#define le32_to_cpu(v) (v)
#define msecs_to_jiffies(v) (v)
#define system_wq NULL
#define rcu_read_lock() ((void)0)
#define rcu_read_unlock() ((void)0)
struct dma_fence { unsigned refs; bool signaled; u32 seq; };
static struct dma_fence *dma_fence_get_rcu_safe(struct dma_fence **f)
{ if (*f) ++(*f)->refs; return *f; }
static void dma_fence_put(struct dma_fence *f)
{ if (f) { assert(f->refs); --f->refs; } }
struct loonggpu_device { struct mutex lock_reset; bool in_gpu_reset;
                        struct { u32 wb[4]; } wb; };
struct loonggpu_ring;
struct loonggpu_ring_funcs {
    unsigned align_mask, nop;
    void (*begin_use)(struct loonggpu_ring *);
    void (*end_use)(struct loonggpu_ring *);
    void (*insert_nop)(struct loonggpu_ring *, uint32_t);
};
enum loonggpu_emit_owner { LOONGGPU_EMIT_SCHEDULER, LOONGGPU_EMIT_DIRECT };
struct loonggpu_ring {
    struct loonggpu_device *adev;
    struct mutex emit_lock;
    struct task_struct *frame_owner, *direct_owner;
    bool direct_scheduler_parked, scheduler_frozen, scheduler_stopped;
    bool scheduler_ready, paused, ready, retained;
    struct { u32 sync_seq, num_fences_mask; atomic_uint last_seq;
             struct dma_fence *fences[32]; } fence_drv;
    const struct loonggpu_ring_funcs *funcs;
    u32 *frame_dw, *ring;
    unsigned frame_capacity, frame_used, max_dw, submission_limit;
    u64 wptr, wptr_old, ptr_mask, current_ctx, ctx_old;
    u32 buf_mask, pending_seq;
    bool pending_seq_valid;
    struct dma_fence *pending_fence, **pending_fence_out;
    int count_dw;
    unsigned overflow_dw, overflow_frames, fence_offs;
    bool stuck_watch_active;
    u32 stuck_watch_wb;
    int stuck_watch;
    unsigned publishes, begins, ends, parks, unparks;
};
static unsigned loonggpu_fence_count_emitted(struct loonggpu_ring *r)
{ return r->fence_drv.sync_seq - atomic_load(&r->fence_drv.last_seq); }
static bool loonggpu_job_resources_pending(struct loonggpu_ring *r)
{ return r->retained; }
static bool lg_ring_sched_thread_avai(struct loonggpu_ring *r)
{ return r->scheduler_ready; }
static void lg_ring_sched_thread_park(struct loonggpu_ring *r)
{ lockdep_assert_held(&r->adev->lock_reset);
  assert(atomic_load(&r->emit_lock.owner) != current);
  assert(!r->paused); r->paused = true; ++r->parks; }
static void lg_ring_sched_thread_unpark(struct loonggpu_ring *r)
{ lockdep_assert_held(&r->adev->lock_reset);
  assert(r->paused); r->paused = false; ++r->unparks; }
static void loonggpu_fence_cancel_pending(struct loonggpu_ring *r)
{ if (r->pending_fence_out) *r->pending_fence_out = NULL;
  dma_fence_put(r->pending_fence);
  r->pending_fence = NULL; r->pending_fence_out = NULL;
  r->pending_seq_valid = false; }
static void loonggpu_fence_publish_pending(struct loonggpu_ring *r)
{ if (!r->pending_seq_valid) return;
  r->fence_drv.sync_seq = r->pending_seq;
  r->pending_fence = NULL; r->pending_fence_out = NULL;
  r->pending_seq_valid = false; }
static void loonggpu_ring_set_wptr(struct loonggpu_ring *r)
{ lockdep_assert_held(&r->emit_lock); assert(!r->pending_seq_valid); ++r->publishes; }
static void loonggpu_ring_lru_touch(struct loonggpu_device *d, struct loonggpu_ring *r)
{ (void)d; (void)r; }
static void mod_delayed_work(void *wq, int *w, unsigned ms)
{ (void)wq; (void)w; assert(ms == 1000); }
/* The frame-owner publisher is a no-op here: these cases exercise the
 * budget/lock transaction only, and the publisher has its own cases in
 * tests/diagnostic-snapshots.c. */
static void loonggpu_ring_publish_owner(struct loonggpu_ring *ring,
					struct task_struct *task)
{
   (void)ring;
   (void)task;
}

#include "production.inc"
static void begin_use(struct loonggpu_ring *r) { ++r->begins; }
static void end_use(struct loonggpu_ring *r) { ++r->ends; }
static const struct loonggpu_ring_funcs funcs = {
    .align_mask = 3, .nop = 0, .insert_nop = loonggpu_ring_insert_nop,
    .begin_use = begin_use, .end_use = end_use,
};
static void reset(struct loonggpu_ring *r)
{
    assert(!r->frame_owner && !r->direct_owner && !r->paused);
    r->fence_drv.sync_seq = 0; atomic_store(&r->fence_drv.last_seq, 0);
    memset(r->fence_drv.fences, 0, sizeof(r->fence_drv.fences));
    r->wptr = 0; r->current_ctx = 42; r->retained = false;
    r->scheduler_frozen = r->scheduler_stopped = false;
    r->ready = r->scheduler_ready = true;
    r->publishes = r->begins = r->ends = r->parks = r->unparks = 0;
    r->overflow_frames = 0;
    for (unsigned i = 0; i < 64; ++i) r->ring[i] = 0xdeadbeef;
}
static void test_leases(struct loonggpu_ring *r)
{
    reset(r);
    assert(loonggpu_ring_alloc(r, 4, LOONGGPU_EMIT_DIRECT) == -EBUSY);
    r->retained = true;
    assert(loonggpu_ring_test_begin(r) == -EBUSY);
    assert(!r->direct_owner && !r->paused && r->parks == r->unparks);
    r->retained = false; r->fence_drv.sync_seq = 1;
    assert(loonggpu_ring_test_begin(r) == -EBUSY);
    atomic_store(&r->fence_drv.last_seq, 1);
    r->scheduler_frozen = true;
    unsigned parks = r->parks;
    assert(loonggpu_ring_test_begin(r) == -EBUSY && r->parks == parks);
    r->scheduler_frozen = false;
    int lease = loonggpu_ring_test_begin(r);
    assert(lease == 1 && r->direct_owner == current && r->paused);
    assert(loonggpu_ring_test_begin(r) == 0); /* Borrow, never unpark recovery. */
    loonggpu_ring_test_end(r, 0);
    assert(r->direct_owner == current && r->paused);
    assert(loonggpu_ring_alloc(r, 4, LOONGGPU_EMIT_SCHEDULER) == -EBUSY);
    assert(!loonggpu_ring_alloc(r, 4, LOONGGPU_EMIT_DIRECT));
    assert(loonggpu_ring_alloc(r, 4, LOONGGPU_EMIT_DIRECT) == -EDEADLK);
    loonggpu_ring_write(r, 7);
    assert(!loonggpu_ring_commit(r));
    assert(loonggpu_ring_commit(r) == -EPERM); /* No double unlock. */
    loonggpu_ring_undo(r);
    loonggpu_ring_test_end(r, lease);
    assert(!r->direct_owner && !r->paused && r->parks == r->unparks);
    assert(!atomic_load(&r->adev->lock_reset.owner));
}
static void test_staging(struct loonggpu_ring *r)
{
    reset(r);
    struct dma_fence pending = {.refs = 1}, *out = &pending;
    assert(!loonggpu_ring_alloc(r, 4, LOONGGPU_EMIT_SCHEDULER));
    r->pending_fence = &pending; r->pending_fence_out = &out;
    r->pending_seq_valid = true; r->pending_seq = 1; r->current_ctx = 99;
    for (unsigned i = 0; i < 5; ++i) loonggpu_ring_write(r, i + 1);
    assert(loonggpu_ring_commit(r) == -ENOSPC);
    assert(!out && !pending.refs && !r->publishes && !r->fence_drv.sync_seq);
    assert(!r->wptr && r->current_ctx == 42 && r->begins == r->ends);
    for (unsigned i = 0; i < 64; ++i) assert(r->ring[i] == 0xdeadbeef);
    assert(!loonggpu_ring_alloc(r, 4, LOONGGPU_EMIT_SCHEDULER));
    u32 words[5] = {1, 2, 3, 4, 5};
    loonggpu_ring_write_multiple(r, words, 5);
    assert(loonggpu_ring_commit(r) == -ENOSPC && !r->publishes);
    r->wptr = 1; /* Padding itself exceeds an otherwise complete frame. */
    assert(!loonggpu_ring_alloc(r, 4, LOONGGPU_EMIT_SCHEDULER));
    loonggpu_ring_write_multiple(r, words, 4);
    assert(loonggpu_ring_commit(r) == -ENOSPC && r->wptr == 1);
    r->wptr = 60;
    assert(!loonggpu_ring_alloc(r, 8, LOONGGPU_EMIT_SCHEDULER));
    for (unsigned i = 0; i < 8; ++i) loonggpu_ring_write(r, i + 10);
    assert(!loonggpu_ring_commit(r) && r->wptr == 4);
    for (unsigned i = 0; i < 8; ++i) assert(r->ring[(60 + i) & 63] == i + 10);
    assert(!loonggpu_ring_alloc(r, 4, LOONGGPU_EMIT_SCHEDULER));
    loonggpu_ring_write(r, 88); r->current_ctx = 0;
    loonggpu_ring_undo(r);
    assert(r->wptr == 4 && r->current_ctx == 42 && r->publishes == 1);
    assert(loonggpu_ring_alloc(r, UINT_MAX, LOONGGPU_EMIT_SCHEDULER) == -EOVERFLOW);
}
static void test_credit_wrap(struct loonggpu_ring *r)
{
    reset(r);
    r->fence_drv.sync_seq = 1; atomic_store(&r->fence_drv.last_seq, UINT_MAX - 2);
    struct dma_fence oldest = {.refs = 1, .seq = UINT_MAX - 1};
    r->fence_drv.fences[oldest.seq & r->fence_drv.num_fences_mask] = &oldest;
    assert(loonggpu_fence_count_emitted(r) == 4);
    assert(loonggpu_ring_alloc(r, 4, LOONGGPU_EMIT_SCHEDULER) == -EBUSY);
    struct dma_fence *wait = loonggpu_ring_credit_fence(r);
    assert(wait == &oldest && oldest.refs == 2);
    dma_fence_put(wait);
    atomic_store(&r->fence_drv.last_seq, UINT_MAX - 1);
    assert(!loonggpu_ring_credit_fence(r));
    assert(!loonggpu_ring_alloc(r, 4, LOONGGPU_EMIT_SCHEDULER));
    loonggpu_ring_undo(r);
    r->fence_drv.sync_seq = UINT_MAX; atomic_store(&r->fence_drv.last_seq, UINT_MAX);
    assert(!loonggpu_ring_alloc(r, 4, LOONGGPU_EMIT_SCHEDULER));
    r->pending_seq = 0; r->pending_seq_valid = true;
    loonggpu_ring_write(r, 100);
    assert(!loonggpu_ring_commit(r) && r->fence_drv.sync_seq == 0);
    assert(loonggpu_fence_count_emitted(r) == 1);
    atomic_store(&r->fence_drv.last_seq, 1);
    assert(loonggpu_ring_alloc(r, 4, LOONGGPU_EMIT_SCHEDULER) == -EIO);
}
static pthread_barrier_t first_encoded, second_attempt;
static void barrier(pthread_barrier_t *b)
{ int r = pthread_barrier_wait(b); assert(!r || r == PTHREAD_BARRIER_SERIAL_THREAD); }
static void *second_writer(void *data)
{
    struct loonggpu_ring *r = data;
    task.id = 2;
    barrier(&first_encoded);
    /* A foreign task cannot append, cancel, or commit somebody's frame. */
    loonggpu_ring_write(r, 0xbad);
    loonggpu_ring_undo(r);
    assert(loonggpu_ring_commit(r) == -EPERM);
    barrier(&second_attempt);
    assert(!loonggpu_ring_alloc(r, 4, LOONGGPU_EMIT_SCHEDULER));
    for (unsigned i = 0; i < 4; ++i) loonggpu_ring_write(r, 22);
    assert(!loonggpu_ring_commit(r));
    return NULL;
}
static void test_two_writers(struct loonggpu_ring *r)
{
    reset(r);
    assert(!pthread_barrier_init(&first_encoded, NULL, 2));
    assert(!pthread_barrier_init(&second_attempt, NULL, 2));
    assert(!loonggpu_ring_alloc(r, 4, LOONGGPU_EMIT_SCHEDULER));
    pthread_t thread;
    assert(!pthread_create(&thread, NULL, second_writer, r));
    for (unsigned i = 0; i < 4; ++i) loonggpu_ring_write(r, 11);
    barrier(&first_encoded); barrier(&second_attempt);
    assert(r->frame_used == 4 && !r->publishes);
    assert(!loonggpu_ring_commit(r));
    assert(!pthread_join(thread, NULL));
    assert(r->publishes == 2 && r->begins == r->ends && !r->frame_owner);
    for (unsigned i = 0; i < 8; ++i) assert(r->ring[i] == (i < 4 ? 11u : 22u));
    assert(!pthread_barrier_destroy(&first_encoded));
    assert(!pthread_barrier_destroy(&second_attempt));
}
int main(void)
{
    struct loonggpu_device dev = {0};
    u32 live[64], frame[16];
    struct loonggpu_ring ring = {.adev = &dev, .ring = live, .frame_dw = frame,
        .frame_capacity = 16, .max_dw = 16, .submission_limit = 4,
        .funcs = &funcs, .buf_mask = 63, .ptr_mask = 63,
        .fence_drv.num_fences_mask = 31};
    mutex_init(&dev.lock_reset); mutex_init(&ring.emit_lock);
    task.id = 1;
    test_leases(&ring); test_staging(&ring); test_credit_wrap(&ring);
    test_two_writers(&ring);
    assert(!pthread_mutex_destroy(&dev.lock_reset.lock));
    assert(!pthread_mutex_destroy(&ring.emit_lock.lock));
    puts("production ring: exclusive leases, interleaved writers, rollback, padding, wrap, credits passed");
    return 0;
}
