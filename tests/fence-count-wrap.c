/*
 * The hardware sequence is 32-bit and wraps; the number of fences the ring has
 * emitted must stay right across that wrap.
 *
 * loonggpu_fence_count_emitted() computes
 *
 *     0x100000000 - last_seq + sync_seq        (in 64 bits)
 *
 * and then truncates.  A plain "sync_seq - last_seq" in 32 bits gives the same
 * answer everywhere except across the wrap: at last_seq == 0xffffffff with one
 * fence emitted the naive form says 0 and the ring believes it has credit it
 * does not have.
 *
 * loonggpu_fence_count_emitted() is production code, extracted into
 * production.inc by verify-fence-count-wrap.py; everything below is the shim.
 * Run it with tests/verify-fence-count-wrap.py.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint32_t u32;
typedef uint64_t u64;

#define READ_ONCE(x) (x)
#define atomic_read(p) (*(int *)(p))
#define lower_32_bits(v) ((u32)((u64)(v) & 0xffffffffu))

struct fence_drv {
   int last_seq;
   u32 sync_seq;
};

struct loonggpu_ring {
   struct fence_drv fence_drv;
};

static int process_calls;

static void
loonggpu_fence_process(struct loonggpu_ring *ring)
{
   (void)ring;
   process_calls++;
}

#include "production.inc"

static int failures;
static struct loonggpu_ring ring;

static void
check(bool ok, const char *name, const char *detail)
{
   if (!ok) {
      printf("  FAIL %s: %s\n", name, detail);
      failures++;
   }
}

static void
set(u32 last, u32 sync)
{
   ring.fence_drv.last_seq = (int)last;
   ring.fence_drv.sync_seq = sync;
   process_calls = 0;
}

int
main(void)
{
   /* C1: nothing in flight.  The u64 form makes this zero without wrapping. */
   set(0, 0);
   check(loonggpu_fence_count_emitted(&ring) == 0,
         "empty-ring-counts-zero",
         "last == sync must count zero, not 0x100000000 truncated by accident");

   /* C2: ordinary progress. */
   set(100, 104);
   check(loonggpu_fence_count_emitted(&ring) == 4,
         "ordinary-progress", "four fences between 100 and 104");

   /* C3: one fence past 0xffffffff: the naive 32-bit form says zero. */
   set(0xffffffffu, 0);
   check(loonggpu_fence_count_emitted(&ring) == 1,
         "wrap-one-fence",
         "one fence emitted across the wrap must count one, not zero");

   /* C4: two past the wrap. */
   set(0xfffffffeu, 1);
   check(loonggpu_fence_count_emitted(&ring) == 3,
         "wrap-three-fences", "0xfffffffe -> 1 is three fences");

   /* C5: the ring is asked to advance before counting. */
   set(10, 11);
   (void)loonggpu_fence_count_emitted(&ring);
   check(process_calls == 1, "counting-processes-first",
         "the count must observe completions before reporting credit");

   printf("{\"case\":\"fence-count-wrap\",\"result\":\"%s\",\"failures\":%d}\n",
          failures ? "fail" : "pass", failures);
   return failures ? 1 : 0;
}
