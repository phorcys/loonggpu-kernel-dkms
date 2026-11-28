// SPDX-License-Identifier: MIT
/* Real task exclusion; hardware retirement and IDR storage are modeled. */
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

struct mutex { pthread_mutex_t raw; };
struct drm_gpuvm { atomic_int refs; };
struct loonggpu_device { unsigned int vmid_mgr; };
struct loonggpu_vm {
	struct drm_gpuvm gpuvm;
	struct loonggpu_device *adev;
	struct mutex pt_lock, bind_admission_lock;
	atomic_bool banned, draining;
	atomic_int ticket_count;
	bool mq_claimed;
	unsigned int mq_users;
	unsigned int id, vmid;
	atomic_int unmaps, unregisters, releases;
};
struct idr { struct loonggpu_vm *slots[2]; };
struct loonggpu_fpriv { struct mutex vm_lock; struct idr vm_ids; };
struct drm_file { struct loonggpu_fpriv *driver_priv; };
struct drm_device { int unused; };
struct drm_loonggpu_vm_destroy { unsigned int vm_id, pad; unsigned long long extensions; };
#define atomic_read(x) atomic_load(x)
#define WRITE_ONCE(x, y) atomic_store(&(x), (y))
#define msecs_to_jiffies(x) (x)
#define LOONGGPU_VM_TICKET_WAIT_MS 2000
#define dev_err(...) ((void)0)

static pthread_mutex_t control = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static bool entered, release_first, attempted, hold_second, release_second;
static int first_error;
/* 0: withdrawal (existing cases), 1: idle's VM lock, 2: PT ban lock. */
static unsigned int pause_stage;
static bool idle_busy;
static void pause_gate(unsigned int stage);
static _Thread_local bool second_task;
static struct loonggpu_device dev;
static struct loonggpu_vm first, other, replacement;
static struct loonggpu_fpriv fpriv;
static atomic_int frees;

static void wait_for(bool *flag)
{
	struct timespec deadline;
	assert(!clock_gettime(CLOCK_REALTIME, &deadline));
	deadline.tv_sec += 5;
	while (!*flag) assert(!pthread_cond_timedwait(&changed, &control, &deadline));
}
static void mutex_lock(struct mutex *m)
{
	if (m == &first.pt_lock) pause_gate(2);
	if (m == &first.bind_admission_lock && second_task) {
		assert(!pthread_mutex_lock(&control));
		attempted = true;
		assert(!pthread_cond_broadcast(&changed));
		if (hold_second) wait_for(&release_second);
		assert(!pthread_mutex_unlock(&control));
	}
	assert(!pthread_mutex_lock(&m->raw));
}
static void mutex_unlock(struct mutex *m) { assert(!pthread_mutex_unlock(&m->raw)); }
static struct loonggpu_vm *idr_find(struct idr *ids, unsigned int id)
{
	assert(id < 2);
	return ids->slots[id];
}
static void idr_remove(struct idr *ids, unsigned int id)
{
	assert(id < 2 && ids->slots[id]);
	ids->slots[id] = NULL;
}
static struct drm_gpuvm *drm_gpuvm_get(struct drm_gpuvm *gpuvm)
{
	assert(atomic_fetch_add(&gpuvm->refs, 1) > 0);
	return gpuvm;
}
static void drm_gpuvm_put(struct drm_gpuvm *gpuvm)
{
	int refs = atomic_fetch_sub(&gpuvm->refs, 1);
	assert(refs > 0);
	if (refs == 1) {
		struct loonggpu_vm *vm = (void *)gpuvm;
		/* Final release must follow the last access to the serialization lock. */
		assert(!pthread_mutex_trylock(&vm->bind_admission_lock.raw));
		assert(!pthread_mutex_unlock(&vm->bind_admission_lock.raw));
		atomic_fetch_add(&vm->releases, 1);
	}
}
static void pause_gate(unsigned int stage)
{
	/* The caller must not carry the IDR mutex into either per-VM lock. */
	assert(!pthread_mutex_trylock(&fpriv.vm_lock.raw));
	assert(!pthread_mutex_unlock(&fpriv.vm_lock.raw));
	if (stage != pause_stage || second_task) return;
	assert(!pthread_mutex_lock(&control));
	entered = true;
	assert(!pthread_cond_broadcast(&changed));
	wait_for(&release_first);
	assert(!pthread_mutex_unlock(&control));
}
static void loonggpu_vm_begin_drain(struct loonggpu_vm *vm)
{
	atomic_store(&vm->draining, true);
}
static void loonggpu_vm_drain_error(struct loonggpu_vm *vm, int err) {}
static int retire_error;
static int loonggpu_cpipe_retire(struct loonggpu_vm *vm)
{
	assert(!vm->mq_users && vm->mq_claimed);
	if (!retire_error)
		vm->mq_claimed = false;
	return retire_error;
}
static bool loonggpu_vm_idle(struct loonggpu_vm *vm)
{
	if (vm == &first) pause_gate(1);
	return !idle_busy;
}
static int loonggpu_vm_wait_idle(struct loonggpu_vm *vm) { return 0; }
static int loonggpu_vm_wait_tickets(struct loonggpu_vm *vm, unsigned int timeout) { return 0; }
static int loonggpu_vm_bind_drain(struct loonggpu_vm *vm) { return 0; }
static int loonggpu_vm_unmap_all(struct loonggpu_vm *vm)
{
	/* Collection access must remain available throughout slow withdrawal. */
	assert(!pthread_mutex_trylock(&fpriv.vm_lock.raw));
	assert(!pthread_mutex_unlock(&fpriv.vm_lock.raw));
	assert(atomic_load(&vm->banned));
	int count = atomic_fetch_add(&vm->unmaps, 1);
	if (vm != &first || count || pause_stage) return 0;
	assert(!pthread_mutex_lock(&control));
	entered = true;
	assert(!pthread_cond_broadcast(&changed));
	wait_for(&release_first);
	assert(!pthread_mutex_unlock(&control));
	return first_error;
}
static void loonggpu_vm_unregister_vmid(struct loonggpu_device *adev, struct loonggpu_vm *vm)
{
	assert(atomic_fetch_add(&vm->unregisters, 1) == 0);
}
static void loonggpu_vmid_free(unsigned int *mgr, unsigned int vmid) { atomic_fetch_add(&frees, 1); }
#include "production.inc"

struct invocation { struct drm_file file; unsigned int id; bool second; int result; };
static void *destroy_thread(void *data)
{
	struct invocation *call = data;
	struct drm_loonggpu_vm_destroy args = {.vm_id = call->id};
	second_task = call->second;
	call->result = loonggpu_vm_destroy_ioctl(NULL, &args, &call->file);
	return NULL;
}
static void init_vm(struct loonggpu_vm *vm, unsigned int id)
{
	memset(vm, 0, sizeof(*vm));
	vm->id = id; vm->vmid = id + 1; vm->adev = &dev;
	atomic_init(&vm->gpuvm.refs, 1);
	assert(!pthread_mutex_init(&vm->pt_lock.raw, NULL));
	assert(!pthread_mutex_init(&vm->bind_admission_lock.raw, NULL));
}
static void fini_vm(struct loonggpu_vm *vm)
{
	assert(!atomic_load(&vm->gpuvm.refs) && atomic_load(&vm->releases) == 1);
	assert(!pthread_mutex_destroy(&vm->pt_lock.raw));
	assert(!pthread_mutex_destroy(&vm->bind_admission_lock.raw));
}
static void exercise(unsigned int mode)
{
	/* Success, retry after withdrawal failure, and reuse of the numeric ID. */
	entered = release_first = attempted = release_second = false;
	hold_second = mode == 2; first_error = mode == 1 ? -EIO : 0;
	atomic_store(&frees, 0);
	init_vm(&first, 0); init_vm(&other, 1); init_vm(&replacement, 0);
	assert(!pthread_mutex_init(&fpriv.vm_lock.raw, NULL));
	fpriv.vm_ids = (struct idr){.slots = {&first, &other}};
	struct invocation a = {.file = {&fpriv}, .id = 0};
	struct invocation b = {.file = {&fpriv}, .id = 0, .second = true};
	struct invocation c = {.file = {&fpriv}, .id = 1};
	pthread_t t1, t2;
	assert(!pthread_create(&t1, NULL, destroy_thread, &a));
	assert(!pthread_mutex_lock(&control)); wait_for(&entered);
	assert(!pthread_mutex_unlock(&control));
	assert(!pthread_create(&t2, NULL, destroy_thread, &b));
	assert(!pthread_mutex_lock(&control)); wait_for(&attempted);
	assert(!pthread_mutex_unlock(&control));

	/* A second VM completes on the same file while the first is stopped. */
	destroy_thread(&c);
	assert(c.result == 0 && atomic_load(&other.releases) == 1);
	assert(atomic_load(&first.unmaps) == 1 && atomic_load(&first.gpuvm.refs) == 3);
	assert(!pthread_mutex_trylock(&fpriv.vm_lock.raw));
	assert(fpriv.vm_ids.slots[0] == &first && !fpriv.vm_ids.slots[1]);
	assert(!pthread_mutex_unlock(&fpriv.vm_lock.raw));
	assert(!pthread_mutex_lock(&control)); release_first = true;
	assert(!pthread_cond_broadcast(&changed)); assert(!pthread_mutex_unlock(&control));
	assert(!pthread_join(t1, NULL));
	assert(a.result == first_error);
	if (mode == 2) {
		/* The old lookup reference protects the old VM, not this new IDR owner. */
		mutex_lock(&fpriv.vm_lock);
		assert(!fpriv.vm_ids.slots[0]); fpriv.vm_ids.slots[0] = &replacement;
		mutex_unlock(&fpriv.vm_lock);
		assert(!pthread_mutex_lock(&control)); release_second = true;
		assert(!pthread_cond_broadcast(&changed)); assert(!pthread_mutex_unlock(&control));
	}
	assert(!pthread_join(t2, NULL));
	assert(b.result == (mode == 1 ? 0 : -ENOENT));
	assert(atomic_load(&first.unmaps) == (mode == 1 ? 2 : 1));
	assert(atomic_load(&first.unregisters) == 1 && atomic_load(&frees) == 2);
	assert(fpriv.vm_ids.slots[0] == (mode == 2 ? &replacement : NULL));
	assert(!atomic_load(&replacement.banned) && !atomic_load(&replacement.unmaps));
	if (mode == 2) {
		struct invocation d = {.file = {&fpriv}, .id = 0};
		destroy_thread(&d); assert(!d.result);
	} else drm_gpuvm_put(&replacement.gpuvm);
	fini_vm(&first); fini_vm(&other); fini_vm(&replacement);
	assert(!pthread_mutex_destroy(&fpriv.vm_lock.raw));
}
static void exercise_initial_gate(unsigned int stage, bool reuse)
{
	entered = release_first = false;
	pause_stage = stage;
	atomic_store(&frees, 0);
	init_vm(&first, 0); init_vm(&other, 1); init_vm(&replacement, 0);
	assert(!pthread_mutex_init(&fpriv.vm_lock.raw, NULL));
	fpriv.vm_ids = (struct idr){.slots = {&first, &other}};
	struct invocation a = {.file = {&fpriv}, .id = 0};
	struct invocation c = {.file = {&fpriv}, .id = 1};
	pthread_t t;
	assert(!pthread_create(&t, NULL, destroy_thread, &a));
	assert(!pthread_mutex_lock(&control)); wait_for(&entered);
	assert(!pthread_mutex_unlock(&control));
	assert(atomic_load(&first.gpuvm.refs) == 2);
	/* First caller is paused in its initial per-VM lock acquisition. */
	destroy_thread(&c); assert(!c.result);
	if (reuse) {
		struct invocation b = {.file = {&fpriv}, .id = 0, .second = true};
		destroy_thread(&b); assert(!b.result);
		assert(atomic_load(&first.gpuvm.refs) == 1);
		mutex_lock(&fpriv.vm_lock);
		assert(!fpriv.vm_ids.slots[0]); fpriv.vm_ids.slots[0] = &replacement;
		mutex_unlock(&fpriv.vm_lock);
	}
	assert(!pthread_mutex_lock(&control)); release_first = true;
	assert(!pthread_cond_broadcast(&changed)); assert(!pthread_mutex_unlock(&control));
	assert(!pthread_join(t, NULL));
	assert(a.result == (reuse ? -ENOENT : 0));
	assert(atomic_load(&first.unmaps) == 1 && atomic_load(&first.unregisters) == 1);
	assert(atomic_load(&frees) == 2);
	assert(!atomic_load(&replacement.banned) && !atomic_load(&replacement.unmaps));
	if (reuse) {
		struct invocation d = {.file = {&fpriv}, .id = 0};
		destroy_thread(&d); assert(!d.result);
	} else drm_gpuvm_put(&replacement.gpuvm);
	fini_vm(&first); fini_vm(&other); fini_vm(&replacement);
	assert(!pthread_mutex_destroy(&fpriv.vm_lock.raw));
}
static void exercise_busy_lookup(void)
{
	pause_stage = 0; idle_busy = true;
	init_vm(&first, 0);
	assert(!pthread_mutex_init(&fpriv.vm_lock.raw, NULL));
	fpriv.vm_ids = (struct idr){.slots = {&first, NULL}};
	struct invocation a = {.file = {&fpriv}, .id = 0};
	destroy_thread(&a);
	assert(a.result == -EBUSY && atomic_load(&first.gpuvm.refs) == 1);
	assert(!atomic_load(&first.banned) && !atomic_load(&first.unmaps));
	assert(fpriv.vm_ids.slots[0] == &first);
	drm_gpuvm_put(&first.gpuvm); fini_vm(&first);
	assert(!pthread_mutex_destroy(&fpriv.vm_lock.raw));
	idle_busy = false;
}
static void exercise_native_owner(void)
{
	pause_stage = 0;
	init_vm(&first, 0);
	assert(!pthread_mutex_init(&fpriv.vm_lock.raw, NULL));
	fpriv.vm_ids = (struct idr){.slots = {&first, NULL}};
	struct invocation a = {.file = {&fpriv}, .id = 0};

	/* A descheduled VM still owns its logical queues and private MQ. */
	first.mq_users = 2;
	destroy_thread(&a);
	assert(a.result == -EBUSY && !first.draining && !first.banned && !first.unmaps);
	assert(fpriv.vm_ids.slots[0] == &first && first.gpuvm.refs == 1);

	first.mq_claimed = true;
	destroy_thread(&a);
	assert(a.result == -EBUSY && !first.draining && !first.banned && !first.unmaps);
	assert(fpriv.vm_ids.slots[0] == &first && first.gpuvm.refs == 1);

	/* Last close kept an unconfirmed firmware owner. */
	first.mq_users = 0;
	retire_error = -EIO;
	destroy_thread(&a);
	assert(a.result == -EBUSY && first.mq_claimed && !first.draining && !first.unmaps);
	assert(fpriv.vm_ids.slots[0] == &first && first.gpuvm.refs == 1);

	retire_error = 0;
	destroy_thread(&a);
	assert(!a.result && !first.mq_claimed && first.unmaps == 1 && first.unregisters == 1);
	fini_vm(&first);
	assert(!pthread_mutex_destroy(&fpriv.vm_lock.raw));
}
int main(void)
{
	for (unsigned int mode = 0; mode < 3; mode++) exercise(mode);
	for (unsigned int stage = 1; stage <= 2; stage++)
		for (unsigned int reuse = 0; reuse < 2; reuse++)
			exercise_initial_gate(stage, reuse);
	exercise_busy_lookup();
	exercise_native_owner();
	puts("PASS: real pthread destroy serialization, independent same-file VM progress, withdrawal retry, ID reuse and native owner exclusion");
	return 0;
}
