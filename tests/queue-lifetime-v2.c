// SPDX-License-Identifier: MIT
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef uint32_t u32;
typedef uint64_t u64;
#define __maybe_unused __attribute__((unused))
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
struct list_head { struct list_head *next, *prev; };
static void INIT_LIST_HEAD(struct list_head *h) { h->next = h->prev = h; }
static bool list_empty(struct list_head *h) { return h->next == h; }
static void list_add_tail(struct list_head *n, struct list_head *h)
{
	n->next = h;
	n->prev = h->prev;
	h->prev->next = n;
	h->prev = n;
}
static void list_del_init(struct list_head *n)
{
	assert(!list_empty(n));
	n->prev->next = n->next;
	n->next->prev = n->prev;
	INIT_LIST_HEAD(n);
}
#define entry(p, t, m) container_of(p, t, m)
#define list_for_each_entry_safe(p, tmp, head, member) \
	for (p = entry((head)->next, typeof(*p), member), \
	     tmp = entry(p->member.next, typeof(*p), member); \
	     &p->member != (head); \
	     p = tmp, tmp = entry(tmp->member.next, typeof(*tmp), member))

struct mutex { pthread_mutex_t native; pthread_t owner; bool held; };
static struct mutex *registry_lock;
static atomic_int lock_attempts;
static void mutex_init(struct mutex *m)
{
	assert(!pthread_mutex_init(&m->native, NULL));
	m->held = false;
}
static void mutex_lock(struct mutex *m)
{
	if (m == registry_lock)
		atomic_fetch_add(&lock_attempts, 1);
	assert(!pthread_mutex_lock(&m->native));
	m->owner = pthread_self();
	m->held = true;
}
static void mutex_unlock(struct mutex *m)
{
	assert(m->held && pthread_equal(m->owner, pthread_self()));
	m->held = false;
	assert(!pthread_mutex_unlock(&m->native));
}
static void mutex_destroy(struct mutex *m)
{
	assert(!m->held);
	assert(!pthread_mutex_destroy(&m->native));
}
#define lockdep_assert_held(m) \
	assert((m)->held && pthread_equal((m)->owner, pthread_self()))

struct kref { atomic_int refs; };
static void kref_put(struct kref *k, void (*release)(struct kref *))
{
	int previous = atomic_fetch_sub(&k->refs, 1);

	assert(previous > 0);
	if (previous == 1)
		release(k);
}
struct drm_device { int unused; };
struct drm_gpuvm { atomic_int refs; };
struct loonggpu_vm { struct drm_gpuvm gpuvm; };
struct drm_sched_entity { bool live; };
struct delayed_work { bool disabled, running; };
struct drm_gpu_scheduler { bool live; struct delayed_work work_tdr; };
static pthread_mutex_t tdr_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t tdr_changed = PTHREAD_COND_INITIALIZER;
struct loonggpu_ring { int unused; };
struct loonggpu_device {
	struct drm_device drm;
	struct mutex entity_lock;
	struct list_head entities;
	struct drm_gpu_scheduler sched[1];
	unsigned int sched_count;
	struct drm_gpu_scheduler *sched_list[1];
	void *cpu_sync_wq, *vm_bind_wq, *exec_prepare_wq;
};
#include "queue-type.inc"
#define MAX_QUEUES 8
struct idr { struct loonggpu_queue *q[MAX_QUEUES]; };
struct loonggpu_fpriv { struct idr queue_ids; struct mutex queue_lock; };
struct drm_file { struct loonggpu_fpriv *driver_priv; };
struct drm_loonggpu_queue_destroy { u32 queue_id, pad;  u64 extensions; };
static struct loonggpu_queue *idr_get_next(struct idr *ids, int *id)
{
	while (*id < MAX_QUEUES) {
		if (ids->q[*id])
			return ids->q[*id];
		++*id;
	}
	return NULL;
}
#define idr_for_each_entry(ids, queue, id) \
	for (id = 0, queue = idr_get_next(ids, &id); queue; \
	     id++, queue = idr_get_next(ids, &id))
static void idr_destroy(struct idr *ids) { memset(ids, 0, sizeof(*ids)); }
static struct loonggpu_queue *idr_remove(struct idr *ids, unsigned int id)
{
	struct loonggpu_queue *q;

	if (id >= MAX_QUEUES)
		return NULL;
	q = ids->q[id];
	ids->q[id] = NULL;
	return q;
}

static struct loonggpu_device dev;
static struct loonggpu_vm vm;
static struct loonggpu_fpriv file;
static atomic_int live_entities, allocations, finies;
static bool pause_fini;
static pthread_barrier_t fini_entered, fini_resume;
static void barrier(pthread_barrier_t *b)
{
	int ret = pthread_barrier_wait(b);

	assert(!ret || ret == PTHREAD_BARRIER_SERIAL_THREAD);
}
static void drm_sched_entity_fini(struct drm_sched_entity *e)
{
	lockdep_assert_held(&dev.entity_lock);
	assert(dev.sched[0].live && e->live);
	e->live = false;
	atomic_fetch_sub(&live_entities, 1);
	atomic_fetch_add(&finies, 1);
	if (pause_fini) {
		barrier(&fini_entered);
		barrier(&fini_resume);
	}
}
static void drm_gpuvm_put(struct drm_gpuvm *v)
{
	assert(atomic_fetch_sub(&v->refs, 1) > 1);
}
static void kfree(void *p)
{
	struct loonggpu_queue *q = p;

	assert(list_empty(&q->entity_node) && !q->entity.live);
	assert(atomic_load(&q->kref.refs) == 0);
	atomic_fetch_sub(&allocations, 1);
	free(p);
}
static void __maybe_unused
disable_delayed_work_sync(struct delayed_work *work)
{
	assert(!pthread_mutex_lock(&tdr_lock));
	work->disabled = true;
	assert(!pthread_cond_broadcast(&tdr_changed));
	while (work->running)
		assert(!pthread_cond_wait(&tdr_changed, &tdr_lock));
	assert(!pthread_mutex_unlock(&tdr_lock));
}

static void drm_sched_fini(struct drm_gpu_scheduler *s)
{
	assert(!pthread_mutex_lock(&tdr_lock));
	assert(s->live && !atomic_load(&live_entities));
	assert(s->work_tdr.disabled && !s->work_tdr.running);
	assert(list_empty(&dev.entities));
	s->live = false;
	assert(!pthread_mutex_unlock(&tdr_lock));
}
static void destroy_workqueue(void *wq)
{
	assert((wq == &dev || wq == &dev.entity_lock) && !dev.sched[0].live && !dev.vm_bind_wq);
	if (wq == &dev) assert(!dev.exec_prepare_wq);
}
static void *loonggpu_job_free_wq = &live_entities;
static void flush_workqueue(void *wq)
{
	assert(wq == loonggpu_job_free_wq && !dev.sched[0].live);
}
static void loonggpu_vm_bind_wq_fini(struct loonggpu_device *adev)
{
	assert(adev == &dev && dev.sched[0].live && dev.cpu_sync_wq);
	assert(dev.vm_bind_wq == &dev.entities);
	dev.vm_bind_wq = NULL;
}
#include "production.inc"

static void setup(void)
{
	memset(&dev, 0, sizeof(dev));
	memset(&file, 0, sizeof(file));
	mutex_init(&dev.entity_lock);
	mutex_init(&file.queue_lock);
	registry_lock = &dev.entity_lock;
	INIT_LIST_HEAD(&dev.entities);
	dev.sched[0].live = true;
	dev.sched_count = 1;
	dev.sched_list[0] = &dev.sched[0];
	dev.cpu_sync_wq = &dev;
	dev.exec_prepare_wq = &dev.entity_lock;
	dev.vm_bind_wq = &dev.entities;
	atomic_store(&vm.gpuvm.refs, 1);
	atomic_store(&finies, 0);
	assert(!atomic_load(&allocations) && !atomic_load(&live_entities));
}
static struct loonggpu_queue *create(unsigned int slot, unsigned int jobs)
{
	struct loonggpu_queue *q = calloc(1, sizeof(*q));

	assert(q && !file.queue_ids.q[slot]);
	q->adev = &dev;
	q->vm = &vm;
	q->entity.live = true;
	atomic_store(&q->kref.refs, 1 + jobs);
	mutex_init(&q->submit_lock);
	atomic_fetch_add(&vm.gpuvm.refs, 1);
	atomic_fetch_add(&allocations, 1);
	atomic_fetch_add(&live_entities, 1);
	loonggpu_queue_register_entity(q);
	file.queue_ids.q[slot] = q;
	return q;
}
static void put_job(struct loonggpu_queue *q)
{
	kref_put(&q->kref, loonggpu_queue_release);
}
static void finish(unsigned int count)
{
	if (dev.sched[0].live)
		loonggpu_sched_fini(&dev);
	assert(!atomic_load(&allocations) && !atomic_load(&live_entities));
	assert(atomic_load(&vm.gpuvm.refs) == 1);
	assert(atomic_load(&finies) == (int)count && !dev.cpu_sync_wq);
	mutex_destroy(&file.queue_lock);
	mutex_destroy(&dev.entity_lock);
}
static void *stop_thread(void *arg)
{
	loonggpu_queue_stop_all(&dev);
	return NULL;
}
static void *put_thread(void *q)
{
	put_job(q);
	return NULL;
}

static void race(bool release_first)
{
	pthread_t first, second;
	struct loonggpu_queue *q;
	int attempts;

	setup();
	q = create(0, 0);
	idr_destroy(&file.queue_ids);
	assert(!pthread_barrier_init(&fini_entered, NULL, 2));
	assert(!pthread_barrier_init(&fini_resume, NULL, 2));
	pause_fini = true;
	assert(!pthread_create(&first, NULL, release_first ? put_thread : stop_thread, q));
	barrier(&fini_entered); /* First thread is in fini, holding entity_lock. */
	attempts = atomic_load(&lock_attempts);
	assert(!pthread_create(&second, NULL, release_first ? stop_thread : put_thread, q));
	while (atomic_load(&lock_attempts) == attempts)
		sched_yield();
	/* Second has reached the mutex; first still owns it and the queue. */
	assert(atomic_load(&allocations) == 1);
	barrier(&fini_resume);
	assert(!pthread_join(first, NULL));
	assert(!pthread_join(second, NULL));
	pause_fini = false;
	assert(!pthread_barrier_destroy(&fini_entered));
	assert(!pthread_barrier_destroy(&fini_resume));
	finish(1);
}

static void *scheduler_teardown(void *unused)
{
	loonggpu_sched_fini(&dev);
	return NULL;
}

static void timeout_teardown_race(void)
{
	pthread_t thread;

	setup();
	dev.sched[0].work_tdr.running = true;
	assert(!pthread_create(&thread, NULL, scheduler_teardown, NULL));
	assert(!pthread_mutex_lock(&tdr_lock));
	while (!dev.sched[0].work_tdr.disabled)
		assert(!pthread_cond_wait(&tdr_changed, &tdr_lock));
	/* A held timeout callback can still restart/access live scheduler state. */
	assert(dev.sched[0].live && dev.sched[0].work_tdr.running);
	dev.sched[0].work_tdr.running = false;
	assert(!pthread_cond_broadcast(&tdr_changed));
	assert(!pthread_mutex_unlock(&tdr_lock));
	assert(!pthread_join(thread, NULL));
	assert(!dev.sched[0].live && dev.sched[0].work_tdr.disabled);
	finish(0);
	puts("PASS: timeout recovery is drained and disabled before runqueue teardown");
}

int main(void)
{
	struct loonggpu_queue *q[MAX_QUEUES];
	struct drm_file drm_file = { .driver_priv = &file };
	struct drm_loonggpu_queue_destroy destroy = {0};

	alarm(10);
	setup();
	finish(0);
	setup();
	create(0, 0);
	loonggpu_queue_close_all(&file);
	finish(1);

	setup();
	for (unsigned int i = 0; i < MAX_QUEUES; i++)
		q[i] = create(i, 2);
	loonggpu_queue_close_all(&file);
	assert(!atomic_load(&live_entities) && atomic_load(&allocations) == MAX_QUEUES);
	loonggpu_sched_fini(&dev);
	for (unsigned int i = 0; i < MAX_QUEUES; i++) {
		put_job(q[i]);
		put_job(q[i]);
	}
	finish(MAX_QUEUES);

	setup();
	q[0] = create(0, 1);
	assert(!loonggpu_queue_destroy_ioctl(&dev.drm, &destroy, &drm_file));
	assert(q[0]->entity.live); /* Explicit destroy preserves already submitted jobs. */
	assert(loonggpu_queue_destroy_ioctl(&dev.drm, &destroy, &drm_file) == -ENOENT);
	loonggpu_sched_fini(&dev); /* Includes this queue, now outside the file IDR. */
	put_job(q[0]);
	finish(1);

	setup();
	q[0] = create(0, 1);
	loonggpu_sched_fini(&dev);
	loonggpu_queue_close_all(&file); /* Already detached; no dead-rq access. */
	put_job(q[0]);
	finish(1);
	timeout_teardown_race();
	race(false);
	race(true);
	puts("queue lifetime: close, detached handles, late refs, both lock races passed");
	return 0;
}
