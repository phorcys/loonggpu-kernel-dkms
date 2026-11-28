// SPDX-License-Identifier: MIT
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

struct list_head { struct list_head *next, *prev; };
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
#define INIT_LIST_HEAD(h) do { (h)->next = (h); (h)->prev = (h); } while (0)
static bool list_empty(struct list_head *h) { return h->next == h; }
static void list_add_tail(struct list_head *n, struct list_head *h)
{
	n->prev = h->prev; n->next = h; h->prev->next = n; h->prev = n;
}
static void list_del(struct list_head *n)
{
	n->prev->next = n->next; n->next->prev = n->prev;
}
#define list_first_entry_or_null(h, t, m) \
	(list_empty(h) ? NULL : container_of((h)->next, t, m))
#define atomic_read(p) atomic_load(p)
#define atomic_inc(p) atomic_fetch_add((p), 1)
#define atomic_dec(p) atomic_fetch_sub((p), 1)
#define GFP_KERNEL 0
#define dev_err(...) ((void)0)
#define jiffies_to_msecs(n) (n)
#define time_after(a, b) ((long)((b) - (a)) < 0)
static atomic_ulong ticks;
#define jiffies atomic_load(&ticks)
static atomic_int allocations;
static bool fail_alloc;
static void *kzalloc(size_t size, int flags)
{
	if (fail_alloc) return NULL;
	void *p = calloc(1, size);
	assert(p); atomic_fetch_add(&allocations, 1); return p;
}
static void kfree(void *p)
{
	assert(p && atomic_fetch_sub(&allocations, 1) > 0); free(p);
}

struct dma_fence;
struct dma_fence_cb {
	struct dma_fence_cb *next;
	void (*func)(struct dma_fence *, struct dma_fence_cb *);
};
struct dma_fence {
	pthread_mutex_t lock;
	atomic_int refs;
	bool signaled;
	struct dma_fence_cb *callbacks;
};
struct loonggpu_vm {
	struct list_head tickets;
	pthread_mutex_t tickets_lock;
	atomic_int ticket_count;
};
/* Control never holds a VM/fence lock while waiting for an observer. */
static pthread_mutex_t control = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static bool pause_callback, callback_paused, callback_release;
static bool pause_wait, wait_entered, wait_release, waiter_attempt, waiter_done;
static bool pause_tail, tail_paused, tail_release;
static bool registration_signal;
static int wait_result;
static _Thread_local bool producer, waiter;

static void notify(void) { assert(!pthread_cond_broadcast(&changed)); }
static void await(bool *condition)
{
	struct timespec until;
	assert(!clock_gettime(CLOCK_REALTIME, &until)); until.tv_sec += 3;
	while (!*condition)
		assert(!pthread_cond_timedwait(&changed, &control, &until));
}
static void ticket_lock(pthread_mutex_t *lock)
{
	assert(!pthread_mutex_lock(&control));
	if (waiter && callback_paused) { waiter_attempt = true; notify(); }
	assert(!pthread_mutex_unlock(&control));
	assert(!pthread_mutex_lock(lock));
}
static void ticket_unlock(pthread_mutex_t *lock)
{
	assert(!pthread_mutex_lock(&control));
	if (producer && pause_callback) {
		pause_callback = false; callback_paused = true; notify();
		await(&callback_release);
	}
	assert(!pthread_mutex_unlock(&control));
	assert(!pthread_mutex_unlock(lock));
}
#define spin_lock_irqsave(lock, flags) do { (flags) = 0; ticket_lock(lock); } while (0)
#define spin_unlock_irqrestore(lock, flags) do { (void)(flags); ticket_unlock(lock); } while (0)
static struct dma_fence *dma_fence_get(struct dma_fence *f)
{
	assert(atomic_fetch_add(&f->refs, 1) > 0); return f;
}
static void dma_fence_put(struct dma_fence *f)
{
	/* The callback tail may continue after its last access to VM storage. */
	assert(!pthread_mutex_lock(&control));
	if (producer && pause_tail) {
		pause_tail = false; tail_paused = true; notify(); await(&tail_release);
	}
	assert(!pthread_mutex_unlock(&control));
	assert(atomic_fetch_sub(&f->refs, 1) > 0);
}
static int dma_fence_add_callback(struct dma_fence *f, struct dma_fence_cb *cb,
				void (*func)(struct dma_fence *, struct dma_fence_cb *))
{
	assert(!pthread_mutex_lock(&f->lock));
	if (registration_signal) { registration_signal = false; f->signaled = true; }
	int ret = f->signaled ? -ENOENT : 0;
	if (!ret) { cb->func = func; cb->next = f->callbacks; f->callbacks = cb; }
	assert(!pthread_mutex_unlock(&f->lock)); return ret;
}
static void signal_fence(struct dma_fence *f)
{
	assert(!pthread_mutex_lock(&f->lock));
	f->signaled = true;
	while (f->callbacks) {
		struct dma_fence_cb *cb = f->callbacks;
		f->callbacks = cb->next;
		cb->func(f, cb);
	}
	assert(!pthread_mutex_unlock(&f->lock));
}
static long dma_fence_wait_timeout(struct dma_fence *f, bool intr, unsigned long left)
{
	/* A real fence may report signaled before callback traversal finishes. */
	assert(!pthread_mutex_lock(&control));
	if (pause_wait) {
		pause_wait = false; wait_entered = true; notify(); await(&wait_release);
	}
	assert(!pthread_mutex_unlock(&control));
	atomic_fetch_add(&ticks, left);
	return 0;
}
static void usleep_range(unsigned int low, unsigned int high)
{
	atomic_fetch_add(&ticks, 1);
}
#include "production.inc"

static struct loonggpu_vm vm;
static struct dma_fence fence[2];
static unsigned long wait_timeout;
static void init(void)
{
	assert(!atomic_load(&allocations));
	atomic_store(&ticks, 0); fail_alloc = false;
	pause_callback = callback_paused = callback_release = false;
	pause_wait = wait_entered = wait_release = waiter_attempt = waiter_done = false;
	pause_tail = tail_paused = tail_release = registration_signal = false;
	INIT_LIST_HEAD(&vm.tickets); atomic_store(&vm.ticket_count, 0);
	assert(!pthread_mutex_init(&vm.tickets_lock, NULL));
	for (unsigned i = 0; i < 2; i++) {
		assert(!pthread_mutex_init(&fence[i].lock, NULL));
		atomic_store(&fence[i].refs, 1);
		fence[i].callbacks = NULL; fence[i].signaled = false;
	}
	wait_timeout = 5;
}
static void finish(void)
{
	assert(!atomic_load(&allocations) && !atomic_read(&vm.ticket_count));
	assert(list_empty(&vm.tickets));
	assert(!pthread_mutex_destroy(&vm.tickets_lock));
	for (unsigned i = 0; i < 2; i++) {
		assert(atomic_load(&fence[i].refs) == 1 && !fence[i].callbacks);
		assert(!pthread_mutex_destroy(&fence[i].lock));
	}
}
static void *producer_thread(void *arg)
{
	producer = true; signal_fence(arg); producer = false; return NULL;
}
static void *wait_thread(void *arg)
{
	waiter = true;
	int ret = loonggpu_vm_wait_tickets(&vm, wait_timeout);
	assert(!pthread_mutex_lock(&control));
	wait_result = ret; waiter_done = true; notify();
	assert(!pthread_mutex_unlock(&control)); return NULL;
}
static void callback_race(bool deadline)
{
	pthread_t p, w;
	init(); assert(!loonggpu_vm_ticket_add(&vm, &fence[0]));
	pause_callback = true;
	if (deadline) {
		pause_wait = true;
		assert(!pthread_create(&w, NULL, wait_thread, NULL));
		assert(!pthread_mutex_lock(&control)); await(&wait_entered);
		assert(!pthread_mutex_unlock(&control));
	}
	assert(!pthread_create(&p, NULL, producer_thread, &fence[0]));
	assert(!pthread_mutex_lock(&control)); await(&callback_paused);
	assert(!atomic_read(&vm.ticket_count));
	if (deadline) {
		atomic_store(&ticks, wait_timeout + 1); wait_release = true; notify();
	} else {
		assert(!pthread_create(&w, NULL, wait_thread, NULL));
	}
	/* The waiter either contends on the callback's final VM lock, or wrongly
	 * returns zero without synchronizing. Neither outcome needs a sleep. */
	struct timespec until;
	assert(!clock_gettime(CLOCK_REALTIME, &until)); until.tv_sec += 3;
	while (!waiter_attempt && !waiter_done)
		assert(!pthread_cond_timedwait(&changed, &control, &until));
	assert(waiter_attempt && !waiter_done);
	callback_release = true; notify();
	assert(!pthread_mutex_unlock(&control));
	assert(!pthread_join(p, NULL) && !pthread_join(w, NULL));
	assert(wait_result == 0); finish();
}
int main(void)
{
	setbuf(stdout, NULL);
	callback_race(false);
	puts("PASS: initial zero-count observation waits for callback's final VM lock release");
	callback_race(true);
	puts("PASS: deadline zero-count observation waits for callback's final VM lock release");

	init();
	assert(!loonggpu_vm_wait_tickets(NULL, 0));
	assert(!loonggpu_vm_wait_tickets(&vm, 0));
	assert(!loonggpu_vm_ticket_add(NULL, &fence[0]));
	assert(!loonggpu_vm_ticket_add(&vm, NULL));
	fail_alloc = true;
	assert(loonggpu_vm_ticket_add(&vm, &fence[0]) == -ENOMEM);
	fail_alloc = false;
	assert(!atomic_read(&vm.ticket_count) && atomic_load(&fence[0].refs) == 1);
	fence[0].signaled = true;
	assert(!loonggpu_vm_ticket_add(&vm, &fence[0]));
	registration_signal = true;
	assert(!loonggpu_vm_ticket_add(&vm, &fence[1]));
	finish();
	puts("PASS: empty/null, allocation failure and completion before callback registration unwind exactly once");

	for (unsigned timeout = 0; timeout < 2; timeout++) {
		init();
		assert(!loonggpu_vm_ticket_add(&vm, &fence[0]));
		assert(!loonggpu_vm_ticket_add(&vm, &fence[0]));
		assert(!loonggpu_vm_ticket_add(&vm, &fence[1]));
		assert(loonggpu_vm_wait_tickets(&vm, timeout ? 5 : 0) == 3);
		assert(atomic_load(&allocations) == 3 && atomic_load(&fence[0].refs) == 3);
		signal_fence(&fence[1]);
		assert(loonggpu_vm_wait_tickets(&vm, 0) == 2);
		signal_fence(&fence[0]);
		assert(!loonggpu_vm_wait_tickets(&vm, 0)); finish();
	}
	puts("PASS: timeout retains every outstanding ticket/reference, independent and duplicate completions drain exact counts");

	init();
	assert(!loonggpu_vm_ticket_add(&vm, &fence[0]));
	pause_tail = true;
	pthread_t p;
	assert(!pthread_create(&p, NULL, producer_thread, &fence[0]));
	assert(!pthread_mutex_lock(&control)); await(&tail_paused);
	assert(!pthread_mutex_unlock(&control));
	assert(!loonggpu_vm_wait_tickets(&vm, 0));
	/* Release VM synchronization storage while the callback owns only its
	 * ticket/fence. This tail must neither access the VM nor wait its lock. */
	assert(!pthread_mutex_destroy(&vm.tickets_lock));
	assert(!pthread_mutex_lock(&control)); tail_release = true; notify();
	assert(!pthread_mutex_unlock(&control));
	assert(!pthread_join(p, NULL));
	assert(!pthread_mutex_init(&vm.tickets_lock, NULL)); finish();
	puts("PASS: after VM lock handoff, callback's independent fence/ticket tail does not delay VM release");
	return 0;
}
