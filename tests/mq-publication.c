// SPDX-License-Identifier: MIT
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
#define U64_MAX UINT64_MAX
#define BIT_ULL(n) (1ULL << (n))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define LOONGGPU_PAGE_SIZE 16384u
#define LOONGGPU_MQ_LENGTH_DW (LOONGGPU_PAGE_SIZE / sizeof(u32))
#include "gpu/loonggpu_cpipe.h"
#define LOONGGPU_RING_CPIPE 0
#define LOONGGPU_CPIPE_EVENT_ID_MASK 0x0fffffffu
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, v) ((x) = (v))
#define atomic_read(x) (*(x))
#define atomic64_set(x, v) (*(x) = (v))
#define check_add_overflow(a, b, p) __builtin_add_overflow(a, b, p)
#define lockdep_assert_held(p) assert(*(p))
#define loonggpu_reset_assert_held(p) assert(p)
#define mutex_lock(p) do { assert(!*(p)); *(p) = true; } while (0)
#define mutex_unlock(p) do { assert(*(p)); *(p) = false; } while (0)
static unsigned long jiffies = 2;
#define time_after_eq(a, b) ((long)((a) - (b)) >= 0)
#define loonggpu_job_timeout_ms 30
#define msecs_to_jiffies(ms) (ms)

struct dma_fence { int status; };
struct loonggpu_ring {
	bool emit_lock;
	u32 wptr;
	struct loonggpu_device *adev;
};
struct loonggpu_device {
	struct loonggpu_ring cpipe, gpipe, bpipe, xdma;
	bool mq_faulted;
	struct { unsigned int host_limit; } vmid_mgr;
	unsigned int vmid_gen, mq_event_id;
	u64 mq_dispatch_event;
	u32 mmio[1];
	unsigned int resets;
};
struct loonggpu_vm {
	struct loonggpu_device *adev;
	void *mq_cpu;
	struct { struct { struct { u64 addr; } va; } kernel_alloc_node; } gpuvm;
	struct dma_fence *last_use[1];
	bool pt_lock, mq_mapped;
	u32 id, mq_epoch, pasid, mq_sequence;
	u64 mq_tail;
	int error;
};
struct loonggpu_queue { struct loonggpu_vm *vm; struct loonggpu_ring *ring; };
struct loonggpu_job {
	struct loonggpu_queue *queue;
	struct dma_fence *cpu_done;
	struct lg200_kernel_descriptor *mq_kd;
	u32 *mq_stream;
	struct { u32 hardware_epoch; } vm_state;
	bool ticket;
	unsigned long mq_deadline;
};
static int dma_fence_get_status(const struct dma_fence *fence) { return fence->status; }
static unsigned int barriers, kicks;
static int space_error, emit_error;
enum kick_result { ACKNOWLEDGED, STALE_REGISTER, DROPPED_FRAME };
static enum kick_result kick_result;
#define LOONGGPU_VM_DEAD_RETIREMENT 1
static void log_warning(const char *fmt, ...) { (void)fmt; }
#define dev_err(dev, ...) log_warning(__VA_ARGS__)
#define readl(addr) (*(addr))
static u32 loonggpu_ring_get_rptr(struct loonggpu_ring *r) { return r->wptr; }
static int loonggpu_reset_read_trylock(struct loonggpu_device *adev) { assert(adev); return 0; }
static void loonggpu_reset_read_unlock(struct loonggpu_device *adev) { assert(adev); }
static unsigned int loonggpu_ring_wptr_reg(struct loonggpu_ring *r)
{
	assert(r->emit_lock);
	return 0;
}
static void loonggpu_vm_ban_reason(struct loonggpu_vm *vm, int reason, int error)
{
	assert(reason == LOONGGPU_VM_DEAD_RETIREMENT && vm->last_use[0]);
	vm->error = error;
}
static void loonggpu_reset_schedule(struct loonggpu_device *adev) { adev->resets++; }
static unsigned int mq_timeouts;
static void loonggpu_reset_request_mq_recovery(struct loonggpu_device *adev)
{
	assert(adev);
	mq_timeouts++;
}
static void dma_wmb(void) { barriers++; }
static int loonggpu_fwq_emit_doorbell(u32 *d, size_t n, u32 pasid, u32 queue)
{
	assert(n == 3 && pasid && !queue);
	d[0] = 1;
	return 3;
}
static int loonggpu_ring_check_space(struct loonggpu_ring *r, u32 count)
{
	assert(r->emit_lock && count == 3);
	return space_error;
}
static int loonggpu_ring_emit(struct loonggpu_ring *r, const u32 *d, u32 count)
{
	assert(r->emit_lock && count == 3 && d[0] == 1);
	return emit_error;
}
static void loonggpu_ring_kick(struct loonggpu_ring *r)
{
	assert(r->emit_lock && barriers == 2);
	kicks++;
	if (kick_result != DROPPED_FRAME)
		r->wptr = (r->wptr + 16) & 255;
	if (kick_result == ACKNOWLEDGED)
		r->adev->mmio[0] = r->wptr;
}
static void loonggpu_vm_ticket_issue(bool *issued)
{
	assert(!*issued);
	*issued = true;
}
static void loonggpu_vm_note_use(struct loonggpu_vm *vm, struct loonggpu_ring *r,
				 struct dma_fence *fence)
{
	assert(vm->pt_lock && r == &vm->adev->cpipe);
	vm->last_use[0] = fence;
}
struct loonggpu_iv { u32 src_id, pasid, vmid, src_data[4]; };
#define dev_warn_ratelimited(dev, ...) log_warning(__VA_ARGS__)
#define atomic64_read(p) (*(p))
#define dma_rmb() ((void)0)
static void atomic64_cmpxchg(u64 *p, u64 old, u64 new)
{
	if (*p == old)
		*p = new;
}
static unsigned int fault_reports;
static void loonggpu_mmu_fault_retry(struct loonggpu_device *dev, u32 vmid, u32 port, u64 addr)
{
	(void)dev; (void)vmid; (void)port; (void)addr;
	fault_reports++;
}
static void loonggpu_fence_process(struct loonggpu_ring *r) { (void)r; }
static u64 *complete_on_wake;
static unsigned int poll_sleeps;
static unsigned int receipt_wake;

static void usleep_range(unsigned int min, unsigned int max)
{
	assert(min == 30 && max == 80);
	poll_sleeps++;
	jiffies += 10;
	if (complete_on_wake && poll_sleeps == receipt_wake)
		*complete_on_wake |= BIT_ULL(63);
}
#include "publication.inc"

static void check_interrupt(u32 source, u32 vmid, u32 host_limit, bool faulted, bool reset)
{
	struct loonggpu_device dev = {.vmid_gen = 5, .vmid_mgr.host_limit = host_limit};
	u64 storage[LOONGGPU_MQ_SIZE / sizeof(u64)] = {0};
	struct loonggpu_vm vm = {.adev = &dev, .mq_cpu = storage};
	struct loonggpu_queue queue = {&vm, &dev.cpipe};
	struct loonggpu_job job = {.queue = &queue, .vm_state.hardware_epoch = dev.vmid_gen};
	struct lg200_dispatch_signal signal = {.count = 1};
	struct loonggpu_mq_submission submit = {.job = &job, .sequence = 37, .event = 37};
	u32 words[4] = {vmid << 28 | source, 0, 0x8000, 0x41010000};
	struct loonggpu_iv iv;

	fault_reports = 0;
	*(u64 *)(vm.mq_cpu + LOONGGPU_MQ_CONSUMER_OFFSET) = 208;
	*(u32 *)(vm.mq_cpu + LOONGGPU_MQ_COMPLETION_OFFSET) = 37;
	assert(loonggpu_job_wait_mq(&submit, 208, &signal) == -ETIMEDOUT);
	loonggpu_ih_decode(words, &iv);
	assert(iv.pasid == 0 && iv.vmid == vmid);
	loonggpu_ih_dispatch(&dev, &iv);
	assert(dev.mq_faulted == faulted && dev.resets == (unsigned int)reset);
	assert(fault_reports == (source == LOONGGPU_SRCID_MMU_PAGE_FAULT ||
				 source == LOONGGPU_SRCID_MMU_PORT_FAULT));
	assert(loonggpu_job_wait_mq(&submit, 208, &signal) == (faulted ? -EIO : -ETIMEDOUT));
	signal.count = 0;
	/* An unarmed slot cannot indicate delivery even if all DMA words match. */
	assert(loonggpu_job_wait_mq(&submit, 208, &signal) == (faulted ? -EIO : -ETIMEDOUT));
	dev.mq_dispatch_event = submit.event | LOONGGPU_CPIPE_EVENT_RECEIVED;
	assert(loonggpu_job_wait_mq(&submit, 208, &signal) == (faulted ? -EIO : 0));
	assert(loonggpu_job_wait_mq(&submit, 208, NULL) == (faulted ? -EIO : 0));
	dev.vmid_gen++;
	assert(loonggpu_job_wait_mq(&submit, 208, NULL) == -EIO);
}

/* The last pending interrupt arrives while the polling worker is asleep.
 * Completion must be checked after that wake, including across jiffy wrap.
 */
static void check_deadline(unsigned long start)
{
	struct loonggpu_device dev = {.mq_dispatch_event = 7};
	u64 storage[LOONGGPU_MQ_SIZE / sizeof(u64)] = {0};
	struct loonggpu_vm vm = {.adev = &dev, .mq_cpu = storage};
	struct loonggpu_queue queue = {&vm, &dev.cpipe};
	struct loonggpu_job job = {.queue = &queue, .mq_deadline = start + 1};
	struct loonggpu_mq_submission submit = {.job = &job, .sequence = 1, .event = 7};
	struct lg200_dispatch_signal signal = {0};

	*(u64 *)(vm.mq_cpu + LOONGGPU_MQ_CONSUMER_OFFSET) = 16;
	*(u32 *)(vm.mq_cpu + LOONGGPU_MQ_COMPLETION_OFFSET) = 1;
	jiffies = start;
	poll_sleeps = 0;
	mq_timeouts = 0;
	complete_on_wake = &dev.mq_dispatch_event;
	receipt_wake = 1;
	assert(loonggpu_job_wait_mq(&submit, 16, &signal) == 0 && poll_sleeps == 1);
	assert(!mq_timeouts);

	/* Same dispatch completes on the last read of the reset drain. */
	jiffies = start;
	poll_sleeps = 0;
	dev.mq_dispatch_event = submit.event;
	receipt_wake = 1 + LOONGGPU_RESET_DRAIN_MS / 10;
	assert(loonggpu_job_wait_mq(&submit, 16, &signal) == 0 && poll_sleeps == receipt_wake);
	assert(mq_timeouts == 1);

	complete_on_wake = NULL;
	dev.mq_dispatch_event = 7;
	jiffies = start;
	poll_sleeps = 0;
	assert(loonggpu_job_wait_mq(&submit, 16, &signal) == -ETIMEDOUT && poll_sleeps == receipt_wake);
	assert(mq_timeouts == 2);
}

/* Exercise the decoded interrupt and the worker against the same armed job. */
static void check_receipt(void)
{
	struct loonggpu_device dev = {0};
	u64 storage[LOONGGPU_MQ_SIZE / sizeof(u64)] = {0};
	struct loonggpu_vm vm = {.adev = &dev, .mq_cpu = storage};
	struct loonggpu_queue queue = {&vm, &dev.cpipe};
	struct loonggpu_job job = {.queue = &queue};
	struct lg200_dispatch_signal signal = {0};
	struct loonggpu_mq_submission submit = {
		.job = &job, .sequence = 7, .event = (1ULL << 32) | 17,
	};
	struct loonggpu_iv iv = {.src_id = LOONGGPU_SRCID_CPIPE, .pasid = 1,
				 .src_data = {17}};

	*(u32 *)(vm.mq_cpu + LOONGGPU_MQ_COMPLETION_OFFSET) = submit.sequence;
	*(u64 *)(vm.mq_cpu + LOONGGPU_MQ_CONSUMER_OFFSET) = 48;
	loonggpu_ih_dispatch(&dev, &iv);
	assert(!dev.mq_dispatch_event);
	assert(loonggpu_job_wait_mq(&submit, 48, &signal) == -ETIMEDOUT);
	dev.mq_dispatch_event = submit.event;
	iv.pasid++;
	loonggpu_ih_dispatch(&dev, &iv);
	iv.pasid--;
	iv.src_data[0]--;
	loonggpu_ih_dispatch(&dev, &iv);
	iv.src_data[0]++;
	iv.src_id = 0;
	loonggpu_ih_dispatch(&dev, &iv);
	assert(dev.mq_dispatch_event == submit.event);
	assert(loonggpu_job_wait_mq(&submit, 48, &signal) == -ETIMEDOUT);
	iv.src_id = LOONGGPU_SRCID_CPIPE;
	loonggpu_ih_dispatch(&dev, &iv);
	loonggpu_ih_dispatch(&dev, &iv);
	assert(dev.mq_dispatch_event == (submit.event | LOONGGPU_CPIPE_EVENT_RECEIVED));
	assert(!loonggpu_job_wait_mq(&submit, 48, &signal));
	submit.event++;
	assert(loonggpu_job_wait_mq(&submit, 48, &signal) == -ETIMEDOUT);
}

static void check_publish(struct dma_fence *previous, int cursor_delta, int space, int emit,
			  bool dispatch, int expected)
{
	static u64 storage[LOONGGPU_MQ_SIZE / sizeof(u64)], prior[ARRAY_SIZE(storage)];
	static u32 stream[LOONGGPU_MQ_LENGTH_DW / 2];
	struct dma_fence current = {0};
	struct loonggpu_device dev = {.vmid_gen = 3, .mq_event_id = LOONGGPU_CPIPE_EVENT_ID_MASK};
	struct loonggpu_vm vm = {
		.adev = &dev, .last_use = {previous}, .mq_cpu = storage,
		.mq_epoch = 3, .mq_mapped = true, .pt_lock = true, .pasid = 0x8600,
		.mq_sequence = previous ? UINT32_MAX : 0, .mq_tail = previous ? LOONGGPU_PAGE_SIZE - 4 : 0,
	};
	struct lg200_kernel_descriptor kd = {.flags = 0xfac};
	struct loonggpu_queue queue = {&vm, &dev.cpipe};
	struct loonggpu_job job = {.queue = &queue, .cpu_done = &current,
				   .mq_kd = dispatch ? &kd : NULL};
	struct loonggpu_mq_submission submit = {.job = &job, .sequence = 1};
	u64 *producer = vm.mq_cpu + LOONGGPU_MQ_PRODUCER_OFFSET;
	u64 *consumer = vm.mq_cpu + LOONGGPU_MQ_CONSUMER_OFFSET;
	struct lg200_dispatch_signal *signal = vm.mq_cpu + LOONGGPU_MQ_DISPATCH_SIGNAL_OFFSET;
	int ret;

	memset(storage, 0xaa, sizeof(storage));
	memset(stream, 0x55, sizeof(stream));
	*producer = vm.mq_tail;
	*consumer = vm.mq_tail + cursor_delta;
	memcpy(prior, storage, sizeof(prior));
	dev.cpipe.adev = &dev;
	dev.cpipe.wptr = dev.mmio[0] = 240;
	kicks = barriers = 0;
	space_error = space;
	emit_error = emit;
	ret = loonggpu_cpipe_publish(&vm, stream, ARRAY_SIZE(stream), loonggpu_job_issue_mq, &submit);
	assert(ret == expected && !dev.cpipe.emit_lock);
	if (ret && !vm.error) {
		assert(!memcmp(storage, prior, sizeof(prior)));
		assert(!job.ticket && !job.mq_deadline && !submit.event);
		assert(!kicks && !barriers && vm.last_use[0] == previous);
		assert(vm.mq_sequence == UINT32_MAX && dev.mq_event_id == LOONGGPU_CPIPE_EVENT_ID_MASK);
	} else {
		assert(vm.error == expected && dev.resets == (kick_result != ACKNOWLEDGED));
		assert(kicks == 1 && *producer == (previous ? LOONGGPU_PAGE_SIZE : 0) + sizeof(stream));
		assert(vm.mq_tail == *producer && vm.mq_sequence == 1 && vm.last_use[0] == &current);
		assert(!memcmp(storage, stream, sizeof(stream)));
		if (previous)
			assert(!*(u32 *)(vm.mq_cpu + LOONGGPU_PAGE_SIZE - 4));
		assert(!*(u32 *)(vm.mq_cpu + LOONGGPU_MQ_COMPLETION_OFFSET) && job.ticket);
		if (dispatch) {
			assert(dev.mq_event_id == 1 && signal->count == 1 && signal->mailbox == U64_MAX);
			assert(dev.mq_dispatch_event == (((u64)vm.pasid << 32) | 1));
			assert(!memcmp(vm.mq_cpu + LOONGGPU_MQ_KD_OFFSET, &kd, sizeof(kd)));
		} else {
			assert(!submit.event && !dev.mq_dispatch_event);
		}
	}
}

int main(void)
{
	struct dma_fence pending = {0}, failed = {.status = -ETIMEDOUT}, done = {.status = 1};

	check_publish(&pending, 0, 0, 0, true, -EBUSY);
	check_publish(&failed, 0, 0, 0, true, -ETIMEDOUT);
	check_publish(&done, -4, 0, 0, true, -EIO);
	check_publish(&done, 4, 0, 0, true, -EIO);
	check_publish(&done, 0, -EAGAIN, 0, true, -EAGAIN);
	check_publish(&done, 0, 0, -ENODEV, true, -ENODEV);
	check_publish(&done, 0, 0, 0, true, 0);
	check_publish(NULL, 0, 0, 0, false, 0);
	kick_result = STALE_REGISTER;
	check_publish(&done, 0, 0, 0, true, -EIO);
	kick_result = DROPPED_FRAME;
	check_publish(&done, 0, 0, 0, false, -EIO);
	check_interrupt(LOONGGPU_SRCID_MMU_PAGE_FAULT, 4, 4, true, true);
	check_interrupt(LOONGGPU_SRCID_MMU_PORT_FAULT, 7, 4, true, true);
	check_interrupt(LOONGGPU_SRCID_MMU_PAGE_FAULT, 3, 4, false, false);
	check_interrupt(LOONGGPU_SRCID_MMU_PAGE_FAULT, 4, 8, false, false);
	check_interrupt(LOONGGPU_SRCID_MMU_PAGE_FAULT, 0, 4, false, true);
	check_interrupt(LOONGGPU_SRCID_MMU_PAGE_FAULT, 8, 4, false, false);
	check_interrupt(LOONGGPU_SRCID_CPIPE, 4, 4, false, false);
	check_receipt();
	puts("PASS: only a received CPIPE vector for the armed PASID and event satisfies the worker");
	check_deadline(2);
	check_deadline(~0UL);
	puts("PASS: MQ receipt at the watchdog or drain deadline, missing IRQ and deadline wrap");
	puts("PASS: reserved firmware VMID fault interrupts invalidate pending and matching MQ completions");
	puts("PASS: pre-publication errors, wrapping doorbell, lost acknowledgment and retained owner");
	return 0;
}
