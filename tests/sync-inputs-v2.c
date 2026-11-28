// SPDX-License-Identifier: MIT
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

typedef uint32_t u32;
struct dma_fence { int refs, status; struct dma_fence *payload; };
static inline struct dma_fence *dma_fence_chain_contained(struct dma_fence *f)
{
	return f->payload ? f->payload : f;
}
struct drm_syncobj { int refs; };
static void drm_syncobj_put(struct drm_syncobj *s) { assert(s && s->refs-- > 1); }
struct drm_file { struct dma_fence *handles[4]; };
static struct drm_file file;
static struct dma_fence a, b, replacement;
static int waits, interrupt_wait;
static bool replace_during_wait;

static void dma_fence_put(struct dma_fence *f)
{
	if (!f)
		return;
	assert(f->refs > 0);
	if (!--f->refs && f->payload)
		dma_fence_put(f->payload);
}
static int dma_fence_get_status(struct dma_fence *f) { return f->status; }
static int drm_syncobj_find_fence(struct drm_file *f, u32 handle,
				uint64_t point, uint64_t flags, struct dma_fence **out)
{
	assert(!point && !flags);
	if (handle >= 4)
		return -ENOENT;
	if (!f->handles[handle])
		return -EINVAL;
	*out = f->handles[handle];
	(*out)->refs++;
	return 0;
}
#include "sync-wait-model.h"
static void sync_wait_schedule(void)
{
	waits++;
	if (replace_during_wait) {
		file.handles[1] = &replacement;
		a.status = b.status = 1;
	}
	if (interrupt_wait)
		current->interrupted = true;
}

#define GFP_KERNEL 0
#define GFP_KERNEL_ACCOUNT 2
#define kvcalloc(n, size, flags) calloc(n, size)
#define kvfree(p) free(p)
#define kfree(p) free(p)
#include "../gpu/loonggpu_sync.h"

static void reset(void)
{
	a = b = (struct dma_fence){ .refs = 1, .status = 1 };
	replacement = (struct dma_fence){ .refs = 1, .status = -EIO };
	file = (struct drm_file){ .handles = { &a, &b, NULL, &replacement } };
	waits = interrupt_wait = 0;
	current->interrupted = false;
	replace_during_wait = false;
}

static void chain_inputs(void)
{
	const int errors[] = {-EIO, -ENOENT, -ECANCELED, -EAGAIN, -ENOMEM};
	u32 handles[16] = {0};

	for (unsigned n = 1; n <= 16; n++) {
		for (unsigned e = 0; e < sizeof(errors) / sizeof(errors[0]); e++) {
			for (unsigned ready = 0; ready < 2; ready++) {
				struct loonggpu_sync_inputs inputs = {0};
				struct dma_fence payload = {.refs = 1, .status = errors[e]};
				struct dma_fence chain = {.refs = 1, .status = ready, .payload = &payload};
				reset();
				file.handles[0] = &chain;
				assert(loonggpu_sync_inputs_capture(&inputs, &file, handles, n) == errors[e]);
				assert(!inputs.count && chain.refs == 1 && payload.refs == 1);
				chain.status = 0;
				payload.status = 0;
				assert(!loonggpu_sync_inputs_capture(&inputs, &file, handles, n));
				assert(chain.refs == (int)n + 1 && payload.refs == 1);
				file.handles[0] = &replacement;
				dma_fence_put(&chain); /* Drop the mutable syncobj's ownership. */
				assert(!loonggpu_sync_inputs_poll(&inputs));
				payload.status = errors[e];
				assert(loonggpu_sync_inputs_poll(&inputs) == errors[e]);
				assert(loonggpu_sync_inputs_wait(&inputs) == errors[e]);
				loonggpu_sync_inputs_fini(&inputs);
				loonggpu_sync_inputs_fini(&inputs);
				assert(!chain.refs && !payload.refs && replacement.refs == 1);
			}
		}
	}
	puts("PASS: legacy chain errors at capture and after source replacement, 1..16 duplicate references");
	for (unsigned bad = 2; bad <= 4; bad++) {
		struct loonggpu_sync_inputs inputs = {0};
		struct dma_fence payload = {.refs = 1, .status = 1};
		struct dma_fence inner = {.refs = 1, .status = 0, .payload = &payload};
		struct dma_fence chain = {.refs = 1, .status = 0, .payload = &inner};
		reset();
		file.handles[0] = &chain;
		handles[1] = bad;
		assert(loonggpu_sync_inputs_capture(&inputs, &file, handles, 2) ==
		       (bad == 2 ? -EINVAL : bad == 3 ? -EIO : -ENOENT));
		assert(!inputs.count && chain.refs == 1 && inner.refs == 1 && payload.refs == 1);
		assert(!loonggpu_sync_inputs_capture(&inputs, &file, handles, 1));
		assert(!loonggpu_sync_inputs_poll(&inputs)); /* Payload success cannot bypass older points. */
		payload.status = -ECANCELED;
		assert(loonggpu_sync_inputs_status(&inputs) == -ECANCELED);
		loonggpu_sync_inputs_fini(&inputs);
		dma_fence_put(&chain);
		assert(!chain.refs && !inner.refs && !payload.refs);
	}
	puts("PASS: nested selected payload, chain ordering and partial lookup cleanup");
}

int main(void)
{
	struct loonggpu_sync_inputs inputs = {0};
	u32 handles[17] = {0, 1};

	{
		struct drm_syncobj a = { .refs = 3 }, b = { .refs = 2 };
		struct drm_syncobj *outputs[] = { &a, NULL, &a, &b, NULL };

		loonggpu_sync_outputs_fini(NULL, 16);
		loonggpu_sync_outputs_fini(outputs, 5);
		loonggpu_sync_outputs_fini(outputs, 5);
		assert(a.refs == 1 && b.refs == 1);
		for (unsigned int i = 0; i < 5; i++)
			assert(!outputs[i]);
		puts("PASS: partial output lookup and duplicate refs cleaned exactly once");
	}
	reset();
	assert(loonggpu_sync_inputs_capture(&inputs, &file, handles, 17) == -EINVAL);
	assert(!inputs.count && a.refs == 1);
	for (unsigned int bad = 2; bad < 5; bad++) {
		reset();
		handles[1] = bad;
		assert(loonggpu_sync_inputs_capture(&inputs, &file, handles, 2) ==
		       (bad == 2 ? -EINVAL : bad == 3 ? -EIO : -ENOENT));
		assert(!inputs.count && a.refs == 1 && b.refs == 1 && replacement.refs == 1);
	}
	reset();
	handles[1] = 1;
	assert(!loonggpu_sync_inputs_capture(&inputs, &file, handles, 2));
	replace_during_wait = true;
	a.status = b.status = 0;
	assert(!loonggpu_sync_inputs_wait(&inputs) && waits == 1);
	assert(file.handles[1] == &replacement && inputs.fences[1] == &b);
	assert(!loonggpu_sync_inputs_status(&inputs));
	b.status = -ECANCELED;
	assert(loonggpu_sync_inputs_status(&inputs) == -ECANCELED);
	assert(loonggpu_sync_inputs_wait(&inputs) == -ECANCELED);
	loonggpu_sync_inputs_fini(&inputs);
	assert(a.refs == 1 && b.refs == 1 && replacement.refs == 1);
	reset();
	a.status = 0;
	assert(!loonggpu_sync_inputs_capture(&inputs, &file, handles, 1));
	assert(loonggpu_sync_inputs_status(&inputs) == -EAGAIN);
	interrupt_wait = -EINTR;
	assert(loonggpu_sync_inputs_wait(&inputs) == -ERESTARTSYS);
	loonggpu_sync_inputs_fini(&inputs);
	assert(a.refs == 1);
	reset();
	handles[1] = 0;
	assert(!loonggpu_sync_inputs_capture(&inputs, &file, handles, 2) && a.refs == 3);
	loonggpu_sync_inputs_fini(&inputs);
	loonggpu_sync_inputs_fini(&inputs);
	assert(a.refs == 1);
	assert(!loonggpu_sync_inputs_capture(&inputs, &file, NULL, 0));
	assert(!loonggpu_sync_inputs_wait(&inputs) && !loonggpu_sync_inputs_status(&inputs));
	assert(loonggpu_sync_inputs_poll(&inputs) == 1);
	reset();
	handles[1] = 1;
	a.status = b.status = 0;
	assert(!loonggpu_sync_inputs_capture(&inputs, &file, handles, 2));
	assert(!loonggpu_sync_inputs_poll(&inputs));
	b.status = -EAGAIN;
	assert(loonggpu_sync_inputs_poll(&inputs) == -EAGAIN);
	b.status = -ENOMEM;
	assert(loonggpu_sync_inputs_poll(&inputs) == -ENOMEM);
	b.status = 1;
	assert(!loonggpu_sync_inputs_poll(&inputs));
	a.status = 1;
	assert(loonggpu_sync_inputs_poll(&inputs) == 1);
	loonggpu_sync_inputs_fini(&inputs);
	assert(a.refs == 1 && b.refs == 1);
	puts("PASS: immutable multi-input snapshot, empty/error rejection and exact references");
	puts("PASS: pending/late error/interrupted wait, duplicate handles and empty list");
	chain_inputs();
	return 0;
}
