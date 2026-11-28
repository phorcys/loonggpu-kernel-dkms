// SPDX-License-Identifier: MIT
#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

typedef uint32_t u32;
typedef uint64_t u64;
enum {
	LOONGGPU_RING_GPIPE, LOONGGPU_RING_CPIPE, LOONGGPU_RING_BPIPE,
	LOONGGPU_RING_XDMA, LOONGGPU_RING_COUNT,
};
struct mutex {
	bool held;
};
static void (*unlock_hook)(struct mutex *);
static void mutex_lock(struct mutex *m)
{
	assert(!m->held);
	m->held = true;
}
static bool mutex_trylock(struct mutex *m)
{
	if (m->held) return false;
	mutex_lock(m);
	return true;
}
static void mutex_unlock(struct mutex *m)
{
	assert(m->held);
	m->held = false;
	if (unlock_hook) unlock_hook(m);
}
#define down_read(m) mutex_lock(m)
#define up_read(m) mutex_unlock(m)
#define down_write(m) mutex_lock(m)
#define up_write(m) mutex_unlock(m)
#define spin_lock_irqsave(m, flags) do { (flags) = 0; mutex_lock(m); } while (0)
#define spin_unlock_irqrestore(m, flags) do { (void)(flags); mutex_unlock(m); } while (0)
#define DMA_RESV_USAGE_BOOKKEEP 3
#define lockdep_assert_held(m) assert((m)->held)
#define lockdep_assert_held_write(m) assert((m)->held)
#define WARN_ON_ONCE(x) (!!(x))
#define WARN_ONCE(cond, fmt) ((void)WARN_ON_ONCE(cond))
#define WRITE_ONCE(x, y) ((x) = (y))
#define READ_ONCE(x) (x)
#define dev_err(...) ((void)0)
#define dev_warn(...) ((void)0)
#define dev_err_ratelimited(...) ((void)0)
#define atomic64_read_acquire(p) (*(p))
#define atomic_read(p) (*(p))
#define atomic_inc(p) (++(*(p)))
#define atomic_dec(p) (--(*(p)))
#define msecs_to_jiffies(x) (x)
#define time_before(a, b) ((long)((a) - (b)) < 0)
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define LOONGGPU_VM_FLUSH_TIMEOUT_MS 200
#define LOONGGPU_VM_TICKET_WAIT_MS 2000
#define DMA_FROM_DEVICE 1
static unsigned long test_ticks;
#define jiffies test_ticks
static unsigned int loonggpu_vm_close_delay_ms;
static void msleep(unsigned int n)
{
	jiffies += n;
}
struct dma_fence {
	unsigned int refs;
	int status;
	unsigned long delay;
	u32 seq;
	bool listed;
};
struct loonggpu_fence { int raw; };
static int raw_live, raw_allocs, armed;
struct loonggpu_ring {
	struct loonggpu_device *adev;
	bool ready;
	unsigned int type;
	struct mutex emit_lock;
	struct {
		u32 sync_seq;
	} fence_drv;
	void *wb_bo;
};
struct loonggpu_gart {
	struct mutex update_lock;
	u64 table_gen, flushed_gen, update_table_gen;
	u32 update_reset_gen;
	bool update_pending;
	u32 programmed_gen;
	struct dma_fence *update_fence;
};
struct loonggpu_device {
	bool dma_retained;
	unsigned int vmid_gen;
	struct mutex vmid_lock, file_lock;
	struct loonggpu_vm *vmid_vm[8];
	struct loonggpu_gart gart;
	struct loonggpu_ring gpipe;
	struct {
		void *dev;
	} drm;
	struct {
		unsigned int leaked;
	} vmid_mgr;
};
static void loonggpu_device_retain_dma(struct loonggpu_device *adev)
{
	assert(adev->file_lock.held);
	adev->dma_retained = true;
}
static void loonggpu_reset_assert_held(struct loonggpu_device *adev) { (void)adev; }
struct dma_resv { bool pending; };
struct drm_gem_object { struct dma_resv *resv; };
struct drm_gpuvm {
	struct drm_gem_object *r_obj;
	unsigned int refs;
};
struct loonggpu_vm {
	struct drm_gpuvm gpuvm;
	struct loonggpu_device *adev;
	struct mutex lock;
	struct mutex pt_lock;
	struct mutex bind_admission_lock;
	struct dma_fence *last_use[LOONGGPU_RING_COUNT];
	struct dma_fence *update_fence, *mapping_fence;
	bool needs_flush, update_pending, update_program;
	u64 pt_gen, update_pt_gen;
	u32 update_reset_gen;
	int vmid_programmed;
	u32 programmed_gen;
	bool banned, gart_identity, rollback_failed, retained;
	const char *retained_stage;
	int retained_error;
	int vmid;
	unsigned int id, ticket_count, bind_inflight;
	u64 pd_addr;
};
struct idr {
	struct loonggpu_vm *vm;
};
struct loonggpu_fpriv {
	struct mutex vm_lock;
	struct idr vm_ids;
};
struct drm_file {
	void *driver_priv;
};
struct drm_device {
	int unused;
};
struct drm_loonggpu_vm_destroy {
	unsigned int pad, vm_id;
	u64 extensions;
};
static struct dma_fence pool[64];
static unsigned int allocated, kicked, undos, unmapped, vmids_freed, lookup_freed;
static int emit_error, alloc_error, kick_status, tickets, unmap_error, unmap_calls;
static int emit_calls, fail_emit_call;
static int space_calls, space_error;
static unsigned int space_sleeps;
static void (*space_sleep_hook)(void);
static struct loonggpu_ring *space_ring;
static u32 space_count;
static unsigned int programs;
static u32 programmed_vmid;
static u64 programmed_pd;
static bool fallback_complete;
static bool loonggpu_vm_flush_every_job;
static void (*wait_hook)(void);
static struct loonggpu_vm *idle_wait_vm;
static unsigned int idle_wait_slices;
static struct loonggpu_device dev;
static struct loonggpu_vm vm;
static bool retirement_testing, retire_access;
static int retire_access_error;
static void (*retire_sleep_hook)(void);
static int loonggpu_reset_read_lock(struct loonggpu_device *adev)
{
	assert(!retire_access && !vm.lock.held && !vm.pt_lock.held);
	if (retire_access_error) return retire_access_error;
	retire_access = true; return 0;
}
static void loonggpu_reset_read_unlock(struct loonggpu_device *adev)
{
	assert(retire_access && !vm.lock.held && !vm.pt_lock.held);
	retire_access = false;
}

static struct dma_fence *dma_fence_get(struct dma_fence *f)
{
	if (f) {
		assert(f->refs);
		f->refs++;
	}
	return f;
}
static void dma_fence_put(struct dma_fence *f)
{
	if (f) {
		assert(f->refs);
		f->refs--;
	}
}
static int dma_fence_get_status(struct dma_fence *f)
{
	assert(f->refs);
	return f->status;
}
static bool dma_fence_is_signaled(struct dma_fence *f)
{
	return dma_fence_get_status(f) != 0;
}
static long dma_fence_wait_timeout(struct dma_fence *f, bool intr, unsigned long left)
{
	assert(f->refs);
	if (idle_wait_vm) {
		assert(!idle_wait_vm->pt_lock.held);
		assert(left && left <= 20);
		assert(++idle_wait_slices <= 100);
	}
	if (wait_hook) {
		void (*hook)(void) = wait_hook;

		wait_hook = NULL;
		hook();
	}
	if (f->status)
		return left ? left : 1;
	if (f->delay && f->delay <= left) {
		jiffies += f->delay;
		f->delay = 0;
		f->status = 1;
		return 1;
	}
	if (f->delay)
		f->delay -= left;
	jiffies += left;
	return 0;
}
static struct dma_fence *new_fence(int status)
{
	struct dma_fence *f = &pool[allocated++];

	assert(allocated <= 64);
	*f = (struct dma_fence){.refs = 1, .status = status};
	return f;
}
static struct loonggpu_fence *loonggpu_fence_alloc(void)
{
	struct loonggpu_fence *raw;

	if (alloc_error)
		return NULL;
	raw = calloc(1, sizeof(*raw));
	assert(raw);
	raw->raw = 1;
	raw_live++;
	raw_allocs++;
	return raw;
}
static struct loonggpu_fence *loonggpu_vm_bind_fence_take_required(struct loonggpu_vm *v)
{
	assert(!retire_access && !v->lock.held && !v->pt_lock.held);
	int old=alloc_error; alloc_error=0;
	struct loonggpu_fence *f=loonggpu_fence_alloc(); alloc_error=old;
	return f;
}
static void kfree(struct loonggpu_fence *raw)
{
	if (!raw)
		return;
	assert(raw->raw && raw_live > 0);
	raw_live--;
	free(raw);
}
static struct dma_fence *loonggpu_fence_arm(struct loonggpu_ring *r,
					 struct loonggpu_fence *raw)
{
	struct dma_fence *f;

	assert(r->emit_lock.held && raw && raw->raw);
	kfree(raw);
	armed++;
	f = new_fence(0);
	f->seq = ++r->fence_drv.sync_seq;
	f->listed = true;
	return f;
}
static struct dma_fence *loonggpu_fence_create(struct loonggpu_ring *r)
{
	struct loonggpu_fence *raw = loonggpu_fence_alloc();

	return raw ? loonggpu_fence_arm(r, raw) : NULL;
}
static int loonggpu_mmu_ring_flush(struct loonggpu_ring *r, u32 vmid)
{
	assert(r->emit_lock.held);
	emit_calls++;
	return !fail_emit_call || emit_calls == fail_emit_call ? emit_error : 0;
}
static int loonggpu_ring_check_space(struct loonggpu_ring *r, u32 count)
{
	assert(r->emit_lock.held);
	space_ring = r;
	assert(count == 10 || count == 23);
	space_calls++;
	space_count = count;
	return space_error;
}
static void usleep_range(unsigned long low, unsigned long high)
{
	if (retirement_testing) {
		assert(!retire_access && !vm.lock.held && !vm.pt_lock.held);
		assert(!dev.gart.update_lock.held && !dev.gpipe.emit_lock.held);
		for (unsigned i=0;i<allocated;i++)
			if (!pool[i].status && pool[i].delay && !--pool[i].delay) pool[i].status=1;
		if (retire_sleep_hook) retire_sleep_hook();
	} else
		assert(space_ring && !space_ring->emit_lock.held);
	assert(!dev.gart.update_lock.held);
	assert(low && low <= high && high <= 100);
	space_sleeps++;
	assert(space_sleeps <= LOONGGPU_VM_FLUSH_TIMEOUT_MS);
	jiffies++; /* Deterministic scheduling delay, not a hardware clock model. */
	if (space_sleep_hook) {
		void (*hook)(void) = space_sleep_hook;
		space_sleep_hook = NULL;
		hook();
	}
}
static int loonggpu_mmu_ring_program_vmid(struct loonggpu_ring *r, u32 id, u64 addr)
{
	programs++;
	programmed_vmid = id;
	programmed_pd = addr;
	return loonggpu_mmu_ring_flush(r, id);
}
static int loonggpu_ring_emit_fence(struct loonggpu_ring *r, u32 seq)
{
	assert(seq == r->fence_drv.sync_seq + 1);
	emit_calls++;
	return !fail_emit_call || emit_calls == fail_emit_call ? emit_error : 0;
}
static int loonggpu_ring_emit_ib(struct loonggpu_ring *r, u64 addr, u32 count, u32 vmid)
{
	assert(r->emit_lock.held && addr == 0x10000 && count == 168 && !vmid);
	emit_calls++;
	return !fail_emit_call || emit_calls == fail_emit_call ? emit_error : 0;
}
static void finish_list(int status)
{
	for (unsigned int i = 0; i < allocated; i++) {
		if (!pool[i].listed)
			continue;
		pool[i].status = status;
		pool[i].listed = false;
		dma_fence_put(&pool[i]);
	}
}
static unsigned int budget_kick_delay;
static void loonggpu_ring_kick(struct loonggpu_ring *r)
{
	kicked++;
	if (kick_status)
		finish_list(kick_status);
	if (budget_kick_delay)
		for (unsigned int i = 0; i < allocated; i++)
			if (pool[i].listed && !pool[i].status)
				pool[i].delay = budget_kick_delay;
	/* Later maintenance/job overtakes the sequence before the waiter runs. */
	r->fence_drv.sync_seq += 2;
}
static void loonggpu_ring_undo(struct loonggpu_ring *r)
{
	undos++;
}
static void loonggpu_bo_dma_sync(void *bo, int dir)
{
}
static void loonggpu_fence_process(struct loonggpu_ring *r)
{
	assert(r->ready);
	if (fallback_complete)
		finish_list(1);
}
static bool dma_resv_test_signaled(struct dma_resv *resv, int usage)
{
	assert(usage == DMA_RESV_USAGE_BOOKKEEP);
	return !resv->pending;
}
static struct loonggpu_vm *idr_find(struct idr *ids, unsigned int id)
{
	return ids->vm;
}
static void idr_remove(struct idr *ids, unsigned int id)
{
	ids->vm = NULL;
}
static void idr_destroy(struct idr *ids)
{
	ids->vm = NULL;
}
#define idr_for_each_entry(ids, vm, id)                                                            \
	for ((id) = 0, (vm) = (ids)->vm; (id) < 1 && (vm); (id)++, (vm) = NULL)
static struct drm_gpuvm *drm_gpuvm_get(struct drm_gpuvm *v)
{
	assert(v->refs);
	v->refs++;
	return v;
}
static void drm_gpuvm_put(struct drm_gpuvm *v)
{
	assert(v->refs);
	if (!--v->refs)
		lookup_freed++;
}
static bool checking_close;
static int loonggpu_vm_wait_tickets(struct loonggpu_vm *v, unsigned int timeout)
{
	return tickets;
}
static int loonggpu_vm_unmap_all(struct loonggpu_vm *v)
{
	assert(v->banned && !v->pt_lock.held);
	if (checking_close || v->retained) assert(v->bind_admission_lock.held && !v->adev->file_lock.held);
	unmap_calls++;
	if (unmap_error)
		return unmap_error;
	unmapped++;
	return 0;
}
static void loonggpu_vmid_free(void *mgr, unsigned int id)
{
	vmids_freed++;
}

static void loonggpu_vm_pt_free_pending_locked(struct loonggpu_vm *v)
{
	assert(v->pt_lock.held && !v->needs_flush);
	assert(v->update_fence && dma_fence_get_status(v->update_fence) == 1);
}

static int bind_drain_error, bind_drain_calls;
static int loonggpu_vm_bind_drain(struct loonggpu_vm *vm)
{
	assert(vm->banned);
	if (checking_close || vm->retained) assert(vm->bind_admission_lock.held && !vm->adev->file_lock.held);
	bind_drain_calls++;
	return bind_drain_error;
}

#include "production.inc"

static struct loonggpu_device dev;
static struct loonggpu_vm vm;
static struct loonggpu_fpriv fpriv;
static struct drm_file file;
static struct drm_loonggpu_vm_destroy destroy_args;
static struct dma_resv vm_resv;
static struct drm_gem_object vm_resv_object = {.resv = &vm_resv};
static void reset(void)
{
	assert(!raw_live);
	raw_allocs = armed = emit_calls = fail_emit_call = 0;
	bind_drain_error = bind_drain_calls = 0;
	space_calls = space_error = 0;
	space_sleeps = 0;
	space_sleep_hook = NULL;
	space_ring = NULL;
	space_count = 0;
	programs = programmed_vmid = 0;
	programmed_pd = 0;
	memset(pool, 0, sizeof(pool));
	allocated = kicked = undos = unmapped = vmids_freed = lookup_freed = 0;
	emit_error = alloc_error = tickets = unmap_error = unmap_calls = 0;
	kick_status = 1;
	fallback_complete = false;
	wait_hook = NULL;
	idle_wait_vm = NULL;
	idle_wait_slices = 0;
	jiffies = 0;
	dev = (struct loonggpu_device){.gpipe = {.ready = true}};
	dev.gpipe.adev = &dev;
	vm_resv.pending = false;
	vm = (struct loonggpu_vm){.adev = &dev, .gpuvm = {.refs = 1, .r_obj = &vm_resv_object},
		.needs_flush = true, .vmid = 1, .vmid_programmed = -1};
	loonggpu_vm_register_vmid(&dev, &vm);
	dev.gart.table_gen = 1;
	loonggpu_vm_flush_every_job = false;
	fpriv = (struct loonggpu_fpriv){.vm_ids.vm = &vm};
	file.driver_priv = &fpriv;
	destroy_args = (struct drm_loonggpu_vm_destroy){0};
}
static void attach(unsigned int type, struct dma_fence *f)
{
	struct loonggpu_ring r = {.type = type};

	mutex_lock(&vm.pt_lock);
	loonggpu_vm_note_use(&vm, &r, f);
	mutex_unlock(&vm.pt_lock);
}
static int wait_vm(void)
{
	int ret;

	mutex_lock(&vm.pt_lock);
	ret = loonggpu_vm_wait_last_use(&vm);
	mutex_unlock(&vm.pt_lock);
	return ret;
}
static void other_destroy(void)
{
	assert(vm.gpuvm.refs == 2);
	fpriv.vm_ids.vm = NULL;
	drm_gpuvm_put(&vm.gpuvm);
	assert(vm.gpuvm.refs == 1 && !lookup_freed);
}
/* Each synchronous bind returns an owned, real maintenance completion. */
static int flush_vm(void)
{
	struct dma_fence *f = NULL;
	int ret = loonggpu_vm_flush_sync(&vm, NULL, &f);

	if (!ret) {
		assert(f == vm.update_fence && f->status == 1);
		dma_fence_put(f);
	} else {
		assert(!f);
	}
	assert(!vm.pt_lock.held && !dev.gart.update_lock.held);
	return ret;
}
static void concurrent_gart_update(void)
{
	assert(vm.pt_lock.held && !dev.gart.update_lock.held);
	assert(!dev.gpipe.emit_lock.held);
	/* Published is not completed: no state may claim the new mapping yet. */
	assert(vm.needs_flush && dev.gart.flushed_gen == 0);
	dev.gart.table_gen++;
}
static void concurrent_reset(void)
{
	loonggpu_vm_invalidate_hw(&dev);
}

static struct loonggpu_vm departing;
static bool close_departing;

static void release_other_vmid(void)
{
	struct loonggpu_fpriv owner = {.vm_ids.vm = &departing};
	struct drm_file owner_file = {.driver_priv = &owner};
	struct drm_loonggpu_vm_destroy args = {0};

	/* Deterministic interleaving after maintenance publication, before wait
	 * returns. The VM/BO teardown internals remain modeled by this fixture. */
	assert(vm.pt_lock.held && !dev.gart.update_lock.held);
	assert(!dev.gpipe.emit_lock.held && !departing.gart_identity);
	assert(dev.vmid_vm[departing.vmid] == &departing);
	if (close_departing)
		loonggpu_vm_close_all(&owner);
	else
		assert(!loonggpu_vm_destroy_ioctl(NULL, &args, &owner_file));
	assert(!owner.vm_ids.vm && departing.banned && !departing.gpuvm.refs);
	assert(!dev.vmid_vm[departing.vmid] && !dev.vmid_lock.held);
	assert(unmapped == 1 && vmids_freed == 1);
}

static void vmid_epoch_cases(void)
{
	/* Both client-directory and identity/VMID0 maintenance must survive
	 * unrelated client VM destruction. No hardware state was lost. */
	for (unsigned int identity = 0; identity < 2; identity++) {
		for (unsigned int close = 0; close < 2; close++) {
			for (unsigned int id = 2; id < 8; id++) {
				reset();
				vm.gart_identity = identity;
				departing = (struct loonggpu_vm){
					.adev = &dev, .vmid = id, .vmid_programmed = -1,
					.gpuvm = {.refs = 1, .r_obj = &vm_resv_object},
				};
				loonggpu_vm_register_vmid(&dev, &departing);
				close_departing = close;
				wait_hook = release_other_vmid;
				assert(!flush_vm());
				assert(!dev.vmid_gen && !vm.banned && kicked == 1);
				assert(dev.vmid_vm[vm.vmid] == &vm);
				assert(!flush_vm() && kicked == 1);
			}
		}
	}
	puts("PASS: unrelated VM destroy/close cannot invalidate client or identity maintenance");

	for (unsigned int id = 1; id < 8; id++) {
		struct loonggpu_vm next;
		struct dma_fence *out = NULL;

		reset();
		loonggpu_vm_unregister_vmid(&dev, &vm);
		vm.vmid = id;
		vm.pd_addr = 0x100000;
		loonggpu_vm_register_vmid(&dev, &vm);
		assert(!flush_vm() && programs == 1);
		assert(!loonggpu_vm_destroy_ioctl(NULL, &destroy_args, &file));
		assert(vm.banned && !dev.vmid_vm[id] && !dev.vmid_gen);

		/* Fresh VM construction starts with no installed directory. Even
		 * with matching epoch and no dirty PTEs, a reused ID must program its
		 * new root. Model construction; execute real registration/prepare. */
		next = (struct loonggpu_vm){
			.adev = &dev, .vmid = id, .vmid_programmed = -1,
			.pd_addr = 0x200000,
		};
		loonggpu_vm_register_vmid(&dev, &next);
		/* A stale unregister cannot remove the replacement owner. */
		loonggpu_vm_unregister_vmid(&dev, &vm);
		assert(dev.vmid_vm[id] == &next && !dev.vmid_gen);
		assert(flush_vm() == -ENOENT && kicked == 1);

		emit_error = -ENOSPC;
		assert(loonggpu_vm_flush_sync(&next, NULL, &out) == -ENOSPC);
		assert(!out && next.vmid_programmed == -1 && kicked == 1);
		emit_error = 0;
		assert(!loonggpu_vm_flush_sync(&next, NULL, &out));
		assert(out && out->status == 1 && next.vmid_programmed == (int)id);
		assert(programs == 2 && programmed_vmid == id && programmed_pd == next.pd_addr);
		assert(kicked == 2 && !dev.vmid_gen);
		dma_fence_put(out);
		out = NULL;

		loonggpu_vm_invalidate_hw(&dev);
		assert(!loonggpu_vm_flush_sync(&next, NULL, &out));
		assert(out && next.programmed_gen == dev.vmid_gen);
		assert(programs == 3 && kicked == 3);
		dma_fence_put(out);
	}
	puts("PASS: reused VMIDs install new roots, reject old owners and still honor hardware epochs");

	for (unsigned int error = 0; error < 2; error++) {
		reset();
		struct dma_fence *use = new_fence(error ? -EIO : 0);

		attach(LOONGGPU_RING_XDMA, use);
		dma_fence_put(use);
		assert(loonggpu_vm_destroy_ioctl(NULL, &destroy_args, &file) ==
		       (error ? -EIO : -ETIMEDOUT));
		assert(dev.vmid_vm[vm.vmid] == &vm && !vmids_freed);
		assert(!dev.vmid_gen && use->refs == 1);
		loonggpu_vm_close_all(&fpriv);
		assert(dev.vmid_vm[vm.vmid] == &vm && !vmids_freed);
		assert(vm.retained && dev.dma_retained && vm.gpuvm.refs == 1);
	}
	puts("PASS: unfinished/error consumers retain the VMID owner across destroy and close");
}

static void prepared_maintenance_cases(void)
{
	/* Complete, emission error, banned VM, failed completion, timeout,
	 * lost interrupt, already current, and failed old use respectively.
	 */
	const int expected[] = {0, -ENOSPC, -ENOENT, -EIO, -ETIMEDOUT, 0, 0, -EIO};

	for (unsigned int test = 0; test < ARRAY_SIZE(expected); test++) {
		struct loonggpu_fence *prepared, *saved;
		struct dma_fence *out = NULL;
		bool consumed = test == 0 || test == 3 || test == 4 || test == 5;
		int before_armed, before_allocs;

		reset();
		if (test == 6)
			assert(!flush_vm());
		prepared = saved = loonggpu_fence_alloc();
		assert(prepared && raw_live == 1);
		before_armed = armed;
		before_allocs = raw_allocs;
		alloc_error = 1; /* Maintenance must use the supplied storage. */
		if (test == 1)
			emit_error = -ENOSPC;
		if (test == 2)
			vm.banned = true;
		if (test == 3)
			kick_status = -EIO;
		if (test == 4 || test == 5)
			kick_status = 0;
		if (test == 5)
			fallback_complete = true;
		if (test == 7) {
			struct dma_fence *old = new_fence(-EIO);

			attach(LOONGGPU_RING_BPIPE, old);
			dma_fence_put(old);
		}
		assert(loonggpu_vm_flush_sync(&vm, &prepared, &out) == expected[test]);
		assert(prepared == (consumed ? NULL : saved));
		assert(raw_live == !consumed && raw_allocs == before_allocs);
		assert(armed == before_armed + consumed);
		assert(!vm.pt_lock.held && !dev.gart.update_lock.held && !dev.gpipe.emit_lock.held);
		if (expected[test])
			assert(!out);
		else
			assert(out && out->status == 1);
		dma_fence_put(out);
		kfree(prepared);
		assert(!raw_live);
	}
	for (int stage = 1; stage <= 3; stage++) {
		struct loonggpu_fence *prepared, *saved;
		struct dma_fence *out = NULL;

		reset();
		prepared = saved = loonggpu_fence_alloc();
		fail_emit_call = stage;
		emit_error = -ENOSPC;
		alloc_error = 1;
		assert(loonggpu_vm_flush_sync(&vm, &prepared, &out) == -ENOSPC);
		assert(prepared == saved && raw_live == 1 && raw_allocs == 1);
		assert(emit_calls == stage && !armed && !kicked && undos == 1 && !out);
		assert(!dev.gpipe.fence_drv.sync_seq && !vm.update_fence && !vm.last_use[0]);
		kfree(prepared);
	}
	puts("PASS: prepared storage transfers once and survives pre-arm errors/reuse");
	puts("PASS: every packet-stage failure undoes staging without arming or reallocating");
}

static void maintenance_capacity_cases(void)
{
	/* Client VMID install, identity, kernel-only and banned withdrawal. */
	for (unsigned int target = 0; target < 4; target++) {
		const int errors[] = {0, -ETIMEDOUT, -EINVAL};
		for (unsigned int i = 0; i < ARRAY_SIZE(errors); i++) {
			reset();
			struct loonggpu_fence *prepared = loonggpu_fence_alloc(), *saved = prepared;
			struct dma_fence *out = NULL;
			vm.gart_identity = target == 1;
			vm.banned = target == 3;
			space_error = errors[i] == -ETIMEDOUT ? -EAGAIN : errors[i];
			alloc_error = 1; /* No replacement of the caller's reserved fence. */
			if (target != 2)
				mutex_lock(&vm.pt_lock);
			int ret = loonggpu_vm_prepare_update(&dev, target == 2 ? NULL : &vm,
							    &prepared, &out, target == 3, false, NULL);
			if (target != 2)
				mutex_unlock(&vm.pt_lock);
			assert(ret == errors[i]);
			assert(space_calls == (errors[i] == -ETIMEDOUT ? LOONGGPU_VM_FLUSH_TIMEOUT_MS + 1 : 1));
			assert(space_sleeps == (errors[i] == -ETIMEDOUT ? LOONGGPU_VM_FLUSH_TIMEOUT_MS : 0));
			assert(space_count == (target == 0 || target == 3 ? 23u : 10u));
			assert(vm.banned == (target == 3) && raw_allocs == 1);
			if (ret) {
				assert(prepared == saved && raw_live == 1 && !out);
				assert(!emit_calls && !armed && !kicked && undos == 1);
				assert(!dev.gpipe.fence_drv.sync_seq && !vm.update_fence && !vm.last_use[0]);
				assert(!dev.gart.update_fence && !dev.gart.flushed_gen);
				assert(vm.needs_flush && vm.vmid_programmed == -1);
			} else {
				assert(!prepared && !raw_live && armed == 1 && kicked == 1);
				assert(out && out->status == 1 && dev.gart.flushed_gen == 1);
			}
			assert(!vm.pt_lock.held && !dev.gart.update_lock.held && !dev.gpipe.emit_lock.held);
			dma_fence_put(out);
			kfree(prepared);
		}
	}
	puts("PASS: capacity preflight precedes all packets and fence ownership for client, identity, kernel and banned-retirement maintenance");

	reset();
	assert(!flush_vm());
	struct dma_fence *previous = vm.update_fence;
	unsigned int old_refs = previous->refs, old_kicks = kicked;
	u32 old_seq = dev.gpipe.fence_drv.sync_seq;
	int old_armed = armed, old_emits = emit_calls;
	struct loonggpu_fence *prepared = loonggpu_fence_alloc(), *saved = prepared;
	struct dma_fence *out = NULL;
	vm.needs_flush = true;
	dev.gart.table_gen++;
	space_error = -EAGAIN;
	assert(loonggpu_vm_flush_sync(&vm, &prepared, &out) == -ETIMEDOUT);
	assert(!out && prepared == saved && previous->refs == old_refs);
	assert(vm.update_fence == previous && dev.gart.update_fence == previous);
	assert(vm.needs_flush && dev.gart.flushed_gen == 1 && dev.gart.table_gen == 2);
	assert(dev.gpipe.fence_drv.sync_seq == old_seq && armed == old_armed && kicked == old_kicks);
	assert(emit_calls == old_emits && !vm.banned);
	kfree(prepared);
	puts("PASS: capacity timeout preserves previous completion, dirty state and epochs without new sequence or publication");
}

static void retirement_wait(void)
{
	assert(vm.banned && !vm.lock.held && !vm.pt_lock.held && !retire_access);
}

static unsigned retire_mode, retire_steps;
static void retirement_interleave(void)
{
	retirement_wait();
	if (retire_steps++) return;
	switch (retire_mode) {
	case 0: finish_list(1); break;
	case 1:
		finish_list(-EIO);
		dma_fence_put(dev.gart.update_fence);
		dev.gart.update_fence=new_fence(1);
		break;
	case 2: finish_list(-EAGAIN); retire_access_error=-EBUSY; break;
	case 3: finish_list(1); atomic_inc(&dev.vmid_gen); kick_status=1; break;
	case 4: space_error=0; break;
	case 6: vm.rollback_failed=true; break;
	default: break;
	}
}
static void final_retirement_yield_cases(void)
{
	for (retire_mode=0;retire_mode<9;retire_mode++) {
		reset();vm.banned=true;retire_steps=0;retire_access_error=0;
		retirement_testing=true;retire_sleep_hook=retirement_interleave;
		struct loonggpu_fence *raw=retire_mode==5 ? NULL : loonggpu_fence_alloc();
		if (retire_mode<=3 || retire_mode==6 || retire_mode==8) kick_status=0;
		if (retire_mode==4 || retire_mode==7) space_error=-EAGAIN;
		if (retire_mode==7) jiffies=~0UL-99;
		alloc_error=1; /* Only guaranteed refill may allocate after entry. */
		int expected=retire_mode==1 || retire_mode==6 ? -EIO : retire_mode==2 ? -EAGAIN :
			retire_mode==7 || retire_mode==8 ? -ETIMEDOUT : 0;
		int ret=loonggpu_vm_lock_retirement(&vm,&raw);
		assert(ret==expected && !unmapped && !vmids_freed);
		assert(retire_access==!ret && vm.lock.held==!ret && !vm.pt_lock.held);
		if (!ret) {mutex_unlock(&vm.lock);loonggpu_reset_read_unlock(&dev);}
		if (retire_mode==3) assert(kicked==2 && raw_allocs==2);
		if (retire_mode==7 || retire_mode==8) assert(space_sleeps==200);
		for (unsigned i=0;i<allocated;i++) {
			unsigned owners=pool[i].listed + (dev.gart.update_fence==&pool[i]) +
				(vm.update_fence==&pool[i]);
			for (unsigned j=0;j<LOONGGPU_RING_COUNT;j++) owners+=vm.last_use[j]==&pool[i];
			assert(pool[i].refs==owners);
		}
		kfree(raw);assert(!raw_live);
		retirement_testing=false;retire_sleep_hook=NULL;retire_access_error=0;
	}
	puts("PASS: final withdrawal yields reset/VM/PT on pending/capacity, retains exact errors across slot replacement/access refusal, reinstalls reset epochs with lock-free guaranteed refill, rejects failed journals, and bounds wrap-safe waits without releasing owners");
}

static void banned_retirement_cases(void)
{
	final_retirement_yield_cases();
	const int expected[] = {0, -EIO, -EIO, -EIO, -ETIMEDOUT,
		-EIO, -ENODEV, -ENOSPC, -EIO, -ETIMEDOUT, 0};

	for (unsigned int test = 0; test < ARRAY_SIZE(expected); test++) {
		struct loonggpu_fence *prepared;
		bool emitted = test == 0 || test == 8 || test == 9 || test == 10;

		reset();
		vm.banned = test != 1;
		vm.rollback_failed = test == 2;
		if (test == 3 || test == 4 || test == 10) {
			struct dma_fence *old = new_fence(test == 3 ? -EIO : 0);

			if (test == 10)
				old->delay = 25;
			attach(LOONGGPU_RING_XDMA, old);
			dma_fence_put(old);
		}
		if (test == 5)
			dev.gart.update_fence = new_fence(-EIO);
		if (test == 6)
			dev.gpipe.ready = false;
		if (test == 7)
			emit_error = -ENOSPC;
		if (test == 8 || test == 9)
			kick_status = test == 8 ? -EIO : 0;
		prepared = loonggpu_fence_alloc();
		alloc_error = 1;
		retirement_testing = true; retire_sleep_hook = retirement_wait;
		assert(loonggpu_vm_lock_retirement(&vm, &prepared) == expected[test]);
		assert(vm.lock.held == !expected[test] && retire_access == !expected[test]);
		if (!expected[test]) {
			mutex_unlock(&vm.lock);
			loonggpu_reset_read_unlock(&dev);
		}
		retirement_testing = false; retire_sleep_hook = NULL;
		assert(vm.banned == (test != 1));
		assert(!vm.pt_lock.held && !dev.gart.update_lock.held && !dev.gpipe.emit_lock.held);
		assert(kicked == emitted && armed == emitted && raw_allocs == 1);
		if (!expected[test]) {
			assert(!vm.needs_flush && vm.update_fence->status == 1 && !prepared);
			assert(!loonggpu_vm_destroy_ioctl(NULL, &destroy_args, &file));
			assert(unmapped == 1 && vmids_freed == 1);
		} else {
			assert(vm.needs_flush && !unmapped && !vmids_freed);
		}
		kfree(prepared);
	}
	/* Ordinary dispatch/flush still rejects a banned VM before emission. */
	reset();
	vm.banned = true;
	assert(flush_vm() == -ENOENT && !kicked && !armed && !raw_allocs);
	puts("PASS: banned withdrawal completes maintenance without unbanning consumers");
	puts("PASS: retirement retains hardware failures, timeouts and failed journals");
}

static void kernel_gart_mutation(void)
{
	assert(!dev.gart.update_lock.held && !dev.gpipe.emit_lock.held);
	assert(!vm.pt_lock.held && !dev.gart.flushed_gen);
	dev.gart.table_gen++;
}

static void kernel_maintenance_cases(void)
{
	struct dma_fence *f, *again;

	reset();
	assert(!loonggpu_vm_prepare_kernel(&dev, &f));
	assert(f && f == dev.gart.update_fence && f->status == 1 && f->refs == 2);
	assert(emit_calls == 2 && kicked == 1 && armed == 1);
	assert(!vm.update_fence && !vm.last_use[0] && vm.needs_flush);
	assert(!loonggpu_vm_prepare_kernel(&dev, &again));
	assert(again == f && f->refs == 3 && kicked == 1 && raw_allocs == 1);
	dma_fence_put(again);
	dma_fence_put(f);
	/* A client maintenance frame replaces the same shared GART completion. */
	assert(!flush_vm() && kicked == 2);
	assert(!loonggpu_vm_prepare_kernel(&dev, &f));
	assert(f == vm.update_fence && kicked == 2 && f->status == 1);
	dma_fence_put(f);
	puts("PASS: kernel/client consumers share maintenance ownership and completed reuse");

	reset();
	wait_hook = kernel_gart_mutation;
	assert(!loonggpu_vm_prepare_kernel(&dev, &f));
	assert(dev.gart.flushed_gen == 1 && dev.gart.table_gen == 2);
	dma_fence_put(f);
	assert(!loonggpu_vm_prepare_kernel(&dev, &f) && kicked == 2);
	assert(dev.gart.flushed_gen == 2);
	dma_fence_put(f);
	loonggpu_vm_invalidate_hw(&dev);
	assert(!loonggpu_vm_prepare_kernel(&dev, &f) && kicked == 3);
	assert(dev.gart.programmed_gen == dev.vmid_gen);
	dma_fence_put(f);
	reset();
	wait_hook = concurrent_reset;
	assert(loonggpu_vm_prepare_kernel(&dev, &f) == -EAGAIN);
	assert(f && f->status == 1 && dev.gart.programmed_gen == 0);
	dma_fence_put(f);
	assert(!loonggpu_vm_prepare_kernel(&dev, &f) && kicked == 2);
	assert(dev.gart.programmed_gen == 1);
	dma_fence_put(f);
	puts("PASS: kernel maintenance captures GART/reset epochs without consuming later updates");

	for (int stage = 0; stage < 4; stage++) {
		reset();
		f = (void *)1;
		if (!stage)
			dev.gpipe.ready = false;
		else if (stage == 1)
			alloc_error = 1;
		else {
			emit_error = -ENOSPC;
			fail_emit_call = stage - 1;
		}
		assert(loonggpu_vm_prepare_kernel(&dev, &f) ==
		       (!stage ? -ENODEV : stage == 1 ? -ENOMEM : -ENOSPC));
		assert(!f && !kicked && !armed && !raw_live && !dev.gart.update_fence);
		assert(!dev.gpipe.fence_drv.sync_seq);
	}
	for (int status = -1; status <= 1; status++) {
		int ret;

		reset();
		kick_status = status < 0 ? -EIO : 0;
		fallback_complete = status == 1;
		ret = loonggpu_vm_prepare_kernel(&dev, &f);

		assert(ret == (status < 0 ? -EIO : status == 0 ? -ETIMEDOUT : 0));
		assert(f && f == dev.gart.update_fence && !vm.banned);
		if (ret) {
			assert(!dev.gart.flushed_gen);
			assert(loonggpu_vm_prepare_kernel(&dev, &again) == ret);
			assert(again == f && kicked == 1 && raw_allocs == 1);
			dma_fence_put(again);
			assert(flush_vm() == ret && kicked == 1);
		} else {
			assert(f->status == 1 && dev.gart.flushed_gen == 1);
		}
		dma_fence_put(f);
		assert(dev.gart.update_fence->refs >= 1);
	}
	puts("PASS: kernel pre-kick failures inert; shared failed/unfinished completion retained");
}

static void bpipe_submit_cases(void)
{
	bool pending;

	/* Preparation errors must preserve the resources even before BPIPE kick. */
	for (int failure = 0; failure < 5; failure++) {
		bool pending = true;
		int ret;

		reset();
		alloc_error = failure == 1;
		if (failure == 2)
			emit_error = -ENOSPC;
		if (failure == 3)
			kick_status = 0;
		if (failure == 4)
			kick_status = -EIO;
		ret = loonggpu_bpipe_test_prepare(&dev, &pending);
		assert(ret == (!failure ? 0 : failure == 1 ? -ENOMEM :
			      failure == 2 ? -ENOSPC : failure == 3 ? -ETIMEDOUT : -EIO));
		assert(pending == (failure >= 3));
		if (dev.gart.update_fence)
			assert(dev.gart.update_fence->refs == (failure == 3 ? 2 : 1));
	}

	for (unsigned int count = 0; count < 2; count++) {
		for (int failure = 0; failure < 6; failure++) {
			struct loonggpu_ring bpipe = { .adev = &dev, .ready = true,
				.type = LOONGGPU_RING_BPIPE };
			struct dma_fence *old;
			bool pending = false;
			int ret;

			reset();
			/* An older job must not be force-signaled on staging failure. */
			old = new_fence(0);
			old->listed = true;
			dma_fence_get(old);
			alloc_error = failure == 1;
			if (failure == 2 || failure == 3) {
				emit_error = -ENOSPC;
				fail_emit_call = failure == 2 ? 1 : count ? 2 : 1;
			}
			if (failure == 4)
				kick_status = 0;
			if (failure == 5)
				kick_status = -EIO;
			ret = loonggpu_bpipe_test_submit(&bpipe,
							count ? 0x10000 : 0, count ? 168 : 0,
							&pending);
			assert(ret == (!failure ? 0 : failure == 1 ? -ENOMEM :
				      failure < 4 ? -ENOSPC : failure == 4 ? -ETIMEDOUT : -EIO));
			assert(pending == (failure >= 4));
			if (failure && failure < 4) {
				assert(old->status == 0 && old->refs == 2 && old->listed);
				assert(!armed && !kicked && !bpipe.fence_drv.sync_seq);
			} else {
				assert(armed == 1 && kicked == 1);
			}
			assert(!raw_live && !bpipe.emit_lock.held);
			dma_fence_put(old);
		}
	}
	reset();
	dev.gpipe.adev = &dev;
	dev.gpipe.fence_drv.sync_seq = UINT_MAX;
	kick_status = 0;
	fallback_complete = true;

	assert(!loonggpu_bpipe_test_submit(&dev.gpipe, 0x10000, 168, &pending));
	assert(!pending && pool[0].seq == 0 && !pool[0].refs);
	puts("PASS: BPIPE staged arm, older-job isolation, immediate IRQ and wrap");
}

static void withdrawal_failure_cases(void)
{
	const int errors[] = {-EIO, -ENOMEM, -ETIMEDOUT, -EAGAIN, -EBUSY, -EINTR, -ENODEV};
	for (unsigned i = 0; i < ARRAY_SIZE(errors); i++) {
		reset();
		unmap_error = errors[i];
		assert(loonggpu_vm_destroy_ioctl(NULL, &destroy_args, &file) == errors[i]);
		assert(unmap_calls == 1 && !unmapped && !vmids_freed && !lookup_freed);
		assert(vm.banned && vm.gpuvm.refs == 1 && fpriv.vm_ids.vm == &vm);
		assert(dev.vmid_vm[vm.vmid] == &vm && !vm.retained && !dev.dma_retained);
		assert(!fpriv.vm_lock.held);
		/* A recoverable modeled withdrawal may succeed on an explicit retry. */
		unmap_error = 0;
		assert(!loonggpu_vm_destroy_ioctl(NULL, &destroy_args, &file));
		assert(unmap_calls == 2 && unmapped == 1 && vmids_freed == 1 && lookup_freed == 1);
		assert(!fpriv.vm_ids.vm && !dev.vmid_vm[vm.vmid]);

		reset();
		unmap_error = errors[i];
		loonggpu_vm_close_all(&fpriv);
		assert(unmap_calls == 1 && !unmapped && !vmids_freed && !lookup_freed);
		assert(vm.retained && dev.dma_retained && dev.vmid_mgr.leaked == 1);
		assert(!strcmp(vm.retained_stage, "unmap") && vm.retained_error == errors[i]);
		assert(vm.gpuvm.refs == 1 && dev.vmid_vm[vm.vmid] == &vm && !fpriv.vm_ids.vm);
	}
	puts("PASS: withdrawal failure preserves destroy IDR/VMID for retry; close transfers the same ownership to retained device state");
}

static void reap_at_close_publication(struct mutex *lock)
{
	if (lock != &dev.file_lock) return;
	/* The transferred owner is now visible to a concurrent reaper. No
	 * later close operation may unlock a mutex in that potentially freed VM. */
	assert(vm.retained && !vm.bind_admission_lock.held);
	assert(dev.dma_retained && dev.vmid_mgr.leaked == 1 && vm.gpuvm.refs == 1);
	unlock_hook = NULL;
	checking_close = false;
	unmap_error = 0; /* Controlled normal retry, not fault DMA-stop evidence. */
	loonggpu_vm_reap_retained(&dev);
	assert(!vm.retained && !vm.gpuvm.refs && lookup_freed == 1 && vmids_freed == 1);
}
static void close_publication_order(void)
{
	reset();
	unmap_error = -ENOMEM;
	unlock_hook = reap_at_close_publication;
	checking_close = true;
	loonggpu_vm_close_all(&fpriv);
	assert(!unlock_hook && !fpriv.vm_ids.vm && !dev.vmid_vm[1]);
	assert(!vm.bind_admission_lock.held && !dev.file_lock.held);
	puts("PASS: close releases per-VM serialization before retained publication permits final retirement");
}

static void retained_cause_cases(void)
{
	const char *stages[] = {"bind", "use", "tickets", "unmap"};
	const int errors[] = {-EBUSY, -EIO, -ETIMEDOUT, -ENOMEM};
	for (unsigned i = 0; i < ARRAY_SIZE(stages); i++) {
		reset();
		if (i == 0) bind_drain_error = errors[i];
		if (i == 1) {
			struct dma_fence *f = new_fence(errors[i]);
			attach(LOONGGPU_RING_XDMA, f); dma_fence_put(f);
		}
		if (i == 2) tickets = errors[i];
		if (i == 3) unmap_error = errors[i];
		checking_close = true;
		loonggpu_vm_close_all(&fpriv);
		checking_close = false;
		assert(!vm.bind_admission_lock.held && !dev.file_lock.held);
		assert(vm.retained && dev.dma_retained && dev.vmid_vm[1] == &vm);
		assert(vm.gpuvm.refs == 1 && !fpriv.vm_ids.vm && !vmids_freed);
		assert(!strcmp(vm.retained_stage, stages[i]) && vm.retained_error == errors[i]);
		/* A different current blocker must not replace the original cause. */
		bind_drain_error = -EINTR;
		loonggpu_vm_reap_retained(&dev);
		assert(vm.retained && vm.gpuvm.refs == 1 && !vmids_freed);
		assert(!strcmp(vm.retained_stage, stages[i]) && vm.retained_error == errors[i]);
	}
	puts("PASS: four close failure stages preserve exact errno and ownership across later reaper refusal");
}

static void retained_reap_cases(void)
{
	for (unsigned ring = 0; ring < LOONGGPU_RING_COUNT; ring++)
	for (unsigned blocked = 0; blocked < 13; blocked++) {
		reset();
		vm.retained = vm.banned = dev.dma_retained = true;
		dev.vmid_mgr.leaked = 1;
		fpriv.vm_ids.vm = NULL;
		if (blocked == 1) { vm.retained = false; dev.vmid_mgr.leaked = 0; }
		if (blocked == 2) vm.banned = false;
		if (blocked == 3) vm.rollback_failed = true;
		if (blocked == 4) vm.bind_inflight = 1;
		if (blocked == 5) vm.mapping_fence = new_fence(0);
		if (blocked == 6) vm_resv.pending = true;
		if (blocked == 7 || blocked == 8) {
			struct dma_fence *f = new_fence(blocked == 7 ? 0 : -EIO);
			attach(ring, f); dma_fence_put(f);
		}
		if (blocked == 9) tickets = 1;
		if (blocked == 10) bind_drain_error = -EBUSY;
		if (blocked == 11) unmap_error = -EAGAIN;
		if (blocked == 12) mutex_lock(&vm.bind_admission_lock);
		loonggpu_vm_close_delay_ms = 5;
		loonggpu_vm_reap_retained(&dev);
		assert(!dev.vmid_lock.held && !vm.pt_lock.held && !vm.lock.held);
		assert(!dev.vmid_gen);
		if (!blocked) {
			assert(!vm.retained && !vm.gpuvm.refs && !dev.vmid_vm[1]);
			assert(!dev.vmid_mgr.leaked && vmids_freed == 1 && lookup_freed == 1);
			assert(unmap_calls == 1 && unmapped == 1 && bind_drain_calls == 1);
			assert(jiffies == 5);
		} else {
			assert(vm.gpuvm.refs == 1 && dev.vmid_vm[1] == &vm);
			assert(!vmids_freed && !lookup_freed && !unmapped);
			assert(vm.retained == (blocked != 1));
			assert(dev.vmid_mgr.leaked == (blocked != 1));
			assert(unmap_calls == (blocked == 11));
			assert(bind_drain_calls == (blocked == 10 || blocked == 11));
			assert(jiffies == (blocked == 11 ? 5 : 0));
			if (blocked == 8) assert(vm.last_use[ring]->status == -EIO);
		}
		if (blocked == 12) mutex_unlock(&vm.bind_admission_lock);
		assert(!vm.bind_admission_lock.held && !dev.file_lock.held);
		loonggpu_vm_close_delay_ms = 0;
	}
	puts("PASS: retained reaper preserves pending/error/quarantine owners and skips live VMs without waiting for external producers");

	/* Actual close transfers its owner; a later successful normal withdrawal
	 * releases exactly that owner plus the temporary registry reference. */
	reset();
	unmap_error = -EBUSY;
	loonggpu_vm_close_all(&fpriv);
	assert(vm.retained && vm.gpuvm.refs == 1 && dev.vmid_mgr.leaked == 1);
	unmap_error = 0;
	loonggpu_vm_reap_retained(&dev);
	loonggpu_vm_reap_retained(&dev);
	assert(unmap_calls == 2 && unmapped == 1 && vmids_freed == 1 && lookup_freed == 1);
	assert(!vm.retained && !dev.vmid_mgr.leaked && !dev.vmid_vm[1]);
	puts("PASS: transient close withdrawal failure can retire once through a later reaper pass");

	for (int status = -EIO; status <= 0; status += EIO) {
		reset();
		vm.banned = vm.retained = true;
		dev.vmid_mgr.leaked = 2;
		struct dma_fence *f = new_fence(status);
		attach(LOONGGPU_RING_XDMA, f); dma_fence_put(f);
		struct loonggpu_vm ready = {.adev = &dev, .vmid = 2,
			.gpuvm = {.refs = 1, .r_obj = &vm_resv_object},
			.banned = true, .retained = true};
		loonggpu_vm_register_vmid(&dev, &ready);
		loonggpu_vm_reap_retained(&dev);
		assert(vm.retained && vm.gpuvm.refs == 1 && dev.vmid_vm[1] == &vm);
		assert(!ready.retained && !ready.gpuvm.refs && !dev.vmid_vm[2]);
		assert(dev.vmid_mgr.leaked == 1 && vmids_freed == 1 && unmapped == 1);
		if (!status) {
			f->status = 1;
			loonggpu_vm_reap_retained(&dev);
			assert(!dev.vmid_mgr.leaked && vmids_freed == 2 && !vm.gpuvm.refs);
		}
	}
	puts("PASS: one retained error or pending VM does not block independent reclaim; later normal completion permits retirement");
}

static void pending_use_snapshot_cases(void)
{
	for (unsigned first = 0; first < LOONGGPU_RING_COUNT; first++) {
		for (unsigned failed = 0; failed <= LOONGGPU_RING_COUNT; failed++) {
			reset();
			struct dma_fence *pending = NULL;
			struct dma_fence *f[LOONGGPU_RING_COUNT];
			for (unsigned i = 0; i < LOONGGPU_RING_COUNT; i++) {
				f[i] = new_fence(i == first ? 0 : 1);
				if (i == failed) f[i]->status = -EIO;
				attach(i, f[i]);
			}
			mutex_lock(&vm.pt_lock);
			int ret = loonggpu_vm_pending_use(&vm, &pending);
			mutex_unlock(&vm.pt_lock);
			assert(ret == (failed < LOONGGPU_RING_COUNT ? -EIO : 1));
			assert(vm.banned == (ret < 0));
			if (ret > 0) {
				assert(pending == f[first] && pending->refs == 3);
				/* Owned snapshot survives replacement of the VM slot. */
				struct dma_fence *next = new_fence(1);
				attach(first, next);
				assert(pending->refs == 2 && !pending->status);
				dma_fence_put(pending);
			} else assert(!pending);
			assert(!kicked && !undos && !jiffies);
		}
	}
	reset();
	struct dma_fence *pending = (void *)1;
	mutex_lock(&vm.pt_lock);
	assert(!loonggpu_vm_pending_use(&vm, &pending) && !pending);
	mutex_unlock(&vm.pt_lock);
	puts("PASS: GPUVM pending-use snapshot checks all four engines, owns selected fence across slot replacement, and performs no wait/hardware effect");
}

/* Run a second real maintenance operation before the first waiter resumes.
 * This models CPU interleaving, not a second GPU or a DMA stop guarantee. */
static struct dma_fence *outer_update, *nested_update, *old_consumer;
static unsigned nested_mode;
static void nested_maintenance(void)
{
	outer_update = dev.gart.update_fence;
	assert(outer_update && outer_update->status == 1);
	dev.gart.table_gen++;
	kick_status = nested_mode == 1 ? -EIO : nested_mode == 2 ? 0 : 1;
	int expected = nested_mode == 1 ? -EIO : nested_mode == 2 ? -ETIMEDOUT : 0;
	assert(loonggpu_vm_prepare_kernel(&dev, &nested_update) == expected);
	assert(nested_update != outer_update);
	assert(dev.gart.flushed_gen == (nested_mode ? 1u : 2u) && kicked == 2);
}

static void complete_old_after_independent_update(void)
{
	assert(!dev.gart.update_lock.held && !dev.gpipe.emit_lock.held);
	assert(vm.pt_lock.held && !vm.update_fence && !old_consumer->status);
	dev.gart.table_gen = 2;
	kick_status = nested_mode ? -EIO : 1;
	assert(loonggpu_vm_prepare_kernel(&dev, &nested_update) ==
	       (nested_mode ? -EIO : 0));
	old_consumer->status = 1;
}
static int peer_status;
static void complete_shared_predecessor(void)
{
	assert(!dev.gart.update_lock.held && !dev.gpipe.emit_lock.held);
	assert(!kicked && !raw_allocs && !armed);
	dev.gart.update_fence->status = peer_status;
	dev.gart.table_gen = 2;
}

static void maintenance_unlock_cases(void)
{
	for (nested_mode = 0; nested_mode < 3; nested_mode++)
	for (unsigned kernel = 0; kernel < 2; kernel++) {
		reset();
		struct dma_fence *out = NULL;
		wait_hook = nested_maintenance;
		int ret = kernel ? loonggpu_vm_prepare_kernel(&dev, &out) :
			loonggpu_vm_flush_sync(&vm, NULL, &out);
		assert(!ret && out == outer_update && out != dev.gart.update_fence);
		assert(out->status == 1 && dev.gart.update_fence == nested_update);
		/* The older caller cannot overwrite the newer completed generation. */
		assert(dev.gart.flushed_gen == (nested_mode ? 1u : 2u) && kicked == 2);
		assert(!dev.gart.update_lock.held && !dev.gpipe.emit_lock.held);
		dma_fence_put(out);
		dma_fence_put(nested_update);
		assert(outer_update->refs == (kernel ? 0u : 2u));
		assert(nested_update->refs == (nested_mode == 2 ? 2u : 1u));
	}
	puts("PASS: a second maintenance producer progresses during completion wait; older return preserves exact fence and newer generation");
	for (nested_mode = 0; nested_mode < 2; nested_mode++) {
		reset();
		old_consumer = new_fence(0);
		attach(LOONGGPU_RING_XDMA, old_consumer);
		wait_hook = complete_old_after_independent_update;
		struct dma_fence *out = NULL;
		assert(loonggpu_vm_flush_sync(&vm, NULL, &out) ==
		       (nested_mode ? -EIO : 0));
		if (!nested_mode) {
			assert(kicked == 2 && dev.gart.flushed_gen == 2 &&
			       out == vm.update_fence && !vm.needs_flush);
		} else {
			assert(kicked == 1 && !out && !vm.update_fence && vm.needs_flush);
			assert(dev.gart.update_fence == nested_update &&
			       nested_update->status == -EIO && !dev.gart.flushed_gen);
		}
		dma_fence_put(out); dma_fence_put(nested_update); dma_fence_put(old_consumer);
		assert(!dev.gart.update_lock.held && !vm.pt_lock.held);
	}
	puts("PASS: independent GART maintenance advances during old-consumer wait; reentry recomputes generation and rejects new shared errors");
	for (peer_status = -EIO; peer_status <= 1; peer_status++) {
		if (peer_status != -EIO && peer_status != 0 && peer_status != 1) continue;
		reset();
		struct dma_fence *before = new_fence(0), *out = NULL;
		dev.gart.update_fence = before;
		wait_hook = complete_shared_predecessor;
		int ret = loonggpu_vm_prepare_kernel(&dev, &out);
		assert(ret == (peer_status < 0 ? peer_status : peer_status ? 0 : -ETIMEDOUT));
		if (ret) {
			assert(out == before && before->refs == 2 && !kicked && !raw_allocs);
			assert(dev.gart.update_fence == before && !dev.gart.flushed_gen);
		} else {
			assert(out != before && before->refs == 0 && kicked == 1);
			assert(out->status == 1 && dev.gart.flushed_gen == 2);
		}
		dma_fence_put(out);
		assert(!dev.gart.update_lock.held && !dev.gpipe.emit_lock.held);
	}
	puts("PASS: shared pending completion waits outside publication lock and preserves success/error/timeout references before any new frame");
	reset(); assert(!flush_vm());
	old_consumer = new_fence(0); attach(LOONGGPU_RING_XDMA, old_consumer);
	assert(!flush_vm() && kicked == 1 && !jiffies && !old_consumer->status);
	dma_fence_put(old_consumer);
	puts("PASS: completed generation fast path does not add an unrelated old-consumer wait");

}

/* Capacity retry must permit another real producer, then revalidate its
 * generation/error and dispose of unused raw storage exactly once. */
static unsigned capacity_mode;
static struct dma_fence *capacity_peer;
static void capacity_other_producer(void)
{
	assert(raw_live == 1 && !emit_calls && !armed && !kicked);
	space_error = 0;
	dev.gart.table_gen = 2;
	kick_status = capacity_mode == 2 ? -EIO : 1;
	assert(loonggpu_vm_prepare_kernel(&dev, &capacity_peer) ==
	       (capacity_mode == 2 ? -EIO : 0));
	assert(raw_live == 1 && kicked == 1 && capacity_peer == dev.gart.update_fence);
}
static void capacity_available(void)
{
	assert(raw_live == 1 && !emit_calls && !armed && !kicked);
	space_error = 0;
}
static void fail_capacity_peer(void)
{
	assert(!dev.gart.update_lock.held && !dev.gpipe.emit_lock.held);
	capacity_peer->status = -EIO;
}
static void capacity_pending_peer(void)
{
	assert(raw_live == 1 && !emit_calls && !armed && !kicked);
	assert(!dev.gart.update_fence);
	capacity_peer = new_fence(0); /* Independent publisher snapshot. */
	dev.gart.update_fence = capacity_peer;
	space_error = 0;
	jiffies = capacity_mode == 5 ? LOONGGPU_VM_FLUSH_TIMEOUT_MS : 75;
	if (capacity_mode == 3)
		wait_hook = fail_capacity_peer;
	else
		capacity_peer->delay = 200; /* Exceeds the remaining 125 tick budget. */
}
static void capacity_retry_cases(void)
{
	for (capacity_mode = 0; capacity_mode < 6; capacity_mode++)
	for (unsigned kernel = 0; kernel < 2; kernel++)
	for (unsigned reserve = 0; reserve < 2; reserve++) {
		reset();
		struct loonggpu_fence *prepared = reserve ? loonggpu_fence_alloc() : NULL;
		struct loonggpu_fence *saved = prepared;
		struct dma_fence *out = NULL;
		space_error = -EAGAIN;
		space_sleep_hook = capacity_mode == 0 ? capacity_available :
			capacity_mode < 3 ? capacity_other_producer : capacity_pending_peer;
		if (!kernel) mutex_lock(&vm.pt_lock);
		int ret = loonggpu_vm_prepare_update(&dev, kernel ? NULL : &vm,
			reserve ? &prepared : NULL, &out, false, false, NULL);
		if (!kernel) mutex_unlock(&vm.pt_lock);
		int expected = capacity_mode == 2 || capacity_mode == 3 ? -EIO :
			capacity_mode >= 4 ? -ETIMEDOUT : 0;
		assert(ret == expected && space_sleeps == 1);
		assert(!dev.gart.update_lock.held && !dev.gpipe.emit_lock.held);
		bool consumed = !ret && !(kernel && capacity_mode == 1);
		assert(raw_live == (reserve && !consumed));
		assert(raw_allocs == (capacity_mode == 1 || capacity_mode == 2 ? 2 : 1));
		if (reserve) assert(prepared == (consumed ? NULL : saved));
		if (ret) {
			assert(out == capacity_peer && !vm.update_fence && vm.needs_flush);
			assert(!vm.banned && !dev.gart.flushed_gen);
			assert(kicked == (capacity_mode == 2 ? 1u : 0u));
		} else {
			assert(out && out->status == 1);
			assert(dev.gart.flushed_gen == (capacity_mode ? 2u : 1u));
			assert(kicked == (capacity_mode == 1 && !kernel ? 2u : 1u));
		}
		if (capacity_mode >= 4) assert(jiffies == LOONGGPU_VM_FLUSH_TIMEOUT_MS);
		dma_fence_put(out);
		if (capacity_mode == 1 || capacity_mode == 2) dma_fence_put(capacity_peer);
		if (capacity_mode >= 3) assert(capacity_peer->refs == 1);
		kfree(prepared);
	}
	puts("PASS: 24 capacity retries release both producer locks, preserve raw storage, revalidate successor success/error, and bound a new pending fence by the original deadline");
	for (unsigned wrap = 0; wrap < 2; wrap++) {
		reset();
		unsigned long start = wrap ? ULONG_MAX - 99 : 0;
		jiffies = start;
		space_error = -EAGAIN;
		assert(flush_vm() == -ETIMEDOUT);
		assert(jiffies - start == LOONGGPU_VM_FLUSH_TIMEOUT_MS);
		assert(space_sleeps == LOONGGPU_VM_FLUSH_TIMEOUT_MS);
		assert(raw_allocs == 1 && !raw_live && !emit_calls && !armed && !kicked);
		assert(vm.needs_flush && !vm.banned && !vm.update_fence);
	}
	puts("PASS: repeated capacity contention has one finite deadline including jiffies wrap; no packet, sequence or completion is published");
}

static unsigned idle_mode;
static struct dma_fence *idle_old, *idle_peer, *idle_replacement;
static void idle_wait_interleave(void)
{
	assert(!vm.pt_lock.held && !vm.lock.held);
	assert(idle_old->refs == 3); /* Test, last_use and the unlocked snapshot. */
	switch (idle_mode) {
	case 0: idle_old->status = 1; break;
	case 1: idle_peer->status = -EIO; break;
	case 2:
	case 3:
		idle_old->status = idle_mode == 2 ? -EIO : 1;
		idle_replacement = new_fence(idle_mode == 2 ? 1 : 0);
		idle_replacement->delay = idle_mode == 3 ? 7 : 0;
		attach(LOONGGPU_RING_GPIPE, idle_replacement);
		assert(idle_old->refs == 2); /* Still owned after slot replacement. */
		break;
	case 4:
		vm.rollback_failed = true;
		break;
	case 5:
		loonggpu_vm_invalidate_hw(&dev);
		idle_old->status = -EIO;
		break;
	}
}
static void retirement_snapshot_cases(void)
{
	for (idle_mode = 0; idle_mode < 6; idle_mode++) {
		reset();
		loonggpu_vm_close_delay_ms = 5;
		idle_old = new_fence(0);
		idle_peer = new_fence(idle_mode == 1 ? 0 : 1);
		attach(LOONGGPU_RING_GPIPE, idle_old);
		attach(LOONGGPU_RING_XDMA, idle_peer);
		idle_wait_vm = &vm;
		wait_hook = idle_wait_interleave;
		int expected = idle_mode == 0 || idle_mode == 3 ? 0 : -EIO;
		assert(loonggpu_vm_wait_idle(&vm) == expected);
		assert(!vm.pt_lock.held && !vm.lock.held);
		assert(jiffies == (idle_mode == 0 ? 5u : idle_mode == 3 ? 12u :
				 idle_mode == 1 || idle_mode == 4 ? 20u : 0u));
		assert(vm.banned == (expected && idle_mode != 4));
		assert(idle_old->refs == (idle_mode == 2 || idle_mode == 3 ? 1u : 2u));
		assert(idle_peer->refs == 2 && !unmapped && !vmids_freed);
		dma_fence_put(idle_old); dma_fence_put(idle_peer);
		if (idle_mode == 2 || idle_mode == 3) {
			assert(idle_replacement->refs == 2);
			dma_fence_put(idle_replacement);
		}
		loonggpu_vm_close_delay_ms = 0;
	}
	puts("PASS: retirement waits outside PT/VM locks, observes other-engine/rollback/reset errors, preserves replaced-fence errors and rescans new users");
	for (unsigned wrap = 0; wrap < 2; wrap++) {
		reset();
		unsigned long start = wrap ? ULONG_MAX - 999 : 0;
		jiffies = start;
		idle_old = new_fence(0); idle_old->delay = 1500;
		idle_peer = new_fence(0); idle_peer->delay = 1500;
		attach(LOONGGPU_RING_GPIPE, idle_old);
		attach(LOONGGPU_RING_CPIPE, idle_peer);
		idle_wait_vm = &vm;
		loonggpu_vm_close_delay_ms = 5;
		assert(loonggpu_vm_wait_idle(&vm) == -ETIMEDOUT);
		assert(jiffies - start == 2000 && idle_wait_slices == 100);
		assert(idle_old->status == 1 && idle_peer->status == 0);
		assert(idle_old->refs == 2 && idle_peer->refs == 2 && !vm.banned);
		loonggpu_vm_close_delay_ms = 0;
		dma_fence_put(idle_old); dma_fence_put(idle_peer);
	}
	puts("PASS: sliced all-engine retirement shares one deadline across successes and jiffies wrap; timeout neither frees backing nor adds the drain delay");
	for (unsigned close = 0; close < 2; close++) {
		reset();
		idle_old = new_fence(0); idle_peer = new_fence(0);
		attach(LOONGGPU_RING_GPIPE, idle_old);
		attach(LOONGGPU_RING_BPIPE, idle_peer);
		idle_mode = 1;
		idle_wait_vm = &vm;
		wait_hook = idle_wait_interleave;
		if (close) loonggpu_vm_close_all(&fpriv);
		else assert(loonggpu_vm_destroy_ioctl(NULL, &destroy_args, &file) == -EIO);
		assert(jiffies == 20 && !unmapped && !vmids_freed && !lookup_freed);
		assert(vm.gpuvm.refs == 1 && dev.vmid_vm[vm.vmid] == &vm);
		assert(vm.retained == close && dev.dma_retained == close);
		assert(fpriv.vm_ids.vm == (close ? NULL : &vm));
		assert(idle_old->refs == 2 && idle_peer->refs == 2);
		dma_fence_put(idle_old); dma_fence_put(idle_peer);
	}
	puts("PASS: actual destroy/close preserve IDR or retained VMID/table owner on a late other-engine error during an unlocked wait");
}


static int test_install_step(struct loonggpu_vm *v, struct loonggpu_fence **raw,
		struct dma_fence *dependency, struct dma_fence **out, unsigned path)
{
	if (path < 2)
		return loonggpu_vm_flush_step(v, raw, dependency, out, path == 1);
	mutex_lock(&v->lock);
	mutex_lock(&v->pt_lock);
	int ret = loonggpu_vm_prepare_step_locked(v, raw, dependency, out);
	assert(v->lock.held && v->pt_lock.held);
	mutex_unlock(&v->pt_lock);
	mutex_unlock(&v->lock);
	return ret;
}

static void forced_step_cases(void)
{
	for (unsigned path = 0; path < 3; path++) {
		reset(); loonggpu_vm_flush_every_job = true;
		vm.banned = path == 1;
		struct loonggpu_fence *raw = loonggpu_fence_alloc();
		struct dma_fence *first = NULL, *next = NULL;
		kick_status = 0;
		assert(test_install_step(&vm, &raw, NULL, &first, path) == LOONGGPU_VM_UPDATE_WAIT);
		assert(!raw && first == vm.update_fence && kicked == 1);
		finish_list(1);
		assert(!test_install_step(&vm, &raw, first, &next, path));
		assert(next == first && kicked == 1 && !raw);
		dma_fence_put(first); dma_fence_put(next); next = NULL;
		/* A new caller still requests its own forced maintenance frame. */
		assert(test_install_step(&vm, &raw, NULL, &next, path) == LOONGGPU_VM_UPDATE_ALLOC);
		assert(!raw && !next && kicked == 1);
		raw = loonggpu_fence_alloc();
		space_error = -EAGAIN;
		assert(test_install_step(&vm, &raw, NULL, &next, path) == LOONGGPU_VM_UPDATE_RETRY);
		assert(raw && !next && kicked == 1);
		space_error = 0;
		assert(test_install_step(&vm, &raw, NULL, &next, path) == LOONGGPU_VM_UPDATE_WAIT);
		assert(!raw && next != first && kicked == 2);
		first = next; next = NULL;
		finish_list(1);
		assert(!test_install_step(&vm, &raw, first, &next, path));
		assert(next == first && kicked == 2);
		dma_fence_put(first); dma_fence_put(next);
	}
	loonggpu_vm_flush_every_job = false;
	puts("PASS: forced maintenance steps reuse their exact completed frame; a fresh caller still requests another flush");
}

static void async_install_cases(void)
{
	forced_step_cases();
	reset(); dev.gpipe.ready = false;
	struct dma_fence *unready = (void *)1;
	assert(loonggpu_vm_flush_async(&vm, NULL, NULL, &unready) == -ENODEV);
	assert(!unready && !kicked && !jiffies);
	for (unsigned path = 0; path < 3; path++)
	for (unsigned mode = 0; mode < 8; mode++) {
		bool retirement = path == 1;
		reset();
		vm.banned = retirement;
		vm.pt_gen = UINT64_MAX;
		struct loonggpu_fence *raw = loonggpu_fence_alloc();
		struct dma_fence *out = NULL, *first;
		kick_status = 0;
		assert(test_install_step(&vm, &raw, NULL, &out, path) == LOONGGPU_VM_UPDATE_WAIT);
		first = out;
		assert(!raw && first == vm.update_fence && kicked == 1 && !jiffies);
		assert(vm.update_pending && vm.update_pt_gen == UINT64_MAX && vm.needs_flush);
		assert(dev.gart.update_pending && dev.gart.update_table_gen == 1);
		assert(!vm.pt_lock.held && !dev.gart.update_lock.held && !dev.gpipe.emit_lock.held);
		dma_fence_put(out); out = NULL;
		raw = loonggpu_fence_alloc();
		assert(test_install_step(&vm, &raw, NULL, &out, path) == LOONGGPU_VM_UPDATE_WAIT);
		assert(out == first && raw && kicked == 1 && !jiffies);
		dma_fence_put(out); out = NULL;
		int error = mode == 1 ? -EIO : mode == 6 ? -EAGAIN : mode == 7 ? -ENOBUFS : 0;
		finish_list(error ?: 1);
		if (mode == 2) { vm.pt_gen++; vm.needs_flush = true; }
		if (mode == 3) loonggpu_vm_invalidate_hw(&dev);
		if (mode == 4) dev.gart.table_gen++;
		if (mode == 5) {
			/* A different task accounts an already completed shared frame. */
			struct dma_fence *peer = NULL;
			assert(!loonggpu_vm_prepare_kernel(&dev, &peer));
			assert(peer == first && kicked == 1 && !dev.gart.update_pending);
			dma_fence_put(peer);
		}
		int ret = test_install_step(&vm, &raw, NULL, &out, path);
		if (error) {
			assert(ret == error && raw && vm.update_pending && vm.needs_flush);
			assert(!dev.gart.flushed_gen && !vmids_freed && !unmapped);
		} else if (mode >= 2 && mode <= 4) {
			assert(ret == LOONGGPU_VM_UPDATE_WAIT && !raw && out != first && kicked == 2);
			assert(first->refs == 0 && vm.update_pending);
			if (mode == 2) assert(vm.needs_flush && !vm.update_pt_gen);
			if (mode == 3) assert(vm.vmid_programmed == -1 && vm.needs_flush);
			dma_fence_put(out); out = NULL;
			finish_list(1);
			assert(!test_install_step(&vm, &raw, NULL, &out, path));
			assert(!vm.update_pending && !vm.needs_flush);
		} else {
			assert(!ret && raw && out == first && kicked == 1);
			assert(!vm.update_pending && !dev.gart.update_pending && !vm.needs_flush);
		}
		dma_fence_put(out); kfree(raw);
		assert(vm.banned == (retirement || error));
		assert(!jiffies && !vm.pt_lock.held && !dev.gart.update_lock.held);
	}
	reset();
	space_error = -EAGAIN;
	struct loonggpu_fence *raw = loonggpu_fence_alloc();
	struct dma_fence *out = NULL;
	assert(loonggpu_vm_flush_async(&vm, &raw, NULL, &out) == LOONGGPU_VM_UPDATE_RETRY);
	assert(raw && !out && !kicked && !jiffies && !space_sleeps);
	space_error = 0; kick_status = 0;
	assert(loonggpu_vm_flush_async(&vm, &raw, NULL, &out) == LOONGGPU_VM_UPDATE_WAIT);
	assert(!raw && out && kicked == 1);
	dma_fence_put(out); finish_list(1);
	reset(); assert(!flush_vm());
	struct dma_fence *snapshot = new_fence(0);
	raw = NULL; out = NULL;
	assert(loonggpu_vm_flush_async(&vm, &raw, snapshot, &out) == LOONGGPU_VM_UPDATE_WAIT);
	assert(out == snapshot && kicked == 1 && !jiffies);
	dma_fence_put(out); out = NULL;
	snapshot->status = -EAGAIN;
	assert(loonggpu_vm_flush_async(&vm, &raw, snapshot, &out) == -EAGAIN);
	assert(out == snapshot && kicked == 1 && snapshot->refs == 2);
	dma_fence_put(out); dma_fence_put(snapshot);
	assert(!snapshot->refs);
	puts("PASS: async GPUVM install/banned withdrawal yields without waits, preserves exact fences/dirty generations and replaced pending/error dependencies, rejects errors, reinstalls reset/shared mutations, and reuses completed peer accounting");
}

static unsigned int budget_successors, budget_capacity_ticks;
static void budget_replace_shared(void)
{
	assert(!dev.gart.update_lock.held && !dev.gpipe.emit_lock.held);
	struct dma_fence *old = dev.gart.update_fence;
	dev.gart.update_fence = new_fence(0);
	dev.gart.update_fence->delay = 90;
	dev.gart.table_gen++;
	dma_fence_put(old);
	if (--budget_successors)
		wait_hook = budget_replace_shared;
}
static void budget_release_capacity(void)
{
	/* Account scheduling/competition before capacity becomes available. */
	jiffies += budget_capacity_ticks - 1;
	space_error = 0;
}
static void synchronous_budget_cases(void)
{
	/* Independent elapsed-time oracle, with no production deadline helper. */
	for (unsigned target = 0; target < 3; target++)
	for (unsigned wrap = 0; wrap < 2; wrap++)
	for (unsigned mode = 0; mode < 10; mode++) {
		if (target == 2 && (mode == 3 || mode == 8)) continue; /* No per-VM predecessor. */
		reset();
		vm.gart_identity = target == 1;
		jiffies = wrap ? ~0UL - 99 : 0;
		unsigned long start = jiffies;
		struct dma_fence *out = NULL;
		struct loonggpu_fence *raw = loonggpu_fence_alloc(), *saved = raw;
		if (mode != 7 && mode != 9) {
			dev.gart.update_fence = new_fence(0);
			dev.gart.update_fence->delay = mode == 0 ? 90 : mode == 3 ? 80 :
				mode == 6 ? 200 : 150;
		}
		if (mode == 0) { budget_successors = 2; wait_hook = budget_replace_shared; }
		if (mode == 1 || mode == 7 || mode == 9) space_error = -EAGAIN;
		budget_capacity_ticks = mode == 9 ? 200 : 100;
		if (mode == 7 || mode == 9) space_sleep_hook = budget_release_capacity;
		if (mode == 3 || mode == 8) {
			vm.update_fence = new_fence(0);
			vm.update_fence->delay = mode == 8 ? 150 : 80;
			vm.update_pending = true;
		}
		budget_kick_delay = mode == 2 ? 100 : mode == 3 ? 80 :
			mode == 4 ? 40 : mode == 5 ? 50 : mode == 7 ? 150 : 0;
		kick_status = budget_kick_delay ? 0 : 1;
		if (target != 2) mutex_lock(&vm.pt_lock);
		int ret = loonggpu_vm_prepare_update(&dev, target == 2 ? NULL : &vm,
			&raw, &out, false, false, NULL);
		if (target != 2) mutex_unlock(&vm.pt_lock);
		assert(ret == (mode == 4 || mode == 5 ? 0 : -ETIMEDOUT));
		assert(jiffies - start == (mode == 4 ? 190u : 200u));
		bool emitted = (mode >= 2 && mode <= 5) || mode == 7;
		assert(kicked == emitted && armed == emitted);
		assert(raw == (emitted ? NULL : saved) && raw_live == !emitted);
		assert(vm.banned == (target != 2 && emitted && ret));
		assert(!dev.gart.update_lock.held && !dev.gpipe.emit_lock.held);
		assert(out == (mode == 8 ? vm.update_fence : dev.gart.update_fence));
		dma_fence_put(out);
		kfree(raw); budget_kick_delay = 0;
		assert(!unmapped && !vmids_freed);
		for (unsigned i = 0; i < allocated; i++) {
			unsigned owners = pool[i].listed + (dev.gart.update_fence == &pool[i]) +
				(vm.update_fence == &pool[i]);
			for (unsigned j = 0; j < LOONGGPU_RING_COUNT; j++)
				owners += vm.last_use[j] == &pool[i];
			assert(pool[i].refs == owners);
		}
	}
	puts("PASS: synchronous maintenance shares one wrap-safe 200ms budget across replaced shared fences, per-VM predecessor, capacity and own completion; expiry before emit preserves raw storage, expiry after emit retains DMA ownership");
}

int main(void)
{
	synchronous_budget_cases();
	async_install_cases();

	retirement_snapshot_cases();
	capacity_retry_cases();
	maintenance_unlock_cases();
	pending_use_snapshot_cases();
	retained_reap_cases();
	withdrawal_failure_cases();
	retained_cause_cases();
	close_publication_order();
	const int loss_statuses[] = {-EIO, 0, 1};
	struct dma_fence *a, *b;

	vmid_epoch_cases();
	reset();
	a = new_fence(1);
	b = new_fence(0);
	attach(LOONGGPU_RING_GPIPE, a);
	attach(LOONGGPU_RING_BPIPE, b);
	assert(wait_vm() == -ETIMEDOUT && test_ticks == 2000);
	b->status = 1;
	assert(!wait_vm());
	/* Replacing one ring's fence cannot drop the other's reference. */
	a = new_fence(1);
	attach(LOONGGPU_RING_GPIPE, a);
	assert(pool[0].refs == 1 && b->refs == 2 && a->refs == 2);
	puts("PASS: independent engines, bounded wait, replacement ownership");
	/* The newly added consumer must also prevent unmapping until retired. */
	struct dma_fence *xdma = new_fence(0);

	attach(LOONGGPU_RING_XDMA, xdma);
	assert(wait_vm() == -ETIMEDOUT);
	xdma->status = -EIO;
	assert(wait_vm() == -EIO && vm.banned);


	reset();
	a = new_fence(0);
	b = new_fence(0);
	a->delay = b->delay = 1500;
	attach(LOONGGPU_RING_GPIPE, a);
	attach(LOONGGPU_RING_BPIPE, b);
	assert(wait_vm() == -ETIMEDOUT && test_ticks == 2000);
	b->status = -EIO;
	assert(wait_vm() == -EIO && vm.banned);
	puts("PASS: common timeout budget and error completion is not retirement");

	reset();
	mutex_lock(&dev.gpipe.emit_lock);
	a = loonggpu_fence_emit(&dev.gpipe);
	mutex_unlock(&dev.gpipe.emit_lock);
	assert(a->refs == 2); /* list + scheduler return reference */
	attach(LOONGGPU_RING_GPIPE, a);
	finish_list(1); /* IRQ before run_job returns */
	assert(a->refs == 2);
	dma_fence_get(a); /* scheduler parent */
	dma_fence_put(a); /* returned run_job reference */
	assert(a->refs == 2 && dma_fence_get_status(a) == 1);
	dma_fence_put(a);     /* parent */
	assert(a->refs == 1); /* VM */
	puts("PASS: immediate IRQ before scheduler takes ownership");

	reset();
	assert(!flush_vm());
	assert(kicked == 1 && vm.last_use[0]->refs == 3 && !vm.pt_lock.held);
	/* Zero after 32-bit wrap is still a real fence, never 'unused'. */
	dev.gpipe.fence_drv.sync_seq = UINT_MAX;
	vm.needs_flush = true;
	assert(!flush_vm());
	assert(vm.last_use[0]->seq == 0 && pool[0].refs == 0);
	puts("PASS: maintenance ownership, overtake, sequence zero");

	reset();
	wait_hook = concurrent_gart_update;
	assert(!flush_vm());
	assert(dev.gart.flushed_gen == 1 && dev.gart.table_gen == 2);
	assert(!flush_vm() && kicked == 2);
	assert(dev.gart.flushed_gen == 2);
	/* All consumers share completion; no engine-local page-table state. */
	assert(!flush_vm() && kicked == 2);
	for (unsigned int i = 0; i < LOONGGPU_RING_COUNT; i++) {
		struct dma_fence *use = new_fence(0);

		attach(i, use);
		dma_fence_put(use);
		assert(!flush_vm() && kicked == 2);
		use->status = 1;
	}
	loonggpu_vm_invalidate_hw(&dev);
	assert(!flush_vm() && kicked == 3);
	assert(vm.programmed_gen == dev.vmid_gen);
	reset();
	wait_hook = concurrent_reset;
	assert(flush_vm() == -EAGAIN);
	assert(vm.programmed_gen == 0 && dev.gart.programmed_gen == 0);
	assert(!flush_vm() && kicked == 2 && vm.programmed_gen == 1);
	reset();
	vm.gart_identity = true;
	assert(!flush_vm());
	assert(vm.vmid_programmed == -1);
	assert(!flush_vm() && kicked == 1);
	dev.gart.table_gen++;
	assert(!flush_vm() && kicked == 2);
	/* Hardware invalidation also forces identity VMID0 maintenance. */
	loonggpu_vm_invalidate_hw(&dev);
	assert(!flush_vm() && kicked == 3);
	assert(dev.gart.programmed_gen == dev.vmid_gen);
	puts("PASS: shared translation completion, GART mutation, reset snapshot, identity");

	/* State loss never drops a fence or turns a failed use into retirement. */
	for (unsigned int i = 0; i < ARRAY_SIZE(loss_statuses); i++) {
		int status = loss_statuses[i];
		unsigned int refs;

		reset();
		assert(!flush_vm());
		a = vm.update_fence;
		a->status = status;
		refs = a->refs;
		loonggpu_vm_invalidate_hw(&dev);
		assert(vm.update_fence == a && dev.gart.update_fence == a);
		assert(vm.last_use[0] == a && a->refs == refs && a->status == status);
		assert(!unmapped && !vmids_freed && !vm.needs_flush);
		assert(flush_vm() == (status < 0 ? status : status ? 0 : -ETIMEDOUT));
		assert(kicked == (status == 1 ? 2 : 1));
	}
	puts("PASS: hardware loss invalidates installations without retiring ownership");

	reset();
	emit_error = -ENOSPC;
	assert(flush_vm() == -ENOSPC);
	assert(!kicked && !allocated && undos == 1 && !vm.last_use[0]);
	assert(!raw_live && !armed && raw_allocs == 1);
	reset();
	alloc_error = 1;
	assert(flush_vm() == -ENOMEM);
	assert(!kicked && !undos && !vm.last_use[0] && !raw_live && !armed);
	reset();
	kick_status = 0;
	fallback_complete = true;
	assert(!flush_vm() && vm.last_use[0]->refs == 3);
	reset();
	kick_status = 0;
	assert(flush_vm() == -ETIMEDOUT && vm.banned);
	assert(vm.last_use[0]->refs == 4); /* list, last use, VM update, GART update */
	assert(loonggpu_vm_destroy_ioctl(NULL, &destroy_args, &file) == -ETIMEDOUT);
	assert(!unmapped && !vmids_freed && vm.gpuvm.refs == 1 && fpriv.vm_ids.vm == &vm);
	assert(!loonggpu_vm_lookup_bind(&fpriv, 0));
	loonggpu_vm_close_all(&fpriv);
	assert(dev.dma_retained && vm.retained && vm.gpuvm.refs == 1);
	assert(dev.vmid_mgr.leaked == 1 && !lookup_freed && !unmapped && !vmids_freed);
	puts("PASS: failed emission unwinds, lost IRQ fallback, timed-out VM retained");

	reset();
	kick_status = -EIO;
	assert(flush_vm() == -EIO && vm.banned);
	assert(loonggpu_vm_destroy_ioctl(NULL, &destroy_args, &file) == -EIO);
	assert(!unmapped && !vmids_freed && vm.gpuvm.refs == 1);
	loonggpu_vm_close_all(&fpriv);
	assert(dev.dma_retained && vm.retained && vm.gpuvm.refs == 1);
	assert(dev.vmid_mgr.leaked == 1 && !unmapped && !vmids_freed);
	puts("PASS: forced error fence cannot release tables or VMID");

	reset();
	assert(!flush_vm());
	vm.rollback_failed = true;
	assert(loonggpu_vm_destroy_ioctl(NULL, &destroy_args, &file) == -EIO);
	assert(!unmapped && !vmids_freed && vm.gpuvm.refs == 1);
	loonggpu_vm_close_all(&fpriv);
	assert(dev.dma_retained && vm.retained && vm.gpuvm.refs == 1);
	assert(dev.vmid_mgr.leaked == 1 && !unmapped && !vmids_freed);
	puts("PASS: completed fences cannot release a failed rollback journal");

	reset();
	kick_status = -EIO;
	assert(flush_vm() == -EIO && vm.needs_flush);
	assert(dev.gart.flushed_gen == 0);
	{
		struct loonggpu_vm other = {
			.adev = &dev, .vmid = 2, .vmid_programmed = -1,
			.needs_flush = true,
		};
		struct dma_fence *out = NULL;

		assert(loonggpu_vm_flush_sync(&other, NULL, &out) == -EIO);
		assert(!out && kicked == 1 && other.needs_flush);
	}
	puts("PASS: failed shared GART update rejects another VM without resubmission");

	reset();
	assert(!flush_vm());
	assert(!loonggpu_vm_destroy_ioctl(NULL, &destroy_args, &file));
	assert(unmapped == 1 && vmids_freed == 1 && lookup_freed == 1 && !fpriv.vm_ids.vm);
	reset();
	tickets = 1;
	assert(loonggpu_vm_destroy_ioctl(NULL, &destroy_args, &file) == -EBUSY);
	assert(!unmapped && vm.gpuvm.refs == 1);
	reset();
	vm.bind_inflight = 1;
	assert(loonggpu_vm_destroy_ioctl(NULL, &destroy_args, &file) == -EBUSY);
	assert(!vm.banned && vm.gpuvm.refs == 1);
	reset();
	vm.mapping_fence = new_fence(0);
	assert(!vm.bind_inflight && !vm_resv.pending);
	assert(loonggpu_vm_destroy_ioctl(NULL, &destroy_args, &file) == -EBUSY);
	assert(!vm.banned && !unmapped && !vmids_freed && !vm.lock.held);
	vm.mapping_fence->status = 1;
	vm_resv.pending = true;
	assert(loonggpu_vm_destroy_ioctl(NULL, &destroy_args, &file) == -EBUSY);
	assert(!vm.banned && !unmapped && !vmids_freed);
	vm_resv.pending = false;
	assert(!loonggpu_vm_destroy_ioctl(NULL, &destroy_args, &file));
	assert(unmapped == 1 && vmids_freed == 1);
	puts("PASS: actual destroy refuses pending bind completion and EXEC reservation independently");
	reset();
	a = new_fence(0);
	a->delay = 1;
	attach(LOONGGPU_RING_GPIPE, a);
	wait_hook = other_destroy;
	assert(loonggpu_vm_destroy_ioctl(NULL, &destroy_args, &file) == -ENOENT);
	assert(!unmapped && lookup_freed == 1);
	reset();
	bind_drain_error = -EBUSY;
	assert(loonggpu_vm_destroy_ioctl(NULL, &destroy_args, &file) == -EBUSY);
	assert(!unmapped && !vmids_freed && fpriv.vm_ids.vm == &vm);
	loonggpu_vm_close_all(&fpriv);
	assert(dev.dma_retained && vm.retained && vm.gpuvm.refs == 1);
	assert(!unmapped && !vmids_freed && dev.vmid_mgr.leaked == 1);
	bind_drain_error = 0;
	puts("PASS: incomplete bind retirement retains VM ID, tables and backing on destroy/close");
	puts("PASS: successful teardown, active bind/ticket refusal, concurrent destroy reference");
	banned_retirement_cases();
	prepared_maintenance_cases();
	maintenance_capacity_cases();
	kernel_maintenance_cases();
	bpipe_submit_cases();
	return 0;
}
