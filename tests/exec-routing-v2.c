// SPDX-License-Identifier: MIT
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint32_t u32;
typedef uint64_t u64;
#define GFP_KERNEL 0
#define LOONGGPU_FAMILY_LG200 1
#define LOONGGPU_RING_GPIPE 0
#define LOONGGPU_RING_BPIPE 2
#define LOONGGPU_RING_XDMA 3
#define DMA_TO_DEVICE 0
#define READ_ONCE(x) (x)
#define ERR_PTR(e) ((void *)(intptr_t)(e))
#define PTR_ERR(p) ((int)(intptr_t)(p))
#define IS_ERR(p) ((uintptr_t)(p) >= (uintptr_t)-4095)
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
#define dev_warn_ratelimited(...) ((void)0)
#define dev_err_ratelimited(...) ((void)0)
#define dev_info(...) ((void)0)

struct mutex { bool held; };
static void mutex_init(struct mutex *m)
{
	m->held = false;
}
static void mutex_lock(struct mutex *m) { assert(!m->held); m->held = true; }
static bool mutex_trylock(struct mutex *m)
{
	if (m->held) return false;
	m->held = true; return true;
}
static void mutex_unlock(struct mutex *m)
{
	assert(m->held);
	m->held = false;
}
#define lockdep_assert_held(p) assert((p)->held)
#define down_read mutex_lock
#define up_read mutex_unlock
struct dma_fence {
	int refs, status;
	int error;
	unsigned long flags;
	u64 context, seqno;
	bool allocated;
	bool scheduler;
	bool scheduled_stage;
	struct dma_fence *chain_parent;
};
#include "vm-state-types.inc"
static int dma_fence_get_status(struct dma_fence *f) { return f->status; }
struct drm_sched_job;
struct drm_sched_backend_ops { void (*free_job)(struct drm_sched_job *); };
struct drm_gpu_scheduler { const struct drm_sched_backend_ops *ops; };
struct drm_sched_fence {
	struct dma_fence finished, scheduled;
	struct drm_gpu_scheduler *sched;
	struct dma_fence *parent;
};
struct dma_fence_cb { int unused; };
struct work_struct { void (*fn)(struct work_struct *); };
struct xarray { struct dma_fence **slots; unsigned count; };
struct drm_sched_job {
	struct drm_sched_fence *s_fence;
	struct drm_gpu_scheduler *sched;
	struct work_struct work;
	struct xarray dependencies;
	struct dma_fence_cb finish_cb;
};
struct drm_sched_rq { struct drm_gpu_scheduler *sched; };
struct drm_sched_entity {
	bool live;
	u64 fence_context;
	struct drm_sched_rq *rq;
	struct dma_fence *dependency;
	struct dma_fence_cb cb;
};
struct drm_gpuvm { int refs; };
struct kref { int refs; };
struct loonggpu_device;
struct loonggpu_ring {
	struct loonggpu_device *adev;
	u32 type;
	bool ready;
	struct mutex emit_lock;
	struct { u32 sync_seq; } fence_drv;
};
struct drm_device { struct loonggpu_device *adev; };
struct loonggpu_device {
	u64 features;
	struct drm_device drm;
	int family;
	void *exec_prepare_wq;
	struct loonggpu_ring gpipe, bpipe, xdma;
	void *sched_list[4];
};
struct loonggpu_vm {
	struct drm_gpuvm gpuvm;
	struct mutex lock, pt_lock, bind_admission_lock;
	bool banned, gart_identity;
	u64 gart_base, mapping_seq, last_destructive_seq, installed_seq;
	u32 vmid, id;
};
struct loonggpu_queue {
	struct drm_sched_entity entity;
	struct mutex submit_lock;
	struct loonggpu_device *adev;
	struct loonggpu_vm *vm;
	struct loonggpu_ring *ring;
	struct kref kref;
	u64 fence_context;
	u32 id, type;
};
static u64 dma_fence_context_alloc(unsigned int count)
{
	static u64 context = 1;
	u64 first = context;

	context += count;
	return first;
}
struct loonggpu_fpriv { struct mutex queue_lock; int queue_ids; };
struct drm_file { struct loonggpu_fpriv *driver_priv; };
struct drm_loonggpu_queue_create { u32 vm_id, type, priority, flags, queue_id, pad;  u64 extensions; };
struct drm_loonggpu_exec_ib { u64 addr; u32 size_dw; };
#include "sync-types.inc"
struct loonggpu_vm_ib_snapshot { int unused; };
static struct loonggpu_vm_ib_snapshot ib_snapshot;
struct loonggpu_job {
	struct work_struct prepare_work, dispatch_work;
	struct dma_fence *cpu_done, *cpu_parent;
	struct dma_fence *prepare_done, *prepare_dependency;
	struct loonggpu_fence *prepare_raw;
	unsigned long prepare_deadline;
	bool prepare_started;
	int prepare_error;
	struct loonggpu_sync_inputs inputs;
	struct dma_fence **kernel_deps;
	size_t kernel_dep_count;
	struct loonggpu_vm_exec_state vm_state;
	struct drm_sched_job base;
	struct loonggpu_queue *queue;
	struct drm_loonggpu_exec_ib *ibs;
	struct loonggpu_vm_ib_snapshot *ib_views;
	u32 ib_count;
	int fence_fallback;
	bool cpu_sync;
};
enum drm_sched_priority { P0, P1, P2 };

static struct loonggpu_device dev;
static struct loonggpu_vm vm;
static struct loonggpu_fpriv priv;
static struct loonggpu_queue *published;
static struct dma_fence hw;
static int allocations, fail, step, kicks, undos, notes, inline_calls, ib_calls;
static int vm_binds, prepares, syncs, tickets, fallbacks, cpu_arms;
static bool admission_external;
static bool reset_held, loonggpu_ring_inline_ib;
static bool loonggpu_bringup_debug, loonggpu_stall_kick;
static struct loonggpu_ring *expected_ring;

static void *kzalloc(size_t size, int flags)
{
	void *p;

	if (fail == 1)
		return NULL;
	p = calloc(1, size);
	assert(p);
	allocations++;
	return p;
}
static void kfree(void *p)
{
	if (p) {
		allocations--;
		free(p);
	}
}
static struct dma_fence *dma_fence_get(struct dma_fence *f)
{
	if (f) { assert(f->refs > 0); f->refs++; }
	return f;
}
static void dma_fence_put(struct dma_fence *f)
{
	if (f) {
		assert(f->refs > 0);
		if (!--f->refs) {
			if (f->chain_parent) dma_fence_put(f->chain_parent);
			if (f->chain_parent || f->allocated) kfree(f);
		}
	}
}

static bool prepare_alloc_fail;
static struct work_struct *prepare_queued;
static bool prep_queue_work(void *wq, struct work_struct *w)
{
	assert(wq && wq == dev.exec_prepare_wq && !prepare_queued && w->fn);
	prepare_queued = w;
	return true;
}
#define queue_work prep_queue_work
static struct dma_fence *loonggpu_exec_fence_alloc(u64 context)
{
	if (prepare_alloc_fail) return NULL;
	struct dma_fence *f = kzalloc(sizeof(*f), 0);
	*f = (struct dma_fence){.refs=1,.context=context,.allocated=true};
	return f;
}
static int loonggpu_job_alloc_cpu_done(struct loonggpu_job *job)
{
	if (job->cpu_done) return 0;
	job->cpu_done = loonggpu_exec_fence_alloc(dma_fence_context_alloc(1));
	return job->cpu_done ? 0 : -ENOMEM;
}
static bool prep_begin_signalling(void) { return true; }
static void prep_end_signalling(bool cookie) { assert(cookie); }
static void prep_set_error(struct dma_fence *f, int error) { assert(error < 0); f->error=error; }
static void prep_signal(struct dma_fence *f) { assert(!f->status); f->status=f->error ?: 1; }
#define dma_fence_begin_signalling prep_begin_signalling
#define dma_fence_end_signalling prep_end_signalling
#define dma_fence_set_error prep_set_error
#define dma_fence_signal prep_signal

static void kref_init(struct kref *k) { k->refs = 1; }
static struct loonggpu_device *to_loonggpu(struct drm_device *d) { return d->adev; }
static struct loonggpu_vm *loonggpu_vm_lookup(struct loonggpu_fpriv *p, u32 id)
{
	if (fail == 2 || id != 7)
		return NULL;
	vm.gpuvm.refs++;
	return &vm;
}
static void drm_gpuvm_put(struct drm_gpuvm *v) { assert(v->refs > 0); v->refs--; }
static int drm_sched_entity_init(struct drm_sched_entity *e, enum drm_sched_priority p,
				 void **s, int count, void *guilty)
{
	assert(p <= P2 && s == &dev.sched_list[container_of(e, struct loonggpu_queue, entity)->ring->type] && count == 1);
	if (fail == 3)
		return -ENOMEM;
	e->live = true;
	return 0;
}
static void drm_sched_entity_fini(struct drm_sched_entity *e)
{
	assert(e->live);
	e->live = false;
}
/* Entity registry/lifetime is exercised by queue-lifetime-v2 separately. */
static void loonggpu_queue_register_entity(struct loonggpu_queue *q)
{
	assert(q->entity.live);
}
static void loonggpu_queue_release(struct kref *ref)
{
	struct loonggpu_queue *q = container_of(ref, struct loonggpu_queue, kref);

	drm_sched_entity_fini(&q->entity);
	drm_gpuvm_put(&q->vm->gpuvm);
	kfree(q);
}
static void kref_put(struct kref *ref, void (*release)(struct kref *))
{
	assert(ref->refs > 0);
	if (!--ref->refs)
		release(ref);
}
static int idr_alloc(int *ids, struct loonggpu_queue *q, int start, int end, int flags)
{
	assert(priv.queue_lock.held && q->entity.live && !published);
	if (fail == 4)
		return -ENOSPC;
	published = q;
	return 9;
}
static unsigned int loonggpu_job_timeout_ms = 5000;
static int loonggpu_reset_wait_recovery(struct loonggpu_device *d, long timeout)
{
	assert(d == &dev && timeout > 0);
	return 0;
}
static int loonggpu_reset_read_lock(struct loonggpu_device *d)
{
	assert(d == &dev && !reset_held);
	if (fail == 5)
		return -EBUSY;
	reset_held = true;
	return 0;
}
static void loonggpu_reset_read_unlock(struct loonggpu_device *d)
{
	assert(reset_held && !vm.lock.held && !vm.pt_lock.held);
	reset_held = false;
}
static void locked(struct loonggpu_ring *r)
{
	assert(r == expected_ring && reset_held && r->emit_lock.held);
	assert(vm.lock.held && vm.pt_lock.held && vm.bind_admission_lock.held && !admission_external);
}
struct loonggpu_fence { int unused; };
#define LOONGGPU_VM_FLUSH_TIMEOUT_MS 200
#define msecs_to_jiffies(x) (x)
#define time_before(a,b) ((long)((a)-(b)) < 0)
static unsigned long jiffies;
static int prep_mode, prep_sleeps;
static struct dma_fence prep_gate;
static void (*prep_hook)(void);
static void usleep_range(unsigned low, unsigned high)
{
	assert(admission_external ? (low == 1000 && high == 2000) : (low == 50 && high == 100));
	assert(!reset_held && !vm.lock.held && !vm.pt_lock.held && !expected_ring->emit_lock.held);
	assert(!kicks && !vm_binds && !syncs);
	assert(!vm.bind_admission_lock.held || admission_external);
	jiffies++; prep_sleeps++;
	assert(prep_sleeps <= 201);
	if (prep_hook) prep_hook();
}
static struct loonggpu_fence *loonggpu_fence_alloc(void)
{
	assert(!reset_held && !vm.lock.held && !vm.pt_lock.held);
	if (prep_mode == 7) fail = 5;
	return prep_mode == 3 ? NULL : kzalloc(sizeof(struct loonggpu_fence), 0);
}
static int loonggpu_vm_prepare_step_locked(struct loonggpu_vm *v,
		struct loonggpu_fence **raw, struct dma_fence *dependency, struct dma_fence **out)
{
	assert(v == &vm && reset_held && vm.lock.held && vm.pt_lock.held);
	assert(vm.bind_admission_lock.held && !admission_external);
	assert(!expected_ring->emit_lock.held && !kicks && !vm_binds);
	prepares++; *out = NULL;
	if (dependency) {
		assert(dependency == &prep_gate);
		if (dependency->status <= 0) {
			*out = dma_fence_get(dependency);
			return dependency->status ?: LOONGGPU_VM_UPDATE_WAIT;
		}
	}
	if (prep_mode == 2 || prep_mode == 3 || prep_mode >= 5) {
		if (!*raw) return LOONGGPU_VM_UPDATE_ALLOC;
		if (prep_mode == 5) return -EIO;
		if (prep_mode == 6) return LOONGGPU_VM_UPDATE_RETRY;
		kfree(*raw); *raw = NULL;
		prep_mode = 1;
	}
	if (prep_mode == 1 && !dependency) {
		*out = dma_fence_get(&prep_gate);
		return LOONGGPU_VM_UPDATE_WAIT;
	}
	if (prep_mode == 4) return LOONGGPU_VM_UPDATE_RETRY;
	return fail == 6 ? -ETIMEDOUT : 0;
}
static int emit_step(struct loonggpu_ring *r)
{
	locked(r);
	return fail == 10 + ++step ? -ENOSPC : 0;
}
static int loonggpu_ring_emit_vm_bind(struct loonggpu_ring *r, u32 id, u32 pasid)
{
	assert(prepares >= 1 && id == vm.vmid && !pasid);
	vm_binds++;
	return emit_step(r);
}
static void loonggpu_job_sync_bos(struct loonggpu_job *j, int direction)
{
	locked(j->queue->ring);
	assert(prepares && direction == DMA_TO_DEVICE);
	syncs++;
}
static int loonggpu_vm_ib_check(struct loonggpu_vm *v,
				const struct loonggpu_vm_ib_snapshot *snapshot)
{
	assert(v == &vm && vm.pt_lock.held && snapshot == &ib_snapshot);
	assert(!vm_binds && !syncs && !kicks);
	return fail == 7 ? -EINVAL : 0;
}
static int loonggpu_job_emit_inline(struct loonggpu_ring *r,
				    const struct loonggpu_vm_ib_snapshot *snapshot)
{
	assert(r->type == LOONGGPU_RING_GPIPE && snapshot == &ib_snapshot);
	inline_calls++;
	return emit_step(r);
}
static int loonggpu_ring_emit_ib(struct loonggpu_ring *r, u64 a, u32 n, u32 id)
{
	assert(syncs && a == 0x80000 + (vm.gart_identity ? vm.gart_base : 0));
	assert(n == 168 && id == (vm.gart_identity ? 0 : vm.vmid));
	ib_calls++;
	return emit_step(r);
}
static int loonggpu_vm_ticket_add(struct loonggpu_vm *v, struct dma_fence *f)
{
	assert(vm.pt_lock.held && v == &vm && f && !kicks);
	tickets++;
	return fail == 8 ? -ENOMEM : 0;
}
static int loonggpu_ring_emit_fence(struct loonggpu_ring *r, u32 seq)
{
	assert(tickets && seq == r->fence_drv.sync_seq + 1);
	return emit_step(r);
}
static struct dma_fence *loonggpu_fence_emit(struct loonggpu_ring *r)
{
	locked(r);
	if (fail == 9)
		return NULL;
	hw.refs = 2; /* completion list + caller */
	return &hw;
}
static void loonggpu_vm_note_use(struct loonggpu_vm *v, struct loonggpu_ring *r,
				 struct dma_fence *f)
{
	locked(r);
	assert(v == &vm && f == &hw && hw.refs == 2 && !kicks);
	hw.refs++;
	notes++;
}
static void loonggpu_ring_kick(struct loonggpu_ring *r)
{
	locked(r);
	assert(notes == 1 && hw.refs == 3);
	kicks++;
	hw.refs--; /* Simulate immediate completion releasing list reference. */
}
static void loonggpu_ring_undo(struct loonggpu_ring *r) { locked(r); undos++; }
static void loonggpu_ring_fence_fallback_arm(struct loonggpu_ring *r, int *fb,
					    struct dma_fence *f)
{
	assert(r == expected_ring && !r->emit_lock.held && reset_held);
	assert(f == &hw && hw.refs == 2 && kicks == 1);
	fallbacks++;
}
static struct dma_fence *loonggpu_job_arm_cpu_sync(struct loonggpu_job *j,
						struct dma_fence *f)
{
	assert(f == &hw && (fallbacks || loonggpu_stall_kick) && !vm.pt_lock.held);
	cpu_arms++;
	if (j->cpu_done) {
		assert(!j->cpu_parent); j->cpu_parent = f;
		return dma_fence_get(j->cpu_done);
	}
	return f;
}

#include "production.inc"

static void reset(void)
{
	assert(!allocations && !published && !reset_held && !vm.bind_admission_lock.held);
	admission_external = false;
	memset(&dev, 0, sizeof(dev));
	memset(&vm, 0, sizeof(vm));
	memset(&priv, 0, sizeof(priv));
	dev.drm.adev = &dev;
	dev.family = LOONGGPU_FAMILY_LG200;
	dev.gpipe = (struct loonggpu_ring){ .adev = &dev, .ready = true,
		.type = LOONGGPU_RING_GPIPE };
	dev.bpipe = (struct loonggpu_ring){ .adev = &dev, .ready = true,
		.type = LOONGGPU_RING_BPIPE };
	dev.xdma = (struct loonggpu_ring){ .adev = &dev, .ready = true,
		.type = LOONGGPU_RING_XDMA };
	dev.features = loonggpu_exec_features(&dev);
	vm.gpuvm.refs = 1;
	vm.vmid = 3;
	vm.gart_base = 0x4000000;
	fail = step = kicks = undos = notes = inline_calls = ib_calls = 0;
	assert(!prepare_queued);
	dev.exec_prepare_wq = &prepare_queued;
	prepare_alloc_fail = false;
	prep_mode = prep_sleeps = 0; prep_hook = NULL; jiffies = 0;
	prep_gate = (struct dma_fence){.refs=1};
	vm_binds = prepares = syncs = tickets = fallbacks = cpu_arms = 0;
	loonggpu_ring_inline_ib = loonggpu_stall_kick = false;
}

static unsigned prepare_scenario;
static void prepare_interleave(void)
{
	switch (prepare_scenario) {
	case 0: case 1: prep_gate.status = 1; break;
	case 3: prep_mode = 0; break;
	case 6: vm.banned = true; break;
	case 7: vm.last_destructive_seq = 1; break;
	case 8: fail = 7; break;
	case 9: prep_gate.status = -EIO; break;
	case 10: prep_gate.status = -EAGAIN; break;
	case 11: fail = 5; break;
	case 12: expected_ring->ready = false; break;
	case 14: vm.banned = true; prep_gate.status = -EIO; break;
	case 15: fail = 5; prep_gate.status = -EAGAIN; break;
	default: break;
	}
}
static void prepare_retry_cases(void)
{
	for (unsigned engine = 0; engine < 3; engine++)
	for (prepare_scenario = 0; prepare_scenario < 19; prepare_scenario++) {
		reset(); expected_ring = engine == 0 ? &dev.gpipe : engine == 1 ? &dev.bpipe : &dev.xdma;
		struct loonggpu_queue q = {.ring=expected_ring,.vm=&vm};
		struct drm_sched_fence sf = {0};
		struct drm_loonggpu_exec_ib ib = {.addr=0x80000,.size_dw=168};
		struct loonggpu_job j = {.queue=&q,.base.s_fence=&sf,
			.ibs=&ib,.ib_count=1,.ib_views=&ib_snapshot,.cpu_sync=true};
		prep_mode = prepare_scenario == 1 ? 2 : prepare_scenario == 2 ? 3 :
			(prepare_scenario == 3 || prepare_scenario == 5) ? 4 : 1;
		if (prepare_scenario >= 16) prep_mode = prepare_scenario - 11;
		prep_hook = prepare_interleave;
		if (prepare_scenario == 13) jiffies = ~0UL - 99;
		j.dispatch_work.fn = loonggpu_job_dispatch_work;
		assert(!loonggpu_job_alloc_cpu_done(&j));
		struct dma_fence *f = loonggpu_run_job(&j.base);
		assert(f == j.cpu_done && !f->status && !prep_sleeps && !kicks && prepare_queued);
		struct work_struct *w = prepare_queued; prepare_queued = NULL; w->fn(w);
		int error = 0;
		switch (prepare_scenario) {
		case 2: error=-ENOMEM; break;
		case 4: case 5: case 13: case 17: error=-ETIMEDOUT; break;
		case 6: case 12: error=-ENODEV; break;
		case 7: error=-ESTALE; break;
		case 8: error=-EINVAL; break;
		case 9: case 14: case 16: error=-EIO; break;
		case 10: case 15: error=-EAGAIN; break;
		case 11: case 18: error=-EBUSY; break;
		}
		if (error) {
			assert(f->status == error && !j.cpu_parent);
			assert(!kicks && !vm_binds && !syncs && !ib_calls && !tickets && !undos);
		} else {
			assert(f == j.cpu_done && j.cpu_parent == &hw && !f->status && kicks == 1 && ib_calls == 1 && syncs == 1);
			assert(prep_sleeps == 1 && prepares >= 2);
		}
		if (prepare_scenario == 4 || prepare_scenario == 5 || prepare_scenario == 13)
			assert(prep_sleeps == 200);
		dma_fence_put(f); dma_fence_put(j.cpu_done); dma_fence_put(j.cpu_parent);
		assert(prep_gate.refs == 1 && !allocations);
		assert(!reset_held && !vm.lock.held && !vm.pt_lock.held && !expected_ring->emit_lock.held);
	}
	puts("PASS: final dispatch returns pending CPU parent before worker; actual EXEC maintenance retries drop reset/VM/PT locks, allocate only outside locks, recheck ban/view/IB/reset/readiness, preserve exact errors and enforce fixed wrap-safe deadline without duplicate IB publication");
}

static unsigned admission_case;
static void admission_interleave(void)
{
	assert(admission_external && vm.bind_admission_lock.held);
	switch (admission_case) {
	case 0: vm.bind_admission_lock.held = admission_external = false; break;
	case 1: vm.banned = true; break;
	case 2: fail = 5; break;
	case 3: vm.banned = true; prep_gate.status = -EIO; break;
	case 4: vm.banned = true; prep_gate.status = -EAGAIN; break;
	}
}
static void admission_cases(void)
{
	for (unsigned engine = 0; engine < 3; engine++)
	for (admission_case = 0; admission_case < 5; admission_case++) {
		reset(); expected_ring = engine == 0 ? &dev.gpipe : engine == 1 ? &dev.bpipe : &dev.xdma;
		struct loonggpu_queue q = {.ring=expected_ring,.vm=&vm};
		struct drm_sched_fence sf = {0};
		struct loonggpu_job job = {.queue=&q,.base.s_fence=&sf};
		job.dispatch_work.fn = loonggpu_job_dispatch_work;
		assert(!loonggpu_job_alloc_cpu_done(&job));
		vm.bind_admission_lock.held = admission_external = true;
		prep_hook = admission_interleave;
		if (admission_case == 3) job.vm_state.update = &prep_gate;
		if (admission_case == 4) job.prepare_dependency = dma_fence_get(&prep_gate);
		struct dma_fence *f = loonggpu_run_job(&job.base);
		assert(f == job.cpu_done && !f->status && prepare_queued);
		assert(!prep_sleeps && !prepares && !kicks && !reset_held && !vm.lock.held);
		/* Busy admission alone must not consume maintenance's retry budget. */
		assert(!job.prepare_started);
		struct work_struct *w = prepare_queued; prepare_queued = NULL; w->fn(w);
		int error = admission_case == 1 ? -ENODEV : admission_case == 2 ? -EBUSY :
			admission_case == 3 ? -EIO : admission_case == 4 ? -EAGAIN : 0;
		assert(prep_sleeps == 1 && !reset_held && !vm.lock.held && !vm.pt_lock.held);
		if (error) {
			assert(f->status == error && !prepares && !kicks && !job.cpu_parent);
			assert(admission_external && vm.bind_admission_lock.held);
			vm.bind_admission_lock.held = admission_external = false;
		} else {
			assert(!f->status && kicks == 1 && job.cpu_parent == &hw);
			assert(!vm.bind_admission_lock.held);
		}
		dma_fence_put(f); dma_fence_put(job.cpu_done); dma_fence_put(job.cpu_parent);
		assert(!allocations && prep_gate.refs == 1);
	}
	puts("PASS: three-ring transaction exclusion, callback yielding, close/reset refusal while admission stays busy, causal errors and serialization outside maintenance deadline");
}

static void deferred_allocation_cases(void)
{
	for (unsigned mode = 0; mode < 3; mode++) {
		reset(); expected_ring = &dev.xdma;
		struct loonggpu_queue q = {.ring=expected_ring,.vm=&vm};
		struct drm_sched_fence sf = {0};
		struct loonggpu_job job = {.queue=&q,.base.s_fence=&sf};
		job.dispatch_work.fn = loonggpu_job_dispatch_work;
		assert(!loonggpu_job_alloc_cpu_done(&job));
		prep_mode = mode ? 1 : 0;
		prepare_alloc_fail = true; /* Dispatch must use pre-paid storage. */
		struct dma_fence *f = loonggpu_run_job(&job.base);
		assert(!prep_sleeps);
		if (!mode) {
			assert(f == &hw && !prepare_queued && kicks == 1 && !cpu_arms);
			assert(!job.cpu_done->status && !job.cpu_parent);
			dma_fence_put(f);
		} else {
			assert(f == job.cpu_done && prepare_queued && !f->status && !kicks);
			prep_gate.status = 1;
			loonggpu_stall_kick = mode == 2;
			struct work_struct *w = prepare_queued; prepare_queued = NULL; w->fn(w);
			assert(job.cpu_parent == &hw && !f->status && kicks == (mode != 2));
			assert(cpu_arms == 1 && undos == (mode == 2));
			dma_fence_put(f); dma_fence_put(job.cpu_parent);
			loonggpu_stall_kick = false;
		}
		dma_fence_put(job.cpu_done);
		assert(!allocations && prep_gate.refs == 1);
	}
	puts("PASS: pre-paid dispatch completion under allocation refusal; no-CPU-sync fast path retains raw parent; unpublished stall parent is relayed");
}

static void scheduler_prepare_cases(void)
{
	for (unsigned mode = 0; mode < 13; mode++) {
		reset(); expected_ring = &dev.xdma;
		struct loonggpu_queue q = {.ring=expected_ring,.vm=&vm};
		struct drm_sched_fence sf = {0};
		struct drm_loonggpu_exec_ib ib = {.addr=0x80000,.size_dw=168};
		struct loonggpu_job j = {.queue=&q,.base.s_fence=&sf,
			.ibs=&ib,.ib_count=1,.ib_views=&ib_snapshot};
		assert(!loonggpu_job_alloc_cpu_done(&j));
		j.prepare_work.fn = loonggpu_job_prepare_work;
		j.dispatch_work.fn = loonggpu_job_dispatch_work;
		prep_mode = mode == 0 ? 0 : 1;
		if (mode == 2) prep_mode = 2;
		if (mode == 6) prepare_alloc_fail = true;
		if (mode == 7) vm.banned = true;
		struct dma_fence *dep = loonggpu_prepare_job(&j.base, &q.entity);
		assert(!prep_sleeps && !kicks && !syncs);
		assert(!vm.lock.held && !vm.pt_lock.held && !reset_held);
		if (mode == 0 || mode == 6 || mode == 7) {
			assert(!dep && !prepare_queued);
		} else {
			assert(dep && dep == j.prepare_done && !dep->status && prepare_queued);
			struct dma_fence *same = loonggpu_prepare_job(&j.base, &q.entity);
			assert(same == dep && !prep_sleeps);
			dma_fence_put(same);
			/* A ready peer can dispatch before stalled preparation work.
			 * GPUVM behavior is modeled here; real installation and
			 * cross-VM hardware progress have separate fixtures. */
			if (mode == 1) {
				int old_mode = prep_mode; prep_mode = 0;
				struct loonggpu_job peer = {.queue=&q,.base.s_fence=&sf,
					.ibs=&ib,.ib_count=1,.ib_views=&ib_snapshot};
				assert(!loonggpu_prepare_job(&peer.base, &q.entity));
				assert(loonggpu_run_job(&peer.base) == &hw && kicks == 1);
				kicks = syncs = vm_binds = ib_calls = tickets = notes = fallbacks = cpu_arms = 0;
				prep_mode = old_mode;
			}
			struct work_struct *w = prepare_queued; prepare_queued = NULL;
			prepare_scenario = mode == 3 ? 9 : (mode == 4 || mode == 10) ? 4 : mode == 5 ? 6 : 0;
			prep_hook = prepare_interleave;
			if (mode == 9) fail = 5;
			if (mode == 10) jiffies += 199; /* queued time consumes original budget */
			if (mode == 11) prep_mode = 3; /* replenishment fails in worker */
			w->fn(w);
			if (mode == 9) fail = 0; /* transient access refusal has ended */
			if (mode == 10) assert(prep_sleeps == 1);
			assert(dep->status && !vm.lock.held && !vm.pt_lock.held && !reset_held);
			assert(!loonggpu_prepare_job(&j.base, &q.entity));
			if (mode == 8) vm.last_destructive_seq = 1; /* prepare/run gap */
			if (mode == 12) prep_mode = 4; /* new capacity wait in the gap */
		}
		struct dma_fence *f = loonggpu_run_job(&j.base);
		int err = mode == 3 ? -EIO : mode == 4 ? -ETIMEDOUT :
			mode == 5 || mode == 7 ? -ENODEV : mode == 6 ? -ENOMEM :
			mode == 8 ? -ESTALE : mode == 9 ? -EBUSY :
			mode == 10 || mode == 12 ? -ETIMEDOUT : mode == 11 ? -ENOMEM : 0;
		if (!IS_ERR(f) && f == j.cpu_done) {
			assert(f == j.cpu_done && !f->status && prepare_queued && !kicks);
			if (mode == 12) assert(prep_sleeps == 1);
			struct work_struct *w = prepare_queued; prepare_queued = NULL; w->fn(w);
			if (err) assert(f->status == err && !j.cpu_parent && !kicks && !syncs);
			else assert(!f->status && j.cpu_parent == &hw && kicks == 1);
			dma_fence_put(f); dma_fence_put(j.cpu_parent);
		} else if (err) assert(IS_ERR(f) && PTR_ERR(f) == err && !kicks && !syncs);
		else assert(f == &hw && kicks == 1);
		if (mode == 12) assert(prep_sleeps == 200);
		dma_fence_put(j.cpu_done);
		dma_fence_put(dep); dma_fence_put(j.prepare_done);
		assert(prep_gate.refs == 1 && !allocations);
	}
	puts("PASS: scheduler prepare returns pending fence without waiting; peer progress, worker success/error/timeout/close, OOM, fresh dispatch view and wait ownership");
}

int main(void)
{
	admission_cases();
	deferred_allocation_cases();
	scheduler_prepare_cases();
	prepare_retry_cases();
	struct drm_file file = { .driver_priv = &priv };

	/* Each optional engine has its own admission gates, with shared VM state. */
	/* The rings are enabled by hw init, so the feature only depends on the
	 * ring being ready and on LG200 admission -- not on a module switch. */
	for (unsigned int mask = 0; mask < 4; mask++) {
		reset();
		dev.bpipe.ready = mask & 1;
		dev.xdma.ready = mask & 2;
		u64 features = DRM_LOONGGPU_FEATURE_TIMELINE_SYNCS | DRM_LOONGGPU_FEATURE_LARGE_SYNC_INPUTS |
			((mask & 1) ? DRM_LOONGGPU_FEATURE_BPIPE_QUEUE : 0) |
			((mask & 2) ? DRM_LOONGGPU_FEATURE_XDMA_QUEUE : 0);

		assert(loonggpu_exec_features(&dev) == features);
		dev.family = 2;
		assert(loonggpu_exec_features(&dev) == (DRM_LOONGGPU_FEATURE_TIMELINE_SYNCS | DRM_LOONGGPU_FEATURE_LARGE_SYNC_INPUTS));
	}
	for (int gate = 0; gate < 3; gate++) {
		reset();
		if (gate == 1)
			dev.bpipe.ready = dev.xdma.ready = false;
		if (gate == 2)
			dev.family = 2;
		dev.features = loonggpu_exec_features(&dev);
		for (u32 type = 0; type <= DRM_LOONGGPU_QUEUE_COMPUTE_NATIVE + 1; type++) {
			struct drm_loonggpu_queue_create a = { .vm_id = 7, .type = type };
			int ret = loonggpu_queue_create_ioctl(&dev.drm, &a, &file);

			assert(!!(loonggpu_exec_features(&dev) & ~(DRM_LOONGGPU_FEATURE_TIMELINE_SYNCS | DRM_LOONGGPU_FEATURE_LARGE_SYNC_INPUTS)) == (gate == 0));
			if (type >= DRM_LOONGGPU_QUEUE_COMPUTE_NATIVE || (type >= 2 && gate != 0)) {
				assert(ret == (type > DRM_LOONGGPU_QUEUE_COMPUTE_NATIVE ? -EINVAL : -EOPNOTSUPP));
				assert(!allocations && vm.gpuvm.refs == 1 && !a.queue_id);
				continue;
			}
			assert(!ret && a.queue_id == 9 && published);
			assert(published->ring == (type == 2 ? &dev.bpipe :
						 type == 3 ? &dev.xdma : &dev.gpipe));
			assert(published->type == type && vm.gpuvm.refs == 2);
			drm_sched_entity_fini(&published->entity);
			drm_gpuvm_put(&vm.gpuvm);
			kfree(published);
			published = NULL;
		}
	}
	for (int scenario = 0; scenario < 16; scenario++) {
		int bad = scenario % 8 + 1;
		struct drm_loonggpu_queue_create a = { .vm_id = 7,
			.type = scenario < 8 ? DRM_LOONGGPU_QUEUE_BPIPE : DRM_LOONGGPU_QUEUE_XDMA };

		reset();
		fail = bad <= 4 ? bad : 0;
		if (bad == 5)
			vm.banned = true;
		if (bad == 6)
			a.flags = 1;
		if (bad == 7)
			a.pad = 1;
		if (bad == 8)
			a.priority = 3;
		assert(loonggpu_queue_create_ioctl(&dev.drm, &a, &file) < 0);
		assert(!allocations && !published && vm.gpuvm.refs == 1 && !a.queue_id);
	}
	puts("PASS: real queue admission, feature gate, engine routing and failure unwind");

	for (int scenario = 0; scenario < 12 * 14; scenario++) {
		int failure = scenario % 14, mode = scenario / 14;
		unsigned int engine = mode % 3;
		bool identity = (mode / 3) & 1, inl = (mode / 3) & 2;
		struct drm_sched_fence sf = {0};
		struct loonggpu_queue q = { .vm = &vm };
		struct drm_loonggpu_exec_ib ib = { .addr = 0x80000, .size_dw = 168 };
		struct loonggpu_job j = { .cpu_sync = true, .queue = &q, .base.s_fence = &sf,
			.ibs = &ib, .ib_count = 1, .ib_views = &ib_snapshot };
		struct dma_fence *f;

		if (failure == 10)
			continue; /* Packet-stage failures use 11, 12 and 13. */
		reset();
		expected_ring = engine == 1 ? &dev.bpipe : engine == 2 ? &dev.xdma : &dev.gpipe;
		q.ring = expected_ring;
		vm.gart_identity = identity;
		loonggpu_ring_inline_ib = inl;
		if (failure == 1)
			q.ring = NULL;
		if (failure == 2)
			expected_ring->ready = false;
		if (failure == 3)
			vm.banned = true;
		if (failure == 4)
			loonggpu_stall_kick = true;
		if (failure >= 5)
			fail = failure;
		f = loonggpu_run_job(&j.base);
		bool error = (failure > 0 && failure != 4 &&
			      !(identity && failure == 13));
		assert(IS_ERR(f) == error);
		assert(!reset_held && !vm.lock.held && !vm.pt_lock.held &&
		       !expected_ring->emit_lock.held);
		if (error) {
			assert(!kicks && !notes && !fallbacks && !cpu_arms);
			assert(undos == (failure >= 8));
		} else if (failure == 4) {
			assert(f == &hw && !kicks && undos == 1 && !notes && !cpu_arms);
		} else {
			assert(f == &hw && kicks == 1 && notes == 1 && !undos);
			assert(vm_binds == !identity && prepares == 1 && syncs == 1);
			assert(ib_calls == (!!engine || !inl) && inline_calls == (!engine && inl));
			assert(fallbacks == 1 && cpu_arms == 1 && hw.refs == 2);
		}
	}
	puts("PASS: shared VM preparation; native BPIPE/XDMA and inline GPIPE isolation");
	puts("PASS: client/identity VA, pre-kick errors, immediate completion and retirement");
	for (int identity = 0; identity < 4; identity++) {
		struct drm_sched_fence sf = {0};
		struct loonggpu_queue q = { .vm = &vm };
		struct loonggpu_job j = { .cpu_sync = true, .queue = &q, .base.s_fence = &sf };

		reset();
		expected_ring = q.ring = identity & 2 ? &dev.xdma : &dev.bpipe;
		vm.gart_identity = identity & 1;
		assert(loonggpu_run_job(&j.base) == &hw);
		assert(kicks == 1 && prepares == 1 && vm_binds == !(identity & 1));
		assert(!ib_calls && !inline_calls && tickets == 1 && notes == 1);
		assert(cpu_arms == 1 && !reset_held && !vm.pt_lock.held);
	}
	puts("PASS: BPIPE/XDMA fence-only EXEC uses the same preparation and completion contract");
	for (unsigned int mode = 0; mode < 3; mode++) {
		struct dma_fence input = { .refs = 1, .status = mode == 0 ? 0 : -EIO };
		struct drm_sched_fence sf = {0};
		struct loonggpu_queue q = { .vm = &vm };
		struct loonggpu_job j = { .cpu_sync = true, .queue = &q, .base.s_fence = &sf,
			.inputs = { .fences = { &input }, .count = 1 } };

		reset();
		expected_ring = q.ring = mode == 2 ? &dev.xdma : &dev.bpipe;
		assert(PTR_ERR(loonggpu_run_job(&j.base)) == (mode == 0 ? -EAGAIN : -EIO));
		assert(!reset_held && !prepares && !syncs && !vm_binds && !ib_calls && !kicks);
		assert(!notes && !tickets && !cpu_arms);
	}
	puts("PASS: pending/failed input never enters hardware preparation or dispatch");
	for (unsigned engine = 0; engine < 3; engine++) {
		const int outcomes[] = {0, -EIO, -ENOMEM, -ECANCELED, -EAGAIN, 1};
		for (unsigned n = 0; n < sizeof(outcomes) / sizeof(outcomes[0]); n++) {
			struct dma_fence earlier = {.refs = 1, .status = n == 5 ? 1 : 0};
			struct dma_fence later = {.refs = 1, .status = outcomes[n]};
			struct dma_fence *captured[] = {&earlier, &later};
			struct drm_sched_fence sf = {0};
			struct loonggpu_queue q = {.vm = &vm};
			struct drm_loonggpu_exec_ib ib = {.addr = 0x80000, .size_dw = 168};
			struct loonggpu_job j = {.queue = &q, .base.s_fence = &sf,
				.ibs = &ib, .ib_count = 1, .ib_views = &ib_snapshot,
				.kernel_deps = captured, .kernel_dep_count = 2};

			reset();
			expected_ring = q.ring = engine == 0 ? &dev.gpipe :
				engine == 1 ? &dev.bpipe : &dev.xdma;
			struct dma_fence *result = loonggpu_run_job(&j.base);
			if (outcomes[n] == 1) {
				assert(result == &hw && kicks == 1 && prepares == 1 && syncs == 1);
			} else {
				assert(IS_ERR(result) && PTR_ERR(result) == (outcomes[n] ?: -EAGAIN));
				assert(!reset_held && !prepares && !syncs && !vm_binds && !ib_calls && !kicks);
				assert(!notes && !tickets && !cpu_arms);
			}
			assert(earlier.refs == 1 && later.refs == 1);
		}
	}
	puts("PASS: every engine checks exact kernel dependencies before hardware access, including a late error behind a pending peer");
	for (unsigned int engine = 0; engine < 3; engine++) {
		struct dma_fence wrapper = { .refs = 1, .status = 1 };
		struct dma_fence payload = { .refs = 1, .status = -ENOENT };
		struct drm_sched_fence sf = {0};
		struct loonggpu_queue q = { .vm = &vm };
		struct loonggpu_job j = { .cpu_sync = true, .queue = &q, .base.s_fence = &sf,
			.inputs = { .fences = { &wrapper }, .errors = { &payload }, .count = 1 } };

		reset();
		expected_ring = q.ring = engine == 0 ? &dev.gpipe : engine == 1 ? &dev.bpipe : &dev.xdma;
		assert(PTR_ERR(loonggpu_run_job(&j.base)) == -ENOENT);
		assert(!reset_held && !prepares && !syncs && !vm_binds && !ib_calls && !kicks);
		assert(!notes && !tickets && !cpu_arms);
	}
	puts("PASS: completed timeline wrapper cannot hide failed point payload on any engine");
	for (unsigned int engine = 0; engine < 3; engine++) {
		for (unsigned int scenario = 0; scenario < 10; scenario++) {
			struct dma_fence update = { .refs = 1, .status = 1 };
			struct drm_sched_fence sf = {0};
			struct loonggpu_queue q = { .vm = &vm };
			struct drm_loonggpu_exec_ib ib = { .addr = 0x80000, .size_dw = 168 };
			struct loonggpu_job j = { .cpu_sync = true, .queue = &q, .base.s_fence = &sf,
				.ibs = &ib, .ib_count = 1, .ib_views = &ib_snapshot,
				.vm_state = { .mapping_seq = 7, .update = &update } };
			int error = scenario == 0 ? -ESTALE : scenario == 1 ? -EAGAIN : -EIO;

			reset();
			expected_ring = q.ring = engine == 0 ? &dev.gpipe :
				engine == 1 ? &dev.bpipe : &dev.xdma;
			vm.installed_seq = scenario == 0 || scenario == 9 ? 8 : 7;
			vm.last_destructive_seq = scenario == 0 ? 8 : 0;
			vm.mapping_seq = scenario == 5 ? 9 : vm.installed_seq;
			if (scenario == 1)
				update.status = 0;
			if (scenario == 2)
				update.status = -EIO;
			if (scenario >= 6 && scenario < 9) {
				vm.banned = true;
				update.status = scenario == 6 ? -ENOENT :
					scenario == 7 ? -ECANCELED : 1;
				error = update.status < 0 ? update.status : -ENODEV;
			}
			if (scenario < 3 || (scenario >= 6 && scenario < 9)) {
				assert(PTR_ERR(loonggpu_run_job(&j.base)) == error);
				assert(!prepares && !syncs && !vm_binds && !ib_calls && !kicks);
				assert(!notes && !tickets && !cpu_arms && !undos);
			} else {
				if (scenario == 4)
					j.vm_state.update = NULL; /* No prior maintenance. */
				assert(loonggpu_run_job(&j.base) == &hw);
				assert(kicks == 1 && ib_calls == 1);
			}
			assert(!reset_held && !vm.lock.held && !vm.pt_lock.held);
		}
	}
	puts("PASS: installed view remains valid after later logical publication");
	puts("PASS: banned EXEC preserves its failed mapping fence before any hardware effect");
	return 0;
}
