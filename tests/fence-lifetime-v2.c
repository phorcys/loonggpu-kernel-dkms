// SPDX-License-Identifier: MIT
/* Deterministic IRQ/scheduler interleavings against gpu/loonggpu_fence.c. */
#include <assert.h>
#include <errno.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef unsigned int gfp_t;
typedef uint32_t u32;
typedef int32_t s32;
typedef uint64_t u64;
typedef unsigned int spinlock_t;
#define GFP_KERNEL 0
#define __GFP_NOFAIL 1
#define PAGE_SIZE 4096
#define BUILD_BUG_ON(x) _Static_assert(!(x), "allocation exceeds one page")
#define kzalloc_obj(t, flags) kzalloc(sizeof(t), flags)
#define lockdep_assert_held(p) assert(*(p))
#define READ_ONCE(x) (x)
#define le32_to_cpu(x) (x)
#define atomic_set(p, v) (*(p) = (v))
#define atomic_read(p) (*(p))
#define spin_lock_init(p) (*(p) = 0)
#define spin_lock_irqsave(p, flags)                                                                \
	do {                                                                                       \
		(flags) = 0;                                                                       \
		assert(!*(p));                                                                     \
		++*(p);                                                                            \
	} while (0)
#define spin_unlock_irqrestore(p, flags)                                                           \
	do {                                                                                       \
		(void)(flags);                                                                     \
		assert(*(p));                                                                      \
		--*(p);                                                                            \
	} while (0)
static void wake_up_all(int *queue);
static void wait_tick(void);
static unsigned long jiffies;
static unsigned int ticks, wait_limit;
#define msecs_to_jiffies(ms) ((unsigned long)(ms))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define min(a, b) ((a) < (b) ? (a) : (b))
/* Deterministic clock and completion injection, not a kernel waitqueue model. */
#define wait_event_timeout(queue, condition, timeout) \
	do { \
		unsigned long stop = jiffies + (timeout); \
		(void)(queue); \
		while (!(condition) && (long)(stop - jiffies) > 0) { \
			jiffies++; \
			assert(++ticks <= wait_limit); \
			wait_tick(); \
		} \
	} while (0)
#define container_of(p, type, member) ((type *)((char *)(p) - offsetof(type, member)))
struct list_head {
	struct list_head *next, *prev;
};
#define INIT_LIST_HEAD(h)                                                                          \
	do {                                                                                       \
		(h)->next = (h);                                                                   \
		(h)->prev = (h);                                                                   \
	} while (0)
static void list_add_tail(struct list_head *entry, struct list_head *head)
{
	entry->prev = head->prev;
	entry->next = head;
	head->prev->next = entry;
	head->prev = entry;
}
static struct loonggpu_ring *observed_ring;
static int list_empty(const struct list_head *head);
static void list_del_init(struct list_head *entry)
{
	entry->next->prev = entry->prev;
	entry->prev->next = entry->next;
	INIT_LIST_HEAD(entry);
}
#define list_entry(p, type, member) container_of(p, type, member)
#define list_for_each_entry_safe(p, n, head, member)                                               \
	for (p = list_entry((head)->next, __typeof__(*p), member),                                 \
	    n = list_entry(p->member.next, __typeof__(*p), member);                                \
	     &p->member != (head); p = n, n = list_entry(n->member.next, __typeof__(*n), member))
struct dma_fence;
struct dma_fence_ops {
	const char *(*get_driver_name)(struct dma_fence *f);
	const char *(*get_timeline_name)(struct dma_fence *f);
	void (*release)(struct dma_fence *f);
	void (*wait)(void);
};
struct dma_fence {
	const struct dma_fence_ops *ops;
	unsigned int refs, signaled;
	int error;
	u64 context;
	spinlock_t inline_lock;
	spinlock_t *lock;
};
/* Use the driver definitions, including the kernel reset error source. */
#define __KERNEL__ 1
typedef int atomic_t;
#define rcu_access_pointer(p) (p)
#include "fence-header.inc"
#define LOONGGPU_VM_BIND_FENCE_RESERVE 2
struct loonggpu_vm_bind_reserve {
	struct loonggpu_fence *fences[LOONGGPU_VM_BIND_FENCE_RESERVE];
};
struct loonggpu_vm {
	struct loonggpu_vm_bind_reserve *bind_reserve;
	spinlock_t bind_reserve_lock;
};
struct loonggpu_ring {
	struct loonggpu_fence_driver fence_drv;
	u32 *wb;
	u64 wb_gpu_addr;
	int fence_wait, emit_lock;
};
struct loonggpu_device { struct loonggpu_ring gpipe, cpipe, bpipe, xdma; };
static int list_empty(const struct list_head *head)
{
	assert(observed_ring->fence_drv.process_lock);
	return head->next == head;
}
static unsigned int wakes;
static void wake_up_all(int *queue)
{
	struct loonggpu_ring *r = container_of(queue, struct loonggpu_ring, fence_wait);
	struct loonggpu_fence *f, *tmp;

	assert(!r->fence_drv.process_lock);
	/* Every completed prefix must have been removed before this wake. */
	list_for_each_entry_safe(f, tmp, &r->fence_drv.fences, link) {
		assert((s32)(f->seqno - r->fence_drv.last_seq) > 0);
		assert(!f->base.signaled);
	}
	wakes++;
}
static const char *loonggpu_ring_name(struct loonggpu_ring *r)
{
	return "test";
}
static int fail_alloc, nofail_calls;
static void *freed_pointer;
static void *kzalloc(size_t size, int flags)
{
	if (flags & __GFP_NOFAIL) { assert(size <= PAGE_SIZE); nofail_calls++; }
	void *p = fail_alloc && !(flags & __GFP_NOFAIL) ? NULL : calloc(1, size);

	if (p == freed_pointer)
		freed_pointer = NULL;
	return p;
}
/* An immediate free is forbidden while an RCU reader still holds the address. */
static unsigned int rcu_readers, releases;
static unsigned int synchronizations;
static void (*finish_reader)(void);
static struct dma_fence *deferred;
/* Deterministic stalled-reader schedule, not the kernel RCU implementation. */
static inline void synchronize_rcu(void)
{
	assert(!observed_ring->fence_drv.process_lock);
	if (finish_reader)
		finish_reader();
	assert(!rcu_readers);
	synchronizations++;
}
static inline void kfree(void *p)
{
	if (!p)
		return;
	assert(!rcu_readers);
	freed_pointer = p;
	free(p);
	releases++;
}
static void dma_fence_free(struct dma_fence *f)
{
	assert(!deferred);
	deferred = f;
}
/* Also permits testing the old custom-release implementation as a negative. */
#define kfree_rcu(p, member) dma_fence_free(&(p)->base)
static void grace_period(void)
{
	assert(!rcu_readers && deferred);
	free(deferred);
	deferred = NULL;
	releases++;
}
static u64 dma_fence_context_alloc(unsigned int n)
{
	return 1;
}
static void dma_fence_init(struct dma_fence *f, const struct dma_fence_ops *ops, spinlock_t *lock,
			   u64 context, u64 seq)
{
	f->context = context;
	f->ops = ops;
	f->refs = 1;
	f->lock = lock ?: &f->inline_lock;
}
static struct dma_fence *dma_fence_get(struct dma_fence *f)
{
	if (f) {
		assert(f != freed_pointer);
		assert(f->refs);
		f->refs++;
	}
	return f;
}
static void dma_fence_put(struct dma_fence *f)
{
	if (!f)
		return;
	assert(f != freed_pointer);
	assert(f->refs);
	if (--f->refs)
		return;
	if (f->ops && f->ops->release)
		f->ops->release(f);
	else
		dma_fence_free(f);
}
static void dma_fence_signal(struct dma_fence *f)
{
	assert(f->refs);
	f->signaled = 1;
	/* Linux's detachable-ops rule: default release and default wait. */
	if (!f->ops->release && !f->ops->wait)
		f->ops = NULL;
}
static void dma_fence_set_error(struct dma_fence *f, int err)
{
	assert(f->refs);
	f->error = err;
}
struct loonggpu_vm_wait_state { struct dma_fence *fence; int notifications; };
static void loonggpu_vm_wait_source_end(struct loonggpu_vm_wait_state *s, int error)
{
	assert(s->fence->signaled && !s->fence->ops && s->fence->error == error);
	s->notifications++;
}
#define dma_fence_lock_irqsave(f, flags) spin_lock_irqsave((f)->lock, flags)
#define dma_fence_unlock_irqrestore(f, flags) spin_unlock_irqrestore((f)->lock, flags)
#define dma_fence_is_signaled_locked(f) ((f)->signaled)
#define dma_fence_signal_locked(f) dma_fence_signal(f)
#include "production.inc"

enum completion_mode { NO_COMPLETION, IRQ_COMPLETION, WB_ONLY, FORCE_ERROR };
static enum completion_mode completion;
static unsigned int complete_at;
static void wait_tick(void)
{
	if (ticks != complete_at)
		return;
	if (completion == FORCE_ERROR) {
		loonggpu_fence_force_complete_source(observed_ring, -EIO, LOONGGPU_FENCE_ERROR_DEVICE_RESET);
	} else if (completion != NO_COMPLETION) {
		*observed_ring->wb = observed_ring->fence_drv.sync_seq;
		if (completion == IRQ_COMPLETION)
			loonggpu_fence_process(observed_ring);
	}
}

static void drain_tests(struct loonggpu_ring *ring)
{
	struct dma_fence *f, *g;
	unsigned int before;
	const enum completion_mode cases[] = {
		IRQ_COMPLETION, WB_ONLY, FORCE_ERROR, NO_COMPLETION,
	};

	assert(!loonggpu_fence_wait_empty(ring, 0));
	for (unsigned int i = 0; i < ARRAY_SIZE(cases); i++) {
		completion = cases[i];
		jiffies = 0;
		ticks = 0;
		complete_at = 2;
		wait_limit = 9;
		before = wakes;
		f = loonggpu_fence_emit(ring);
		int ret = loonggpu_fence_wait_empty(ring, 9);

		if (completion == NO_COMPLETION) {
			assert(ret == -ETIMEDOUT && ticks == 9);
			assert(!f->signaled && wakes == before);
			loonggpu_fence_force_complete_source(ring, -EIO, LOONGGPU_FENCE_ERROR_DEVICE_RESET);
		} else if (completion == FORCE_ERROR) {
			assert(ret == -EIO && ticks == 2);
			assert(to_loonggpu_fence(f)->error_source == LOONGGPU_FENCE_ERROR_DEVICE_RESET);
			assert(f->signaled && f->error == -EIO);
			assert(wakes == before + 1);
		} else {
			assert(!ret && f->signaled && !f->error);
			assert(ticks == (completion == WB_ONLY ? 5 : 2));
			assert(wakes == before + 1);
		}
		dma_fence_put(f);
		grace_period();
		if (completion == FORCE_ERROR || completion == NO_COMPLETION) {
			/* Even an already empty list cannot hide absent WB progress. */
			assert(loonggpu_fence_wait_empty(ring, 0) == -EIO);
			*ring->wb = ring->fence_drv.sync_seq;
			assert(!loonggpu_fence_wait_empty(ring, 0));
		}
	}
	/* A completed prefix is insufficient; the tail must retire too. */
	f = loonggpu_fence_emit(ring);
	g = loonggpu_fence_emit(ring);
	*ring->wb = to_loonggpu_fence(f)->seqno;
	assert(loonggpu_fence_wait_empty(ring, 0) == -ETIMEDOUT);
	assert(f->signaled && !g->signaled);
	dma_fence_put(f);
	grace_period();
	*ring->wb = to_loonggpu_fence(g)->seqno;
	assert(!loonggpu_fence_wait_empty(ring, 0));
	dma_fence_put(g);
	grace_period();
	/* Hardware sequence and host deadline both wrap during the wait. */
	ring->fence_drv.last_seq = UINT32_MAX;
	ring->fence_drv.sync_seq = UINT32_MAX;
	*ring->wb = UINT32_MAX;
	f = loonggpu_fence_emit(ring);
	completion = WB_ONLY;
	jiffies = (unsigned long)-3;
	ticks = 0;
	assert(!loonggpu_fence_wait_empty(ring, 9));
	assert(ticks == 5 && !ring->fence_drv.sync_seq);
	dma_fence_put(f);
	grace_period();
	ring->fence_drv.cpu_addr = NULL;
	assert(loonggpu_fence_wait_empty(ring, 0) == -ENODEV);
	ring->fence_drv.cpu_addr = ring->wb;
	puts("PASS: bounded IRQ/WB drain, errors, timeout, prefix, wraps and absent WB");
}

static struct dma_fence *reader_fence;
static const struct dma_fence_ops *reader_ops;
static spinlock_t *reader_lock;

static void finish_external_reader(void)
{
	assert(rcu_readers == 1);
	assert(reader_fence->signaled && !reader_fence->ops);
	assert(observed_ring->fence_drv.fences.next ==
	       &observed_ring->fence_drv.fences);
	/* Cached before signal: ring, lock and module ops must still exist. */
	assert(!strcmp(reader_ops->get_timeline_name(reader_fence), "test"));
	assert(!strcmp(reader_ops->get_driver_name(reader_fence), "loonggpu"));
	assert(reader_lock == &reader_fence->inline_lock);
	assert(!*reader_lock);
	rcu_readers--;
	finish_reader = NULL;
}

static void external_lifetime_tests(struct loonggpu_ring *ring)
{
	for (unsigned int completed = 0; completed < 2; completed++) {
		unsigned int before = synchronizations;
		struct dma_fence *f = loonggpu_fence_emit(ring);

		reader_fence = f;
		reader_ops = f->ops;
		reader_lock = f->lock;
		assert(!reader_ops->release && !reader_ops->wait);
		rcu_readers++;
		finish_reader = finish_external_reader;
		if (completed) {
			*ring->wb = ring->fence_drv.sync_seq;
			loonggpu_fence_process(ring);
		}
		loonggpu_fence_driver_fini(ring);
		assert(synchronizations == before + 1 && !rcu_readers);
		assert(!finish_reader && f->signaled && !f->ops && f->refs == 1);
		assert(f->error == (completed ? 0 : -ENODEV));
		/* The late final put uses core release, without ring or module ops. */
		dma_fence_put(f);
		grace_period();
	}
	puts("PASS: pending and already-completed fences drain cached RCU readers");
}

static void software_fence_tests(void)
{
	_Static_assert(offsetof(struct loonggpu_vm_bind_fence, base) == 0,
		       "VM_BIND default free requires base first");
	_Static_assert(offsetof(struct loonggpu_cpu_fence, base) == 0,
		       "CPU default free requires base first");
	for (unsigned int complete = 0; complete < 2; complete++) {
		struct loonggpu_vm_bind_fence *bind = kzalloc_obj(*bind, GFP_KERNEL);
		struct loonggpu_cpu_fence *cpu = kzalloc_obj(*cpu, GFP_KERNEL);

		assert(bind && cpu);
		struct dma_fence *fences[] = { &bind->base, &cpu->base };
		struct loonggpu_vm_wait_state notification = {.fence = &bind->base};

		dma_fence_init(&bind->base, &loonggpu_vm_bind_fence_ops, &bind->lock, 1, 1);
		dma_fence_init(&cpu->base, &loonggpu_cpu_fence_ops, &cpu->lock, 2, 1);
		for (unsigned int i = 0; i < ARRAY_SIZE(fences); i++) {
			struct dma_fence *f = fences[i];

			assert(!f->ops->release && !f->ops->wait);
			if (complete) {
				if (!i) {
					bind->wait_state = &notification;
					loonggpu_vm_bind_done_signal(f, -EIO);
					loonggpu_vm_bind_done_signal(f, -ECANCELED);
					assert(!bind->wait_state && notification.notifications == 1);
				} else {
					dma_fence_set_error(f, -EIO);
					dma_fence_signal(f);
				}
				assert(!f->ops && f->error == -EIO);
			}
			rcu_readers++;
			dma_fence_put(f);
			assert(deferred == f);
			rcu_readers--;
			grace_period();
		}
	}
	puts("PASS: actual VM_BIND/CPU ops detach; early and late puts defer free");
}

static void bind_fence_reserve_tests(struct loonggpu_ring *ring, bool use_nofail)
{
	struct loonggpu_vm *vm = calloc(1, sizeof(*vm));
	struct loonggpu_vm_bind_reserve *reserve = calloc(1, sizeof(*reserve));
	struct loonggpu_fence *raw, *abort, *saved;
	struct dma_fence *external;

	assert(vm && reserve);
	vm->bind_reserve = reserve;
	loonggpu_vm_bind_fence_refill(vm);
	assert(reserve->fences[0] && reserve->fences[1]);
	saved = reserve->fences[0];
	fail_alloc = 1;
	/* MAP must fail instead of exhausting the UNMAP emergency storage. */
	assert(!loonggpu_vm_bind_fence_take(vm, false, GFP_KERNEL));
	assert(reserve->fences[0] == saved);
	int old_nofail = nofail_calls;
	raw = loonggpu_vm_bind_fence_take_required(vm);
	assert(nofail_calls == old_nofail);
	abort = loonggpu_vm_bind_fence_take(vm, true, GFP_KERNEL);
	assert(raw == saved && abort && raw != abort);
	assert(!raw->base.refs && !abort->base.refs);
	loonggpu_vm_bind_fence_refill(vm);
	assert(!reserve->fences[0] && !reserve->fences[1]);
	assert(!loonggpu_vm_bind_fence_take(vm, true, GFP_KERNEL));
	struct loonggpu_fence *required = loonggpu_vm_bind_fence_take_required(vm);
	assert(required && required != raw && required != abort);
	assert(nofail_calls == old_nofail + 1);
	/* Both reserve-backed and NOFAIL-backed armed storage must survive VM. */
	if (use_nofail) {
		kfree(raw);
		raw = required;
	} else {
		kfree(required);
	}
	/* Cancellation returns only unarmed storage even under persistent OOM. */
	loonggpu_vm_bind_fence_return(vm, &abort);
	assert(!abort && reserve->fences[0]);
	loonggpu_vm_bind_fence_refill(vm);
	assert(reserve->fences[0] && !reserve->fences[1]);
	abort = loonggpu_vm_bind_fence_take(vm, true, GFP_KERNEL);
	loonggpu_vm_bind_fence_return(vm, &abort);

	external = dma_fence_get(loonggpu_fence_arm(ring, raw));
	raw = NULL; /* prepare_update transfers ownership at arm, before kick. */
	loonggpu_vm_bind_fence_return(vm, &raw);
	assert(external->refs == 2 && !external->signaled);
	/* Refill recovers capacity without waiting for an exported fence's put. */
	fail_alloc = 0;
	loonggpu_vm_bind_fence_refill(vm);
	assert(reserve->fences[0] && reserve->fences[1]);
	assert(&reserve->fences[0]->base != external &&
	       &reserve->fences[1]->base != external);
	raw = loonggpu_fence_alloc();
	unsigned int before = releases;
	loonggpu_vm_bind_fence_return(vm, &raw);
	assert(!raw && releases == before + 1); /* Full pool frees surplus raw. */

	/* VM teardown frees only spare raw storage; ring/exporter still own f. */
	for (unsigned int i = 0; i < LOONGGPU_VM_BIND_FENCE_RESERVE; i++)
		kfree(reserve->fences[i]);
	free(reserve);
	free(vm);
	*ring->wb = ring->fence_drv.sync_seq;
	loonggpu_fence_process(ring);
	assert(external->signaled && external->refs == 1 && !external->ops);
	rcu_readers++;
	dma_fence_put(external);
	assert(deferred == external);
	rcu_readers--;
	grace_period();
	puts("PASS: bind reserve survives OOM, preserves MAP isolation, returns raw and refills consumed capacity");
	puts("PASS: armed reserve fence outlives VM teardown and late external put respects RCU");
}

int main(void)
{
	struct loonggpu_ring ring = {.emit_lock = 1};
	struct dma_fence *f, *parent, *fallback;
	u32 wb = 0;

	observed_ring = &ring;
	ring.wb = &wb;
	loonggpu_fence_driver_init(&ring);
	/* Completion before run_job arms fallback or returns to the scheduler. */
	f = loonggpu_fence_emit(&ring);
	wb = ring.fence_drv.sync_seq;
	loonggpu_fence_process(&ring);
	fallback = dma_fence_get(f);
	parent = dma_fence_get(f);
	dma_fence_put(f); /* scheduler consumes run_job's returned reference */
	assert(parent->signaled && !parent->error);
	dma_fence_put(fallback);
	rcu_readers++;
	dma_fence_put(parent);
	assert(deferred == parent && releases == 0);
	rcu_readers--;
	grace_period();
	puts("PASS: IRQ before scheduler/fallback; RCU reader survives last put");

	/* Completion after scheduler adoption, including the fallback owner. */
	f = loonggpu_fence_emit(&ring);
	fallback = dma_fence_get(f);
	parent = dma_fence_get(f);
	dma_fence_put(f);
	wb = ring.fence_drv.sync_seq;
	loonggpu_fence_process(&ring);
	assert(parent->signaled);
	dma_fence_put(fallback);
	dma_fence_put(parent);
	grace_period();
	puts("PASS: IRQ after scheduler adoption; balanced list/parent/fallback refs");

	f = loonggpu_fence_emit(&ring);
	loonggpu_fence_force_complete_source(&ring, -EIO, LOONGGPU_FENCE_ERROR_DEVICE_RESET);
	assert(f->refs && f->signaled && f->error == -EIO);
	dma_fence_put(f);
	grace_period();
	puts("PASS: forced completion preserves caller's error fence");

	fail_alloc = 1;
	assert(!loonggpu_fence_emit(&ring));
	assert(ring.fence_drv.fences.next == &ring.fence_drv.fences);
	loonggpu_fence_driver_fini(&ring);
	assert(releases == 3 && !deferred);
	puts("PASS: allocation failure and empty teardown");
	fail_alloc = 0;
	u32 seq = ring.fence_drv.sync_seq;
	struct loonggpu_fence *first = loonggpu_fence_alloc();
	struct loonggpu_fence *second = loonggpu_fence_alloc();

	assert(first && second && !first->base.refs && !second->base.refs);
	assert(ring.fence_drv.sync_seq == seq);
	assert(ring.fence_drv.fences.next == &ring.fence_drv.fences);
	/* Cancellation is a raw free, with no dma_fence or sequence to undo. */
	kfree(first);
	assert(ring.fence_drv.sync_seq == seq && releases == 4 && !deferred);
	first = loonggpu_fence_alloc();
	assert(first && !first->base.refs);
	fail_alloc = 1;
	/* Allocation order is reversed at submission; seq follows arm order. */
	f = dma_fence_get(loonggpu_fence_arm(&ring, first));
	parent = dma_fence_get(loonggpu_fence_arm(&ring, second));
	assert(f && parent);
	assert(to_loonggpu_fence(f)->seqno == seq + 1);
	assert(to_loonggpu_fence(parent)->seqno == seq + 2);
	assert(f->refs == 2 && parent->refs == 2);
	wb = seq + 1;
	loonggpu_fence_process(&ring);
	assert(f->signaled && !parent->signaled && f->refs == 1 && parent->refs == 2);
	dma_fence_put(f);
	grace_period();
	wb = seq + 2;
	loonggpu_fence_process(&ring);
	assert(parent->signaled && parent->refs == 1);
	dma_fence_put(parent);
	grace_period();
	assert(releases == 6 && !deferred);
	assert(ring.fence_drv.fences.next == &ring.fence_drv.fences);
	puts("PASS: raw cancellation and allocation-free arm in submission order");
	fail_alloc = 0;
	drain_tests(&ring);
	external_lifetime_tests(&ring);
	software_fence_tests();
	bind_fence_reserve_tests(&ring, false);
	bind_fence_reserve_tests(&ring, true);
	return 0;
}
