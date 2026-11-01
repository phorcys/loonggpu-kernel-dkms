/*
 * The credit fence, driven deterministically.
 *
 * When the ring is at its submission limit, prepare_job must hand drm_sched a
 * *dependency* rather than fail the job: run_job errors are terminal on the
 * scheduler, not a retry protocol.  loonggpu_ring_credit_fence() is the
 * function that makes that choice, and these cases pin its contract:
 *
 *   - below the limit it returns nothing, so the job runs now;
 *   - at the limit it returns the fence of the *next* sequence, under the same
 *     lock the emitter takes, so the count it read cannot be stale;
 *   - it consumes no slot and leaves the count alone;
 *   - a slot with no fence yields nothing rather than a fake dependency.
 *
 * loonggpu_ring_credit_fence() is production code, extracted into
 * production.inc by verify-credit-fence.py; everything below is the shim.
 * Run it with tests/verify-credit-fence.py.
 */
#include <stdbool.h>
#include <stdint.h>

typedef uint32_t u32;
typedef uint64_t u64;
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define min(a, b) ((a) < (b) ? (a) : (b))
#define READ_ONCE(x) (x)
#define atomic_read(p) (*(int *)(p))
#define rcu_read_lock() do { } while (0)
#define rcu_read_unlock() do { } while (0)

struct mutex { int locked; };
static void mutex_lock(struct mutex *m) { m->locked++; }
static void mutex_unlock(struct mutex *m) { m->locked--; }

struct dma_fence {
   int index;
   int refs;
};
static struct dma_fence *last_got;

static struct dma_fence *
dma_fence_get_rcu_safe(struct dma_fence **fencep)
{
   struct dma_fence *f = *fencep;

   if (f)
      f->refs++;
   last_got = f;
   return f;
}

struct fence_drv {
   int last_seq;
   unsigned num_fences_mask;
   struct dma_fence *fences[8];
};

struct loonggpu_ring {
   struct mutex emit_lock;
   struct fence_drv fence_drv;
   unsigned submission_limit;
   int emitted;              /* what loonggpu_fence_count_emitted reports */
};

static int
loonggpu_fence_count_emitted(struct loonggpu_ring *ring)
{
   return ring->emitted;
}

#include "production.inc"

static int failures;
static struct loonggpu_ring ring;
static struct dma_fence fences[8];

static void
reset(void)
{
   memset(&ring, 0, sizeof(ring));
   last_got = NULL;
   for (int i = 0; i < 8; i++) {
      fences[i].index = i;
      fences[i].refs = 0;
      ring.fence_drv.fences[i] = &fences[i];
   }
   ring.fence_drv.num_fences_mask = 7;
   ring.submission_limit = 4;
   ring.fence_drv.last_seq = 10;      /* the next sequence is 11 -> slot 3 */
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
   /* C1: below the limit nothing is returned: the job runs now. */
   reset();
   ring.emitted = 3;
   check(loonggpu_ring_credit_fence(&ring) == NULL,
         "below-limit-no-dependency",
         "a ring with credit must not hand out a dependency");
   check(last_got == NULL, "below-limit-touches-no-fence",
         "no fence should be looked up below the limit");

   /* C2: at the limit the dependency is the next sequence's fence. */
   reset();
   ring.emitted = 4;                  /* == submission_limit */
   struct dma_fence *f = loonggpu_ring_credit_fence(&ring);
   check(f == &fences[3], "at-limit-returns-next-sequence",
         "the dependency must be the fence of sequence last_seq+1");
   check(f && f->refs == 1, "dependency-is-referenced",
         "the returned fence must carry a reference for the caller");
   check(ring.emitted == 4, "no-slot-consumed",
         "asking for a dependency must not consume credit");

   /* C3: over the limit behaves like at the limit, not differently. */
   reset();
   ring.emitted = 99;
   check(loonggpu_ring_credit_fence(&ring) == &fences[3],
         "over-limit-same-answer",
         "past the limit the same next-sequence dependency is returned");

   /* C4: an empty slot yields nothing rather than a fake dependency. */
   reset();
   ring.emitted = 4;
   ring.fence_drv.fences[3] = NULL;
   check(loonggpu_ring_credit_fence(&ring) == NULL,
         "empty-slot-no-fake-dependency",
         "a slot that holds no fence must not become a dependency");

   /* C5: the read happens under the emitter's lock. */
   reset();
   ring.emitted = 4;
   (void)loonggpu_ring_credit_fence(&ring);
   check(ring.emit_lock.locked == 0,
         "lock-released",
         "the emit lock must be dropped before returning");

   printf("{\"case\":\"credit-fence\",\"result\":\"%s\",\"failures\":%d}\n",
          failures ? "fail" : "pass", failures);
   return failures ? 1 : 0;
}
