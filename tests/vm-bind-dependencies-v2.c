// SPDX-License-Identifier: MIT
/* Actual async dependency callbacks against pthread fence locks. The complete
 * admission/worker/retirement state machine is covered by vm-bind-async-v2.c. */
#define main synchronous_wait_fixture_main
#define dma_fence_remove_callback fixture_remove_callback
#include "sync-wait-v2.c"
#undef dma_fence_remove_callback
#undef main

typedef uint64_t u64;
struct list_head { struct list_head *next, *prev; };
struct drm_exec { int unused; };
struct delayed_work { int unused; };
struct loonggpu_device { void *vm_bind_wq; };
struct loonggpu_vm { struct loonggpu_device *adev; struct delayed_work bind_work; };
struct loonggpu_vm_bind_async;
struct loonggpu_vm_bind_request {
	struct loonggpu_vm *vm;
	struct loonggpu_sync_inputs inputs;
	struct loonggpu_vm_bind_async *async;
};
#include "async-types.inc"

static pthread_mutex_t state_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t state_changed = PTHREAD_COND_INITIALIZER;
static bool hold_callback, callback_entered, release_callback, remove_entered, disarm_done;
static unsigned wakes;
static struct loonggpu_device device;
static struct loonggpu_vm vm = {.adev=&device};
static struct loonggpu_vm_bind_request req;
static struct loonggpu_vm_bind_async async;
static struct dma_fence previous, old_users[3];
static struct dma_fence *user_fences[3];

static void mod_delayed_work(void *wq, struct delayed_work *work, unsigned delay)
{
	assert(wq == device.vm_bind_wq && work == &vm.bind_work && !delay);
	pthread_mutex_lock(&state_lock);
	wakes++;
	if (hold_callback) {
		callback_entered = true;
		pthread_cond_broadcast(&state_changed);
		struct timespec until = deadline();
		while (!release_callback)
			assert(!pthread_cond_timedwait(&state_changed, &state_lock, &until));
	}
	pthread_mutex_unlock(&state_lock);
}
static bool dma_fence_remove_callback(struct dma_fence *f, struct dma_fence_cb *cb)
{
	pthread_mutex_lock(&state_lock);
	remove_entered = true;
	pthread_cond_broadcast(&state_changed);
	pthread_mutex_unlock(&state_lock);
	return fixture_remove_callback(f, cb);
}
#include "dependencies.inc"

static void fanin_reset(unsigned count)
{
	reset(count, true);
	memset(&async, 0, sizeof(async));
	req = (struct loonggpu_vm_bind_request){.vm=&vm,.inputs=inputs,.async=&async};
	async.req = &req;
	async.previous = &previous;
	previous = (struct dma_fence){.refs=2};
	for (unsigned i=0; i<3; i++) {
		old_users[i] = (struct dma_fence){.refs=2};
		user_fences[i] = &old_users[i];
	}
	async.user_count = 3;
	async.users = user_fences;
	async.user_waits = calloc(3, sizeof(*async.user_waits));
	assert(async.user_waits);
	hold_callback = callback_entered = release_callback = remove_entered = disarm_done = false;
	wakes = 0;
}
static void fanin_finish(void)
{
	loonggpu_vm_bind_dependencies_disarm(&async);
	assert(!active && !async.dependencies_armed);
	unsigned before = wakes;
	for (unsigned i=0; i<test_count; i++) {
		if (!order[i].status) signal_fence(&order[i], 1);
		if (!payload[i].status) signal_fence(&payload[i], 1);
	}
	if (!previous.status) signal_fence(&previous, 1);
	for (unsigned i=0; i<3; i++) if (!old_users[i].status) signal_fence(&old_users[i], 1);
	assert(wakes == before);
	loonggpu_sync_inputs_fini(&inputs);
	free(async.user_waits);
	assert(!pthread_cond_destroy(&task.changed));
	assert(!pthread_mutex_destroy(&task.lock));
}
static void *producer(void *data)
{
	signal_fence(data, -EIO);
	return NULL;
}
static void *disarmer(void *data)
{
	(void)data;
	loonggpu_vm_bind_dependencies_disarm(&async);
	loonggpu_vm_bind_hardware_disarm(&async);
	pthread_mutex_lock(&state_lock);
	disarm_done = true;
	pthread_cond_broadcast(&state_changed);
	pthread_mutex_unlock(&state_lock);
	return NULL;
}
static void running_callback_teardown(void)
{
	for (unsigned which=0; which<5; which++) {
		struct dma_fence hardware = {.refs=1};
		fanin_reset(17);
		assert(loonggpu_vm_bind_dependencies(&req) == 1 && active == 38);
		struct dma_fence *f = which == 0 ? &order[0] : which == 1 ? &payload[16] :
				     which == 2 ? &previous : which == 3 ? &old_users[2] : &hardware;
		if (which == 4) {
			hardware.refs++; /* GPUVM snapshot reference, held through disarm. */
			async.hardware = &hardware;
			assert(loonggpu_vm_bind_dependency(&vm, &async.hardware_wait, async.hardware) == 1);
		}
		hold_callback = true;
		pthread_t signaler, cleanup;
		assert(!pthread_create(&signaler, NULL, producer, f));
		pthread_mutex_lock(&state_lock);
		struct timespec until = deadline();
		while (!callback_entered)
			assert(!pthread_cond_timedwait(&state_changed, &state_lock, &until));
		pthread_mutex_unlock(&state_lock);
		assert(!pthread_create(&cleanup, NULL, disarmer, NULL));
		pthread_mutex_lock(&state_lock);
		while (!remove_entered && !disarm_done)
			assert(!pthread_cond_timedwait(&state_changed, &state_lock, &until));
		assert(remove_entered && !disarm_done);
		release_callback = true;
		pthread_cond_broadcast(&state_changed);
		pthread_mutex_unlock(&state_lock);
		assert(!pthread_join(signaler, NULL) && !pthread_join(cleanup, NULL));
		assert(disarm_done && !active && removes == 38 + (which == 4) && wakes == 1);
		assert(!async.hardware && hardware.refs == 1);
		hold_callback = false;
		fanin_finish();
	}
	puts("PASS: pthread disarm joins an executing inline/overflow/previous/EXEC/hardware callback under the fence lock before storage teardown");
}
static void registration_races(void)
{
	for (unsigned position=1; position<=8; position++) {
		fanin_reset(2);
		on_add = &payload[1]; signal_at_add = position; injected_status = -ENOMEM;
		int ret = loonggpu_vm_bind_dependencies(&req);
		if (ret == 1) {
			assert(wakes);
			loonggpu_vm_bind_dependencies_disarm(&async);
			ret = loonggpu_vm_bind_dependencies(&req);
		}
		assert(ret == -ENOMEM && !active && !async.dependencies_armed);
		fanin_finish();
	}
	puts("PASS: payload error at every registration slot either returns immediately or queues a rescan, with complete partial-arm cleanup");
}
static void all_sources_and_success(void)
{
	const unsigned counts[] = {0,1,16,17,4096};
	for (unsigned i=0; i<sizeof(counts)/sizeof(counts[0]); i++) {
		fanin_reset(counts[i]);
		assert(loonggpu_vm_bind_dependencies(&req) == 1 && active == counts[i]*2+4);
		/* Every payload succeeds, but earlier chain and internal ordering
		 * dependencies remain pending and must still block installation. */
		for (unsigned n=0; n<counts[i]; n++) signal_fence(&payload[n], 1);
		loonggpu_vm_bind_dependencies_disarm(&async);
		assert(loonggpu_vm_bind_dependencies(&req) == 1 && active == counts[i]+4);
		for (unsigned n=0; n<counts[i]; n++) signal_fence(&order[n], 1);
		signal_fence(&previous, 1);
		for (unsigned n=0; n<2; n++) signal_fence(&old_users[n], 1);
		loonggpu_vm_bind_dependencies_disarm(&async);
		assert(loonggpu_vm_bind_dependencies(&req) == 1 && active == 1);
		signal_fence(&old_users[2], 1);
		loonggpu_vm_bind_dependencies_disarm(&async);
		assert(loonggpu_vm_bind_dependencies(&req) == 0 && !active);
		fanin_finish();
	}
	puts("PASS: 0..4096 paired inputs and all internal sources arm independently; payload success never bypasses chain, previous mapping or final EXEC");
	fanin_reset(17);
	for (unsigned i=0; i<17; i++) {
		if(i<16) req.inputs.fences[i] = req.inputs.errors[i] = &order[0];
		else loonggpu_sync_input_extra(&req.inputs, 16)->fence = loonggpu_sync_input_extra(&req.inputs, 16)->error = &order[0];
	}
	/* The inputs copy shares overflow storage; restore its original fence
	 * before releasing the separately owned snapshot in fanin_finish. */
	assert(loonggpu_vm_bind_dependencies(&req) == 1 && active == 21);
	signal_fence(&order[0], -EAGAIN);
	loonggpu_vm_bind_dependencies_disarm(&async);
	assert(loonggpu_vm_bind_dependencies(&req) == -EAGAIN && !active);
	loonggpu_sync_input_extra(&req.inputs, 16)->fence = &order[16];
	loonggpu_sync_input_extra(&req.inputs, 16)->error = &payload[16];
	fanin_finish();
	puts("PASS: duplicate input snapshots retain distinct callback slots while same-entry ordering/payload aliases are deduplicated");
}
int main(void)
{
	running_callback_teardown(); registration_races(); all_sources_and_success();
	fragmented = true;
	running_callback_teardown(); all_sources_and_success();
	puts("PASS: block-backed inputs join executing overflow callbacks and release all dependencies");
	return 0;
}
