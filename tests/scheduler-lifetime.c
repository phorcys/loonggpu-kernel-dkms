/* SPDX-License-Identifier: MIT
 * Scheduler adapter across a reset: freezing the ring's scheduler around a
 * timed-out job, putting a job back instead of stopping a second time when a
 * timeout lands inside the cooldown, and the paired resume that unparks the
 * thread once per epoch.
 *
 * Run with tests/verify-scheduler-lifetime.py.
 */
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <errno.h>
struct list_head { struct list_head *next, *prev; };
#define LIST_HEAD(n) struct list_head n = { &(n), &(n) }
static bool list_empty(struct list_head *h) { return h->next == h; }
static void list_add(struct list_head *n, struct list_head *h)
{ n->next = h->next; n->prev = h; h->next->prev = n; h->next = n; }
static void list_del_init(struct list_head *n)
{ n->prev->next = n->next; n->next->prev = n->prev; n->next = n->prev = n; }
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
typedef struct { unsigned held; } lock_t;
#define lockdep_assert_held(l) assert((l)->held)
static void spin_lock(lock_t *l) { assert(!l->held); l->held = 1; }
static void spin_unlock(lock_t *l) { assert(l->held); l->held = 0; }
#define WRITE_ONCE(x, y) ((x) = (y))
struct loonggpu_device { lock_t lock_reset; bool admission_open; };
struct drm_sched_job { struct list_head list; int error; bool completed; };
struct drm_gpu_scheduler { lock_t job_list_lock; struct list_head pending_list;
                          struct loonggpu_device *adev; bool paused; };
struct loonggpu_ring { struct drm_gpu_scheduler sched; struct loonggpu_device *adev;
                      bool scheduler_stopped, scheduler_frozen; };
static unsigned stops, starts, parks, unparks;
static int start_error;
static void lg_drm_sched_stop(struct drm_gpu_scheduler *s, struct drm_sched_job *bad)
{
    assert(!s->adev->admission_open);
    s->paused = true;
    stops++;
    if (bad) { assert(list_empty(&bad->list)); list_add(&bad->list, &s->pending_list); }
}
static int lg_drm_sched_start(struct drm_gpu_scheduler *s, int error)
{
    assert(s->paused && !s->adev->admission_open);
    starts++;
    if (start_error) return start_error;
    while (!list_empty(&s->pending_list)) {
        struct drm_sched_job *j = container_of(s->pending_list.next,
                                              struct drm_sched_job, list);
        list_del_init(&j->list);
        j->error = error;
        j->completed = true;
    }
    s->paused = false;
    return 0;
}
static void lg_ring_sched_thread_park(struct loonggpu_ring *r)
{ r->sched.paused = true; parks++; }
static void lg_ring_sched_thread_unpark(struct loonggpu_ring *r)
{ r->sched.paused = false; unparks++; }
#include "production.inc"
int main(void)
{
    struct loonggpu_device adev = {.lock_reset.held = 1};
    struct loonggpu_ring ring = {.adev = &adev, .sched.adev = &adev};
    ring.sched.pending_list.next = ring.sched.pending_list.prev = &ring.sched.pending_list;
    struct drm_sched_job bad = {0}, later = {0};
    bad.list.next = bad.list.prev = &bad.list;
    later.list.next = later.list.prev = &later.list;
    list_add(&later.list, &ring.sched.pending_list);
    loonggpu_sched_freeze_for_reset(&ring, &bad);
    assert(stops == 1 && ring.scheduler_stopped && ring.scheduler_frozen);
    assert(!list_empty(&bad.list) && !bad.completed && !later.completed);
    loonggpu_sched_freeze_for_reset(&ring, NULL);
    assert(stops == 1); /* Never detach pending parents twice. */
    list_del_init(&bad.list); /* A second timeout in a long cooldown. */
    loonggpu_sched_freeze_for_reset(&ring, &bad);
    assert(stops == 1 && !list_empty(&bad.list));
    assert(loonggpu_sched_resume_new_epoch(&ring) == -EBUSY);
    start_error = -EOPNOTSUPP;
    assert(loonggpu_sched_finish_canceled(&ring, -ECANCELED) == -EOPNOTSUPP);
    assert(ring.scheduler_stopped && !bad.completed && !parks);
    start_error = 0;
    assert(!loonggpu_sched_finish_canceled(&ring, -ECANCELED));
    assert(bad.completed && later.completed && bad.error == -ECANCELED);
    assert(!ring.scheduler_stopped && ring.scheduler_frozen && parks == 1);
    assert(!loonggpu_sched_finish_canceled(&ring, -ECANCELED));
    assert(starts == 2 && parks == 1);
    assert(!loonggpu_sched_resume_new_epoch(&ring));
    assert(!ring.scheduler_frozen && !ring.sched.paused && unparks == 1);
    assert(!loonggpu_sched_resume_new_epoch(&ring) && unparks == 1);
    puts("scheduler adapter: freeze/repeated TDR/cancel/unsupported start/paired resume passed");
    return 0;
}
