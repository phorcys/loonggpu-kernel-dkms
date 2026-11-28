// SPDX-License-Identifier: MIT
/* Actual capture -> status -> run_job -> snapshot cleanup, with reservation
 * locks and scheduler context pruning modeled at their API boundaries. */
#define main routing_fixture_main
#include "exec-routing-v2.c"
#undef main

#define DMA_RESV_USAGE_KERNEL 0
struct dma_resv {
	bool held;
	struct dma_fence **fences;
	unsigned *usages;
	size_t count;
};
struct drm_gem_object { struct dma_resv *resv; };
struct drm_exec { struct drm_gem_object *objects[3]; bool locked; };
struct drm_gpuvm_exec { struct drm_exec exec; };
struct dma_resv_iter { struct dma_resv *resv; unsigned usage; size_t index; };
static struct drm_gem_object *drm_exec_obj(struct drm_exec *exec, unsigned long i)
{
	assert(exec->locked);
	return i < 3 ? exec->objects[i] : NULL;
}
static struct dma_fence *next_fence(struct dma_resv_iter *c)
{
	assert(c->resv->held);
	while (c->index < c->resv->count) {
		size_t i = c->index++;
		if (!c->resv->usages || c->resv->usages[i] <= c->usage)
			return c->resv->fences[i];
	}
	return NULL;
}
#define dma_resv_for_each_fence(c, r, u, f) \
	for (*(c) = (struct dma_resv_iter){.resv=(r),.usage=(u)}, f=next_fence(c); \
	     f; f=next_fence(c))
struct dma_fence_chain { struct dma_fence base; };
static unsigned chain_allocs, fail_chain;
static struct drm_sched_fence *to_drm_sched_fence(struct dma_fence *f)
{
	if (!f->scheduler)
		return NULL;
	return f->scheduled_stage ? container_of(f, struct drm_sched_fence, scheduled) :
		(struct drm_sched_fence *)f;
}
static struct dma_fence_chain *dma_fence_chain_alloc(void)
{
	return ++chain_allocs == fail_chain ? NULL : kzalloc(sizeof(struct dma_fence_chain), 0);
}
static void dma_fence_chain_init(struct dma_fence_chain *chain, struct dma_fence *prev,
				 struct dma_fence *payload, u64 seqno)
{
	static u64 context = 1ull << 63;
	assert(!prev && !payload->chain_parent && payload->scheduler && seqno == 1);
	chain->base = (struct dma_fence){.refs=1,.context=context++,.seqno=seqno,
		.chain_parent=payload};
}
static bool fail_snapshot;
static unsigned snapshot_allocs;
static struct dma_fence *error_after_count;
static void *snapshot_alloc(size_t count, size_t size)
{
	snapshot_allocs++;
	if (fail_snapshot)
		return NULL;
	if (error_after_count)
		error_after_count->status = -ETIME;
	return kzalloc(count * size, GFP_KERNEL);
}
#define kvcalloc(n, s, flags) snapshot_alloc(n, s)
#define kvfree kfree
#define GFP_KERNEL_ACCOUNT 0
static struct dma_fence *scheduled[5000];
static unsigned scheduled_count, add_calls, fail_add;
static int drm_sched_job_add_dependency(struct drm_sched_job *job, struct dma_fence *f)
{
	(void)job;
	if (++add_calls == fail_add) {
		dma_fence_put(f); /* Core consumes the passed reference on failure too. */
		return -ENOMEM;
	}
	/* Match core's same-context ordering reduction, without giving it an
	 * invented error-propagation guarantee. Snapshots must remain exact. */
	for (unsigned i = 0; i < scheduled_count; i++) {
		if (scheduled[i]->context != f->context)
			continue;
		if (f->seqno > scheduled[i]->seqno) {
			dma_fence_put(scheduled[i]);
			scheduled[i] = f;
		} else {
			dma_fence_put(f);
		}
		return 0;
	}
	assert(scheduled_count < sizeof(scheduled) / sizeof(scheduled[0]));
	scheduled[scheduled_count++] = f;
	return 0;
}
#include "kernel-deps.inc"

/* Execute Linux's actual same-entity/pipelining decision. Only the callback
 * registration boundary and fence state are modeled, not core scheduling. */
#define DRM_SCHED_FENCE_DONT_PIPELINE 3
#define DMA_FENCE_FLAG_SIGNALED_BIT 0
#define test_bit(bit, flags) (!!(*(flags) & (1UL << (bit))))
static bool trace_drm_sched_job_unschedulable_enabled(void) { return false; }
static void trace_drm_sched_job_unschedulable(struct drm_sched_job *j, struct dma_fence *f) {}
static void drm_sched_entity_wakeup(struct dma_fence *f, struct dma_fence_cb *cb) {}
static void drm_sched_entity_kill_jobs_cb(struct dma_fence *f, struct dma_fence_cb *cb);
static struct dma_fence *kill_wait;
static struct dma_fence_cb *kill_cb;
static struct work_struct *kill_work;
static unsigned canceled_frees;
static int dma_fence_add_callback(struct dma_fence *f, struct dma_fence_cb *cb,
				 void (*fn)(struct dma_fence *, struct dma_fence_cb *))
{
	if ((f->chain_parent ? f->chain_parent : f)->status)
		return -ENOENT;
	if (fn != drm_sched_entity_wakeup) {
		assert(fn == drm_sched_entity_kill_jobs_cb && !kill_wait);
		kill_wait = f;
		kill_cb = cb;
	}
	return 0;
}
#include "scheduler-decision.inc"

#define xa_for_each(xa, index, f) \
	for ((index) = 0; (index) < (xa)->count; (index)++) \
		if (((f) = (xa)->slots[index]))
static void xa_erase(struct xarray *xa, unsigned long index) { xa->slots[index] = NULL; }
static struct dma_fence *dma_fence_get_rcu(struct dma_fence *f)
{
	return f->refs ? dma_fence_get(f) : NULL;
}
#define WARN_ON(x) assert(!(x))
#define INIT_WORK(work, func) ((work)->fn = (func))
static void schedule_work(struct work_struct *work) { assert(!kill_work); kill_work = work; }
static void drm_sched_fence_scheduled(struct drm_sched_fence *f, struct dma_fence *parent)
{
	assert(!parent && !f->scheduled.status);
	f->scheduled.status = 1;
}
static void drm_sched_fence_finished(struct drm_sched_fence *f, int error)
{
	assert(f->scheduled.status == 1 && !f->finished.status);
	f->finished.status = error;
}
#include "scheduler-kill.inc"

static void canceled_free(struct drm_sched_job *job)
{
	assert(job->s_fence->finished.status == -ESRCH && !job->s_fence->parent);
	assert(!kill_wait && !kill_work);
	canceled_frees++;
}

static void complete_kill_wait(void)
{
	struct dma_fence *f = kill_wait;
	struct dma_fence_cb *cb = kill_cb;
	assert(f && (f->chain_parent ? f->chain_parent : f)->status);
	kill_wait = NULL;
	kill_cb = NULL;
	drm_sched_entity_kill_jobs_cb(f, cb);
	assert(kill_work);
	struct work_struct *work = kill_work;
	kill_work = NULL;
	work->fn(work);
}

static bool core_blocks(struct drm_sched_entity *entity, struct loonggpu_job *job)
{
	bool blocked = false;
	for (unsigned i = 0; i < scheduled_count; i++) {
		entity->dependency = dma_fence_get(scheduled[i]);
		if (drm_sched_entity_add_dependency_cb(entity, &job->base)) {
			/* A real pending callback retains this dependency. Here we
			 * detach it immediately and repeat the decision after signal. */
			blocked = true;
			dma_fence_put(entity->dependency);
		}
		entity->dependency = NULL;
	}
	return blocked;
}

static struct dma_resv reservations[3];
static struct drm_gem_object objects[3];
static struct drm_gpuvm_exec captured_exec;
static void start(void)
{
	assert(!allocations && !scheduled_count);
	assert(!kill_wait && !kill_work);
	canceled_frees = 0;
	reset();
	snapshot_allocs = add_calls = fail_add = 0;
	chain_allocs = fail_chain = 0;
	fail_snapshot = false;
	error_after_count = NULL;
	for (unsigned i = 0; i < 3; i++) {
		reservations[i] = (struct dma_resv){.held=true};
		objects[i].resv = &reservations[i];
		captured_exec.exec.objects[i] = &objects[i];
	}
	captured_exec.exec.locked = true;
}
static void cleanup(struct loonggpu_job *j)
{
	loonggpu_sync_inputs_fini(&j->inputs);
	loonggpu_job_kernel_deps_fini(j);
	assert(!j->kernel_deps && !j->kernel_dep_count);
	loonggpu_job_kernel_deps_fini(j); /* Empty and already cleaned are safe. */
	while (scheduled_count)
		dma_fence_put(scheduled[--scheduled_count]);
	assert(!allocations);
}
static void dispatch(struct loonggpu_job *j, unsigned engine, int expected)
{
	struct drm_sched_fence sf = {0};
	struct loonggpu_queue q = {.vm=&vm};
	struct drm_loonggpu_exec_ib ib = {.addr=0x80000,.size_dw=168};

	for (unsigned i = 0; i < 3; i++) reservations[i].held = false;
	captured_exec.exec.locked = false;
	expected_ring = q.ring = engine == 0 ? &dev.gpipe : engine == 1 ? &dev.bpipe : &dev.xdma;
	j->queue = &q; j->base.s_fence = &sf;
	j->ibs = &ib; j->ib_count = 1; j->ib_views = &ib_snapshot;
	struct dma_fence *f = loonggpu_run_job(&j->base);
	if (!expected) {
		assert(f == &hw && kicks == 1 && prepares == 1 && syncs == 1);
	} else {
		assert(IS_ERR(f) && PTR_ERR(f) == expected);
		assert(!prepares && !syncs && !vm_binds && !ib_calls && !inline_calls && !kicks);
		assert(!notes && !tickets && !cpu_arms && !reset_held);
	}
}
static void counts_and_filtering(void)
{
	const unsigned counts[] = {0,1,17,4096,4097};
	for (unsigned n = 0; n < sizeof(counts)/sizeof(counts[0]); n++) {
		unsigned count = counts[n];
		start();
		struct loonggpu_job j = {0};
		struct dma_fence *fences = calloc(count + 3, sizeof(*fences));
		struct dma_fence **refs = calloc(count + 3, sizeof(*refs));
		unsigned *usage = calloc(count + 3, sizeof(*usage));
		assert(fences && refs && usage);
		for (unsigned i = 0; i < count + 3; i++) {
			fences[i] = (struct dma_fence){.refs=1,.context=i+1,.seqno=1,
				.status=i < count ? 1 : -EIO};
			refs[i] = &fences[i];
			usage[i] = i < count ? DMA_RESV_USAGE_KERNEL : i - count + 1;
		}
		reservations[0].fences = refs; reservations[0].usages = usage;
		reservations[0].count = count + 3;
		assert(!loonggpu_job_capture_kernel_deps(&j, &captured_exec));
		assert(j.kernel_dep_count == count && scheduled_count == count);
		assert(snapshot_allocs == !!count);
		/* Reservation replacement does not invalidate the accepted snapshot. */
		reservations[0].count = 0;
		for (unsigned i = 0; i < count; i++) dma_fence_put(&fences[i]);
		dispatch(&j, n % 3, 0);
		cleanup(&j);
		for (unsigned i = 0; i < count + 3; i++)
			assert(fences[i].refs == (i < count ? 0 : 1));
		free(usage); free(refs); free(fences);
	}
	puts("PASS: 0/1/17/4096/4097 exact KERNEL snapshots survive reservation replacement; READ/WRITE/BOOKKEEP errors stay outside this contract");
}
static void errors_and_pruning(void)
{
	const int errors[] = {-ENOENT,-EIO,-ENOMEM,-EAGAIN,-ECANCELED};
	for (unsigned engine = 0; engine < 3; engine++) {
		for (unsigned e = 0; e < sizeof(errors)/sizeof(errors[0]); e++) {
			start();
			struct loonggpu_job j = {0};
			struct dma_fence old = {.refs=2,.context=5,.seqno=1};
			struct dma_fence newer = {.refs=1,.context=5,.seqno=2};
			struct dma_fence *first[] = {&old}, *second[] = {&newer};
			reservations[0].fences = first; reservations[0].count = 1;
			reservations[1].fences = first; reservations[1].count = 1;
			reservations[2].fences = second; reservations[2].count = 1;
			assert(!loonggpu_job_capture_kernel_deps(&j, &captured_exec));
			assert(j.kernel_dep_count == 3 && scheduled_count == 1 && scheduled[0] == &newer);
			assert(old.refs == 4 && newer.refs == 3);
			/* Complete in context order; the newer success cannot erase an
			 * earlier operation's error captured from another reservation. */
			old.status = errors[e];
			newer.status = 1;
			reservations[0].count = reservations[1].count = reservations[2].count = 0;
			dma_fence_put(&old); dma_fence_put(&old); dma_fence_put(&newer);
			dispatch(&j, engine, errors[e]);
			cleanup(&j);
			assert(!old.refs && !newer.refs);
		}
	}
	puts("PASS: all engines reject five late errors on an older same-context fence pruned by scheduler, with duplicate snapshot references balanced");
}
static void admission_failures(void)
{
	for (unsigned mode = 0; mode < 4; mode++) {
		for (unsigned position = 0; position < 3; position++) {
			start();
			struct loonggpu_job j = {0};
			struct dma_fence f[3];
			struct dma_fence *refs[3];
			for (unsigned i = 0; i < 3; i++) {
				f[i] = (struct dma_fence){.refs=1,.context=i+1,.seqno=1};
				refs[i] = &f[i];
				reservations[i].fences = &refs[i]; reservations[i].count = 1;
			}
			int expected = -ENOMEM;
			if (mode == 0) { f[position].status = expected = -EIO; }
			if (mode == 1) fail_snapshot = true;
			if (mode == 2) fail_add = position + 1;
			if (mode == 3) { error_after_count = &f[position]; expected = -ETIME; }
			assert(loonggpu_job_capture_kernel_deps(&j, &captured_exec) == expected);
			if (mode == 0) assert(!snapshot_allocs && !add_calls);
			if (mode == 1) assert(snapshot_allocs == 1 && !add_calls);
			if (mode == 2) assert(j.kernel_dep_count == position + 1 && scheduled_count == position);
			if (mode == 3) assert(j.kernel_dep_count == position && scheduled_count == position);
			assert(!prepares && !syncs && !kicks);
			cleanup(&j);
			for (unsigned i = 0; i < 3; i++) assert(f[i].refs == 1);
		}
	}
	puts("PASS: known errors, snapshot OOM, every scheduler-add failure and errors between count/capture unwind partial references without hardware side effects");
}
static bool scheduler_ready(struct dma_fence *f, bool same_entity)
{
	/* Core may elide same-entity fences or wait only for scheduling on its
	 * scheduler. A distinct non-scheduler chain must await its payload. */
	if (f->scheduler || same_entity)
		return true;
	if (f->chain_parent)
		return f->chain_parent->status != 0;
	return f->status != 0;
}
static void scheduler_completion(void)
{
	for (unsigned mode = 0; mode < 6; mode++) {
		start();
		struct loonggpu_job j = {0};
		struct dma_fence producer = {.refs=1,.context=7,.seqno=1,.scheduler=true};
		struct dma_fence *ref = &producer;
		reservations[1].fences = &ref; reservations[1].count = 1;
		if (mode == 0) fail_chain = 1;
		if (mode == 1) fail_add = 1;
		int expected = mode < 2 ? -ENOMEM : 0;
		assert(loonggpu_job_capture_kernel_deps(&j, &captured_exec) == expected);
		assert(chain_allocs == 1 && j.kernel_dep_count == 1);
		if (!expected) {
			assert(scheduled_count == 1 && scheduled[0] != &producer);
			assert(!scheduled[0]->scheduler && scheduled[0]->context != producer.context);
			/* Same-entity and same-scheduler optimizations both see a fresh
			 * wrapper, while the original fence remains unchanged. */
			assert(scheduler_ready(&producer, mode & 1));
			assert(!scheduler_ready(scheduled[0], scheduled[0]->context == producer.context));
			producer.status = mode < 4 ? 1 : -EIO;
			assert(scheduler_ready(scheduled[0], false));
			dispatch(&j, mode % 3, producer.status < 0 ? producer.status : 0);
		}
		cleanup(&j);
		assert(producer.refs == 1 && producer.scheduler && producer.context == 7);
	}
	puts("PASS: scheduler fences use independent completion contexts, cannot pipeline/elide before payload completion, and unwind wrapper/add OOM without modifying the producer");
	for (unsigned kind = 0; kind < 2; kind++) {
		for (unsigned position = 1; position <= 3; position++) {
			start();
			struct loonggpu_job j = {0};
			struct dma_fence f[3];
			struct dma_fence *refs[3];
			for (unsigned i = 0; i < 3; i++) {
				f[i] = (struct dma_fence){.refs=1,.context=7,.seqno=i+1,.scheduler=true};
				refs[i] = &f[i];
				reservations[i].fences = &refs[i]; reservations[i].count = 1;
			}
			if (kind) fail_add = position;
			else fail_chain = position;
			assert(loonggpu_job_capture_kernel_deps(&j, &captured_exec) == -ENOMEM);
			assert(j.kernel_dep_count == position && scheduled_count == position - 1);
			cleanup(&j);
			for (unsigned i = 0; i < 3; i++) assert(f[i].refs == 1);
		}
	}
	puts("PASS: each wrapper allocation and scheduler-add failure releases earlier wrappers and all original snapshot references");
}
static void explicit_completion(void)
{
	const int results[] = {1, -ENOENT, -EIO, -ENOMEM, -EAGAIN, -ECANCELED};
	struct drm_gpu_scheduler sched = {0}, foreign = {0};
	struct drm_sched_rq rq = {.sched = &sched};
	for (unsigned relation = 0; relation < 5; relation++) {
		for (unsigned engine = 0; engine < 3; engine++) {
			for (unsigned e = 0; e < sizeof(results)/sizeof(results[0]); e++) {
				start();
				struct loonggpu_job j = {0};
				struct drm_sched_fence producer = {
					.finished = {.refs=1,.context=11,.seqno=1,.scheduler=true},
					.scheduled = {.refs=1,.context=10,.seqno=1},
					.sched = relation == 2 ? &foreign : &sched,
				};
				struct drm_sched_entity entity = {.rq=&rq,
					.fence_context = relation == 0 || relation == 3 ? 10 : 20};
				if (relation >= 3)
					producer.finished.flags = 1UL << DRM_SCHED_FENCE_DONT_PIPELINE;
				unsigned long flags = producer.finished.flags;
				loonggpu_sync_inputs_append(&j.inputs, dma_fence_get(&producer.finished), &producer.finished);
				assert(!explicit_inputs(&j));
				/* On the original driver, same-entity and same-scheduler
				 * cases reach run_job while finished is still pending. */
				assert(core_blocks(&entity, &j));
				producer.scheduled.status = 1;
				assert(core_blocks(&entity, &j));
				assert(!prepares && !syncs && !kicks);
				producer.finished.status = results[e];
				producer.finished.error = results[e] < 0 ? results[e] : 0;
				assert(!core_blocks(&entity, &j));
				dispatch(&j, engine, results[e] < 0 ? results[e] : 0);
				cleanup(&j);
				assert(producer.finished.refs == 1 && producer.scheduled.refs == 1);
				assert(producer.finished.flags == flags && producer.finished.context == 11);
			}
		}
	}
	puts("PASS: actual Linux dependency decision waits explicit finished inputs across entities/schedulers/flags; three engines preserve success and five errors");
}

static void explicit_vectors(void)
{
	const unsigned counts[] = {0, 1, 16, 17, 4096};
	for (unsigned kind = 0; kind < 3; kind++) {
		for (unsigned c = 0; c < sizeof(counts)/sizeof(counts[0]); c++) {
			unsigned count = counts[c];
			start();
			struct loonggpu_job j = {0};
			struct dma_fence producer = {.refs=1,.context=31,.seqno=1,.scheduler=kind != 0};
			struct dma_fence *order = &producer;
			if (kind == 2) {
				struct dma_fence_chain *chain = dma_fence_chain_alloc();
				assert(chain);
				dma_fence_chain_init(chain, NULL, dma_fence_get(&producer), 1);
				order = &chain->base;
			}
			chain_allocs = 0;
			assert(!loonggpu_sync_inputs_reserve(&j.inputs, count));
			for (unsigned i = 0; i < count; i++)
				loonggpu_sync_inputs_append(&j.inputs, dma_fence_get(order), &producer);
			assert(!explicit_inputs(&j));
			assert(chain_allocs == (kind == 1 ? count : 0));
			assert(scheduled_count == (kind == 1 ? count : !!count));
			producer.status = -ECANCELED;
			if (kind == 2) order->status = 1; /* Core chain doesn't copy payload errors. */
			dispatch(&j, c % 3, count ? -ECANCELED : 0);
			loonggpu_sync_inputs_fini(&j.inputs);
			/* Drop the source before scheduler teardown, so the scheduler
			 * must own its references independently of the input snapshot. */
			if (kind == 2) dma_fence_put(order);
			cleanup(&j);
			assert(producer.refs == 1);
		}
	}
	puts("PASS: 0/1/16/17/4096 explicit inputs keep independent ownership; direct fences and timeline chains avoid extra wrappers, duplicate scheduler fences retain completion");
	for (unsigned kind = 0; kind < 2; kind++) {
		for (unsigned position = 1; position <= 3; position++) {
			start();
			struct loonggpu_job j = {0};
			struct dma_fence f[3];
			for (unsigned i = 0; i < 3; i++) {
				f[i] = (struct dma_fence){.refs=1,.context=7,.seqno=i+1,.scheduler=true};
				loonggpu_sync_inputs_append(&j.inputs, dma_fence_get(&f[i]), &f[i]);
			}
			if (kind) fail_add = position;
			else fail_chain = position;
			assert(explicit_inputs(&j) == -ENOMEM);
			assert(j.inputs.count == 3 && scheduled_count == position - 1);
			assert(!prepares && !syncs && !kicks);
			cleanup(&j);
			for (unsigned i = 0; i < 3; i++) assert(f[i].refs == 1);
		}
	}
	puts("PASS: explicit wrapper/add OOM at every input unwinds the complete snapshot and partial scheduler references before hardware work");
}

static void cancel_scheduled_inputs(void)
{
	const struct drm_sched_backend_ops ops = {.free_job = canceled_free};
	struct drm_gpu_scheduler sched = {.ops = &ops};
	for (unsigned kernel = 0; kernel < 2; kernel++) {
		for (unsigned test = 0; test < 7; test++) {
			unsigned mode = test < 2 ? 1 - test : test;
			start();
			struct drm_sched_fence producer = {
				.finished = {.refs=1,.context=11,.seqno=1,.scheduler=true},
				.scheduled = {.refs=1,.context=10,.seqno=1,.scheduler=true,.scheduled_stage=true},
				.sched = &sched,
			};
			struct drm_sched_fence output = {0};
			struct dma_fence ordinary = {.refs=1,.context=40};
			struct dma_fence *input = mode == 5 ? &producer.finished :
				mode == 6 ? &ordinary : &producer.scheduled;
			struct loonggpu_job j = {.base = {.sched=&sched,.s_fence=&output}};
			if (mode != 0) producer.scheduled.status = 1;
			if (mode == 2 || mode == 4) producer.finished.status = 1;
			if (mode == 3) producer.finished.status = -EIO;
			/* Model the core's get_rcu failure: the finished reference is
			 * already gone, but scheduled keeps the pair storage alive. */
			if (mode == 4) producer.finished.refs = 0;
			if (kernel) {
				reservations[0].fences = &input; reservations[0].count = 1;
				assert(!loonggpu_job_capture_kernel_deps(&j, &captured_exec));
			} else {
				loonggpu_sync_inputs_append(&j.inputs, dma_fence_get(input), input);
				assert(!explicit_inputs(&j));
			}
			j.base.dependencies = (struct xarray){.slots=scheduled,.count=scheduled_count};
			drm_sched_entity_kill_jobs_work(&j.base.work);
			if (mode == 0 || mode == 1 || mode >= 5) {
				assert(!canceled_frees && !output.finished.status);
				producer.scheduled.status = 1;
				assert(kill_wait && (mode >= 5 || kill_wait == &producer.finished));
				producer.finished.status = 1;
				ordinary.status = 1;
				complete_kill_wait();
			}
			assert(canceled_frees == 1 && !kill_wait && !kill_work);
			assert(!prepares && !syncs && !kicks);
			cleanup(&j);
			assert(producer.scheduled.refs == 1 && producer.finished.refs == (mode == 4 ? 0 : 1));
			assert(ordinary.refs == 1);
		}
	}
	puts("PASS: actual Linux kill work waits finished siblings of explicit/KERNEL scheduled inputs, including already-signaled scheduled fences and expired finished references");
}

static void scheduled_submission(void)
{
	struct drm_gpu_scheduler sched = {0}, foreign = {0};
	struct drm_sched_rq rq = {.sched = &sched};
	for (unsigned kernel = 0; kernel < 2; kernel++) {
		for (unsigned relation = 0; relation < 3; relation++) {
			start();
			struct drm_sched_fence producer = {
				.finished = {.refs=1,.context=11,.seqno=1,.scheduler=true},
				.scheduled = {.refs=1,.context=10,.seqno=1,.scheduler=true,.scheduled_stage=true},
				.sched = relation == 2 ? &foreign : &sched,
			};
			struct drm_sched_entity entity = {.rq=&rq,.fence_context=relation ? 20 : 10};
			struct dma_fence *input = &producer.scheduled;
			struct loonggpu_job j = {0};
			fail_chain = 1; /* Scheduled input must not require a new chain. */
			if (kernel) {
				reservations[0].fences = &input; reservations[0].count = 1;
				assert(!loonggpu_job_capture_kernel_deps(&j, &captured_exec));
			} else {
				loonggpu_sync_inputs_append(&j.inputs, dma_fence_get(input), input);
				assert(!explicit_inputs(&j));
			}
			assert(!chain_allocs && scheduled_count == 1 && scheduled[0] == input);
			/* Same-entity FIFO already schedules the producer before this
			 * consumer; the other two relations must actually wait here. */
			if (relation) assert(core_blocks(&entity, &j));
			producer.scheduled.status = 1;
			assert(!core_blocks(&entity, &j) && !producer.finished.status);
			dispatch(&j, relation, 0);
			cleanup(&j);
			assert(producer.scheduled.refs == 1 && producer.finished.refs == 1);
		}
		start();
		struct drm_sched_fence producer = {
			.finished = {.refs=1},
			.scheduled = {.refs=1,.context=10,.scheduler=true,.scheduled_stage=true},
		};
		struct dma_fence *input = &producer.scheduled;
		struct loonggpu_job j = {0};
		fail_add = 1;
		if (kernel) {
			reservations[0].fences = &input; reservations[0].count = 1;
			assert(loonggpu_job_capture_kernel_deps(&j, &captured_exec) == -ENOMEM);
		} else {
			loonggpu_sync_inputs_append(&j.inputs, dma_fence_get(input), input);
			assert(explicit_inputs(&j) == -ENOMEM);
		}
		assert(!chain_allocs && !scheduled_count);
		cleanup(&j);
		assert(producer.scheduled.refs == 1 && producer.finished.refs == 1);
	}
	puts("PASS: scheduled inputs preserve normal exact-fence ordering without chain allocation; both admission paths unwind scheduler-add failure");
}

static void cancel_mixed_dependencies(void)
{
	const struct drm_sched_backend_ops ops = {.free_job = canceled_free};
	struct drm_gpu_scheduler sched = {.ops = &ops};
	for (unsigned kernel = 0; kernel < 2; kernel++) {
		start();
		struct drm_sched_fence producer = {
			.finished = {.refs=1,.context=11,.scheduler=true},
			.scheduled = {.refs=1,.context=10,.status=1,.scheduler=true,.scheduled_stage=true},
		};
		struct drm_sched_fence later = {.finished={.refs=1,.context=21,.scheduler=true}};
		struct dma_fence ordinary = {.refs=1,.context=30};
		struct drm_sched_fence output = {0};
		struct dma_fence *inputs[] = {&producer.scheduled, &producer.scheduled,
			&later.finished, &ordinary};
		struct loonggpu_job j = {.base={.sched=&sched,.s_fence=&output}};
		if (kernel) {
			reservations[0].fences = inputs; reservations[0].count = 4;
			assert(!loonggpu_job_capture_kernel_deps(&j, &captured_exec));
		} else {
			for (unsigned i = 0; i < 4; i++)
				loonggpu_sync_inputs_append(&j.inputs, dma_fence_get(inputs[i]), inputs[i]);
			assert(!explicit_inputs(&j));
		}
		assert(scheduled_count == 3 && chain_allocs == 1);
		later.finished.status = -EIO;
		j.base.dependencies = (struct xarray){.slots=scheduled,.count=scheduled_count};
		drm_sched_entity_kill_jobs_work(&j.base.work);
		assert(!canceled_frees && kill_wait == &producer.finished);
		producer.finished.status = 1;
		complete_kill_wait();
		assert(!canceled_frees && !output.finished.status && kill_wait == &ordinary);
		ordinary.status = 1;
		complete_kill_wait();
		assert(canceled_frees == 1);
		cleanup(&j);
		assert(producer.scheduled.refs == 1 && producer.finished.refs == 1);
		assert(later.finished.refs == 1 && ordinary.refs == 1);
	}
	puts("PASS: cancellation retains duplicated scheduled, wrapped finished and ordinary inputs until all producers finish, even behind a failed peer");
}

static void preparation_core_dependency(void)
{
	reset(); expected_ring=&dev.xdma; prep_mode=1;
	struct drm_gpu_scheduler sched={0};
	struct drm_sched_rq rq={.sched=&sched};
	struct loonggpu_queue q={.ring=expected_ring,.vm=&vm};
	q.entity.rq=&rq; q.entity.fence_context=dma_fence_context_alloc(2);
	struct loonggpu_job job={.queue=&q};
	job.prepare_work.fn=loonggpu_job_prepare_work;
	q.entity.dependency=loonggpu_prepare_job(&job.base,&q.entity);
	assert(q.entity.dependency && prepare_queued && !prep_sleeps);
	assert(drm_sched_entity_add_dependency_cb(&q.entity,&job.base));
	assert(q.entity.dependency==job.prepare_done && !q.entity.dependency->scheduler);
	/* Ready hardware may complete before the next callback registration. */
	struct work_struct *w=prepare_queued;prepare_queued=NULL;
	prep_gate.status=1;w->fn(w);
	assert(!drm_sched_entity_add_dependency_cb(&q.entity,&job.base));
	q.entity.dependency=NULL;
	loonggpu_job_prepare_release(&job);dma_fence_put(job.prepare_done);
	assert(prep_gate.refs==1 && !allocations);
	puts("PASS: actual Linux scheduler neither elides nor pipelines private preparation fence; pending and already-completed registration both release correctly");
}

int main(void)
{
	preparation_core_dependency();
	cancel_scheduled_inputs(); scheduled_submission(); cancel_mixed_dependencies();
	explicit_completion(); explicit_vectors();
	counts_and_filtering(); errors_and_pruning(); admission_failures(); scheduler_completion();
	return 0;
}
