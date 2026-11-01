/* SPDX-License-Identifier: MIT
 * Deterministic host shim for the accepted-job ownership of a BPIPE copy.
 *
 * bpipe_draw_cs_copy(), its wait helper and the drawcall types are production
 * code extracted from loonggpu/loonggpu_bpipe.c into production.inc.  This
 * file supplies the environment: a job registry that records who freed a job,
 * a mock scheduler that may free it before submit returns, and a scripted
 * fence.  The packet macros come from the same file; the two definitions that
 * live in loonggpu.h (GSPKT, LG2XX_SCMD32_OP_NOP) are copied with their
 * values.
 *
 * No DRM node, no MMIO, no module load, no GPU commands.  Run it with
 * tests/verify-bpipe-accepted-job.py.
 */
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint32_t u32;
typedef uint64_t u64;
typedef int32_t s32;

enum loonggpu_family_type {
	CHIP_NO_GPU = 0,
	CHIP_LG100,
	CHIP_LG200,
	CHIP_LG210,
};

struct bpipe_box {
	int x1;
	int y1;
	int x2;
	int y2;
};

struct bpipe_buffer {
	u64 addr;	/* va */
	int width;
	int height;
	int pitch;
	int32_t bpp;
	uint32_t tiling;
};

#define BPIPE_TILING_ARRAY_MODE_LINEAR	1
#define BPIPE_TILING_ARRAY_MODE_TILED4	2
#define BPIPE_TILING_ARRAY_MODE_TILED8	3

/* from loonggpu.h / loonggpu_ring.h */
#define LG2XX_SCMD32_OP_NOP 0x00
#define GSPKT(op, n) (((op) & 0xFF) | ((n) & 0xFFFF) << 16)
#define LOONGGPU_FENCE_OWNER_UNDEFINED ((void *)0ul)

#define DRM_ERROR(fmt, ...) \
	do { fprintf(stderr, "[error] " fmt, ##__VA_ARGS__); } while (0)
#define msecs_to_jiffies(ms) (ms)

/* --- environment ------------------------------------------------------- */

struct dma_fence {
	int refs;
	int error;
	bool signaled;
};

static int fence_puts;
static int fence_put_null;
static int fence_over_put;

static int dma_fence_is_signaled(struct dma_fence *f)
{
	return f && f->signaled;
}

static int dma_fence_put(struct dma_fence *f)
{
	if (!f) {
		fence_put_null++;
		return 0;
	}
	fence_puts++;
	if (f->refs <= 0) {
		fence_over_put++;
		return 0;
	}
	return --f->refs;
}

static long wait_result;
static long dma_fence_wait_timeout(struct dma_fence *f, bool intr, long timeout)
{
	(void)f;
	(void)intr;
	(void)timeout;
	return wait_result;
}

struct drm_sched_entity {
	int unused;
};

struct loonggpu_vm;
struct loonggpu_sa_bo;

struct loonggpu_ib {
	struct loonggpu_sa_bo *sa_bo;
	uint32_t length_dw;
	uint64_t gpu_addr;
	uint32_t *ptr;
	uint32_t flags;
};

struct loonggpu_job {
	struct loonggpu_ib *ibs;
	uint32_t num_ibs;
};

struct loonggpu_device {
	enum loonggpu_family_type family_type;
	struct {
		struct drm_sched_entity entity;
	} bpipe;
};

struct loonggpu_ring {
	struct loonggpu_device *adev;
	bool ready;
};

/* ERESTARTSYS is a kernel-internal value (512); the wait can return it. */
#define ERESTARTSYS 512

/* The job API the extracted function calls into; the shim implements it
 * below. */
static int loonggpu_job_alloc_with_ib(struct loonggpu_device *adev, unsigned size,
				      struct loonggpu_job **job);
static int loonggpu_job_submit(struct loonggpu_job *job,
			       struct drm_sched_entity *entity,
			       void *owner, struct dma_fence **f);
static void loonggpu_job_free(struct loonggpu_job *job);

/* The dump helper is guarded by "if (0)" in the caller and never runs here. */
struct bpipe_drawcall;
static void bpipe_drawcall_dump(struct bpipe_drawcall *dc);

#include "production.inc"

static void bpipe_drawcall_dump(struct bpipe_drawcall *dc)
{
	(void)dc;
}

/* --- job registry ------------------------------------------------------ */

#define MAX_JOBS 8

struct job_record {
	struct loonggpu_job *job;
	struct loonggpu_ib *ibs;
	uint32_t *data;
	unsigned size;
	bool live;
	bool scheduler_owned;
};

static struct job_record records[MAX_JOBS];
static int caller_free;
static int scheduler_free;
static int double_free;
static int alloc_fail;

static struct job_record *find_record(struct loonggpu_job *job)
{
	for (int i = 0; i < MAX_JOBS; i++)
		if (records[i].job == job)
			return &records[i];
	return NULL;
}

static void host_release(struct loonggpu_job *job)
{
	struct job_record *rec = find_record(job);

	if (!rec || !rec->live) {
		double_free++;
		return;
	}
	rec->live = false;
	/* Poison so a later write through the stale ib pointer is visible. */
	memset(rec->data, 0xdd, rec->size);
}

static int loonggpu_job_alloc_with_ib(struct loonggpu_device *adev, unsigned size,
				      struct loonggpu_job **job)
{
	(void)adev;

	if (alloc_fail)
		return -ENOMEM;

	for (int i = 0; i < MAX_JOBS; i++) {
		struct job_record *rec = &records[i];

		if (rec->live)
			continue;
		memset(rec, 0, sizeof(*rec));
		rec->job = calloc(1, sizeof(*rec->job));
		rec->ibs = calloc(1, sizeof(*rec->ibs));
		/* loonggpu_job_alloc_with_ib() gives the ib a buffer of "size"
		 * bytes; the emit path writes dwords into it. */
		rec->size = size + 64;
		rec->data = calloc(1, rec->size);
		rec->ibs->ptr = rec->data;
		rec->ibs->length_dw = 0;
		rec->job->ibs = rec->ibs;
		rec->job->num_ibs = 1;
		rec->live = true;
		*job = rec->job;
		return 0;
	}

	return -ENOMEM;
}

/* The two ways loonggpu_job_submit() can answer. */
enum submit_mode {
	SUBMIT_REJECT,
	SUBMIT_ACCEPT,
	SUBMIT_ACCEPT_AND_FREE_EARLY,
};

static enum submit_mode submit_mode = SUBMIT_ACCEPT;
static struct dma_fence submitted_fence;

static int loonggpu_job_submit(struct loonggpu_job *job,
			       struct drm_sched_entity *entity,
			       void *owner, struct dma_fence **f)
{
	(void)entity;
	(void)owner;

	if (submit_mode == SUBMIT_REJECT)
		return -ENOMEM;

	/* Accepted: the scheduler owns the job now.  In the early-free mode it
	 * is already gone when this function returns, which is what makes a
	 * caller-side free a second free rather than a leak. */
	scheduler_free++;
	{
		struct job_record *rec = find_record(job);

		if (rec)
			rec->scheduler_owned = true;
	}
	if (submit_mode == SUBMIT_ACCEPT_AND_FREE_EARLY)
		host_release(job);

	/* The test programs error/signaled before the call; the scheduler only
	 * hands the caller one reference. */
	submitted_fence.refs = 1;
	*f = &submitted_fence;

	return 0;
}

static void loonggpu_job_free(struct loonggpu_job *job)
{
	caller_free++;
	host_release(job);
}

/* --- harness ----------------------------------------------------------- */

static int failures;

static void check(bool ok, const char *name, const char *detail)
{
	printf("{\"case\":\"%s\",\"result\":\"%s\",\"detail\":\"%s\"}\n",
	       name, ok ? "pass" : "fail", detail ? detail : "");
	if (!ok)
		failures++;
}

static struct loonggpu_device adev;
static struct loonggpu_ring ring;
static struct bpipe_box sbox = { .x1 = 0, .y1 = 0, .x2 = 64, .y2 = 64 };
static struct bpipe_box dbox = { .x1 = 0, .y1 = 0, .x2 = 64, .y2 = 64 };
static struct bpipe_buffer sbo = { .addr = 0x1000, .width = 64, .height = 64,
				   .pitch = 64, .bpp = 32,
				   .tiling = BPIPE_TILING_ARRAY_MODE_LINEAR };
static struct bpipe_buffer dbo = { .addr = 0x2000, .width = 64, .height = 64,
				   .pitch = 64, .bpp = 32,
				   .tiling = BPIPE_TILING_ARRAY_MODE_LINEAR };

static void reset_counters(void)
{
	caller_free = 0;
	scheduler_free = 0;
	double_free = 0;
	fence_puts = 0;
	fence_put_null = 0;
	fence_over_put = 0;
	alloc_fail = 0;
	submitted_fence.error = 0;
	submitted_fence.signaled = false;
	submitted_fence.refs = 0;
}

static int copy(void)
{
	return bpipe_draw_cs_copy(&ring, &sbox, &dbox, &sbo, &dbo);
}

static int live_jobs(void)
{
	int live = 0;

	for (int i = 0; i < MAX_JOBS; i++)
		live += records[i].live;
	return live;
}

int main(void)
{
	int r;

	memset(&adev, 0, sizeof(adev));
	adev.family_type = CHIP_LG200;
	ring.adev = &adev;
	ring.ready = true;

	/* C1: refused submission keeps the job with the caller. */
	reset_counters();
	submit_mode = SUBMIT_REJECT;
	wait_result = 1;
	r = copy();
	check(r == -ENOMEM, "reject-propagates", "submit error is returned");
	check(caller_free == 1 && scheduler_free == 0 && double_free == 0,
	      "reject-frees-once", "the caller frees the refused job exactly once");
	check(fence_puts == 0 && fence_put_null == 0,
	      "no-fence-put", "a refused submit produced no fence to drop");

	/* C2: accepted, wait timed out. */
	reset_counters();
	submit_mode = SUBMIT_ACCEPT;
	wait_result = 0;
	r = copy();
	check(r == -ETIMEDOUT, "timeout-code", "a timed out wait reports -ETIMEDOUT");
	check(caller_free == 0 && scheduler_free == 1 && double_free == 0,
	      "no-double-free", "the caller does not free an accepted job");
	check(fence_puts == 1 && fence_over_put == 0,
	      "fence-put-once", "the caller drops its fence reference once");

	/* C3: accepted, wait interrupted/failed with a negative value. */
	reset_counters();
	submit_mode = SUBMIT_ACCEPT;
	wait_result = -ERESTARTSYS;
	r = copy();
	check(r == -ERESTARTSYS, "wait-error-propagates",
	      "a negative wait result is returned unchanged");
	check(caller_free == 0 && double_free == 0, "no-double-free",
	      "an interrupted wait does not free the scheduler's job");
	check(fence_puts == 1, "fence-put-once", "one fence put");

	/* C4: accepted, the fence signalled an error. */
	reset_counters();
	submit_mode = SUBMIT_ACCEPT;
	wait_result = 1;
	submitted_fence.signaled = true;
	submitted_fence.error = -EIO;
	r = copy();
	check(r == -EIO, "fence-error-not-success",
	      "a signalled error is not reported as a completed copy");
	check(caller_free == 0 && fence_puts == 1, "ownership",
	      "job stays with the scheduler, fence put once");

	/* C5: accepted and completed. */
	{
		int live_before = live_jobs();

		reset_counters();
		submit_mode = SUBMIT_ACCEPT;
		wait_result = 1;
		submitted_fence.signaled = true;
		r = copy();
		check(r == 0, "success", "a completed copy returns 0");
		check(caller_free == 0 && double_free == 0 && fence_puts == 1,
		      "ownership", "job stays with the scheduler, fence put once");
		/* The copy allocated one job; the scheduler keeps it. */
		check(live_jobs() == live_before + 1, "job-alive",
		      "the accepted job is still alive: this function did not free it");
	}

	/* C6: woke up without a terminal fence - must not look like success. */
	reset_counters();
	submit_mode = SUBMIT_ACCEPT;
	wait_result = 1;
	submitted_fence.signaled = false;
	r = copy();
	check(r != 0, "pending-is-not-success",
	      "a wake-up without a terminal fence is not success");
	check(caller_free == 0 && fence_puts == 1, "ownership",
	      "ownership unchanged");

	/* C7: the scheduler frees the job before submit returns, and the copy
	 * still reports success. */
	reset_counters();
	submit_mode = SUBMIT_ACCEPT_AND_FREE_EARLY;
	wait_result = 1;
	submitted_fence.signaled = true;
	r = copy();
	check(r == 0, "early-free-success", "copy reports success");
	check(caller_free == 0 && double_free == 0,
	      "no-second-free",
	      "a job freed by the scheduler during submit is never freed again");

	/* C8: same early free, but the wait fails. */
	reset_counters();
	submit_mode = SUBMIT_ACCEPT_AND_FREE_EARLY;
	wait_result = 0;
	r = copy();
	check(r == -ETIMEDOUT, "early-free-timeout", "-ETIMEDOUT returned");
	check(caller_free == 0 && double_free == 0,
	      "no-second-free",
	      "the failure path does not touch the scheduler's job");

	printf("{\"case\":\"bpipe-accepted-job\",\"result\":\"%s\",\"failures\":%d,\"double_free\":%d}\n",
	       failures ? "fail" : "pass", failures, double_free);
	return failures ? 1 : 0;
}
