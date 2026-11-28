// SPDX-License-Identifier: MIT
/* Execute actual capture/publication with modeled DRM ownership; no GPU/core emulation claim. */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint32_t u32, __u32;
typedef uint64_t u64, __u64;
#define GFP_KERNEL 0
#define GFP_KERNEL_ACCOUNT 2
#define __GFP_NOFAIL 1
#define PAGE_SIZE 4096
#define BUILD_BUG_ON(x) _Static_assert(!(x), "allocation exceeds one page")
#define kzalloc_obj(obj, flags) kzalloc(sizeof(obj), flags)
#define u64_to_user_ptr(p) ((void *)(uintptr_t)(p))
struct dma_fence {
	int refs, status;
	struct dma_fence *payload;
};
static struct dma_fence *dma_fence_chain_contained(struct dma_fence *f)
{
	return f->payload ? f->payload : f;
}
struct dma_fence_chain {
	struct dma_fence *fence;
	struct dma_fence_chain *prev;
	u64 point;
};
struct drm_syncobj {
	int refs;
	struct dma_fence *fence;
	struct dma_fence_chain *chain;
};
struct drm_file {
	int unused;
};
static struct drm_file file;
static struct drm_syncobj objects[18];
static struct dma_fence old, done, stub;
static struct dma_fence large_order[4096], large_payload[4096];
static unsigned large_count;
static int bad_large_lookup = -1;
static int allocs, live, fail_alloc, copies, fail_copy, publications;
static int nofail_calls, held_spinlocks;
static bool forbid_alloc, poison_lookup, persistent_oom;
static u64 lookup_point[20];
static void *owned[512];
static void *kzalloc(size_t size, int flags)
{
	assert(!forbid_alloc);
	if (flags & __GFP_NOFAIL) {
		assert(size <= PAGE_SIZE && !held_spinlocks);
		nofail_calls++;
	}
	if ((++allocs == fail_alloc || persistent_oom) && !(flags & __GFP_NOFAIL))
		return NULL;
	void *p = calloc(1, size);
	assert(p);
	for (int i = 0; i < 512; i++)
		if (!owned[i]) {
			owned[i] = p;
			live++;
			return p;
		}
	abort();
}
static void kfree(void *p)
{
	if (!p)
		return;
	for (int i = 0; i < 512; i++)
		if (owned[i] == p) {
			owned[i] = NULL;
			live--;
			free(p);
			return;
		}
	assert(!"free without owned allocation");
}
static struct dma_fence_chain *dma_fence_chain_alloc(void)
{
	return kzalloc(sizeof(struct dma_fence_chain), 0);
}
static void dma_fence_chain_free(struct dma_fence_chain *chain)
{
	kfree(chain);
}
static struct dma_fence *dma_fence_get(struct dma_fence *f)
{
	if (f)
		f->refs++;
	return f;
}
static void dma_fence_put(struct dma_fence *f)
{
	if (f) {
		assert(f->refs > 1);
		f->refs--;
	}
}
static int dma_fence_get_status(struct dma_fence *f)
{
	return f->status;
}
#include "sync-wait-model.h"
static void sync_wait_schedule(void)
{
	assert(!"capture fixture does not block; sync-wait-v2 covers waits");
}
static struct drm_syncobj *drm_syncobj_find(struct drm_file *f, u32 h)
{
	assert(f == &file);
	if (!h || h > 19)
		return NULL;
	struct drm_syncobj *o =
		&objects[h == 19 ? 0 : h - 1]; /* handle 19 aliases handle 1 */
	o->refs++;
	return o;
}
static void drm_syncobj_put(struct drm_syncobj *s)
{
	assert(s->refs > 1);
	s->refs--;
}
static int drm_syncobj_find_fence(struct drm_file *f, u32 h, u64 point,
				  u64 flags, struct dma_fence **out)
{
	assert(!flags);
	if (h >= 1000 && h - 1000 < large_count) {
		unsigned i = h - 1000;
		assert(point == ((i & 1) ? (i == large_count - 1 ? UINT64_MAX :
			((1ULL << 48) | i)) : 0));
		if ((int)i == bad_large_lookup) {
			*out = (void *)(uintptr_t)1; /* core failure does not transfer ownership */
			return -ENOENT;
		}
		*out = dma_fence_get(&large_order[i]);
		return 0;
	}
	struct drm_syncobj *s = drm_syncobj_find(f, h);
	if (!s)
		return -ENOENT;
	drm_syncobj_put(s);
	lookup_point[h] = point;
	if (poison_lookup) {
		*out = (void *)(uintptr_t)1;
		return -EINVAL;
	}
	if (!s->fence)
		return -EINVAL;
	*out = dma_fence_get(s->fence);
	return 0;
}
static void drm_syncobj_replace_fence(struct drm_syncobj *s,
				      struct dma_fence *f)
{
	dma_fence_put(s->fence);
	s->fence = dma_fence_get(f);
	publications++;
}
static void drm_syncobj_add_point(struct drm_syncobj *s,
				  struct dma_fence_chain *c,
				  struct dma_fence *f, u64 p)
{
	assert(c && p);
	c->fence = dma_fence_get(f);
	c->point = p;
	c->prev = s->chain;
	s->chain = c;
	publications++;
}
static unsigned long copy_from_user(void *to, const void *from, size_t size)
{
	if (++copies == fail_copy || !from)
		return size;
	memcpy(to, from, size);
	return 0;
}
#define kvcalloc(n, size, flags) kzalloc((n) * (size), (flags))
#define kvfree(p) kfree(p)
#include "production.inc"
#define LOONGGPU_VM_BIND_MAX_SYNCS LOONGGPU_SYNC_MAX_INPUTS
#define READ_ONCE(x) (x)
#define spin_lock_irqsave(p, f) ((f) = 0, assert(!*(p)), *(p) = 1, held_spinlocks++)
#define spin_unlock_irqrestore(p, f) ((void)(f), assert(*(p)), *(p) = 0, held_spinlocks--)
struct loonggpu_vm_bind_reserve {
	struct dma_fence_chain *chains[LOONGGPU_VM_BIND_MAX_SYNCS];
};
struct loonggpu_vm {
	struct loonggpu_vm_bind_reserve *bind_reserve;
	int bind_reserve_lock;
};
#include "bind-reserve.inc"
static void reset(void)
{
	assert(!live && !held_spinlocks);
	nofail_calls = 0;
	old = (struct dma_fence){ .refs = 19, .status = 1 };
	done = stub = (struct dma_fence){ .refs = 1, .status = 1 };
	for (int i = 0; i < 18; i++)
		objects[i] = (struct drm_syncobj){ .refs = 1, .fence = &old };
	allocs = fail_alloc = copies = fail_copy = publications = 0;
	forbid_alloc = poison_lookup = persistent_oom = false;
	memset(lookup_point, 0, sizeof(lookup_point));
}
static void clean_objects(void)
{
	for (int i = 0; i < 18; i++) {
		struct drm_syncobj *s = &objects[i];
		assert(s->refs == 1);
		dma_fence_put(s->fence);
		s->fence = NULL;
		while (s->chain) {
			struct dma_fence_chain *c = s->chain;
			s->chain = c->prev;
			dma_fence_put(c->fence);
			dma_fence_chain_free(c);
		}
	}
	assert(!live && old.refs == 1 && done.refs == 1 && stub.refs == 1);
}
static bool inline_mode;
static struct loonggpu_sync_native storage;
static void release_native(struct loonggpu_sync_native *native)
{
	if (inline_mode) {
		assert(native == &storage);
		loonggpu_sync_native_fini(native);
		assert(!native->count);
		for (unsigned int i = 0; i < 16; i++)
			assert(!native->outputs[i] && !native->chains[i] &&
			       !native->points[i]);
	} else {
		loonggpu_sync_native_free(native);
	}
}
static int capture_raw(struct drm_loonggpu_sync *in, u32 ni,
			struct drm_loonggpu_sync *out, u32 no,
			struct loonggpu_sync_inputs *inputs,
			struct loonggpu_sync_native **native,
			struct drm_syncobj ***outputs)
{
	if (inline_mode) {
		*native = NULL;
		*outputs = NULL;
		int ret = loonggpu_sync_native_capture_into(&file, (uintptr_t)in,
			ni, (uintptr_t)out, no, inputs, &storage);
		if (!ret) {
			*native = &storage;
			*outputs = storage.outputs;
		}
		return ret;
	}
	return loonggpu_sync_native_capture(&file, (uintptr_t)in, ni,
					    (uintptr_t)out, no, inputs, native,
					    outputs);
}
static int capture(struct drm_loonggpu_sync *in, u32 ni,
		   struct drm_loonggpu_sync *out, u32 no,
		   struct loonggpu_sync_inputs *inputs,
		   struct loonggpu_sync_native **native,
		   struct drm_syncobj ***outputs)
{
	int ret = capture_raw(in, ni, out, no, inputs, native, outputs);

	if (!ret && *native) {
		ret = loonggpu_sync_native_prepare(*native);
		if (ret) {
			release_native(*native);
			*native = NULL;
			*outputs = NULL;
		}
	}
	return ret;
}

static void delayed_prepare_cases(void)
{
	struct drm_loonggpu_sync in[1], out[1];
	struct loonggpu_sync_inputs inputs = { 0 };
	struct loonggpu_sync_native *native = NULL;
	struct drm_syncobj **outputs = NULL;

	in[0] = (struct drm_loonggpu_sync){ .handle = 1,
					    .flags = 1, .point = 7 };
	out[0] = (struct drm_loonggpu_sync){ .handle = 2,
					     .flags = 1, .point = 9 };
	reset();
	inline_mode = false;
	assert(!capture_raw(in, 1, out, 1, &inputs, &native, &outputs));
	assert(native && !native->chains[0] && allocs == 1);
	fail_alloc = allocs + 1;
	assert(loonggpu_sync_native_prepare(native) == -ENOMEM);
	assert(!native->chains[0] && live == 1);
	release_native(native);
	loonggpu_sync_inputs_fini(&inputs);
	clean_objects();
	puts("PASS: timeline chain allocation is delayed and failed prepare leaves no unpublished chain");

	reset();
	inline_mode = true;
	native = NULL;
	outputs = NULL;
	assert(!capture_raw(in, 1, out, 1, &inputs, &native, &outputs));
	assert(native == &storage && !native->chains[0] && !allocs);
	assert(!loonggpu_sync_native_prepare(native));
	assert(native->chains[0] && allocs == 1);
	assert(!loonggpu_sync_native_prepare(native));
	forbid_alloc = true;
	loonggpu_sync_publish(outputs, 1, native, &done);
	release_native(native);
	loonggpu_sync_inputs_fini(&inputs);
	clean_objects();
	assert(!live);
	puts("PASS: timeline prepare is idempotent and publication remains allocation-free");
}
static void deferred_exec_input_cases(void)
{
	struct drm_loonggpu_sync in = {.handle = 1};
	struct drm_loonggpu_sync out = {.handle = 2};
	struct loonggpu_sync_inputs inputs = {.defer_exec_input_errors = true};
	struct loonggpu_sync_native *native = NULL;
	struct drm_syncobj **outputs = NULL;

	reset();
	inline_mode = false;
	old.status = -ETIMEDOUT;
	assert(!capture(&in, 1, &out, 1, &inputs, &native, &outputs));
	assert(!publications && loonggpu_sync_inputs_poll(&inputs) == -ETIMEDOUT);
	release_native(native);
	loonggpu_sync_inputs_fini(&inputs);
	assert(!inputs.defer_exec_input_errors);

	out.handle = 99;
	inputs.defer_exec_input_errors = true;
	assert(capture(&in, 1, &out, 1, &inputs, &native, &outputs) == -ENOENT);
	assert(!inputs.count && !native && !outputs && !publications);
	clean_objects();
	puts("PASS: deferred EXEC retains terminal input and validates every output");
}

static void run_mode(bool mode)
{
	struct drm_loonggpu_sync in[17], out[17];
	struct loonggpu_sync_inputs inputs = { 0 };
	struct loonggpu_sync_native *native = NULL;
	struct drm_syncobj **outputs = NULL;
	inline_mode = mode;
	for (unsigned int count = 0; count <= 16; count++) {
		reset();
		for (unsigned int i = 0; i < count; i++) {
			in[i] = (struct drm_loonggpu_sync){
				.handle = i + 1,
				.flags = i % 2,
				.point = i % 2 ? UINT64_MAX - i : 0
			};
			out[i] = (struct drm_loonggpu_sync){
				.handle = i + 1,
				.flags = i % 2,
				.point = i % 2 ? UINT64_MAX - i : 0
			};
		}
		assert(!capture(in, count, out, count, &inputs, &native,
				&outputs));
		assert(!publications && inputs.count == count);
		for (unsigned int i = 0; i < count; i++)
			assert(lookup_point[i + 1] == in[i].point &&
			       inputs.fences[i] == &old);
		forbid_alloc = true;
		loonggpu_sync_publish(outputs, count, native, &done);
		assert(publications == (int)count);
		for (unsigned int i = 0; i < count; i++) {
			if (i % 2)
				assert(objects[i].chain &&
				       objects[i].chain->fence == &done &&
				       objects[i].chain->point == out[i].point);
			else
				assert(objects[i].fence == &done);
			assert(inputs.fences[i] ==
			       &old); /* replacing output does not change input */
		}
		release_native(native);
		loonggpu_sync_inputs_fini(&inputs);
		assert(live ==
		       (int)(count /
			     2)); /* transferred chains outlive request cleanup */
		clean_objects();
	}
	puts("PASS: counts 0..16, mixed binary/timeline, exact u64 points, immutable same-object inputs, no allocation at publish, chain lifetime");
	for (int failure = 0; failure < 25; failure++) {
		if (inline_mode && failure == 2)
			continue; /* No native-record allocation: only two chains. */
		reset();
		in[0] = (struct drm_loonggpu_sync){ .handle = 1,
						    .flags = 1,
						    .point = 4 };
		in[1] = in[0];
		out[0] = (struct drm_loonggpu_sync){ .handle = 2,
						     .flags = 1,
						     .point = 5 };
		out[1] = (struct drm_loonggpu_sync){ .handle = 3,
						     .flags = 1,
						     .point = 6 };
		u32 ni = 2, no = 2;
		int expected = -EINVAL;
		switch (failure) {
		case 0:
		case 1:
		case 2:
			fail_alloc = failure + 1;
			expected = -ENOMEM;
			break;
		case 3:
		case 4:
			fail_copy = failure - 2;
			expected = -EFAULT;
			break;
		case 5:
			in[1].flags = 2;
			break;
		case 6:
			in[1].point = 0;
			break;
		case 7:
			in[1].flags = 0;
			break;
		case 8:
			out[1].flags = 2;
			break;
		case 9:
			out[1].point = 0;
			break;
		case 10:
			out[1].flags = 0;
			break;
		case 11:
			in[1].handle = 99;
			expected = -ENOENT;
			break;
		case 12:
			out[1].handle = 99;
			expected = -ENOENT;
			break;
		case 13:
			in[1].handle = 0;
			break;
		case 14:
			out[1].handle = 0;
			break;
		case 15:
			out[1].handle = 2;
			break;
		case 16:
			out[0].handle = 1;
			out[1].handle = 19;
			break;
		case 17:
			ni = LOONGGPU_SYNC_MAX_NATIVE_INPUTS + 1;
			break;
		case 18:
			no = 17;
			break;
		case 19:
			poison_lookup = true;
			break;
		case 20:
			old.status = -EIO;
			expected = -EIO;
			break;
		case 21:
			objects[0].fence = NULL;
			dma_fence_put(&old);
			break;
		case 22:
			fail_copy = 1;
			expected = -EFAULT;
			break;
		case 23:
			fail_copy = 2;
			expected = -EFAULT;
			break;
		case 24:
			inputs.count = 1;
			inputs.fences[0] = dma_fence_get(&old);
			break;
		}
		assert(capture(in, ni, out, no, &inputs, &native, &outputs) ==
		       expected);
		assert(!native && !outputs && !publications && !live);
		loonggpu_sync_inputs_fini(&inputs);
		clean_objects();
	}
	puts("PASS: allocation/copy/lookup/descriptor/alias/count/failed-input errors leave output unchanged and release owned refs only");
	reset();
	old.status = 0;
	in[0] = (struct drm_loonggpu_sync){ .handle = 1,
					    .flags = 1,
					    .point = 7 };
	assert(!capture(in, 1, out, 0, &inputs, &native, &outputs));
	assert(loonggpu_sync_inputs_status(&inputs) == -EAGAIN);
	old.status = -ECANCELED;
	assert(loonggpu_sync_inputs_status(&inputs) == -ECANCELED);
	release_native(native);
	loonggpu_sync_inputs_fini(&inputs);
	clean_objects();
	reset();
	/* A successful chain wrapper must not hide a failed selected-point payload. */
	old.payload = &stub;
	stub.payload = &done;
	old.status = 1;
	done.status = 0;
	in[0] = (struct drm_loonggpu_sync){ .handle = 1,
					    .flags = 1,
					    .point = 9 };
	assert(!capture(in, 1, out, 0, &inputs, &native, &outputs));
	assert(inputs.fences[0] == &old && inputs.errors[0] == &done);
	assert(loonggpu_sync_inputs_status(&inputs) == -EAGAIN);
	done.status = -ENOENT;
	assert(loonggpu_sync_inputs_status(&inputs) == -ENOENT);
	assert(loonggpu_sync_inputs_wait(&inputs) == -ENOENT);
	release_native(native);
	loonggpu_sync_inputs_fini(&inputs);
	assert(capture(in, 1, out, 0, &inputs, &native, &outputs) == -ENOENT);
	clean_objects();
	puts("PASS: nested timeline payload error survives successful wrapper completion");
	reset();
	old.payload = &done;
	old.status = -EIO;
	assert(capture(in, 1, out, 0, &inputs, &native, &outputs) == -EIO);
	assert(!native && !outputs && !inputs.count && !publications);
	clean_objects();
	puts("PASS: an errored wrapper cannot be hidden by a successful payload");
	reset();
	struct drm_syncobj *legacy[] = { &objects[0], &objects[0] };
	forbid_alloc = true;
	loonggpu_sync_publish(legacy, 2, NULL, &done);
	assert(publications == 2 && objects[0].fence == &done);
	clean_objects();
	puts("PASS: pending/late input error and legacy duplicate-output behavior preserved");
}
static void bind_reserve_cases(void)
{
	for (unsigned int shape = 0; shape < 4; shape++) {
		for (unsigned int n = 0; n <= 16; n++) {
			struct loonggpu_vm_bind_reserve reserve = {0};
			struct loonggpu_vm vm = {.bind_reserve = &reserve};
			struct loonggpu_sync_native native = {0};
			struct loonggpu_sync_inputs inputs = {0};
			struct drm_loonggpu_sync out[16];
			unsigned int timelines = 0;

			reset();
			loonggpu_vm_bind_chains_refill(&vm);
			assert(live == 16);
			for (unsigned int i = 0; i < n; i++) {
				bool timeline = shape == 0 || (shape < 3 && i % 2 == shape - 1);
				out[i] = (struct drm_loonggpu_sync){.handle = i + 1,
					.flags = timeline ? DRM_LOONGGPU_SYNC_TIMELINE : 0,
					.point = timeline ? (1ull << 40) + i : 0};
				timelines += timeline;
			}
			forbid_alloc = true;
			assert(!loonggpu_sync_native_capture_into(&file, 0, 0,
				(uintptr_t)out, n, &inputs, &native));
			assert(!loonggpu_vm_bind_sync_prepare(&vm, &native, true, false));
			assert(!loonggpu_vm_bind_sync_prepare(&vm, &native, true, false));
			loonggpu_vm_bind_chains_return(&vm, &native);
			for (unsigned int i = 0; i < 16; i++)
				assert(reserve.chains[i] && !native.chains[i]);
			assert(!loonggpu_vm_bind_sync_prepare(&vm, &native, true, false));
			loonggpu_sync_publish(native.outputs, n, &native, &done);
			loonggpu_vm_bind_chains_return(&vm, &native);
			loonggpu_sync_native_fini(&native);
			for (unsigned int i = 0; i < 16; i++)
				dma_fence_chain_free(reserve.chains[i]);
			memset(&reserve, 0xa5, sizeof(reserve));
			memset(&vm, 0xa5, sizeof(vm));
			assert(live == (int)timelines);
			for (unsigned int i = 0; i < n; i++) {
				if (out[i].point)
					assert(objects[i].chain->point == out[i].point &&
					       objects[i].chain->fence == &done);
				else
					assert(objects[i].fence == &done);
			}
			clean_objects();
		}
	}
	puts("PASS: UNMAP 0..16 binary/timeline outputs prepare and cancel without allocation; published points outlive VM reserve");

	/* A hole at every possible output index: rollback must return earlier loans. */
	for (unsigned int hole = 0; hole < 16; hole++) {
		struct loonggpu_vm_bind_reserve reserve = {0};
		struct loonggpu_vm vm = {.bind_reserve = &reserve};
		struct loonggpu_sync_native native = {.count = 16};

		reset();
		loonggpu_vm_bind_chains_refill(&vm);
		for (unsigned int i = 0; i < 16; i++)
			native.points[i] = i + 1;
		dma_fence_chain_free(reserve.chains[hole]);
		reserve.chains[hole] = NULL;
		persistent_oom = true;
		loonggpu_vm_bind_chains_refill(&vm);
		assert(loonggpu_vm_bind_sync_prepare(&vm, &native, true, false) == -ENOMEM);
		for (unsigned int i = 0; i < 16; i++)
			assert(!native.chains[i] && !!reserve.chains[i] == (i != hole));
		assert(!publications && live == 15);
		assert(!loonggpu_vm_bind_sync_prepare(&vm, &native, true, true));
		assert(nofail_calls == 1 && live == 16);
		loonggpu_vm_bind_chains_return(&vm, &native);
		persistent_oom = false;
		loonggpu_vm_bind_chains_refill(&vm);
		forbid_alloc = true;
		assert(!loonggpu_vm_bind_sync_prepare(&vm, &native, true, false));
		loonggpu_vm_bind_chains_return(&vm, &native);
		for (unsigned int i = 0; i < 16; i++)
			dma_fence_chain_free(reserve.chains[i]);
		clean_objects();
	}
	puts("PASS: partial UNMAP chain preparation returns all loans on OOM and retries after lock-free refill");

	reset();
	struct loonggpu_vm_bind_reserve reserve = {0};
	struct loonggpu_vm vm = {.bind_reserve = &reserve};
	struct loonggpu_sync_native native = {.count = 1, .points = {1}};
	loonggpu_vm_bind_chains_refill(&vm);
	persistent_oom = true;
	assert(loonggpu_vm_bind_sync_prepare(&vm, &native, false, true) == -ENOMEM);
	assert(!native.chains[0] && live == 16);
	persistent_oom = false;
	assert(!loonggpu_vm_bind_sync_prepare(&vm, &native, false, false));
	assert(live == 17);
	loonggpu_vm_bind_chains_return(&vm, &native);
	assert(live == 16); /* Full reserve releases dynamic surplus. */
	native.count = 17;
	assert(loonggpu_vm_bind_sync_prepare(&vm, &native, true, false) == -EINVAL);
	for (unsigned int i = 0; i < 16; i++)
		dma_fence_chain_free(reserve.chains[i]);
	clean_objects();
	puts("PASS: MAP cannot consume UNMAP chain reserve; dynamic surplus and invalid bounds are handled");
}

static void sustained_unmap_outputs(void)
{
	struct loonggpu_vm_bind_reserve reserve = {0};
	struct loonggpu_vm vm = {.bind_reserve = &reserve};
	struct loonggpu_sync_native native = {0};
	struct loonggpu_sync_inputs inputs = {0};
	struct drm_loonggpu_sync out[16];

	reset();
	loonggpu_vm_bind_chains_refill(&vm);
	persistent_oom = true;
	for (unsigned int round = 0; round < 3; round++) {
		for (unsigned int i = 0; i < 16; i++)
			out[i] = (struct drm_loonggpu_sync){.handle = i + 1,
				.flags = DRM_LOONGGPU_SYNC_TIMELINE, .point = (1ull << 40) + 16 * round + i};
		assert(!loonggpu_sync_native_capture_into(&file, 0, 0, (uintptr_t)out, 16,
						       &inputs, &native));
		if (round) {
			assert(loonggpu_vm_bind_sync_prepare(&vm, &native, true, false) == -ENOMEM);
			assert(publications == (int)round * 16);
		}
		assert(!loonggpu_vm_bind_sync_prepare(&vm, &native, true, true));
		int prepared_allocs = allocs;
		assert(!loonggpu_vm_bind_sync_prepare(&vm, &native, true, true));
		assert(allocs == prepared_allocs);
		forbid_alloc = true;
		loonggpu_sync_publish(native.outputs, native.count, &native, &done);
		loonggpu_sync_native_fini(&native);
		forbid_alloc = false;
		assert(live == (int)(round + 1) * 16);
		assert(nofail_calls == (int)round * 16);
	}
	/* Retained old timeline nodes cannot be recycled into later generations. */
	memset(&reserve, 0xa5, sizeof(reserve));
	memset(&vm, 0xa5, sizeof(vm));
	for (unsigned int i = 0; i < 16; i++) {
		struct dma_fence_chain *chain = objects[i].chain;
		for (int round = 2; round >= 0; round--, chain = chain->prev)
			assert(chain && chain->point == (1ull << 40) + 16 * round + i && chain->fence == &done);
		assert(!chain);
	}
	clean_objects();
	puts("PASS: synchronous UNMAP replenishes 16 timeline outputs across exhausted reserves while 48 published chains outlive VM teardown");
}

static struct drm_loonggpu_sync large_desc[4096];
static void large_setup(unsigned count)
{
	reset();
	large_count = count;
	bad_large_lookup = -1;
	for (unsigned i = 0; i < count; i++) {
		large_payload[i] = (struct dma_fence){.refs = 1};
		large_order[i] = (struct dma_fence){.refs = 1, .payload = &large_payload[i]};
		large_desc[i] = (struct drm_loonggpu_sync){
			.handle = 1000 + i, .flags = i & 1,
			.point = (i & 1) ? (i == count - 1 ? UINT64_MAX : ((1ULL << 48) | i)) : 0,
		};
	}
}
static void large_clean(void)
{
	for (unsigned i = 0; i < large_count; i++)
		assert(large_order[i].refs == 1 && large_payload[i].refs == 1);
	assert(!live && !publications);
	large_count = 0;
	clean_objects();
}
static void required_large_inputs(void)
{
	const unsigned sizes[] = {17, 32, 33, 4096};

	for (unsigned c = 0; c < sizeof(sizes) / sizeof(sizes[0]); c++) {
		unsigned count = sizes[c];
		for (unsigned failure = 0; failure < 5; failure++) {
			large_setup(count);
			fail_alloc = 1;
			struct loonggpu_sync_inputs in = {.required = true};
			struct loonggpu_sync_native out = {0};
			int expected = 0;
			if (failure == 1) { bad_large_lookup = count - 1; expected = -ENOENT; }
			if (failure == 2) { large_desc[count - 1].flags = 2; expected = -EINVAL; }
			if (failure == 3) { large_payload[count - 1].status = -EIO; expected = -EIO; }
			if (failure == 4) { fail_copy = (count + 15) / 16; expected = -EFAULT; }
			int ret = loonggpu_sync_native_capture_into(&file,
				(uintptr_t)large_desc, count, 0, 0, &in, &out);
			assert(ret == expected);
			assert(!nofail_calls);
			if (!ret) {
				assert(!in.extra && in.blocks && in.count == count);
				assert(copies == (int)((count + 15) / 16));
				memset(large_desc, 0xa5, sizeof(large_desc));
				struct loonggpu_sync_inputs moved = in;
				memset(&in, 0, sizeof(in));
				for (unsigned i = 0; i < count; i++) {
					assert(loonggpu_sync_input_fence(&moved, i) == &large_order[i]);
					assert(loonggpu_sync_input_error(&moved, i) == &large_payload[i]);
					assert(large_order[i].refs == 2);
				}
				large_payload[count - 1].status = -ECANCELED;
				assert(loonggpu_sync_inputs_status(&moved) == -ECANCELED);
				loonggpu_sync_inputs_fini(&moved);
				assert(!moved.blocks && !moved.required);
				loonggpu_sync_inputs_fini(&moved);
			}
			assert(!in.blocks && !in.extra && !in.count && !in.required);
			loonggpu_sync_native_fini(&out);
			large_clean();
		}
		large_setup(count);
		persistent_oom = true;
		struct loonggpu_sync_inputs in = {.required = true};
		struct loonggpu_sync_native out = {0};
		assert(loonggpu_sync_native_capture_into(&file,
			(uintptr_t)large_desc, count, 0, 0, &in, &out) == -ENOMEM);
		assert(!copies && !in.blocks && !in.extra && !in.count && !nofail_calls);
		persistent_oom = false;
		large_clean();
	}
	puts("PASS: 17/32/33/4096 inputs use page-bounded fallback and reject persistent OOM before descriptor copy");
}

static void large_inputs(void)
{
	const unsigned sizes[] = {0, 1, 16, 17, 31, 32, 33, 1024, 4096};
	for (unsigned c = 0; c < sizeof(sizes)/sizeof(sizes[0]); c++) {
		unsigned count = sizes[c];
		large_setup(count);
		struct loonggpu_sync_inputs in = {0};
		struct loonggpu_sync_native out = {0};
		assert(!loonggpu_sync_native_capture_into(&file, (uintptr_t)large_desc,
			count, 0, 0, &in, &out));
		assert(in.count == count && !!in.extra == (count > 16));
		assert(live == (count > 16) && copies == (int)((count + 15) / 16));
		memset(large_desc, 0xa5, sizeof(large_desc));
		/* The EXEC ioctl moves the struct and zeroes the old owner. No
		 * pointer may retain the old inline array or a temporary copy. */
		struct loonggpu_sync_inputs moved = in;
		memset(&in, 0, sizeof(in));
		for (unsigned i = 0; i < count; i++) {
			assert(loonggpu_sync_input_fence(&moved, i) == &large_order[i]);
			assert(loonggpu_sync_input_error(&moved, i) == &large_payload[i]);
			assert(large_order[i].refs == 2);
		}
		if (count) {
			assert(!loonggpu_sync_inputs_poll(&moved));
			large_payload[count - 1].status = -ECANCELED;
			assert(loonggpu_sync_inputs_status(&moved) == -ECANCELED);
		}
		loonggpu_sync_inputs_fini(&in);
		loonggpu_sync_inputs_fini(&moved);
		loonggpu_sync_inputs_fini(&moved);
		loonggpu_sync_native_fini(&out);
		large_clean();
	}
	puts("PASS: 0/1/16/17/31/32/33/1024/4096 native inputs retain exact points, payload errors and movable ownership");
	const unsigned positions[] = {0, 15, 16, 17, 31, 32, 4095};
	for (unsigned kind = 0; kind < 3; kind++) {
		for (unsigned p = 0; p < sizeof(positions)/sizeof(positions[0]); p++) {
			large_setup(4096);
			unsigned i = positions[p];
			int expected = kind == 0 ? -EINVAL : kind == 1 ? -ENOENT : -EIO;
			if (!kind) large_desc[i].flags = 2;
			else if (kind == 1) bad_large_lookup = i;
			else large_payload[i].status = -EIO;
			struct loonggpu_sync_inputs in = {0};
			struct loonggpu_sync_native out = {0};
			struct drm_loonggpu_sync signal = {.handle = 1};
			assert(loonggpu_sync_native_capture_into(&file, (uintptr_t)large_desc,
				4096, (uintptr_t)&signal, 1, &in, &out) == expected);
			assert(!in.count && !in.extra && !out.count && objects[0].fence == &old);
			large_clean();
		}
	}
	puts("PASS: partial chunk descriptor/lookup/payload failures unwind every retained input and preserve old outputs");
	for (unsigned chunk = 1; chunk <= 257; chunk++) {
		large_setup(4096);
		struct loonggpu_sync_inputs in = {0};
		struct loonggpu_sync_native out = {0};
		struct drm_loonggpu_sync signal = {.handle = 1};
		fail_copy = chunk;
		assert(loonggpu_sync_native_capture_into(&file, (uintptr_t)large_desc,
			4096, (uintptr_t)&signal, 1, &in, &out) == -EFAULT);
		assert(!in.count && !in.extra && !out.count && objects[0].fence == &old);
		large_clean();
	}
	puts("PASS: every one of 256 input copies and the output copy can fail without leaks or publication");
	for (unsigned failure = 1; failure <= 2; failure++) {
		large_setup(17);
		struct loonggpu_sync_inputs in = {0};
		struct loonggpu_sync_native *out = NULL;
		struct drm_syncobj **outputs = NULL;
		fail_alloc = failure; /* native record, then overflow snapshot/waits */
		assert(loonggpu_sync_native_capture(&file, (uintptr_t)large_desc, 17,
			0, 0, &in, &out, &outputs) == -ENOMEM);
		assert(!in.count && !in.extra && !out && !outputs && !copies);
		large_clean();
	}
	for (unsigned native = 0; native < 2; native++) {
		assert(loonggpu_sync_counts_valid(native, 16, 16));
		assert(loonggpu_sync_counts_valid(native, 17, 16) == !!native);
		assert(loonggpu_sync_counts_valid(native, 4096, 16) == !!native);
		assert(!loonggpu_sync_counts_valid(native, 4097, 0));
		assert(!loonggpu_sync_counts_valid(native, UINT32_MAX, 0));
		assert(!loonggpu_sync_counts_valid(native, 0, 17));
	}
	puts("PASS: large snapshot allocation failure precedes user copy; native/legacy input and output limits remain distinct");
}

int main(void)
{
	large_inputs();
	required_large_inputs();
	struct drm_loonggpu_sync in[16], out[16];
	struct loonggpu_sync_inputs inputs = { 0 };
	struct loonggpu_sync_native *native;
	struct drm_syncobj **outputs;

	bind_reserve_cases();
	sustained_unmap_outputs();
	delayed_prepare_cases();
	deferred_exec_input_cases();
	run_mode(false);
	run_mode(true);
	/* Binary capture and publication must work with all allocations forbidden. */
	reset();
	inline_mode = true;
	forbid_alloc = true;
	for (unsigned int i = 0; i < 16; i++)
		in[i] = out[i] = (struct drm_loonggpu_sync){ .handle = i + 1 };
	assert(!capture(in, 16, out, 16, &inputs, &native, &outputs));
	loonggpu_sync_publish(outputs, 16, native, &done);
	release_native(native);
	loonggpu_sync_inputs_fini(&inputs);
	assert(!allocs);
	/* Reuse finalized caller storage; the previous published fences survive. */
	assert(!capture(in, 16, out, 16, &inputs, &native, &outputs));
	loonggpu_sync_publish(outputs, 16, native, &stub);
	release_native(native);
	loonggpu_sync_inputs_fini(&inputs);
	clean_objects();
	puts("PASS: caller-owned binary capture allocates nothing; finalized storage is reusable");
	return 0;
}
