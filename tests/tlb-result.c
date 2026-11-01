/* SPDX-License-Identifier: MIT
 * Host shim for the TLB invalidation result.
 *
 * loonggpu_tlb_fence_work() and loonggpu_vm_tlb_flush() are production code
 * extracted from loonggpu/loonggpu_vm.c into production.inc.  The shim supplies
 * fences that carry an error, a scripted MMU flush, an allocator that can fail
 * and a workqueue that runs the worker inline.  No DRM node, no MMIO.
 *
 * Run with tests/verify-tlb-result.py.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint64_t u64;
typedef int64_t s64;

#define container_of(ptr, type, member) \
   ((type *)((char *)(ptr) - offsetof(type, member)))
#define READ_ONCE(x) (*(volatile __typeof__(x) *)&(x))
#define WRITE_ONCE(x, v) (*(volatile __typeof__(x) *)&(x) = (v))
#define GFP_KERNEL 0

struct dma_fence {
   int error;
   int signaled;
   int refs;
};

static struct dma_fence stub_fence = { 0, 1, 1 };

static struct dma_fence *dma_fence_get(struct dma_fence *f)
{
   if (f)
      f->refs++;
   return f;
}

static void dma_fence_put(struct dma_fence *f)
{
   if (f)
      f->refs--;
}

static long dma_fence_wait(struct dma_fence *f, bool intr)
{
   (void)intr;
   f->signaled = 1;
   return f->error;
}

static void dma_fence_set_error(struct dma_fence *f, int error) { f->error = error; }
static void dma_fence_signal(struct dma_fence *f) { f->signaled = 1; }
static struct dma_fence *dma_fence_get_stub(void) { return &stub_fence; }
static void dma_fence_init(struct dma_fence *f, const void *ops, void *lock,
                           unsigned context, unsigned seqno)
{
   (void)ops; (void)lock; (void)context; (void)seqno;
   f->error = 0;
   f->signaled = 0;
   f->refs = 1;
}

typedef struct { s64 counter; } atomic64_t;
static s64 atomic64_inc_return(atomic64_t *v) { return ++v->counter; }

struct work_struct { void (*fn)(struct work_struct *); int ran; };
#define INIT_WORK(w, f) do { (w)->fn = (f); (w)->ran = 0; } while (0)
static void schedule_work(struct work_struct *w)
{
   if (w->fn) {
      w->ran++;
      w->fn(w);
   }
}

typedef struct { int unused; } spinlock_t;
static void spin_lock_init(spinlock_t *l) { (void)l; }
static void spin_lock_irqsave(spinlock_t *l, unsigned long flags) { (void)l; (void)flags; }
static void spin_unlock_irqrestore(spinlock_t *l, unsigned long flags) { (void)l; (void)flags; }

#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

struct device { int unused; };
/* The page-table log the flush worker marks. */
struct tlb_op_entry {
   u64 tlb_seq;
   u64 ts_ns;
   bool flush_acked;
};
struct loonggpu_device {
   struct device *dev;
   atomic64_t tlb_flush_seq;
   u64 tlb_flushed_seq;
   unsigned long tlb_fence_context;
   /* The fence holds a reference on this; the shim models it as a counter. */
   struct drm_device *ddev;
   struct tlb_op_entry pte_op_log[4];
};

struct loonggpu_vm {
   spinlock_t tlb_lock;
   struct dma_fence *last_tlb_flush;
};

struct loonggpu_tlb_fence {
   struct dma_fence base;
   spinlock_t lock;
   struct loonggpu_device *ldev;
   /* The device reference the worker holds; the probe does not model the
    * device lifetime, so the get/put pair is counted and ignored. */
   struct drm_device *ddev;
   struct dma_fence *dependency;
   struct work_struct work;
   u64 seq;
};

struct drm_device {
   int refs;
};

static int ddev_gets, ddev_puts;

static void drm_dev_get(struct drm_device *ddev)
{
   if (!ddev)
      return;
   ddev->refs++;
   ddev_gets++;
}

static void drm_dev_put(struct drm_device *ddev)
{
   if (!ddev)
      return;
   ddev->refs--;
   ddev_puts++;
}

static const struct dma_fence_ops { int unused; } loonggpu_tlb_fence_ops;

/* module parameter the wrapper reads */
static unsigned int loonggpu_vm_tlb_fence = 1;

static int flush_error, flush_calls, alloc_fail, err_logs;

static int loonggpu_mmu_flush_all_tlb(struct loonggpu_device *ldev)
{
   (void)ldev;
   flush_calls++;
   return flush_error;
}

#define dev_err_ratelimited(dev, fmt, ...) do { (void)(dev); err_logs++; } while (0)
#define dev_info_ratelimited(dev, fmt, ...) do { (void)(dev); } while (0)
#define kmalloc(size, flags) (alloc_fail ? NULL : test_alloc(size))

static void *test_alloc(size_t size)
{
   static char pool[8][256];
   static int next;

   if (size > sizeof(pool[0]))
      return NULL;
   return pool[next++ & 7];
}

#include "production.inc"

static int failures;

static void check(bool ok, const char *name, const char *detail)
{
   printf("{\"case\":\"%s\",\"result\":\"%s\",\"detail\":\"%s\"}\n",
          name, ok ? "pass" : "fail", detail ? detail : "");
   if (!ok)
      failures++;
}

static struct loonggpu_device adev;
static struct drm_device shim_ddev;
static struct loonggpu_vm vm;

static void reset(void)
{
   memset(&adev, 0, sizeof(adev));
   memset(&vm, 0, sizeof(vm));
   flush_error = flush_calls = alloc_fail = err_logs = 0;
   loonggpu_vm_tlb_fence = 1;
   stub_fence.error = 0;
}

int main(void)
{
   struct dma_fence job, *fence;
   u64 seq;

   /* C1: a page-table job that failed is not invalidated, and the failure is
    * what the TLB fence carries. */
   reset();
   job.error = -5;   /* -EIO */
   job.signaled = 0;
   fence = &job;
   seq = loonggpu_vm_tlb_flush(&adev, &vm, &fence);
   check(flush_calls == 0 && err_logs == 1,
         "failed-job-not-flushed",
         "a failed page-table update does not trigger an invalidation");
   check(fence->error == -5 && fence->signaled,
         "error-propagated",
         "the TLB fence carries the job's error instead of a success");

   /* C2: the normal path publishes the generation and signals cleanly. */
   reset();
   job.error = 0;
   job.signaled = 0;
   fence = &job;
   seq = loonggpu_vm_tlb_flush(&adev, &vm, &fence);
   check(seq == 1 && flush_calls == 1 && adev.tlb_flushed_seq == 1,
         "success-publishes",
         "a successful invalidation publishes its generation");
   check(fence->error == 0 && vm.last_tlb_flush == fence,
         "success-fence",
         "the published fence is the one that covered the flush");

   /* C3: an allocation failure with a clean flush still works (inline). */
   reset();
   alloc_fail = 1;
   job.error = 0;
   job.signaled = 0;
   fence = &job;
   seq = loonggpu_vm_tlb_flush(&adev, &vm, &fence);
   check(seq == 1 && fence == &stub_fence && adev.tlb_flushed_seq == 1,
         "oom-inline-ok",
         "without a wrapper the invalidation runs inline and is published");

   /* C4: an allocation failure with a failing inline flush must not return a
    * generation or install a stub success. */
   reset();
   alloc_fail = 1;
   flush_error = -110;   /* -ETIMEDOUT */
   job.error = 0;
   job.signaled = 0;
   fence = &job;
   seq = loonggpu_vm_tlb_flush(&adev, &vm, &fence);
   check(seq == 0 && fence == &job && adev.tlb_flushed_seq == 0 && err_logs == 1,
         "oom-flush-failure",
         "a failed inline flush claims no generation and leaves the job fence");

   /* C5: an allocation failure with a failed job propagates that error and
    * does not flush. */
   reset();
   alloc_fail = 1;
   job.error = -125;   /* -ECANCELED */
   job.signaled = 0;
   fence = &job;
   seq = loonggpu_vm_tlb_flush(&adev, &vm, &fence);
   check(seq == 0 && flush_calls == 0 && fence == &job && err_logs == 1,
         "oom-failed-job",
         "no invalidation is claimed for a job that failed");

   /* C6: with the mechanism off, nothing happens at all. */
   reset();
   loonggpu_vm_tlb_fence = 0;
   job.error = 0;
   fence = &job;
   seq = loonggpu_vm_tlb_flush(&adev, &vm, &fence);
   check(seq == 0 && flush_calls == 0 && fence == &job,
         "mechanism-off",
         "the switch-off path is untouched");

   /*
    * C7: the published generation is a maximum, not a completion prefix.
    *
    * Two updates claim generations 1 and 2.  The flush for generation 2 runs
    * first, so the maximum becomes 2 while generation 1's own invalidation has
    * not run.  The exact per-entry answer must stay false for generation 1 -
    * that is the flag the fault dump has to read - and the maximum must not be
    * presented as an acknowledgement of it.
    */
   reset();
   loonggpu_vm_tlb_fence = 1;
   adev.pte_op_log[0].tlb_seq = 1;
   adev.pte_op_log[0].ts_ns = 1;
   adev.pte_op_log[0].flush_acked = false;
   adev.pte_op_log[1].tlb_seq = 2;
   adev.pte_op_log[1].ts_ns = 1;
   adev.pte_op_log[1].flush_acked = false;
   {
      /* A fence for generation 2, run through the worker directly. */
      struct loonggpu_tlb_fence probe = { 0 };

      probe.ldev = &adev;
      probe.seq = 2;
      loonggpu_tlb_fence_work(&probe.work);
   }
   check(adev.pte_op_log[1].flush_acked,
         "own-generation-marked",
         "the flush marks the log entry of the generation it covered");
   check(!adev.pte_op_log[0].flush_acked && adev.tlb_flushed_seq == 2,
         "max-is-not-a-prefix",
         "an earlier generation is NOT acknowledged just because a later flush "
         "lifted the maximum");

   printf("{\"case\":\"tlb-result\",\"result\":\"%s\",\"failures\":%d}\n",
          failures ? "fail" : "pass", failures);
   return failures ? 1 : 0;
}
