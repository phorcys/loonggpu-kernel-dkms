/* SPDX-License-Identifier: MIT
 * Host shim for the userq doorbell's publish decision.
 *
 * lg_userq_publish_stale() is lifted out of loonggpu/loonggpu_drm_userq.c,
 * never re-typed.  At the moment the doorbell would be rung, it decides
 * whether the ticket the preparation was based on still holds.
 *
 * Run with tests/verify-userq-publish.py.
 */
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdint.h>

typedef uint64_t u64;
#define READ_ONCE(x) (x)

struct loonggpu_device {
	bool in_gpu_reset;
	bool ready;
	bool quarantined;
};
struct loonggpu_drm_userq {
	bool retained;
};
struct loonggpu_vm {
	bool closing;
	u64 pt_gen;
};

static bool loonggpu_cpipe_drm_ready(struct loonggpu_device *adev)
{
	return adev->ready;
}
static bool loonggpu_cpipe_resources_quarantined(struct loonggpu_device *adev)
{
	return adev->quarantined;
}

#include "production.inc"

static struct loonggpu_device adev;
static struct loonggpu_drm_userq q;
static struct loonggpu_vm vm;

static bool stale(u64 prepare, u64 publish, bool flushed, u64 flush_gen,
		  u64 flush_epoch)
{
	return lg_userq_publish_stale(&adev, &q, &vm, prepare, publish, flushed,
				      flush_gen, flush_epoch);
}

int main(void)
{
	/* 0. A quiet device with a matching ticket may ring. */
	adev = (struct loonggpu_device){.ready = true};
	vm.pt_gen = 41;
	assert(!stale(7, 7, true, 41, 7));

	/* 1. A reset that began and finished during the preparation leaves
	 * in_gpu_reset == 0 again; the epoch is what still catches it. */
	assert(stale(7, 8, true, 41, 8));

	/* 2. The plain flags, for the reset that is still running. */
	adev.in_gpu_reset = true;
	assert(stale(7, 7, true, 41, 7));
	adev.in_gpu_reset = false;

	/* 3. The pipe cannot accept work. */
	adev.ready = false;
	assert(stale(7, 7, true, 41, 7));
	adev.ready = true;
	adev.quarantined = true;
	assert(stale(7, 7, true, 41, 7));
	adev.quarantined = false;

	/* 4. The queue or the file went away during the preparation. */
	q.retained = true;
	assert(stale(7, 7, true, 41, 7));
	q.retained = false;
	vm.closing = true;
	assert(stale(7, 7, true, 41, 7));
	vm.closing = false;

	/* 5. A page-table change after the flush means the firmware would walk
	 * entries nothing invalidated. */
	vm.pt_gen = 42;
	assert(stale(7, 7, true, 41, 7));
	vm.pt_gen = 41;

	/* ... and the flush's own epoch has to be the published one. */
	assert(stale(7, 7, true, 41, 6));

	/* 6. With no flush this doorbell never claimed a generation, so a page
	 * table change is not its business: the next doorbell flushes. */
	vm.pt_gen = 99;
	assert(!stale(7, 7, false, 0, 0));

	puts("userq publish: an epoch, a queue, a file and a flush ticket decide the "
	     "doorbell; a reset that came and went does not hide behind in_gpu_reset");
	return 0;
}
