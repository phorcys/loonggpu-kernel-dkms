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
#define READ_ONCE(x) (x)
#define atomic_read(x) (*(x))
#define WRITE_ONCE(x, v) ((x) = (v))
#define dev_err(...) ((void)0)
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

#define list_for_each_entry(p, head, member) \
	for (p = entry((head)->next, typeof(*p), member); \
	     &p->member != (head); p = entry(p->member.next, typeof(*p), member))
struct kref { atomic_int count; };
static void kref_init(struct kref *ref) { atomic_init(&ref->count, 1); }
static void kref_get(struct kref *ref) { assert(atomic_fetch_add(&ref->count, 1) > 0); }
static void kref_put(struct kref *ref, void (*release)(struct kref *))
{
	int old = atomic_fetch_sub(&ref->count, 1);
	assert(old > 0);
	if (old == 1) release(ref);
}
#define list_first_entry_or_null(head, type, member) \
	(list_empty(head) ? NULL : entry((head)->next, type, member))
struct mutex { pthread_mutex_t native; pthread_t owner; bool held; };
static struct mutex loonggpu_retained_lock = { .native = PTHREAD_MUTEX_INITIALIZER };
static struct list_head loonggpu_retained_devices = {
	&loonggpu_retained_devices, &loonggpu_retained_devices,
};
static struct mutex *registry_lock;
static struct mutex *cleanup_watch;
static atomic_int lock_attempts, cleanup_attempts;
static _Thread_local bool file_lock_held;
static void mutex_init(struct mutex *m)
{
	assert(!pthread_mutex_init(&m->native, NULL));
	m->held = false;
}
static void mutex_lock(struct mutex *m)
{
	if (m == registry_lock || m == cleanup_watch)
		atomic_fetch_add(&lock_attempts, 1);
	if (m == cleanup_watch) atomic_fetch_add(&cleanup_attempts, 1);
	assert(!pthread_mutex_lock(&m->native));
	m->owner = pthread_self();
	m->held = true;
	if (m == registry_lock) file_lock_held = true;
}
static void mutex_unlock(struct mutex *m)
{
	assert(m->held && pthread_equal(m->owner, pthread_self()));
	m->held = false;
	if (m == registry_lock) file_lock_held = false;
	assert(!pthread_mutex_unlock(&m->native));
}
static void mutex_destroy(struct mutex *m)
{
	assert(!m->held);
	assert(!pthread_mutex_destroy(&m->native));
}
#define lockdep_assert_held(m) \
	assert((m)->held && pthread_equal((m)->owner, pthread_self()))

struct idr { bool live; };
static void idr_init(struct idr *idr) { assert(!idr->live); idr->live = true; }
struct drm_device { pthread_rwlock_t gate; atomic_bool unplugged; atomic_int refs; };
struct pci_bus { int domain; unsigned int number; };
struct pci_dev { struct pci_bus *bus; unsigned int devfn; };
static struct pci_bus bus = { .domain = 1, .number = 2 };
static struct pci_dev pdev = { .bus = &bus, .devfn = 3 };
static int pci_domain_nr(struct pci_bus *b) { return b->domain; }
static atomic_int module_refs;
#define THIS_MODULE (&module_refs)
static void __module_get(atomic_int *refs) { assert(*refs > 0); ++*refs; }
static void drm_dev_get(struct drm_device *dev) { assert(dev->refs > 0); ++dev->refs; }
struct loonggpu_ring { bool fence_stopped; int fence_work; };
static int cancelled, quiesced;
static void cancel_delayed_work_sync(int *work) { cancelled++; }
static void loonggpu_ring_fence_fallback_fini(struct loonggpu_ring *ring)
{
	assert(ring->fence_stopped);
	quiesced++;
}
struct drm_file { void *driver_priv; };
struct work_struct { void (*fn)(struct work_struct *); };
struct delayed_work {
	struct work_struct work;
	pthread_mutex_t lock;
	pthread_cond_t changed;
	bool pending, running, disabled;
};
struct workqueue_struct { bool live; };
#define to_delayed_work(w) container_of(w, struct delayed_work, work)
#define WQ_UNBOUND 1
#define WQ_MEM_RECLAIM 2
#define msecs_to_jiffies(ms) (ms)
static bool wq_failure, action_failure;
static int wq_allocated, wq_destroyed;
static atomic_int disable_calls;
static void (*managed_reaper_fini)(struct drm_device *, void *);
static void init_delayed_work(struct delayed_work *d, void (*fn)(struct work_struct *))
{
	*d = (struct delayed_work){.work.fn = fn};
	assert(!pthread_mutex_init(&d->lock, NULL));
	assert(!pthread_cond_init(&d->changed, NULL));
}
#define INIT_DELAYED_WORK(d, fn) init_delayed_work(d, fn)
static struct workqueue_struct *alloc_workqueue(const char *name, int flags, int max_active)
{
	assert(flags == (WQ_UNBOUND | WQ_MEM_RECLAIM) && max_active == 1);
	if (wq_failure) return NULL;
	struct workqueue_struct *q = calloc(1, sizeof(*q));
	assert(q);
	q->live = true;
	wq_allocated++;
	return q;
}
static bool queue_delayed_work(struct workqueue_struct *q, struct delayed_work *d, int delay)
{
	assert(q && q->live && delay == 1000);
	pthread_mutex_lock(&d->lock);
	bool accepted = !d->disabled && !d->pending;
	if (accepted) d->pending = true;
	pthread_mutex_unlock(&d->lock);
	return accepted;
}
static void disable_delayed_work_sync(struct delayed_work *d)
{
	atomic_fetch_add(&disable_calls, 1);
	pthread_mutex_lock(&d->lock);
	d->disabled = true;
	d->pending = false;
	while (d->running) pthread_cond_wait(&d->changed, &d->lock);
	pthread_mutex_unlock(&d->lock);
}
static void destroy_workqueue(struct workqueue_struct *q)
{
	assert(q && q->live);
	q->live = false;
	wq_destroyed++;
	free(q);
}
static int drmm_add_action_or_reset(struct drm_device *drm,
		void (*fn)(struct drm_device *, void *), void *data)
{
	if (action_failure) {
		fn(drm, data);
		return -ENOMEM;
	}
	managed_reaper_fini = fn;
	return 0;
}
struct loonggpu_device {
	struct drm_device drm;
	struct mutex file_lock;
	struct list_head files, retained_link;
	struct pci_dev *pdev;
	atomic_bool dma_retained;
	struct delayed_work retained_work;
	struct workqueue_struct *retained_wq;
	int retained_domain;
	unsigned int retained_bus, retained_devfn;
	struct loonggpu_ring gpipe, cpipe, bpipe, xdma;
	struct { unsigned int leaked; } vmid_mgr;
};
#define to_loonggpu(p) container_of(p, struct loonggpu_device, drm)
#include "file-type.inc"
static struct loonggpu_device adev;
static unsigned int reap_budget;
static atomic_uint reap_calls, release_calls;
static bool pause_reap;
static void module_put(atomic_int *refs)
{
	assert(atomic_fetch_sub(refs, 1) > 0); /* Worker may drop the last retention pin. */
}
static void drm_dev_put(struct drm_device *dev)
{
	assert(atomic_fetch_sub(&dev->refs, 1) > 1);
	release_calls++;
}

static atomic_int allocated, freed, queue_calls, vm_calls, stop_calls, actions;
static bool memory_failure, init_failure, resources_alive, retain_on_close;
static unsigned int action_mask;
static atomic_int readers;
static pthread_mutex_t pause_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t pause_changed = PTHREAD_COND_INITIALIZER;
static bool pause_alloc, pause_close, pause_entered, resume;
static struct loonggpu_fpriv *paused_file;

static void pause_here(bool enabled)
{
	if (!enabled)
		return;
	pthread_mutex_lock(&pause_lock);
	pause_entered = true;
	pthread_cond_broadcast(&pause_changed);
	while (!resume)
		pthread_cond_wait(&pause_changed, &pause_lock);
	pthread_mutex_unlock(&pause_lock);
}
#define GFP_KERNEL 0
static void *kzalloc(size_t size, int flags)
{
	pause_here(pause_alloc);
	if (memory_failure)
		return NULL;
	void *p = calloc(1, size);

	assert(p);
	allocated++;
	return p;
}
static void kfree(void *p) { assert(p); freed++; free(p); }
static int drmm_mutex_init(struct drm_device *dev, struct mutex *m)
{
	mutex_init(m);
	if (init_failure) {
		mutex_destroy(m);
		return -ENOMEM;
	}
	return 0;
}
static bool drm_dev_enter(struct drm_device *dev, int *idx)
{
	assert(dev == &adev.drm);
	pthread_rwlock_rdlock(&dev->gate);
	if (atomic_load(&dev->unplugged)) {
		pthread_rwlock_unlock(&dev->gate);
		return false;
	}
	atomic_fetch_add(&readers, 1);
	*idx = 0;
	return true;
}
static void drm_dev_exit(int idx)
{
	assert(idx == 0 && atomic_fetch_sub(&readers, 1) > 0);
	pthread_rwlock_unlock(&adev.drm.gate);
}
static void loonggpu_vm_reap_retained(struct loonggpu_device *device)
{
	assert(!file_lock_held);
	assert(device == &adev && resources_alive && atomic_load(&readers));
	reap_calls++;
	pause_here(pause_reap);
	mutex_lock(&device->file_lock);
	unsigned int count = reap_budget < device->vmid_mgr.leaked ?
		reap_budget : device->vmid_mgr.leaked;
	device->vmid_mgr.leaked -= count;
	reap_budget -= count;
	mutex_unlock(&device->file_lock);
}
static void loonggpu_queue_close_all(struct loonggpu_fpriv *fpriv)
{
	lockdep_assert_held(&fpriv->cleanup_lock);
	assert(!pthread_mutex_trylock(&adev.file_lock.native));
	assert(!pthread_mutex_unlock(&adev.file_lock.native));
	assert(resources_alive && fpriv->queue_ids.live && fpriv->vm_ids.live);
	pause_here(pause_close && (!paused_file || paused_file == fpriv));
	fpriv->queue_ids.live = false;
	queue_calls++;
}
static void loonggpu_vm_close_all(struct loonggpu_fpriv *fpriv)
{
	lockdep_assert_held(&fpriv->cleanup_lock);
	assert(resources_alive && !fpriv->queue_ids.live && fpriv->vm_ids.live);
	if (retain_on_close) {
		mutex_lock(&adev.file_lock);
		loonggpu_device_retain_dma(fpriv->adev);
		fpriv->adev->vmid_mgr.leaked++;
		mutex_unlock(&adev.file_lock);
	}
	fpriv->vm_ids.live = false;
	vm_calls++;
}
static void loonggpu_vm_bind_stop_all(struct loonggpu_device *device)
{
	assert(!pthread_mutex_trylock(&device->file_lock.native));
	assert(!pthread_mutex_unlock(&device->file_lock.native));
	assert(device == &adev && resources_alive);
	stop_calls++;
}
enum {
	loonggpu_reset_fini_action, loonggpu_display_fini_action,
	loonggpu_dc_hw_fini_action, loonggpu_sched_fini_action,
	loonggpu_hw_fini_action, loonggpu_ih_sw_fini_action,
	loonggpu_ring_fini_action, loonggpu_gart_fini_action,
	loonggpu_vmid_fini_action, loonggpu_mmu_fault_fini_action,
};
static void drmm_release_action(struct drm_device *dev, int action, void *data)
{
	assert(dev == &adev.drm && data == &adev);
	assert(list_empty(&adev.files) && stop_calls == 1);
	assert(adev.retained_work.disabled && !adev.retained_work.running &&
	       !adev.retained_work.pending);
	assert(queue_calls == allocated && vm_calls == allocated);
	assert(!(action_mask & (1u << action)));
	action_mask |= 1u << action;
	resources_alive = false;
	actions++;
}
#include "production.inc"

static void setup(void)
{
	assert(list_empty(&loonggpu_retained_devices));
	memset(&adev, 0, sizeof(adev));
	adev.pdev = &pdev;
	adev.drm.refs = module_refs = 1;
	cancelled = quiesced = 0;
	reap_budget = reap_calls = release_calls = 0;
	pause_reap = false;
	action_mask = 0;
	retain_on_close = false;
	assert(!pthread_rwlock_init(&adev.drm.gate, NULL));
	allocated = freed = queue_calls = vm_calls = stop_calls = actions = 0;
	memory_failure = init_failure = false;
	pause_alloc = pause_close = pause_entered = resume = false;
	atomic_store(&readers, 0);
	atomic_store(&lock_attempts, 0);
	atomic_store(&cleanup_attempts, 0);
	registry_lock = &adev.file_lock;
	cleanup_watch = NULL; paused_file = NULL;
	resources_alive = true;
	wq_failure = action_failure = false;
	wq_allocated = wq_destroyed = 0;
	atomic_store(&disable_calls, 0);
	managed_reaper_fini = NULL;
	assert(!loonggpu_file_init(&adev));
}
static void finish(void)
{
	assert(list_empty(&adev.files) && allocated == freed);
	assert(allocated == queue_calls && allocated == vm_calls);
	assert(!atomic_load(&readers));
	assert(managed_reaper_fini);
	managed_reaper_fini(&adev.drm, &adev);
	assert(!adev.retained_wq && wq_allocated == wq_destroyed);
	pthread_cond_destroy(&adev.retained_work.changed);
	pthread_mutex_destroy(&adev.retained_work.lock);
	mutex_destroy(&adev.file_lock);
	pthread_rwlock_destroy(&adev.drm.gate);
}
static void *remove_device(void *unused)
{
	atomic_store(&adev.drm.unplugged, true);
	pthread_rwlock_wrlock(&adev.drm.gate);
	pthread_rwlock_unlock(&adev.drm.gate);
	loonggpu_drm_teardown(&adev);
	return NULL;
}
static void *close_file(void *file)
{
	loonggpu_postclose(&adev.drm, file);
	return NULL;
}
static void *open_file(void *file)
{
	assert(!loonggpu_open(&adev.drm, file));
	return NULL;
}
static void wait_pause(void)
{
	pthread_mutex_lock(&pause_lock);
	while (!pause_entered)
		pthread_cond_wait(&pause_changed, &pause_lock);
	pthread_mutex_unlock(&pause_lock);
}
static void release_pause(void)
{
	pthread_mutex_lock(&pause_lock);
	resume = true;
	pthread_cond_broadcast(&pause_changed);
	pthread_mutex_unlock(&pause_lock);
}

static void failure_and_order(void)
{
	struct drm_file files[3] = {0}, rejected = {0};

	setup();
	memory_failure = true;
	assert(loonggpu_open(&adev.drm, &rejected) == -ENOMEM);
	assert(!rejected.driver_priv && !atomic_load(&readers));
	memory_failure = false;
	for (unsigned int i = 0; i < 3; i++)
		assert(!loonggpu_open(&adev.drm, &files[i]));
	loonggpu_postclose(&adev.drm, &files[0]);
	assert(freed == 1 && queue_calls == 1 && vm_calls == 1);
	remove_device(NULL);
	assert(actions == 10 && queue_calls == 3 && freed == 1);
	assert(loonggpu_open(&adev.drm, &rejected) == -ENODEV);
	for (unsigned int i = 0; i < 3; i++)
		loonggpu_postclose(&adev.drm, &files[i]);
	finish();
	puts("PASS: open failure, normal close, removal drain and late close");
}
static void close_remove_race(bool close_first)
{
	struct drm_file file = {0};
	pthread_t first, second;

	setup();
	assert(!loonggpu_open(&adev.drm, &file));
	pause_close = true;
	cleanup_watch = &((struct loonggpu_fpriv *)file.driver_priv)->cleanup_lock;
	assert(!pthread_create(&first, NULL, close_first ? close_file : remove_device,
			       close_first ? &file : NULL));
	wait_pause();
	int attempts = atomic_load(&cleanup_attempts);

	assert(!pthread_create(&second, NULL, close_first ? remove_device : close_file,
			       close_first ? NULL : &file));
	while (atomic_load(&cleanup_attempts) < attempts + 1) sched_yield();
	assert(atomic_load(&((struct loonggpu_fpriv *)file.driver_priv)->refcount.count) == 2);
	/* Both contenders reached the same per-file cleanup lock; cleanup cannot be duplicated. */
	assert(!queue_calls && !freed && resources_alive);
	release_pause();
	assert(!pthread_join(first, NULL) && !pthread_join(second, NULL));
	assert(actions == 10 && stop_calls == 1);
	finish();
	puts("PASS: close/removal contention; one owner, no late hardware use");
}
static void independent_file_progress(void)
{
	struct drm_file first = {0}, other = {0};
	pthread_t closer;

	setup();
	assert(!loonggpu_open(&adev.drm, &first));
	paused_file = first.driver_priv; pause_close = true;
	assert(!pthread_create(&closer, NULL, close_file, &first));
	wait_pause();
	assert(!queue_calls && !vm_calls && !freed);
	/* A different file can be opened, cleaned and freed while the first
	 * file's queue teardown is stopped, using the same device registry. */
	assert(!loonggpu_open(&adev.drm, &other));
	loonggpu_postclose(&adev.drm, &other);
	assert(queue_calls == 1 && vm_calls == 1 && freed == 1);
	assert(first.driver_priv == paused_file && !list_empty(&adev.files));
	release_pause(); assert(!pthread_join(closer, NULL));
	assert(queue_calls == 2 && vm_calls == 2 && freed == 2 && !first.driver_priv);
	remove_device(NULL); finish();
	puts("PASS: paused file cleanup permits independent file open/close and exact final reference release");
}
static void open_remove_race(void)
{
	struct drm_file file = {0};
	pthread_t opener, remover;

	setup();
	pause_alloc = true;
	assert(!pthread_create(&opener, NULL, open_file, &file));
	wait_pause();
	assert(atomic_load(&readers) == 1);
	assert(!pthread_create(&remover, NULL, remove_device, NULL));
	while (!atomic_load(&adev.drm.unplugged))
		sched_yield();
	assert(!stop_calls && !actions);
	release_pause();
	assert(!pthread_join(opener, NULL) && !pthread_join(remover, NULL));
	assert(file.driver_priv && !freed && queue_calls == 1 && actions == 10);
	loonggpu_postclose(&adev.drm, &file);
	finish();
	puts("PASS: unplug waits for an admitted open to publish its registered file");
}
static void *retain_device(void *unused)
{
	loonggpu_device_retain_dma(&adev);
	return NULL;
}

static void retained_lifetime(bool close_first)
{
	struct drm_file file = {0};
	pthread_t workers[8];
	struct pci_bus same_bus = bus, other_bus = bus;
	struct pci_dev replacement = { .bus = &same_bus, .devfn = pdev.devfn };
	struct pci_dev other = replacement;

	setup();
	assert(!loonggpu_device_check_reprobe(&pdev));
	assert(!loonggpu_open(&adev.drm, &file));
	retain_on_close = true;
	if (close_first) {
		loonggpu_postclose(&adev.drm, &file);
		for (unsigned int i = 0; i < 8; i++)
			assert(!pthread_create(&workers[i], NULL, retain_device, NULL));
		for (unsigned int i = 0; i < 8; i++)
			assert(!pthread_join(workers[i], NULL));
		assert(adev.dma_retained && module_refs == 2 && adev.drm.refs == 2);
	}
	/* A different PCI object in the same domain/bus/function is still blocked. */
	assert(loonggpu_device_check_reprobe(&replacement) == (close_first ? -EBUSY : 0));
	other.devfn++;
	assert(!loonggpu_device_check_reprobe(&other));
	other = replacement;
	other.bus = &other_bus;
	other_bus.number++;
	assert(!loonggpu_device_check_reprobe(&other));
	other_bus = bus;
	other_bus.domain++;
	assert(!loonggpu_device_check_reprobe(&other));

	retain_on_close = true;
	remove_device(NULL);
	assert(adev.dma_retained && module_refs == 2 && adev.drm.refs == 2);
	assert(actions == 6 && cancelled == 4 && quiesced == 4);
	assert(action_mask == (((1u << 5) - 1) | (1u << loonggpu_mmu_fault_fini_action)));
	loonggpu_postclose(&adev.drm, &file);
	/* Last file/probe references disappear; retained owners survive. */
	assert(--module_refs == 1 && --adev.drm.refs == 1);
	assert(loonggpu_device_check_reprobe(&replacement) == -EBUSY);
	finish();
	puts("PASS: retained ownership, work drain, backing preservation and reprobe exclusion");
	/* Failed retirement still has no proven reset/DMA recovery route. */
	list_del_init(&adev.retained_link);
	module_refs = adev.drm.refs = 0;
}

static void *reap_device(void *unused)
{
	int idx;
	assert(drm_dev_enter(&adev.drm, &idx));
	loonggpu_device_reap_retained(&adev);
	drm_dev_exit(idx);
	return NULL;
}
static void retained_release_cases(void)
{
	struct drm_file file = {0};
	setup();
	assert(!loonggpu_open(&adev.drm, &file));
	reap_device(NULL);
	assert(!reap_calls && !release_calls);
	loonggpu_device_retain_dma(&adev);
	adev.vmid_mgr.leaked = 3;
	reap_device(NULL); /* No VM has become eligible. */
	assert(adev.dma_retained && module_refs == 2 && adev.drm.refs == 2);
	reap_budget = 1;
	reap_device(NULL);
	assert(adev.vmid_mgr.leaked == 2 && !release_calls);
	assert(loonggpu_device_check_reprobe(&pdev) == -EBUSY);
	reap_budget = 2;
	reap_device(NULL);
	assert(!adev.dma_retained && !adev.vmid_mgr.leaked && release_calls == 1);
	assert(module_refs == 1 && adev.drm.refs == 1 && !loonggpu_device_check_reprobe(&pdev));
	reap_device(NULL);
	assert(release_calls == 1);
	/* A later orphan must acquire fresh device/module ownership. */
	loonggpu_device_retain_dma(&adev);
	adev.vmid_mgr.leaked = reap_budget = 1;
	assert(module_refs == 2 && adev.drm.refs == 2);
	reap_device(NULL);
	assert(release_calls == 2 && module_refs == 1 && adev.drm.refs == 1);
	loonggpu_postclose(&adev.drm, &file);
	remove_device(NULL);
	assert(actions == 10);
	finish();
	puts("PASS: retained device/module ownership releases once only after all orphans retire and can be reacquired");
}
static void retained_reap_races(void)
{
	for (unsigned race = 0; race < 3; race++) {
		struct drm_file file = {0}, other = {0};
		pthread_t reaper, contender;
		setup();
		assert(!loonggpu_open(&adev.drm, &file));
		if (race == 2) assert(!loonggpu_open(&adev.drm, &other));
		loonggpu_device_retain_dma(&adev);
		adev.vmid_mgr.leaked = reap_budget = 1;
		pause_reap = true;
		assert(!pthread_create(&reaper, NULL, reap_device, NULL));
		wait_pause();
		if (race == 0) {
			assert(!pthread_create(&contender, NULL, reap_device, NULL));
			while (atomic_load(&reap_calls) != 2) sched_yield();
		} else if (race == 1) {
			assert(!pthread_create(&contender, NULL, remove_device, NULL));
			while (!atomic_load(&adev.drm.unplugged)) sched_yield();
			assert(!actions && atomic_load(&readers) == 1);
		} else {
			retain_on_close = true;
			assert(!pthread_create(&contender, NULL, close_file, &other));
			assert(!pthread_join(contender, NULL));
			assert(vm_calls == 1 && freed == 1 && !release_calls);
		}
		release_pause();
		assert(!pthread_join(reaper, NULL));
		if (race != 2) assert(!pthread_join(contender, NULL));
		assert(release_calls == (race != 2));
		pause_reap = false;
		if (race == 2) {
			assert(adev.dma_retained && adev.vmid_mgr.leaked == 1);
			assert(module_refs == 2 && adev.drm.refs == 2);
			retain_on_close = false;
			reap_budget = 1;
			reap_device(NULL);
		}
		assert(!adev.dma_retained && module_refs == 1 && adev.drm.refs == 1);
		loonggpu_postclose(&adev.drm, &file);
		if (race != 1) remove_device(NULL);
		assert(actions == 10 && !loonggpu_device_check_reprobe(&pdev));
		finish();
	}
	puts("PASS: concurrent reapers and independent close preserve ownership; unplug drains admitted reaper before hardware teardown");
}

static bool pause_worker_tail;
static void *run_reaper_work(void *unused)
{
	struct delayed_work *d = &adev.retained_work;
	pthread_mutex_lock(&d->lock);
	assert(d->pending && !d->running && !d->disabled);
	d->pending = false;
	d->running = true;
	pthread_mutex_unlock(&d->lock);
	d->work.fn(&d->work);
	/* The SRCU reader has ended, but code still runs in the work callback.
	 * Removal must wait for workqueue completion before binding teardown. */
	pause_here(pause_worker_tail);
	pthread_mutex_lock(&d->lock);
	d->running = false;
	pthread_cond_broadcast(&d->changed);
	pthread_mutex_unlock(&d->lock);
	return NULL;
}
static void retained_worker_progress(void)
{
	struct drm_file file = {0};
	setup();
	assert(!loonggpu_open(&adev.drm, &file));
	retain_on_close = true;
	loonggpu_postclose(&adev.drm, &file);
	assert(list_empty(&adev.files) && adev.retained_work.pending);
	module_refs--; /* Last file pin gone: only retention pins module code. */
	assert(module_refs == 1);
	run_reaper_work(NULL); /* Still pending or error: keep ownership and retry. */
	assert(adev.retained_work.pending && adev.dma_retained && !release_calls);
	reap_budget = 1; /* Normal retirement becomes possible, without VM_CREATE. */
	run_reaper_work(NULL);
	assert(!adev.retained_work.pending && !adev.dma_retained && !module_refs);
	assert(release_calls == 1 && adev.drm.refs == 1);
	assert(!loonggpu_device_check_reprobe(&pdev));
	remove_device(NULL);
	finish();
	puts("PASS: last-file orphan retries without VM_CREATE and releases only after normal retirement; PCI binding outlives final module pin");
}
static void retained_worker_remove(void)
{
	for (unsigned int tail = 0; tail < 2; tail++) {
		pthread_t worker, remover;
		setup();
		loonggpu_device_retain_dma(&adev);
		adev.vmid_mgr.leaked = reap_budget = 1;
		pause_reap = !tail;
		pause_worker_tail = tail;
		assert(!pthread_create(&worker, NULL, run_reaper_work, NULL));
		wait_pause();
		assert(!pthread_create(&remover, NULL, remove_device, NULL));
		if (tail) {
			while (!atomic_load(&disable_calls)) sched_yield();
			assert(!atomic_load(&readers));
		} else {
			while (!atomic_load(&adev.drm.unplugged)) sched_yield();
			assert(atomic_load(&readers) == 1);
		}
		assert(!actions && resources_alive);
		release_pause();
		assert(!pthread_join(worker, NULL) && !pthread_join(remover, NULL));
		assert(actions == 10 && !adev.dma_retained && release_calls == 1);
		assert(!queue_delayed_work(adev.retained_wq, &adev.retained_work, 1000));
		pause_worker_tail = pause_reap = false;
		finish();
	}
	/* Work queued before unplug but not started must not enter retirement. */
	setup();
	loonggpu_device_retain_dma(&adev);
	adev.vmid_mgr.leaked = 1;
	atomic_store(&adev.drm.unplugged, true);
	run_reaper_work(NULL);
	assert(!reap_calls && !adev.retained_work.pending && adev.dma_retained);
	remove_device(NULL);
	/* Retaining during removal cannot restart the disabled work. */
	loonggpu_device_retain_dma(&adev);
	assert(!adev.retained_work.pending && adev.dma_retained);
	finish();
	list_del_init(&adev.retained_link);
	module_refs = adev.drm.refs = 0;
	puts("PASS: unplug rejects unstarted retirement, waits for SRCU and work tail, and prevents all late requeue");
}
static void retained_worker_close(void)
{
	struct drm_file file = {0};
	pthread_t worker, closer;
	setup();
	assert(!loonggpu_open(&adev.drm, &file));
	loonggpu_device_retain_dma(&adev);
	adev.vmid_mgr.leaked = reap_budget = 1;
	pause_reap = retain_on_close = true;
	assert(!pthread_create(&worker, NULL, run_reaper_work, NULL));
	wait_pause();
	assert(!pthread_create(&closer, NULL, close_file, &file));
	assert(!pthread_join(closer, NULL));
	assert(vm_calls == 1 && freed == 1 && !release_calls);
	release_pause();
	assert(!pthread_join(worker, NULL));
	assert(adev.dma_retained && adev.vmid_mgr.leaked == 1);
	assert(adev.retained_work.pending && release_calls == 0);
	assert(module_refs == 2 && adev.drm.refs == 2);
	pause_reap = retain_on_close = false;
	reap_budget = 1;
	run_reaper_work(NULL);
	assert(!adev.dma_retained && !adev.retained_work.pending && release_calls == 1);
	assert(module_refs == 1 && adev.drm.refs == 1);
	remove_device(NULL);
	finish();
	puts("PASS: close publishing a new orphan during worker retirement preserves its new reference pair and delayed retry");
}
static void reaper_init_failures(void)
{
	for (unsigned int action = 0; action < 2; action++) {
		memset(&adev, 0, sizeof(adev));
		init_failure = false;
		wq_failure = !action;
		action_failure = action;
		wq_allocated = wq_destroyed = 0;
		assert(loonggpu_file_init(&adev) == -ENOMEM);
		assert(!adev.retained_wq && wq_allocated == wq_destroyed);
		pthread_cond_destroy(&adev.retained_work.changed);
		pthread_mutex_destroy(&adev.retained_work.lock);
		mutex_destroy(&adev.file_lock);
	}
	wq_failure = action_failure = false;
	puts("PASS: reaper workqueue and managed-action allocation failures unwind before publication");
}

int main(void)
{
	alarm(15);
	independent_file_progress();
	retained_worker_progress();
	retained_worker_remove();
	retained_worker_close();
	reaper_init_failures();
	retained_release_cases();
	retained_reap_races();
	init_failure = true;
	assert(loonggpu_file_init(&adev) == -ENOMEM);
	failure_and_order();
	close_remove_race(true);
	close_remove_race(false);
	open_remove_race();
	retained_lifetime(true);
	retained_lifetime(false);
	return 0;
}
