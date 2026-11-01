/* SPDX-License-Identifier: MIT
 * Host shim for the bounded WAIT_CS history: which entry a sequence names
 * after 33 and 65 submissions, that a u64 sequence above 2^32 does not alias
 * the u32 hardware sequence, and that the "previous fence" wait picks the
 * oldest outstanding slot.  loonggpu_ctx_add_fence(), loonggpu_ctx_get_fence()
 * and loonggpu_ctx_wait_prev_fence() are production code, extracted into
 * production.inc by tests/verify-ctx-fence-history.py; run that script.
 */
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t u8;
typedef uint32_t u32;
typedef uint64_t u64;

#define U64_MAX (~0ull)
#define unlikely(x) (x)
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, v) ((x) = (v))
#define BUG_ON(x) do { if (x) { fprintf(stderr, "harness: BUG_ON hit\n"); abort(); } } while (0)
#define min(a, b) ((a) < (b) ? (a) : (b))
#define LOONGGPU_MAX_RINGS 8
/* Kernel-internal restart code; not in the libc headers. */
#ifndef ERESTARTSYS
#define ERESTARTSYS 512
#endif
#define DRM_ERROR(fmt, ...) do { (void)0; } while (0)

struct dma_fence {
	u64 seq;
	int refs;
	int signaled;
	int error;
};

#define MAX_ERRNO 4095
static inline bool IS_ERR_VALUE(unsigned long x) { return x >= (unsigned long)-MAX_ERRNO; }
static inline void *ERR_PTR(long error) { return (void *)error; }
static inline long PTR_ERR(const void *ptr) { return (long)ptr; }
static inline bool IS_ERR(const void *ptr) { return IS_ERR_VALUE((unsigned long)ptr); }


static struct dma_fence *last_waited;

static inline struct dma_fence *dma_fence_get(struct dma_fence *f)
{
	if (f)
		f->refs++;
	return f;
}

static void dma_fence_put(struct dma_fence *f)
{
	/* An error pointer is not a fence; the tests pass the result of
	 * get_fence() straight here, so this has to be tolerant like callers are. */
	if (!f || IS_ERR(f))
		return;
	if (--f->refs == 0)
		free(f);
}

static inline bool dma_fence_is_signaled(struct dma_fence *f)
{
	return f && f->signaled;
}

static inline long dma_fence_wait(struct dma_fence *f, bool intr)
{
	(void)intr;
	last_waited = f;
	if (f)
		f->signaled = 1;
	return 0;
}

typedef struct { int lock; } spinlock_t;
#define spin_lock(l) ((void)(l))
#define spin_unlock(l) ((void)(l))

typedef struct { long long counter; } atomic64_t;
static inline long long atomic64_read(const atomic64_t *v) { return v->counter; }

struct loonggpu_device {
	atomic64_t reset_epoch;
};

struct loonggpu_ring {
	unsigned idx;
};

struct loonggpu_ctx_fence {
	struct dma_fence *result;
	struct dma_fence *access;
	u64 epoch;
};

struct loonggpu_ctx_ring {
	uint64_t sequence;
	uint64_t first_evicted_failure;
	int evicted_error;
	uint64_t retired_upto;
	uint64_t first_evicted_unretired;
	uint64_t clean_upto;
	struct loonggpu_ctx_fence *fences;
};

struct loonggpu_ctx {
	struct loonggpu_device *adev;
	spinlock_t ring_lock;
	struct loonggpu_ctx_fence *fences;
	struct loonggpu_ctx_ring rings[LOONGGPU_MAX_RINGS];
};

int loonggpu_sched_jobs = 32;

static struct loonggpu_ctx ctx;
static struct loonggpu_ring ring0 = { .idx = 0 };
static struct loonggpu_device adev;
static struct loonggpu_ctx_fence slots[64];
static struct dma_fence *spare;

/* ---- assertions -------------------------------------------------- */
static int failures;

static void check(bool ok, const char *name, const char *detail)
{
	printf("{\"case\":\"%s\",\"result\":\"%s\",\"detail\":\"%s\"}\n",
	       name, ok ? "pass" : "fail", detail ? detail : "");
	if (!ok)
		failures++;
}

#include "production.inc"

static void harness_reset(void)
{
	unsigned i;

	for (i = 0; i < 64; i++) {
		if (slots[i].result)
			dma_fence_put(slots[i].result);
		slots[i].result = NULL;
		slots[i].access = NULL;
	}
	dma_fence_put(spare);
	spare = NULL;
	memset(&ctx, 0, sizeof(ctx));
	memset(&adev, 0, sizeof(adev));
	ctx.adev = &adev;
	ctx.fences = slots;
	ctx.rings[0].fences = slots;
	ctx.rings[0].first_evicted_failure = U64_MAX;
	ctx.rings[0].first_evicted_unretired = U64_MAX;
	last_waited = NULL;
}

/* Submit through the production add_fence(); every fence is already signaled so
 * the slot may be reused, which is the state the real driver requires. */
static u64 add_fences(unsigned count)
{
	u64 handler = 0;
	unsigned i;

	for (i = 0; i < count; i++) {
		struct dma_fence *f = calloc(1, sizeof(*f));

		if (!f)
			abort();
		f->refs = 1;
		f->seq = ctx.rings[0].sequence;
		f->signaled = 1;
		if (loonggpu_ctx_add_fence(&ctx, &ring0, f, NULL, &handler))
			abort();
		dma_fence_put(f);
	}
	return handler;
}

int main(void)
{
	struct dma_fence *f;

	/* C1: inside the window the fence the sequence names comes back. */
	harness_reset();
	add_fences(5);
	f = loonggpu_ctx_get_fence(&ctx, &ring0, 3);
	check(f && f->seq == 3, "in-window",
	      "get_fence(3) returns the fence of sequence 3");
	dma_fence_put(f);

	/* C2: a sequence that was never submitted is not a waiter. */
	f = loonggpu_ctx_get_fence(&ctx, &ring0, 5);
	check(IS_ERR(f) && PTR_ERR(f) == -22, "future-rejected",
	      "get_fence(sequence) is -EINVAL, not a silent success");
	dma_fence_put(f);

	/* C3: ~0ull means "the latest submitted". */
	f = loonggpu_ctx_get_fence(&ctx, &ring0, ~0ull);
	check(f && f->seq == 4, "latest", "~0ull resolves to the last sequence");
	dma_fence_put(f);

	/* C4-C6: the 33rd submission reuses slot 0.  Sequence 32 now lives there,
	 * sequence 1 is still inside the window, sequence 0 has left it. */
	harness_reset();
	add_fences(33);
	f = loonggpu_ctx_get_fence(&ctx, &ring0, 32);
	check(f && f->seq == 32, "33rd-slot-zero",
	      "after 33 submissions slot 0 holds sequence 32");
	dma_fence_put(f);
	f = loonggpu_ctx_get_fence(&ctx, &ring0, 1);
	check(f && f->seq == 1, "33rd-old-still-named",
	      "sequence 1 is still inside the window and still names its own fence");
	dma_fence_put(f);
	f = loonggpu_ctx_get_fence(&ctx, &ring0, 0);
	check(!IS_ERR(f) && !f, "33rd-evicted",
	      "sequence 0 left the window: no waiter rather than a wrong one");
	dma_fence_put(f);

	/* C7-C8: same questions after two full turns of the history. */
	harness_reset();
	add_fences(65);
	f = loonggpu_ctx_get_fence(&ctx, &ring0, 64);
	check(f && f->seq == 64, "65th-slot-zero",
	      "after 65 submissions get_fence(64) still finds its own fence");
	dma_fence_put(f);
	f = loonggpu_ctx_get_fence(&ctx, &ring0, 32);
	check(!IS_ERR(f) && !f, "65th-evicted", "sequence 32 left the window");
	dma_fence_put(f);

	/* C9-C10: a u64 sequence above 2^32 must not alias the u32 hardware one.
	 * The slot is filled by hand here: submitting 2^32 fences is not a test. */
	harness_reset();
	ctx.rings[0].sequence = 0x100000000ull;
	spare = calloc(1, sizeof(*spare));
	if (!spare)
		abort();
	spare->refs = 1;
	spare->seq = 0xffffffffull;
	spare->signaled = 1;
	slots[0xffffffffull & (32 - 1)].result = dma_fence_get(spare);
	f = loonggpu_ctx_get_fence(&ctx, &ring0, 0xffffffffull);
	check(f && f->seq == 0xffffffffull, "u64-sequence-distinct",
	      "get_fence(0xffffffff) is not truncated to the u32 hardware sequence");
	dma_fence_put(f);
	f = loonggpu_ctx_get_fence(&ctx, &ring0, 0x100000001ull);
	check(IS_ERR(f) && PTR_ERR(f) == -22, "u64-future-rejected",
	      "a sequence past 2^32 is still rejected as future, not wrapped");
	dma_fence_put(f);

	/* C11: an evicted sequence at or after a recorded failure is an error, never
	 * a silent success. */
	harness_reset();
	add_fences(40);
	ctx.rings[0].first_evicted_failure = 2;
	ctx.rings[0].evicted_error = -5;
	f = loonggpu_ctx_get_fence(&ctx, &ring0, 2);
	check(IS_ERR(f) && PTR_ERR(f) == -5, "evicted-failure",
	      "an evicted sequence at or after the failure watermark reports the error");
	dma_fence_put(f);

	/* C12: the previous-fence wait targets the oldest outstanding slot.  With
	 * sequence 33 the next submission reuses slot 1, which still holds the
	 * fence of sequence 1 - waiting on the newest would be a weaker check. */
	harness_reset();
	add_fences(33);
	if (loonggpu_ctx_wait_prev_fence(&ctx, 0))
		check(false, "wait-prev-mask", "wait returned an error");
	else
		check(last_waited && last_waited->seq == 1, "wait-prev-mask",
		      "with sequence 33 the wait targets the slot of sequence 1");

	printf("{\"case\":\"ctx-fence-history\",\"result\":\"%s\",\"failures\":%d}\n",
	       failures ? "fail" : "pass", failures);
	return failures ? 1 : 0;
}
