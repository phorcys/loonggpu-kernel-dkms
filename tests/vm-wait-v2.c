/* SPDX-License-Identifier: MIT */
/* Actual notifier; kernel spinlocks/completions mapped to pthread primitives. */
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#define GFP_KERNEL 0
#define READ_ONCE(x) __atomic_load_n(&(x), __ATOMIC_ACQUIRE)
#define WRITE_ONCE(x, v) __atomic_store_n(&(x), (v), __ATOMIC_RELEASE)
#define WARN_ON_ONCE(x) assert(!(x))
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
typedef atomic_uint refcount_t;
static atomic_int allocations;
static bool fail_alloc;
static void refcount_set(refcount_t *r, unsigned int n) { atomic_store(r, n); }
static void refcount_inc(refcount_t *r) { assert(atomic_fetch_add(r, 1)); }
static bool refcount_dec_and_test(refcount_t *r) { unsigned int n = atomic_fetch_sub(r, 1); assert(n); return n == 1; }
static void *kzalloc(size_t size, int flags) { (void)flags; if (fail_alloc) return NULL; void *p = calloc(1, size); assert(p); allocations++; return p; }
static void kfree(void *p) { if (p) { allocations--; free(p); } }
typedef pthread_mutex_t spinlock_t;
#define spin_lock_init(p) assert(!pthread_mutex_init(p, NULL))
#define spin_lock_irqsave(p, flags) ((void)(flags), assert(!pthread_mutex_lock(p)))
#define spin_unlock_irqrestore(p, flags) ((void)(flags), assert(!pthread_mutex_unlock(p)))
struct list_head { struct list_head *next, *prev; };
static void INIT_LIST_HEAD(struct list_head *h) { h->next = h->prev = h; }
static bool list_empty(struct list_head *h) { return h->next == h; }
static void list_add_tail(struct list_head *n, struct list_head *h)
{ n->prev = h->prev; n->next = h; h->prev->next = n; h->prev = n; }
static void list_del_init(struct list_head *n)
{ n->prev->next = n->next; n->next->prev = n->prev; INIT_LIST_HEAD(n); }
#define list_for_each_entry(p, h, m) \
 for (struct list_head *it = (h)->next; it != (h) && ((p) = container_of(it, __typeof__(*(p)), m), 1); it = it->next)
struct completion { pthread_mutex_t lock; pthread_cond_t cond; bool done, sleeping; };
static bool interrupt_wait;
static void init_completion(struct completion *c)
{ assert(!pthread_mutex_init(&c->lock, NULL)); assert(!pthread_cond_init(&c->cond, NULL)); c->done = c->sleeping = false; }
static void reinit_completion(struct completion *c)
{ assert(!pthread_mutex_lock(&c->lock)); c->done = false; assert(!pthread_mutex_unlock(&c->lock)); }
static void complete_all(struct completion *c)
{ assert(!pthread_mutex_lock(&c->lock)); c->done = true; assert(!pthread_cond_broadcast(&c->cond)); assert(!pthread_mutex_unlock(&c->lock)); }
static int wait_for_completion_interruptible(struct completion *c)
{
 if (interrupt_wait) return -EINTR;
 struct timespec deadline; assert(!clock_gettime(CLOCK_REALTIME, &deadline)); deadline.tv_sec += 2;
 assert(!pthread_mutex_lock(&c->lock));
 c->sleeping = true; assert(!pthread_cond_broadcast(&c->cond));
 while (!c->done) assert(!pthread_cond_timedwait(&c->cond, &c->lock, &deadline));
 c->sleeping = false;
 assert(!pthread_mutex_unlock(&c->lock)); return 0;
}
#include "production.inc"

static void destroy_wait(struct loonggpu_vm_waiter *w)
{ assert(!pthread_cond_destroy(&w->wake.cond)); assert(!pthread_mutex_destroy(&w->wake.lock)); }
static void await_sleep(struct loonggpu_vm_waiter *w)
{
 struct timespec deadline; assert(!clock_gettime(CLOCK_REALTIME, &deadline)); deadline.tv_sec += 2;
 assert(!pthread_mutex_lock(&w->wake.lock));
 while (!w->wake.sleeping) assert(!pthread_cond_timedwait(&w->wake.cond, &w->wake.lock, &deadline));
 assert(!pthread_mutex_unlock(&w->wake.lock));
}
struct worker { struct loonggpu_vm_waiter *wait; int result; };
static void *sleep_worker(void *arg)
{ struct worker *w = arg; w->result = loonggpu_vm_wait_sleep(w->wait); return NULL; }

static void peer_case(int error)
{
 struct loonggpu_vm_wait_state *s = loonggpu_vm_wait_alloc();
 struct loonggpu_vm_waiter w; loonggpu_vm_waiter_init(&w);
 loonggpu_vm_wait_source_begin(s); loonggpu_vm_wait_source_begin(s);
 assert(s->active == 2 && atomic_load(&s->refs) == 3);
 assert(loonggpu_vm_wait_prepare(s, &w) == 1);
 struct worker work = {&w, 12345}; pthread_t thread;
 assert(!pthread_create(&thread, NULL, sleep_worker, &work)); await_sleep(&w);
 loonggpu_vm_wait_source_end(s, error);
 assert(!pthread_join(thread, NULL) && work.result == error);
 assert(s->active == 1);
 /* Resetting the notification cannot lose the observed error. */
 assert(loonggpu_vm_wait_prepare(s, &w) == (error ?: 1));
 loonggpu_vm_wait_source_end(s, 0);
 assert(loonggpu_vm_wait_prepare(s, &w) == error);
 loonggpu_vm_wait_finish(s, &w); destroy_wait(&w);
 /* Error is scoped to registered callers, not a permanent VM poison. */
 struct loonggpu_vm_waiter next; loonggpu_vm_waiter_init(&next);
 assert(!loonggpu_vm_wait_prepare(s, &next));
 loonggpu_vm_wait_finish(s, &next); destroy_wait(&next);
 loonggpu_vm_wait_put(s); assert(!allocations);
}

int main(void)
{
 fail_alloc = true; assert(!loonggpu_vm_wait_alloc() && !allocations); fail_alloc = false;
 peer_case(0); peer_case(-ENOENT); peer_case(-EIO);
 puts("PASS: real pthread waiter wakes on later success/error, preserves first error across rescan; no global poison");
 struct loonggpu_vm_wait_state *s = loonggpu_vm_wait_alloc();
 struct loonggpu_vm_waiter w[2];
 for (unsigned int i = 0; i < 4100; i++) loonggpu_vm_wait_source_begin(s);
 for (unsigned int i = 0; i < 2; i++) { loonggpu_vm_waiter_init(&w[i]); assert(loonggpu_vm_wait_prepare(s, &w[i]) == 1); }
 for (unsigned int i = 0; i < 4099; i++) loonggpu_vm_wait_source_end(s, 0);
 assert(s->active == 1 && allocations == 1);
 for (unsigned int i = 0; i < 2; i++) assert(loonggpu_vm_wait_prepare(s, &w[i]) == 1);
 /* Completion between rescan and sleep remains visible; no wake can be lost. */
 loonggpu_vm_wait_source_end(s, -ENOMEM);
 for (unsigned int i = 0; i < 2; i++) {
  assert(loonggpu_vm_wait_sleep(&w[i]) == -ENOMEM);
  assert(loonggpu_vm_wait_prepare(s, &w[i]) == -ENOMEM);
  loonggpu_vm_wait_finish(s, &w[i]); destroy_wait(&w[i]);
 }
 loonggpu_vm_wait_put(s); assert(!allocations);
 puts("PASS: 4100 completion sources, two waiters, no per-source wait allocation and signal-before-sleep");
 s = loonggpu_vm_wait_alloc(); loonggpu_vm_wait_source_begin(s);
 /* The exact fence may already be signaled while its notifier is running.
  * Registering here must still count the source and receive its error. */
 loonggpu_vm_waiter_init(&w[0]); assert(loonggpu_vm_wait_prepare(s, &w[0]) == 1);
 loonggpu_vm_wait_source_end(s, -ECANCELED);
 assert(loonggpu_vm_wait_sleep(&w[0]) == -ECANCELED);
 loonggpu_vm_wait_finish(s, &w[0]); destroy_wait(&w[0]); loonggpu_vm_wait_put(s);
 s = loonggpu_vm_wait_alloc(); loonggpu_vm_wait_source_begin(s);
 loonggpu_vm_waiter_init(&w[0]); assert(loonggpu_vm_wait_prepare(s, &w[0]) == 1);
 interrupt_wait = true; assert(loonggpu_vm_wait_sleep(&w[0]) == -EINTR); interrupt_wait = false;
 loonggpu_vm_wait_finish(s, &w[0]); destroy_wait(&w[0]);
 loonggpu_vm_wait_put(s); assert(allocations == 1); /* VM gone, relay remains. */
 loonggpu_vm_wait_source_end(s, -ENOENT); assert(!allocations);
 puts("PASS: registration during completion, interrupted/unregistered waiter, notifier outlives VM owner");
 return 0;
}
