/*
 * The per-slot fence history at its wrap boundary.
 *
 * loonggpu_ctx_wait_prev_fence() indexes the ctx ring's fence history with
 * "sequence & (sched_jobs - 1)".  With sched_jobs at 32 the 33rd submission
 * consults slot 0 and the 65th consults it again, waiting on whichever job
 * used that slot last.  The wrap is by design; what has to hold is that the
 * *right* slot is consulted and that the wait's answer is propagated.
 *
 * loonggpu_ctx_wait_prev_fence() is production code, extracted into
 * production.inc by verify-ctx-slot-reuse.py; everything below is the shim.
 * Run it with tests/verify-ctx-slot-reuse.py.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>

#define LOONGGPU_MAX_RINGS 4
/* The kernel's restart code; glibc does not define it. */
#ifndef ERESTARTSYS
#define ERESTARTSYS 512
#endif

struct dma_fence {
   int signaled;
   int error;
   int index;            /* which fence this is, for the harness */
};

static struct dma_fence *waited;      /* the fence the driver waited on */
static int wait_calls;
static long wait_result;
static int error_logs;

static signed long
dma_fence_wait(struct dma_fence *f, bool intr)
{
   (void)intr;
   waited = f;
   wait_calls++;
   return wait_result;
}

#define DRM_ERROR(fmt, ...) (void)(error_logs++)

int loonggpu_sched_jobs = 32;

struct loonggpu_ctx_ring {
   uint64_t sequence;
   struct {
      struct dma_fence *result;
   } fences[64];
};

struct loonggpu_ctx {
   struct loonggpu_ctx_ring rings[LOONGGPU_MAX_RINGS];
};

#include "production.inc"

static int failures;
static struct loonggpu_ctx ctx;

static void
reset(void)
{
   memset(&ctx, 0, sizeof(ctx));
   waited = NULL;
   wait_calls = 0;
   wait_result = 0;
   error_logs = 0;
}

static void
check(bool ok, const char *name, const char *detail)
{
   if (!ok) {
      printf("  FAIL %s: %s\n", name, detail);
      failures++;
   }
}

int
main(void)
{
   struct dma_fence a = { .index = 0 }, b = { .index = 1 }, c = { .index = 2 };

   /* C1: an empty slot waits for nothing. */
   reset();
   ctx.rings[0].sequence = 0;
   check(loonggpu_ctx_wait_prev_fence(&ctx, 0) == 0,
         "empty-slot-returns-0", "an empty slot must not fail");
   check(wait_calls == 0, "empty-slot-does-not-wait",
         "an empty slot must not call dma_fence_wait");

   /* C2: the slot the sequence names is the one waited on. */
   reset();
   ctx.rings[0].sequence = 5;
   ctx.rings[0].fences[5].result = &a;
   ctx.rings[0].fences[6].result = &b;
   check(loonggpu_ctx_wait_prev_fence(&ctx, 0) == 0,
         "named-slot-returns-0", "a clean wait returns 0");
   check(wait_calls == 1 && waited == &a,
         "named-slot-is-waited", "the sequence must select its own slot");

   /* C3: the 33rd submission wraps to slot 0, and waits on slot 0's job. */
   reset();
   ctx.rings[0].sequence = 32;          /* 33rd submission */
   ctx.rings[0].fences[0].result = &b;
   ctx.rings[0].fences[1].result = &c;
   check(loonggpu_ctx_wait_prev_fence(&ctx, 0) == 0 && waited == &b,
         "33rd-wraps-to-slot-0",
         "32 & (32-1) is 0, so the 33rd submission consults slot 0");

   /* C4: the 65th submission lands on slot 0 again. */
   reset();
   ctx.rings[0].sequence = 64;          /* 65th submission */
   ctx.rings[0].fences[0].result = &c;
   check(loonggpu_ctx_wait_prev_fence(&ctx, 0) == 0 && waited == &c,
         "65th-wraps-to-slot-0",
         "64 & (32-1) is 0: the 65th submission consults slot 0");

   /* C5: the wait's error is propagated, and reported once. */
   reset();
   ctx.rings[0].sequence = 7;
   ctx.rings[0].fences[7].result = &a;
   wait_result = -EIO;
   check(loonggpu_ctx_wait_prev_fence(&ctx, 0) == -EIO,
         "wait-error-propagated", "a failed wait must surface");
   check(error_logs == 1, "wait-error-logged-once",
         "a failed wait is reported exactly once");

   /* C6: a restart is returned without a log, because the caller retries. */
   reset();
   ctx.rings[0].sequence = 8;
   ctx.rings[0].fences[8].result = &b;
   wait_result = -ERESTARTSYS;
   check(loonggpu_ctx_wait_prev_fence(&ctx, 0) == -ERESTARTSYS && error_logs == 0,
         "restart-is-not-an-error",
         "a signal interruption is returned silently");

   /* C7: the ring index selects the ring, not the same history. */
   reset();
   ctx.rings[1].sequence = 3;
   ctx.rings[1].fences[3].result = &c;
   ctx.rings[0].fences[3].result = &a;
   check(loonggpu_ctx_wait_prev_fence(&ctx, 1) == 0 && waited == &c,
         "ring-index-selects-its-history",
         "ring 1's sequence must consult ring 1's history");

   printf("{\"case\":\"ctx-slot-reuse\",\"result\":\"%s\",\"failures\":%d}\n",
          failures ? "fail" : "pass", failures);
   return failures ? 1 : 0;
}
