// SPDX-License-Identifier: MIT
/* Actual capture lock helpers; logical transaction contents are a host model. */
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <time.h>

struct mutex { pthread_mutex_t raw; };
struct rw_semaphore { pthread_rwlock_t raw; };
struct loonggpu_vm {
	struct mutex bind_admission_lock;
	struct rw_semaphore lock;
	unsigned value;
	bool banned;
};
static struct loonggpu_vm vm, peer;
static pthread_mutex_t control = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static bool attempted, captured, release_capture;
static _Thread_local bool reader;
static _Thread_local unsigned interrupt_stage;
static unsigned observed;
static bool observed_ban;
static void wait_for(bool *flag)
{
	struct timespec deadline;
	assert(!clock_gettime(CLOCK_REALTIME, &deadline)); deadline.tv_sec += 5;
	while (!*flag) assert(!pthread_cond_timedwait(&changed, &control, &deadline));
}
static int mutex_lock_killable(struct mutex *m)
{
	if (interrupt_stage == 1) return -EINTR;
	if (reader && m == &vm.bind_admission_lock) {
		assert(!pthread_mutex_lock(&control));
		attempted = true; assert(!pthread_cond_broadcast(&changed));
		assert(!pthread_mutex_unlock(&control));
	}
	assert(!pthread_mutex_lock(&m->raw)); return 0;
}
static void mutex_unlock(struct mutex *m) { assert(!pthread_mutex_unlock(&m->raw)); }
static int down_read_killable(struct rw_semaphore *lock)
{
	if (interrupt_stage == 2) return -EINTR;
	assert(!pthread_rwlock_rdlock(&lock->raw)); return 0;
}
static void up_read(struct rw_semaphore *lock) { assert(!pthread_rwlock_unlock(&lock->raw)); }
#include "production.inc"
static void *capture(void *unused)
{
	reader = true;
	assert(!loonggpu_vm_lock_capture(&vm));
	observed = vm.value; observed_ban = vm.banned;
	assert(!pthread_mutex_lock(&control));
	captured = true; assert(!pthread_cond_broadcast(&changed));
	wait_for(&release_capture);
	assert(!pthread_mutex_unlock(&control));
	loonggpu_vm_unlock_capture(&vm);
	return NULL;
}
static void init_vm(struct loonggpu_vm *v)
{
	assert(!pthread_mutex_init(&v->bind_admission_lock.raw, NULL));
	assert(!pthread_rwlock_init(&v->lock.raw, NULL));
}
static void unlocked(struct loonggpu_vm *v)
{
	assert(!pthread_mutex_trylock(&v->bind_admission_lock.raw));
	assert(!pthread_rwlock_trywrlock(&v->lock.raw));
	assert(!pthread_rwlock_unlock(&v->lock.raw));
	assert(!pthread_mutex_unlock(&v->bind_admission_lock.raw));
}
int main(void)
{
	init_vm(&vm); init_vm(&peer);
	for (unsigned mode = 0; mode < 3; mode++) {
		pthread_t task;
		attempted = captured = release_capture = false;
		vm.value = 17; vm.banned = false;
		/* Model an unpublished edit with only admission retained during a wait. */
		assert(!pthread_mutex_lock(&vm.bind_admission_lock.raw));
		assert(!pthread_rwlock_wrlock(&vm.lock.raw));
		vm.value = 99;
		assert(!pthread_rwlock_unlock(&vm.lock.raw));
		assert(!pthread_create(&task, NULL, capture, NULL));
		assert(!pthread_mutex_lock(&control)); wait_for(&attempted);
		assert(!captured); assert(!pthread_mutex_unlock(&control));
		/* Reader has not taken VM lock while waiting on transaction admission. */
		assert(!pthread_rwlock_trywrlock(&vm.lock.raw));
		assert(!pthread_rwlock_unlock(&vm.lock.raw));
		assert(!loonggpu_vm_lock_capture(&peer)); loonggpu_vm_unlock_capture(&peer);
		assert(!pthread_rwlock_wrlock(&vm.lock.raw));
		if (mode == 1) vm.value = 17; /* Successful rollback. */
		if (mode == 2) vm.banned = true; /* Failed rollback stays unavailable. */
		assert(!pthread_rwlock_unlock(&vm.lock.raw));
		assert(!pthread_mutex_unlock(&vm.bind_admission_lock.raw));
		assert(!pthread_mutex_lock(&control)); wait_for(&captured);
		assert(observed == (mode == 1 ? 17 : 99) && observed_ban == (mode == 2));
		assert(pthread_mutex_trylock(&vm.bind_admission_lock.raw) == EBUSY);
		assert(pthread_rwlock_trywrlock(&vm.lock.raw) == EBUSY);
		release_capture = true; assert(!pthread_cond_broadcast(&changed));
		assert(!pthread_mutex_unlock(&control));
		assert(!pthread_join(task, NULL)); unlocked(&vm); unlocked(&peer);
	}
	for (interrupt_stage = 1; interrupt_stage < 3; interrupt_stage++) {
		assert(loonggpu_vm_lock_capture(&vm) == -EINTR); unlocked(&vm);
	}
	interrupt_stage = 0;
	assert(!pthread_mutex_destroy(&vm.bind_admission_lock.raw));
	assert(!pthread_rwlock_destroy(&vm.lock.raw));
	assert(!pthread_mutex_destroy(&peer.bind_admission_lock.raw));
	assert(!pthread_rwlock_destroy(&peer.lock.raw));
	puts("PASS: capture waits outside VM lock; commit/rollback/ban visibility, peer progress, full capture exclusion and both interrupted acquisitions unwind");
	return 0;
}
