/* SPDX-License-Identifier: MIT
 * Host shim for the fallback-timer rearm.
 *
 * loonggpu_fence_process(), its seq-validity rule, the read helper and the
 * rearm/schedule helpers are production code extracted from
 * loonggpu/loonggpu_fence.c into production.inc.  The shim supplies the
 * environment: a writeback word, a counting mod_timer, a minimal fence slot
 * array.  No DRM node, no device, no MMIO.
 *
 * Run with tests/verify-fence-rearm.py.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint32_t u32;
typedef int32_t s32;
#define unlikely(x) (x)

#define HZ 100
#define LOONGGPU_FENCE_JIFFIES_TIMEOUT (HZ / 2)
#define READ_ONCE(x) (*(volatile __typeof__(x) *)&(x))
#define WRITE_ONCE(x, v) (*(volatile __typeof__(x) *)&(x) = (v))
#define max_t(type, a, b) ((type)((a) > (b) ? (a) : (b)))
#define le32_to_cpu(x) (x)
#define msecs_to_jiffies(ms) ((ms) * HZ / 1000)
#define lockdep_is_held(l) (1)
#define rcu_dereference_protected(p, c) (p)
#define RCU_INIT_POINTER(p, v) ((p) = (v))
#define jiffies 1000UL

typedef struct { int counter; } atomic_t;

static int atomic_read(const atomic_t *v) { return v->counter; }
static void atomic_set(atomic_t *v, int i) { v->counter = i; }
static int atomic_cmpxchg(atomic_t *v, int old, int new)
{
   int prev = v->counter;

   if (prev == old)
      v->counter = new;
   return prev;
}

struct timer_list { int armed; };
static int timer_arms;

static void mod_timer(struct timer_list *timer, unsigned long expires)
{
   (void)expires;
   timer->armed = 1;
   timer_arms++;
}

struct dma_fence { int signaled; int refs; };
static int fence_signals, fence_puts;

static int dma_fence_signal(struct dma_fence *fence)
{
   fence_signals++;
   fence->signaled = 1;
   return 0;
}

static void dma_fence_put(struct dma_fence *fence)
{
   fence_puts++;
   if (fence->refs > 0)
      fence->refs--;
}

struct spinlock { int unused; };
static void spin_lock_irqsave(struct spinlock *lock, unsigned long flags)
{
   (void)lock;
   (void)flags;
}
static void spin_unlock_irqrestore(struct spinlock *lock, unsigned long flags)
{
   (void)lock;
   (void)flags;
}
typedef struct spinlock spinlock_t;

/* module parameter the schedule helper reads */
static unsigned int loonggpu_fence_timeout_ms;

struct loonggpu_fence_driver {
   uint64_t gpu_addr;
   volatile u32 *cpu_addr;
   u32 sync_seq;
   atomic_t last_seq;
   bool initialized;
   struct timer_list fallback_timer;
   unsigned num_fences_mask;
   spinlock_t lock;
   struct dma_fence **fences;
};

struct loonggpu_ring {
   struct loonggpu_fence_driver fence_drv;
};

#include "production.inc"

/* --- harness ------------------------------------------------------------ */

static int failures;

static void check(bool ok, const char *name, const char *detail)
{
   printf("{\"case\":\"%s\",\"result\":\"%s\",\"detail\":\"%s\"}\n",
          name, ok ? "pass" : "fail", detail ? detail : "");
   if (!ok)
      failures++;
}

#define SLOTS 8

static struct loonggpu_ring ring;
static struct dma_fence slot_fences[SLOTS];
static struct dma_fence *slots[SLOTS];
static u32 writeback;

static void setup(u32 last, u32 sync, bool initialized)
{
   memset(&ring, 0, sizeof(ring));
   memset(slots, 0, sizeof(slots));
   memset(slot_fences, 0, sizeof(slot_fences));
   timer_arms = 0;
   fence_signals = 0;
   fence_puts = 0;
   writeback = last;
   ring.fence_drv.cpu_addr = &writeback;
   ring.fence_drv.num_fences_mask = SLOTS - 1;
   ring.fence_drv.fences = slots;
   ring.fence_drv.initialized = initialized;
   atomic_set(&ring.fence_drv.last_seq, last);
   ring.fence_drv.sync_seq = sync;
}

static void place_fence(u32 seq)
{
   struct dma_fence *fence = &slot_fences[seq & (SLOTS - 1)];

   memset(fence, 0, sizeof(*fence));
   fence->refs = 1;
   slots[seq & (SLOTS - 1)] = fence;
}

int main(void)
{
   /* C1: a stale writeback word must not stop the observation.  This is the
    * case a lost interrupt leaves behind: watermark 10, 11 emitted, the word
    * still reads 9. */
   setup(10, 11, true);
   place_fence(11);
   writeback = 9;
   loonggpu_fence_process(&ring);
   check(timer_arms == 1, "stale-rearms",
         "a stale word re-arms the fallback timer while a fence is outstanding");
   check(fence_signals == 0 && atomic_read(&ring.fence_drv.last_seq) == 10,
         "stale-no-completion",
         "the stale word neither signals nor moves the completed prefix");

   /* C2: and the next observation, now with a valid word, completes it. */
   writeback = 11;
   loonggpu_fence_process(&ring);
   check(fence_signals == 1 && atomic_read(&ring.fence_drv.last_seq) == 11,
         "next-sample-completes",
         "the rearmed observation completes the fence when the word catches up");
   check(timer_arms == 1, "idle-does-not-arm",
         "once the emitted sequence is reached no further timer is armed");

   /* C3: a word ahead of what was emitted is also invalid - and also rearmed. */
   setup(10, 11, true);
   writeback = 12;
   loonggpu_fence_process(&ring);
   check(timer_arms == 1 && atomic_read(&ring.fence_drv.last_seq) == 10,
         "future-word",
         "a future word is not consumed, but the timer stays armed");

   /* C4: a backward word (force-completion overtaken by old DMA write). */
   setup(12, 13, true);
   writeback = 10;
   loonggpu_fence_process(&ring);
   check(timer_arms == 1 && atomic_read(&ring.fence_drv.last_seq) == 12,
         "backward-word",
         "a backward word does not move the prefix backwards and keeps observing");

   /* C5: nothing outstanding - never arm an idle ring. */
   setup(10, 10, true);
   writeback = 9;
   loonggpu_fence_process(&ring);
   check(timer_arms == 0, "idle-stale",
         "an idle ring is not re-armed by a stale word");
   writeback = 10;
   loonggpu_fence_process(&ring);
   check(timer_arms == 0, "idle-equal",
         "an idle ring is not armed by an unchanged word");

   /* C6: after fini/suspend the timer is not resurrected. */
   setup(10, 11, false);
   writeback = 9;
   loonggpu_fence_process(&ring);
   check(timer_arms == 0, "not-initialized",
         "a driver that is down does not get its timer re-armed");

   /* C7: progress without completion keeps observing. */
   setup(4, 6, true);
   place_fence(5);
   writeback = 5;
   loonggpu_fence_process(&ring);
   check(fence_signals == 1 && timer_arms == 1,
         "progress-rearms",
         "a partial completion signals its slot and keeps the observer alive");

   /* C8: u32 wrap. */
   setup(0xfffffffeu, 0xffffffffu, true);
   place_fence(0xffffffffu);
   writeback = 0xffffffffu;
   loonggpu_fence_process(&ring);
   check(fence_signals == 1 && timer_arms == 0
            && atomic_read(&ring.fence_drv.last_seq) == 0xffffffffu,
         "wrap-completes",
         "the wrap case completes the last slot and then stops observing");

   /* C9: unchanged-but-valid word with something outstanding still observes. */
   setup(10, 11, true);
   writeback = 10;
   loonggpu_fence_process(&ring);
   check(timer_arms == 1, "equal-rearms",
         "a valid but unchanged word keeps the observation alive");

   printf("{\"case\":\"fence-rearm\",\"result\":\"%s\",\"failures\":%d}\n",
          failures ? "fail" : "pass", failures);
   return failures ? 1 : 0;
}
