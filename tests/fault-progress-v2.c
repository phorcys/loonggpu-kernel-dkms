// SPDX-License-Identifier: MIT
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef uint32_t u32;
typedef int32_t s32;
typedef uint64_t u64;
enum { LOONGGPU_RING_GPIPE, LOONGGPU_RING_CPIPE, LOONGGPU_RING_BPIPE,
       LOONGGPU_RING_XDMA, LOONGGPU_RING_COUNT };
#define READ_ONCE(x) (x)
#define lockdep_assert_held(lock) ((void)0)
#define atomic_read(a) (*(a))
struct dma_fence { u64 context, seqno; int status; };
static int dma_fence_get_status(struct dma_fence *f) { return f->status; }
struct loonggpu_fence_driver { u64 context; u32 last_seq; };
struct loonggpu_ring { struct loonggpu_fence_driver fence_drv; };
struct loonggpu_device { struct loonggpu_ring gpipe, cpipe, bpipe, xdma; };
struct loonggpu_vm {
	struct loonggpu_device *adev;
	struct dma_fence *last_use[LOONGGPU_RING_COUNT];
};

#include "production.inc"

int main(void)
{
	struct loonggpu_device dev = {
		.gpipe = {{ 42, UINT32_MAX }}, .cpipe = {{ 43, 123 }},
		.bpipe = {{ 44, 7 }}, .xdma = {{ 45, 6 }},
	};
	struct dma_fence fences[] = {
		{ 42, 1, 0 }, { 76, 128, 0 }, { 44, 7, 1 }, { 45, 8, -EIO },
	};
	struct loonggpu_vm vm = { .adev = &dev };
	struct loonggpu_fault_record rec = {};
	struct loonggpu_fault_fence *f = rec.last_use;

	loonggpu_fault_snapshot_fences(&vm, &rec);
	assert(!f[1].context && f[1].completed == 123 && !f[1].ring_timeline);
	for (unsigned int i = 0; i < LOONGGPU_RING_COUNT; i++)
		vm.last_use[i] = &fences[i];
	loonggpu_fault_snapshot_fences(&vm, &rec);
	assert(!strcmp(loonggpu_fault_progress(f, 1, 1, UINT32_MAX), "no-advance"));
	assert(!strcmp(loonggpu_fault_progress(f, 1, 1, 0), "wb-advanced"));
	assert(!strcmp(loonggpu_fault_progress(f, 1, 1, 1), "wb-reached"));
	assert(!strcmp(loonggpu_fault_progress(f, 1, 2, 1), "reset"));
	assert(!strcmp(loonggpu_fault_progress(f + 1, 1, 1, 129), "untracked"));
	assert(!strcmp(loonggpu_fault_progress(f + 2, 1, 1, 9), "done-at-snapshot"));
	assert(!strcmp(loonggpu_fault_progress(f + 3, 1, 1, 99), "failed-at-snapshot"));
	puts("Fault progress: wrap, reset, software timeline and errors PASS");
	return 0;
}
