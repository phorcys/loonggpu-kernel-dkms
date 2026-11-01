/* SPDX-License-Identifier: MIT
 * Host shim for the access-gate consumer rule.
 *
 * One production function is lifted out of loonggpu/loonggpu_object.c:
 * loonggpu_bo_fence().  It is the single place that decides which side of a
 * reservation the gate lands on, and a gate that a usage-filtered wait cannot
 * see is not a gate.
 *
 * Run with tests/verify-gate-consumers.py.
 */
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdint.h>

typedef struct { int id; } lg_dma_resv_t;
struct loonggpu_bo { lg_dma_resv_t *resv; };
#define to_dma_resv(bo) ((bo)->resv)

struct dma_fence { int tag; };
static struct dma_fence access_fence = {.tag = 1};
static struct dma_fence client_fence = {.tag = 2};

/* The one fact loonggpu_bo_fence() asks about the fence. */
static bool loonggpu_is_access_fence(struct dma_fence *f)
{
	return f == &access_fence;
}

static unsigned shared_calls, excl_calls;
static void lg_dma_resv_add_shared_fence(lg_dma_resv_t *resv, struct dma_fence *f)
{
	(void)resv; (void)f; shared_calls++;
}
static void lg_dma_resv_add_excl_fence(lg_dma_resv_t *resv, struct dma_fence *f)
{
	(void)resv; (void)f; excl_calls++;
}

/* The modern branch is the only one this tree builds; the guard in
 * loonggpu_dma_resv_helper.h makes that a requirement, not an assumption. */
#define LG_DMA_RESV_ADD_FENCE 1
#include "production.inc"

int main(void)
{
	lg_dma_resv_t resv = {.id = 7};
	struct loonggpu_bo bo = {.resv = &resv};

	/* 1. A caller that asks for the shared side still gets the gate on the
	 * exclusive side: the legacy CS BO list does not describe read/write
	 * intent, so a reader-side lifetime gate would be ignored by every
	 * wait_all=false consumer. */
	shared_calls = excl_calls = 0;
	loonggpu_bo_fence(&bo, &access_fence, true);
	assert(excl_calls == 1 && shared_calls == 0);

	/* 2. An ordinary fence added "shared" stays shared. */
	shared_calls = excl_calls = 0;
	loonggpu_bo_fence(&bo, &client_fence, true);
	assert(shared_calls == 1 && excl_calls == 0);

	/* 3. An ordinary fence added exclusive stays exclusive. */
	shared_calls = excl_calls = 0;
	loonggpu_bo_fence(&bo, &client_fence, false);
	assert(excl_calls == 1 && shared_calls == 0);

	/* 4. The coercion is about the fence, not the caller: the same access fence
	 * asked for exclusive is still exclusive, and asking twice does not
	 * silently move it to the shared side. */
	shared_calls = excl_calls = 0;
	loonggpu_bo_fence(&bo, &access_fence, false);
	loonggpu_bo_fence(&bo, &access_fence, true);
	assert(excl_calls == 2 && shared_calls == 0);

	puts("gate consumers: access fence lands on the exclusive side whatever the "
	     "caller asked for, and ordinary fences keep their side");
	return 0;
}
