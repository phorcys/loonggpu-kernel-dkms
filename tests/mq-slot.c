// SPDX-License-Identifier: MIT
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <errno.h>
#include <stdio.h>

typedef uint32_t u32;
typedef uint64_t u64;
#include "gpu/loonggpu_cpipe.h"

struct loonggpu_fence { int unused; };
struct dma_fence { int status; };
struct loonggpu_device {
	int mq_slot_state, vmid_gen;
	unsigned int max_queues, recoveries;
	struct loonggpu_vm *vmid_vm[4];
	bool vmid_lock, mq_faulted, cpipe_control_lock;
};
struct loonggpu_vm {
	struct loonggpu_device *adev;
	bool bind_admission_lock, lock, pt_lock;
	bool mq_claimed, mq_mapped, mq_parked, mq_cpu, banned;
	unsigned int mq_users;
	u32 pasid;
	struct dma_fence *last_use[1];
	int mq_epoch, gpuvm;
};
#define LOONGGPU_RING_CPIPE 0
#define LOONGGPU_UNMAP_FILTER_BY_PASID 3
#define LOONGGPU_VM_STATE_LIVE 0
#define LOONGGPU_VM_DEAD_RETIREMENT 1
#define LOONGGPU_VM_UPDATE_ALLOC 2
#define msecs_to_jiffies(ms) (ms)
#define time_after_eq(a, b) ((long)((a) - (b)) >= 0)
#define lockdep_assert_held(p) assert(*(p))
#define kfree free
#define WARN_ON_ONCE(p) (p)
static unsigned long jiffies;
static int map_error, unmap_error, reset_error;
static unsigned int unmaps, clears, confirmations;
static int confirmation_error;
#define WRITE_ONCE(p,v) ((p) = (v))
#define READ_ONCE(p) (p)
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define spin_lock_irqsave(p,f) do { (f) = 0; mutex_lock(p); } while (0)
#define spin_unlock_irqrestore(p,f) do { (void)(f); mutex_unlock(p); } while (0)
static void drm_gpuvm_get(int *refs) { ++*refs; }
static void drm_gpuvm_put(int *refs) { assert(*refs > 0); --*refs; }
static void mutex_lock(bool *p) { assert(!*p); *p = true; }
static void mutex_unlock(bool *p) { assert(*p); *p = false; }
static bool mutex_trylock(bool *p) { if (*p) return false; *p = true; return true; }
#define down_write_trylock mutex_trylock
#define loonggpu_reset_read_trylock loonggpu_reset_read_lock
#define down_write mutex_lock
#define up_write mutex_unlock
static int atomic_read(const int *p) { return *p; }
static void atomic_set(int *p, int v) { *p = v; }
static int atomic_cmpxchg(int *p, int old, int new)
{
	int v = *p;
	if (v == old)
		*p = new;
	return v;
}
static void usleep_range(int a, int b) { (void)a; (void)b; jiffies++; }
static int loonggpu_reset_read_lock(struct loonggpu_device *d) { (void)d; return reset_error; }
static void loonggpu_reset_read_unlock(struct loonggpu_device *d) { (void)d; }
static unsigned int admission_busy, recovery_waits;
static int recovery_result;
static int loonggpu_reset_admission_trylock(struct loonggpu_device *d)
{
	if (admission_busy) {
		--admission_busy;
		return -EAGAIN;
	}
	return loonggpu_reset_read_lock(d);
}
static int loonggpu_reset_wait_recovery(struct loonggpu_device *d, long remaining)
{
	assert(remaining > 0 && !d->vmid_vm[1]->bind_admission_lock);
	recovery_waits++;
	return recovery_result;
}
static int loonggpu_vm_state(struct loonggpu_vm *v) { return v->banned; }
static int loonggpu_vm_pending_use(struct loonggpu_vm *v, struct dma_fence **f)
{
	assert(v->pt_lock);
	*f = NULL;
	return 0;
}
static int loonggpu_vm_prepare_mq(struct loonggpu_vm *v) { v->mq_cpu = true; return 0; }
static int loonggpu_cpipe_map(struct loonggpu_vm *v)
{
	assert(v->bind_admission_lock && v->lock);
	assert(v->adev->mq_slot_state == LOONGGPU_MQ_SLOT_CREATING ||
	       v->adev->mq_slot_state == LOONGGPU_MQ_SLOT_LIVE);
	v->mq_mapped = map_error != -ENOMEM;
	if (v->mq_mapped)
		v->mq_epoch = v->adev->vmid_gen;
	return map_error;
}
static int loonggpu_fwq_emit_unmap_queue(u32 *frame, size_t len, u32 filter, u32 pasid)
{
	assert(len == 32 && filter == LOONGGPU_UNMAP_FILTER_BY_PASID);
	frame[0] = pasid;
	return 3;
}
static int loonggpu_cpipe_control_locked(struct loonggpu_vm *v, u32 *frame, u32 count,
					 bool *published)
{
	assert(v->lock && v->adev->cpipe_control_lock);
	if (!count) {
		assert(!published);
		confirmations++;
		return confirmation_error;
	}
	assert(count == 3 && frame[0] == v->pasid);
	unmaps++;
	*published = unmap_error != -EAGAIN;
	return unmap_error;
}
static void loonggpu_reset_request_mq_recovery(struct loonggpu_device *dev)
{
	assert(dev->mq_faulted);
	dev->recoveries++;
}
static void loonggpu_cpipe_clear(struct loonggpu_vm *v) { assert(!v->mq_mapped); clears++; }
static void dma_fence_put(struct dma_fence *f) { (void)f; }
static long dma_fence_wait_timeout(struct dma_fence *f, bool intr, long t)
{
	(void)f; (void)intr; return t;
}
static int dma_fence_get_status(struct dma_fence *f) { return f->status; }
static void loonggpu_vm_ban_reason(struct loonggpu_vm *v, int reason, int error)
{
	assert(reason == LOONGGPU_VM_DEAD_RETIREMENT && error < 0);
	v->banned = true;
}
#include "mq-slot.inc"

static int activate(struct loonggpu_vm *vm)
{
	int ret = loonggpu_cpipe_switch_vm(vm);
	if (ret)
		return ret;
	mutex_lock(&vm->bind_admission_lock);
	down_write(&vm->lock);
	ret = loonggpu_cpipe_restore(vm);
	up_write(&vm->lock);
	mutex_unlock(&vm->bind_admission_lock);
	return ret;
}

int main(void)
{
	struct loonggpu_device dev = {.max_queues = 2};
	struct loonggpu_vm a = {.adev = &dev}, b = {.adev = &dev};

	dev.vmid_vm[1] = &a;
	dev.vmid_vm[2] = &b;
	admission_busy = 1;
	recovery_result = -ENODEV;
	assert(loonggpu_cpipe_open(&a) == -ENODEV && !a.mq_users && !a.mq_cpu);
	recovery_result = 0;
	admission_busy = 1;
	assert(!loonggpu_cpipe_open(&a) && recovery_waits == 2);
	assert(!loonggpu_cpipe_open(&a));
	assert(loonggpu_cpipe_open(&a) == -ENOSPC);
	assert(!loonggpu_cpipe_open(&b));
	assert(!a.mq_claimed && !b.mq_claimed);
	map_error = -ENOMEM;
	assert(activate(&a) == -ENOMEM);
	assert(!a.banned && !a.mq_claimed && dev.mq_slot_state == LOONGGPU_MQ_SLOT_FREE);
	map_error = 0;
	assert(!activate(&a) && !activate(&a) && !unmaps);
	mutex_lock(&a.bind_admission_lock);
	assert(activate(&b) == -ETIMEDOUT && a.mq_mapped && !b.mq_claimed);
	mutex_unlock(&a.bind_admission_lock);
	assert(!activate(&b) && unmaps == 1 && !a.mq_claimed && a.mq_users == 2);
	dev.vmid_gen++;
	assert(!activate(&b) && unmaps == 2 && b.mq_epoch == dev.vmid_gen);
	unmap_error = -EAGAIN;
	assert(activate(&a) == -ETIMEDOUT && b.mq_mapped && !a.mq_claimed);
	assert(!confirmations && !dev.recoveries && !b.banned);
	assert(dev.mq_slot_state == LOONGGPU_MQ_SLOT_RETAINED);
	unmap_error = 0;
	/* Returning to the retained owner must reestablish its registration. */
	unsigned int prior_unmaps = unmaps, prior_clears = clears;
	assert(!activate(&b));
	assert(unmaps == prior_unmaps + 1 && clears == prior_clears + 1);
	assert(b.mq_mapped && dev.mq_slot_state == LOONGGPU_MQ_SLOT_LIVE);
	unmap_error = -ETIMEDOUT;
	assert(!activate(&a) && !b.mq_claimed && b.mq_users == 1);
	assert(confirmations == 1 && !dev.recoveries && !b.banned);
	unmap_error = 0;
	loonggpu_cpipe_close(&b);
	assert(a.mq_claimed && dev.mq_slot_state == LOONGGPU_MQ_SLOT_LIVE);
	loonggpu_cpipe_close(&a);
	assert(a.mq_claimed && a.mq_users == 1);
	reset_error = -EBUSY;
	loonggpu_cpipe_close(&a);
	assert(!a.banned && a.mq_claimed && !a.mq_users);
	reset_error = 0;
	assert(!loonggpu_cpipe_open(&a) && !activate(&a));
	loonggpu_cpipe_close(&a);
	assert(!a.mq_claimed && dev.mq_slot_state == LOONGGPU_MQ_SLOT_FREE);

	assert(!loonggpu_cpipe_open(&b));
	map_error = -EIO;
	assert(activate(&b) == -EIO && b.banned && b.mq_claimed && b.mq_mapped);
	reset_error = -EBUSY;
	loonggpu_cpipe_close(&b);
	assert(b.mq_claimed && dev.mq_slot_state == LOONGGPU_MQ_SLOT_RETAINED);
	reset_error = 0;
	mutex_lock(&b.bind_admission_lock);
	assert(!loonggpu_cpipe_retire(&b));
	mutex_unlock(&b.bind_admission_lock);
	assert(dev.mq_slot_state == LOONGGPU_MQ_SLOT_FREE && !a.gpuvm && !b.gpuvm);
	assert(!loonggpu_cpipe_open(&a));
	map_error = 0;
	assert(!activate(&a));
	unmap_error = confirmation_error = -ETIMEDOUT;
	loonggpu_cpipe_close(&a);
	assert(confirmations == 2 && dev.recoveries == 1 && dev.mq_faulted);
	assert(a.mq_claimed && a.mq_mapped && a.banned);
	assert(dev.mq_slot_state == LOONGGPU_MQ_SLOT_RETAINED);
	puts("PASS: logical queues, firmware slot handoff, retained failures and release");
	return 0;
}
