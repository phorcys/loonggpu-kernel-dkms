// SPDX-License-Identifier: MIT
/* Real queue/worker, pthread locking and controlled workqueue/MMIO shims. */
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint8_t u8;
typedef uint32_t u32;
typedef uint64_t u64;
#define atomic64_t unsigned long long
#define LOONGGPU_MMU_FAULT_QUEUE 8u
#define LOONGGPU_NUM_VMID 8
#define PAGE_SIZE 16384
#define LOONGGPU_ICMD32_SOP_MMU_RETRY 9
#define READ_ONCE(x) (x)
#define module_param_named(...)
#define MODULE_PARM_DESC(...)
#define dev_warn_ratelimited(...) ((void)0)
#define dev_info_ratelimited(...) ((void)0)
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
#define spinlock_t pthread_mutex_t
#define spin_lock(p) test_spin_lock(p)
#define spin_unlock(p) assert(!pthread_mutex_unlock(p))
#define spin_lock_init(p) assert(!pthread_mutex_init(p, NULL))
static void test_spin_lock(pthread_mutex_t *lock);
#define spin_lock_irqsave(p, f) do { (f) = 0; test_spin_lock(p); } while (0)
#define spin_unlock_irqrestore(p, f) do { (void)(f); assert(!pthread_mutex_unlock(p)); } while (0)
static void atomic64_set(atomic64_t *v, int n) { *v = n; }
static void atomic64_inc(atomic64_t *v) { __atomic_fetch_add(v, 1, __ATOMIC_RELAXED); }
static void atomic64_add(unsigned int n, atomic64_t *v)
{
	__atomic_fetch_add(v, n, __ATOMIC_RELAXED);
}
struct work_struct { void (*func)(struct work_struct *); };
#define INIT_WORK(p, fn) ((p)->func = (fn))
struct delayed_work { struct work_struct work; };
#define INIT_DELAYED_WORK(p, fn) ((p)->work.func = (fn))
#define to_delayed_work(w) container_of(w, struct delayed_work, work)
#define schedule_delayed_work(p, delay) schedule_work(&(p)->work)
#define cancel_delayed_work_sync(p) cancel_work_sync(&(p)->work)
#define msecs_to_jiffies(x) (x)
struct drm_gpuvm { int refs; };
struct loonggpu_vm {
	struct drm_gpuvm gpuvm;
	u32 id;
	u64 owner_epoch;
	pthread_rwlock_t lock;
	pthread_mutex_t pt_lock;
	bool banned;
	u32 pasid;
	u64 residency_epoch;
	unsigned int fault_retries;
};
#define LOONGGPU_RING_COUNT 4
#define ktime_get_ns() 1
#define atomic_read(ptr) (*(ptr))
#include "fault-type.inc"
struct loonggpu_device {
	struct delayed_work mmu_retry_work;
	struct { unsigned int host_limit; } vmid_mgr;
	u32 vmid_gen;
	u64 fault_seq;
	struct loonggpu_fault_record faults[LOONGGPU_FAULT_HISTORY];
	spinlock_t mmu_fault_lock, vmid_lock;
	struct loonggpu_mmu_fault_req mmu_fault_q[LOONGGPU_MMU_FAULT_QUEUE];
	u32 mmu_fault_head, mmu_fault_tail;
	bool mmu_retry_quiescing, hw_up;
	atomic64_t mmu_fault_count, mmu_retry_count, mmu_retry_failed;
	struct loonggpu_vm *vmid_vm[LOONGGPU_NUM_VMID];
	u64 gpu_page_size;
};
static struct loonggpu_device dev;
static struct loonggpu_vm vm, replacement;
static _Thread_local bool read_owned, pt_owned, irq_context;
static bool unmapped, replace_on_put;
static unsigned int final_puts;
static int flush_error, command_error;
static pthread_mutex_t work_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t work_done = PTHREAD_COND_INITIALIZER;
static bool pending, running, pause_schedule, pause_command, refill;
static unsigned int scheduled, cancelled, commands, flushes;
static sem_t scheduled_event, release_schedule, command_event, release_command, cancel_event;
static sem_t quiesce_waiting;
static _Thread_local bool observe_queue_contention;

static void test_spin_lock(pthread_mutex_t *lock)
{
	if (observe_queue_contention) {
		assert(lock == &dev.mmu_fault_lock);
		assert(pthread_mutex_trylock(lock) == EBUSY);
		assert(!sem_post(&quiesce_waiting));
		observe_queue_contention = false;
	}
	assert(!pthread_mutex_lock(lock));
}
static bool schedule_work(struct work_struct *work)
{
	/* The enqueue and its scheduling must be atomic against close/cancel.
	 * Admission queues under mmu_fault_lock; the worker re-queues itself
	 * without it, so tolerate both and never disturb the caller's state. */
	if (pthread_mutex_trylock(&dev.mmu_fault_lock) == 0)
		assert(!pthread_mutex_unlock(&dev.mmu_fault_lock));
	assert(!pthread_mutex_lock(&work_lock));
	pending = true;
	scheduled++;
	assert(!pthread_mutex_unlock(&work_lock));
	if (pause_schedule) {
		assert(!sem_post(&scheduled_event));
		assert(!sem_wait(&release_schedule));
	}
	return true;
}
static void cancel_work_sync(struct work_struct *work)
{
	/* Never wait for a worker while holding the lock it needs to exit. */
	assert(!pthread_mutex_trylock(&dev.mmu_fault_lock));
	assert(dev.mmu_retry_quiescing);
	assert(!pthread_mutex_unlock(&dev.mmu_fault_lock));
	assert(!pthread_mutex_lock(&work_lock));
	cancelled++;
	assert(!sem_post(&cancel_event));
	pending = false;
	while (running)
		assert(!pthread_cond_wait(&work_done, &work_lock));
	assert(!pthread_mutex_unlock(&work_lock));
}
static void drm_gpuvm_get(struct drm_gpuvm *v)
{
	assert(__atomic_fetch_add(&v->refs, 1, __ATOMIC_RELAXED) > 0);
}
static void drm_gpuvm_put(struct drm_gpuvm *v)
{
	assert(!irq_context && !read_owned && !pt_owned);
	assert(!pthread_mutex_trylock(&dev.mmu_fault_lock));
	assert(!pthread_mutex_unlock(&dev.mmu_fault_lock));
	assert(__atomic_load_n(&v->refs, __ATOMIC_RELAXED) > 0);
	if (!__atomic_sub_fetch(&v->refs, 1, __ATOMIC_RELAXED))
		final_puts++;
	if (replace_on_put) {
		dev.vmid_vm[1] = &replacement;
		replace_on_put = false;
	}
}
static bool down_read_trylock(pthread_rwlock_t *lock)
{
	if (pthread_rwlock_tryrdlock(lock))
		return false;
	assert(!read_owned);
	read_owned = true;
	return true;
}
static void up_read(pthread_rwlock_t *lock)
{
	assert(read_owned && !pt_owned);
	read_owned = false;
	assert(!pthread_rwlock_unlock(lock));
}
static bool mutex_trylock(pthread_mutex_t *lock)
{
	if (pthread_mutex_trylock(lock))
		return false;
	assert(read_owned && !pt_owned);
	pt_owned = true;
	return true;
}
static void mutex_unlock(pthread_mutex_t *lock)
{
	assert(read_owned && pt_owned);
	pt_owned = false;
	assert(!pthread_mutex_unlock(lock));
}
static bool loonggpu_vm_range_mapped(struct loonggpu_vm *v, u64 addr, u64 size)
{
	assert(read_owned && pt_owned);
	return !unmapped;
}
static void loonggpu_vm_ban(struct loonggpu_vm *v) { v->banned = true; }
static int loonggpu_mmu_flush_vmid(struct loonggpu_device *adev, u32 id)
{
	assert(adev->hw_up && id == 1 && read_owned && pt_owned);
	flushes++;
	return flush_error;
}
bool loonggpu_mmu_fault_retry(struct loonggpu_device *, const struct loonggpu_iv *, u64);
static bool queue_fault(struct loonggpu_device *adev, u32 vmid, u32 port, u64 addr);
static int loonggpu_mmu_exec(struct loonggpu_device *adev, u32 sop, u32 cfg,
			     u32 arg0, u32 arg1)
{
	assert(adev->hw_up && !flush_error && read_owned && pt_owned);
	assert(sop == 9 && cfg == 0 && arg0 == ((2 << 16) | (1 << 8)) && !arg1);
	commands++;
	if (pause_command) {
		assert(!sem_post(&command_event));
		assert(!sem_wait(&release_command));
	}
	if (refill)
		assert(queue_fault(adev, 1, 2, 0x4000));
	return command_error;
}
void loonggpu_mmu_fault_quiesce(struct loonggpu_device *adev);
#include "production.inc"

static bool queue_fault(struct loonggpu_device *adev, u32 vmid, u32 port, u64 addr)
{
	bool queued;

	irq_context = true;
	struct loonggpu_iv iv = { .src_id = 0x20, .vmid = vmid,
				  .src_data = { addr, port << 28 } };
	queued = loonggpu_mmu_fault_retry(adev, &iv, addr);
	irq_context = false;
	return queued;
}
/* Each independent case starts a fresh synthetic VM lifetime. */
static void fresh_vm(void)
{
	assert(vm.gpuvm.refs == 1 && !read_owned && !pt_owned);
	assert(!pending && !running);
	vm.banned = false;
	vm.fault_retries = 0;
	dev.vmid_vm[1] = &vm;
	unmapped = false;
	flush_error = command_error = 0;
}


static void *run_work(void *unused)
{
	assert(!pthread_mutex_lock(&work_lock));
	assert(pending && !running);
	pending = false;
	running = true;
	assert(!pthread_mutex_unlock(&work_lock));
	dev.mmu_retry_work.work.func(&dev.mmu_retry_work.work);
	assert(!pthread_mutex_lock(&work_lock));
	running = false;
	assert(!pthread_cond_broadcast(&work_done));
	assert(!pthread_mutex_unlock(&work_lock));
	return NULL;
}
static void *producer(void *unused)
{
	assert(queue_fault(&dev, 1, 2, 0x4000));
	return NULL;
}
static void *stop(void *unused)
{
	observe_queue_contention = pause_schedule;
	loonggpu_mmu_fault_quiesce(&dev);
	return NULL;
}
static void owner_tests(void)
{
	unsigned int before;
	struct loonggpu_vm orphan = { .gpuvm.refs = 1 };

	fresh_vm();
	loonggpu_mmu_fault_resume(&dev);
	before = commands;
	struct loonggpu_iv old = { .vmid = 1, .pasid = 32768, .src_id = 0x20,
				   .src_data = { 0x4000, 0x21310000 } };
	vm.pasid = 32769;
	assert(!loonggpu_mmu_fault_retry(&dev, &old, 0x4000));
	loonggpu_mmu_fault_retry_enable = false;
	assert(!loonggpu_mmu_fault_retry(&dev, &old, 0x4000));
	assert(!vm.banned && !pending && vm.gpuvm.refs == 1);
	assert(!strcmp(dev.faults[dev.fault_seq % LOONGGPU_FAULT_HISTORY].result,
		       "pasid-mismatch"));
	loonggpu_mmu_fault_retry_enable = true;
	vm.pasid = old.pasid;
	assert(loonggpu_mmu_fault_retry(&dev, &old, 0x4000));
	assert(dev.mmu_fault_q[dev.mmu_fault_head].dw3 == 0x21310000);
	vm.residency_epoch++;
	run_work(NULL);
	assert(commands == before && !vm.banned && vm.gpuvm.refs == 1);
	assert(!pthread_rwlock_wrlock(&vm.lock));
	assert(queue_fault(&dev, 1, 2, 0x4000));
	for (unsigned int i = 1; i < LOONGGPU_MMU_LOCK_RETRY_MAX; i++) {
		run_work(NULL);
		assert(pending && dev.mmu_fault_q[dev.mmu_fault_head].attempts == i);
	}
	run_work(NULL);
	assert(!pending && !vm.banned && vm.gpuvm.refs == 1 && !vm.fault_retries);
	assert(!pthread_rwlock_unlock(&vm.lock));
	puts("PASS: PASID and epoch changes rejected, one lock attempt per round");
	assert(queue_fault(&dev, 1, 2, 0x4000) && vm.gpuvm.refs == 2);
	dev.vmid_vm[1] = &replacement;
	run_work(NULL);
	assert(commands == before && vm.gpuvm.refs == 1);
	assert(!vm.banned && !replacement.banned && !replacement.fault_retries);
	assert(queue_fault(&dev, 1, 2, 0x4000) && replacement.gpuvm.refs == 2);
	run_work(NULL);
	assert(commands == before + 1 && replacement.fault_retries == 1);
	assert(replacement.gpuvm.refs == 1);
	puts("PASS: queued request keeps original owner; reused VMID gets independent budget");

	for (unsigned int fail = 0; fail < 2; fail++) {
		fresh_vm();
		before = commands;
		assert(queue_fault(&dev, 1, 2, 0x4000));
		if (fail)
			command_error = -ETIMEDOUT;
		else
			flush_error = -EIO;
		replace_on_put = true;
		run_work(NULL);
		assert(commands == before + fail && vm.banned && vm.gpuvm.refs == 1);
		assert(dev.vmid_vm[1] == &replacement && !replacement.banned);
		assert(vm.fault_retries == 1);
	}
	puts("PASS: failed flush never retries; errors ban held owner before final put");

	for (unsigned int fail = 0; fail < 4; fail++) {
		fresh_vm();
		before = commands;
		assert(queue_fault(&dev, 1, 2, 0x4000));
		if (fail == 0)
			unmapped = true;
		else if (fail == 1)
			assert(!pthread_rwlock_wrlock(&vm.lock));
		else if (fail == 2)
			assert(!pthread_mutex_lock(&vm.pt_lock));
		else
			dev.vmid_vm[1] = NULL;
		run_work(NULL);
		if (fail == 1 || fail == 2) {
			/* Lock contention is not a fault: the request goes back to the
			 * queue with its reference, the VM stays usable, and the next
			 * worker run retries once the lock is free. */
			assert(commands == before && !vm.banned && vm.gpuvm.refs == 2);
			if (fail == 1)
				assert(!pthread_rwlock_unlock(&vm.lock));
			else
				assert(!pthread_mutex_unlock(&vm.pt_lock));
			run_work(NULL);
			assert(commands == before + 1 && vm.fault_retries == 1);
		} else if (fail == 0) {
			assert(commands == before && vm.banned && vm.gpuvm.refs == 1);
		} else {
			assert(commands == before && !vm.banned && vm.gpuvm.refs == 1);
		}
	}
	puts("PASS: mapping/owner refusal makes no command; lock contention re-queues instead of banning");

	fresh_vm();
	before = commands;
	for (unsigned int i = 0; i < 9; i++) {
		assert(queue_fault(&dev, 1, 2, 0x4000));
		run_work(NULL);
	}
	assert(vm.banned && vm.fault_retries == 8 && commands == before + 8);
	assert(!queue_fault(&dev, 1, 2, 0x4000) && vm.gpuvm.refs == 1);
	puts("PASS: eight accepted retry commands per VM lifetime, then ban without replenishment");

	fresh_vm();
	loonggpu_mmu_fault_retry_enable = false;
	assert(!queue_fault(&dev, 1, 2, 0x4000));
	assert(vm.banned && vm.gpuvm.refs == 1 && !pending);
	loonggpu_mmu_fault_retry_enable = true;
	dev.vmid_vm[1] = &orphan;
	assert(queue_fault(&dev, 1, 2, 0x4000) && orphan.gpuvm.refs == 2);
	dev.vmid_vm[1] = NULL;
	drm_gpuvm_put(&orphan.gpuvm); /* Drop the synthetic VM registry reference. */
	assert(orphan.gpuvm.refs == 1);
	loonggpu_mmu_fault_quiesce(&dev);
	assert(!sem_wait(&cancel_event));
	assert(orphan.gpuvm.refs == 0 && final_puts == 1);
	puts("PASS: rejection takes no reference; cancel releases orphan outside IRQ and locks");
}

int main(void)
{
	pthread_t producer_thread, stopper, worker;

	assert(!sem_init(&scheduled_event, 0, 0));
	assert(!sem_init(&release_schedule, 0, 0));
	assert(!sem_init(&command_event, 0, 0));
	assert(!sem_init(&release_command, 0, 0));
	assert(!sem_init(&cancel_event, 0, 0));
	assert(!sem_init(&quiesce_waiting, 0, 0));
	spin_lock_init(&dev.vmid_lock);
	vm.gpuvm.refs = replacement.gpuvm.refs = 1;
	assert(!pthread_rwlock_init(&vm.lock, NULL));
	assert(!pthread_mutex_init(&vm.pt_lock, NULL));
	assert(!pthread_rwlock_init(&replacement.lock, NULL));
	assert(!pthread_mutex_init(&replacement.pt_lock, NULL));
	dev.vmid_vm[1] = &vm;
	dev.vmid_mgr.host_limit = 4;
	loonggpu_mmu_fault_init(&dev);
	assert(dev.mmu_retry_quiescing);
	loonggpu_mmu_fault_resume(&dev);
	assert(dev.mmu_retry_quiescing && !queue_fault(&dev, 1, 2, 0x4000));
	assert(!vm.banned);
	dev.hw_up = true;
	fresh_vm();
	loonggpu_mmu_fault_resume(&dev);
	for (unsigned int i = 0; i < LOONGGPU_MMU_FAULT_QUEUE - 1; i++)
		assert(queue_fault(&dev, 1, 2, 0x4000 + i));
	assert(!queue_fault(&dev, 1, 2, 0x8000));
	assert(dev.mmu_fault_head == 0 && dev.mmu_fault_q[0].addr == 0x4000);
	loonggpu_mmu_fault_quiesce(&dev);
	assert(!sem_wait(&cancel_event));
	assert(!pending && !dev.mmu_fault_head && !dev.mmu_fault_tail);
	assert(!vm.banned && dev.mmu_retry_failed == LOONGGPU_MMU_FAULT_QUEUE + 1);
	loonggpu_mmu_fault_quiesce(&dev);
	assert(!sem_wait(&cancel_event) && cancelled == 2);
	puts("PASS: startup closed; full queue rejects; quiesce discards old requests");

	fresh_vm();
	loonggpu_mmu_fault_resume(&dev);
	pause_schedule = true;
	assert(!pthread_create(&producer_thread, NULL, producer, NULL));
	assert(!sem_wait(&scheduled_event));
	assert(!pthread_create(&stopper, NULL, stop, NULL));
	assert(!sem_wait(&quiesce_waiting));
	assert(!sem_post(&release_schedule));
	assert(!pthread_join(producer_thread, NULL));
	assert(!pthread_join(stopper, NULL));
	assert(!sem_wait(&cancel_event));
	pause_schedule = false;
	assert(!pending && !dev.mmu_fault_tail && dev.mmu_retry_quiescing);
	assert(!queue_fault(&dev, 1, 2, 0x4000));
	puts("PASS: enqueue/schedule cannot escape close and cancel");

	fresh_vm();
	loonggpu_mmu_fault_resume(&dev);
	assert(queue_fault(&dev, 1, 2, 0x4000));
	pause_command = true;
	assert(!pthread_create(&worker, NULL, run_work, NULL));
	assert(!sem_wait(&command_event));
	/* Mapping teardown and VMID release must wait until the command ends. */
	assert(pthread_rwlock_trywrlock(&vm.lock) == EBUSY);
	assert(pthread_mutex_trylock(&vm.pt_lock) == EBUSY);
	assert(!pthread_create(&stopper, NULL, stop, NULL));
	assert(!sem_wait(&cancel_event));
	assert(!queue_fault(&dev, 1, 2, 0x4000));
	assert(!sem_post(&release_command));
	assert(!pthread_join(worker, NULL));
	assert(!pthread_join(stopper, NULL));
	pause_command = false;
	assert(!pending && !running && vm.gpuvm.refs == 1 && commands == 1);
	puts("PASS: cancellation drains the sleeping command without holding the queue lock");

	fresh_vm();
	loonggpu_mmu_fault_resume(&dev);
	assert(queue_fault(&dev, 1, 2, 0x4000));
	refill = true;
	for (unsigned int i = 0; i < LOONGGPU_MMU_RETRY_BUDGET; i++) {
		run_work(NULL);
		assert(commands == i + 2 && pending);
	}
	refill = false;
	assert(commands == 1 + LOONGGPU_MMU_RETRY_BUDGET && pending);
	assert(dev.mmu_fault_head != dev.mmu_fault_tail);
	run_work(NULL);
	assert(commands == 1 + LOONGGPU_MMU_RETRY_BUDGET && vm.banned);
	assert(dev.mmu_fault_head == dev.mmu_fault_tail && !pending);
	loonggpu_mmu_fault_fini(&dev);
	assert(!sem_wait(&cancel_event));
	assert(vm.gpuvm.refs == 1 && vm.fault_retries == 8);
	puts("PASS: bounded drain retains next request, successful commands cannot refill budget");
	owner_tests();
	const u64 first = dev.fault_seq;
	for (unsigned i = 0; i < LOONGGPU_FAULT_HISTORY; i++)
		assert(!queue_fault(&dev, 0, 2, i));
	loonggpu_fault_finish(&dev, first, "late", 0, NULL);
	assert(!strcmp(dev.faults[first % LOONGGPU_FAULT_HISTORY].result, "kernel-reset"));
	puts("PASS: late retry completion cannot overwrite a wrapped history slot");
	return 0;
}
