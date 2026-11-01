/* SPDX-License-Identifier: MIT
 * Host shim for the freed-mapping clear path.
 *
 * Production functions extracted into production.inc by
 * tests/verify-va-clear-retry.py:
 *
 *   loonggpu_vm_clear_one_freed()        (static, loonggpu/loonggpu_vm.c)
 *   loonggpu_vm_clear_freed_published()  (loonggpu/loonggpu_vm.c)
 *   loonggpu_vm_clear_freed()            (loonggpu/loonggpu_vm.c)
 *   loonggpu_vm_verify_parameters()      (static, loonggpu/loonggpu_vm.c)
 *   loonggpu_vm_verify_unmap_address()   (static, loonggpu/loonggpu_vm.c)
 *
 * Everything else - the ring, the page table job, the fence, the device - is
 * supplied here, so the shim can script a clear that fails and watch what the
 * queue does.  No DRM node, no device, no MMIO.
 *
 * Run with tests/verify-va-clear-retry.py.
 */
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t u8;
typedef uint32_t u32;
typedef int32_t s32;
typedef uint64_t u64;
typedef uint64_t dma_addr_t;

/* ---- the page geometry the driver was built with ---------------------- */
#define LOONGGPU_GPU_PAGE_SHIFT 12
#define LOONGGPU_GPU_PAGE_SIZE (1u << LOONGGPU_GPU_PAGE_SHIFT)
#define LOONGGPU_GPU_PAGE_MASK (LOONGGPU_GPU_PAGE_SIZE - 1)

#define unlikely(x) (x)
#define WRITE_ONCE(x, v) ((x) = (v))
#define READ_ONCE(x) (x)
#define kfree(p) free(p)
#define check_add_overflow(a, b, d) __builtin_add_overflow(a, b, d)

/* ---- minimal list ------------------------------------------------ */
struct list_head {
   struct list_head *next, *prev;
};

#define INIT_LIST_HEAD(ptr) do { (ptr)->next = (ptr); (ptr)->prev = (ptr); } while (0)

static void harness_list_add(struct list_head *n, struct list_head *head)
{
   n->next = head->next;
   n->prev = head;
   head->next->prev = n;
   head->next = n;
}

static void harness_list_add_tail(struct list_head *n, struct list_head *head)
{
   n->prev = head->prev;
   n->next = head;
   head->prev->next = n;
   head->prev = n;
}

static void harness_list_del(struct list_head *e)
{
   /* A double list_del is a real bug in the driver: make it loud here. */
   if (!e->next || !e->prev) {
      fprintf(stderr, "harness: double list_del\n");
      abort();
   }
   e->next->prev = e->prev;
   e->prev->next = e->next;
   e->next = e->prev = NULL;
}

static int harness_list_empty(const struct list_head *h)
{
   return h->next == h;
}

#define list_empty(h) harness_list_empty(h)
#define list_del(e) harness_list_del(e)
#define list_add(n, h) harness_list_add(n, h)
#define list_first_entry(ptr, type, member) \
   ((type *)((char *)((ptr)->next) - offsetof(type, member)))

/* ---- the pieces of the driver the clear touches ---------------------- */
struct device { int unused; };

struct loonggpu_bo {
   u64 size;
};

struct loonggpu_bo_va {
   int unused;
};

struct loonggpu_bo_va_mapping {
   struct list_head list;
   u64 start;
   u64 last;
   u64 offset;
   u64 flags;
   struct loonggpu_bo_va *bo_va;
   unsigned int gate_fence_count;
   struct dma_fence **gate_fences;
};

/* The clear publishes a generation, so the shim records what it published. */
enum loonggpu_pt_op {
   LOONGGPU_PT_OP_WRITE = 0,
   LOONGGPU_PT_OP_CLEAR,
   LOONGGPU_PT_OP_RELOCATE,
   LOONGGPU_PT_OP_CPU_UPDATE,
   LOONGGPU_PT_OP_MOVE,
   LOONGGPU_PT_OP_RESET,
   LOONGGPU_PT_OP_MAX,
};

struct loonggpu_vm {
   struct list_head freed;
   int clear_error;
   unsigned int pasid;
};

static unsigned publish_calls;
static int last_publish_op = -1;

static u64 loonggpu_vm_pt_publish(struct loonggpu_vm *vm, enum loonggpu_pt_op op)
{
   (void)vm;
   publish_calls++;
   last_publish_op = (int)op;
   return publish_calls;
}


struct loonggpu_device {
   struct device *dev;
   struct {
      u64 max_pfn;
   } vm_manager;
};

struct dma_fence {
   int seq;
   int refs;
   int signaled;
};

/* ---- scripted environment --------------------------------------- */
int loonggpu_vm_skip_clear_freed;
unsigned int loonggpu_vm_clear_grace_us;

static int cannot_submit;
static int update_calls;
static int update_fail_at = -1;      /* 0-based index of the clear that fails */
static int update_error = -12;       /* -ENOMEM */
static u64 published_start[8];
static u64 published_last[8];
static int published_count;
static int freed_count;
static u64 freed_start[8];
static int note_inflight_calls, note_cleared_calls;
static int sleep_calls;
static int info_messages, error_messages;
static unsigned int last_gate_count;
static int last_gate_seq[8];
static int gate_puts;
static int fence_seq;
static int fences_live;

static bool loonggpu_device_cannot_submit(struct loonggpu_device *adev)
{
   (void)adev;
   return cannot_submit != 0;
}

static u64 loonggpu_bo_size(struct loonggpu_bo *bo)
{
   return bo ? bo->size : 0;
}

static struct dma_fence *fence_new(void)
{
   struct dma_fence *f = calloc(1, sizeof(*f));

   if (!f) {
      fprintf(stderr, "harness: out of memory\n");
      abort();
   }
   f->seq = ++fence_seq;
   f->refs = 1;
   fences_live++;
   return f;
}

static void dma_fence_put(struct dma_fence *f)
{
   if (!f)
      return;
   if (--f->refs == 0) {
      fences_live--;
      free(f);
   }
}

static void loonggpu_vm_note_inflight(struct loonggpu_device *ldev,
                                      struct loonggpu_vm *vm,
                                      u64 start, u64 last)
{
   (void)ldev; (void)vm; (void)start; (void)last;
   note_inflight_calls++;
}

static void loonggpu_vm_note_cleared(struct loonggpu_vm *vm, u64 start, u64 last)
{
   (void)vm; (void)start; (void)last;
   note_cleared_calls++;
}

static void loonggpu_vm_free_mapping(struct loonggpu_device *ldev,
                                     struct loonggpu_vm *vm,
                                     struct loonggpu_bo_va_mapping *mapping,
                                     struct dma_fence *fence)
{
   unsigned int i;

   (void)ldev; (void)vm; (void)fence;
   for (i = 0; i < mapping->gate_fence_count; i++) {
      gate_puts++;
      dma_fence_put(mapping->gate_fences[i]);
   }
   kfree(mapping->gate_fences);
   if (freed_count < 8)
      freed_start[freed_count] = mapping->start;
   freed_count++;
   free(mapping);
}

static void usleep_range(unsigned long lo, unsigned long hi)
{
   (void)lo; (void)hi;
   sleep_calls++;
}

#define dev_info_ratelimited(dev, fmt, ...) do { (void)(dev); info_messages++; } while (0)
#define dev_err_ratelimited(dev, fmt, ...) do { (void)(dev); error_messages++; } while (0)
#define dev_dbg(dev, fmt, ...) do { (void)(dev); } while (0)

/*
 * The page-table clear.  It publishes one fence per successful call and takes
 * over the caller's fence the way production does (put, then store), and it
 * answers an error for the call index @update_fail_at without touching the
 * caller's fence - exactly the contract loonggpu_vm_clear_one_freed() relies
 * on.
 */
static int loonggpu_vm_bo_update_mapping(struct loonggpu_device *ldev,
                                         struct dma_fence *exclusive,
                                         struct dma_fence **gate,
                                         unsigned int gate_count,
                                         dma_addr_t *pages_addr,
                                         struct loonggpu_vm *vm,
                                         u64 start, u64 last,
                                         u64 flags, u64 addr,
                                         struct dma_fence **fence)
{
   int index = update_calls++;
   struct dma_fence *f;
   unsigned int i;

   (void)ldev; (void)exclusive; (void)pages_addr; (void)vm;
   (void)flags; (void)addr;

   /* The clear must carry the submissions it may not overtake. */
   last_gate_count = gate_count;
   for (i = 0; i < gate_count; i++)
      if (gate && gate[i])
         last_gate_seq[i] = gate[i]->seq;

   if (index == update_fail_at)
      return update_error;

   if (published_count < 8) {
      published_start[published_count] = start;
      published_last[published_count] = last;
   }
   published_count++;

   f = fence_new();
   if (fence) {
      dma_fence_put(*fence);
      *fence = f;
   } else {
      dma_fence_put(f);
   }
   return 0;
}

int loonggpu_vm_clear_freed(struct loonggpu_device *ldev,
                            struct loonggpu_vm *vm,
                            struct dma_fence **fence);

#include "production.inc"

/* ---- assertions -------------------------------------------------- */
static int failures;

static void check(bool ok, const char *name, const char *detail)
{
   printf("{\"case\":\"%s\",\"result\":\"%s\",\"detail\":\"%s\"}\n",
          name, ok ? "pass" : "fail", detail ? detail : "");
   if (!ok)
      failures++;
}

static struct loonggpu_device adev;
static struct loonggpu_vm vm;
static struct loonggpu_bo_va bo_va;

static struct loonggpu_bo_va_mapping *mapping_new(u64 start, u64 last)
{
   struct loonggpu_bo_va_mapping *m = calloc(1, sizeof(*m));

   if (!m) {
      fprintf(stderr, "harness: out of memory\n");
      abort();
   }
   m->start = start;
   m->last = last;
   m->bo_va = &bo_va;
   return m;
}

static void reset(void)
{
   struct loonggpu_bo_va_mapping *m, *tmp;

   if (!vm.freed.next || !vm.freed.prev)
      INIT_LIST_HEAD(&vm.freed);
   for (m = (struct loonggpu_bo_va_mapping *)vm.freed.next;
        m != (struct loonggpu_bo_va_mapping *)&vm.freed; m = tmp) {
      tmp = (struct loonggpu_bo_va_mapping *)m->list.next;
      free(m);
   }
   INIT_LIST_HEAD(&vm.freed);
   memset(&adev, 0, sizeof(adev));
   adev.vm_manager.max_pfn = 0x100000;   /* 4 GiB of VA in 4 KiB pages */
   vm.clear_error = 0;
   vm.pasid = 7;

   cannot_submit = 0;
   update_calls = 0;
   update_fail_at = -1;
   update_error = -12;
   published_count = 0;
   freed_count = 0;
   note_inflight_calls = note_cleared_calls = 0;
   sleep_calls = 0;
   info_messages = error_messages = 0;
   fence_seq = 0;
   loonggpu_vm_skip_clear_freed = 0;
   loonggpu_vm_clear_grace_us = 0;
   last_gate_count = 0;
   memset(last_gate_seq, 0, sizeof(last_gate_seq));
   gate_puts = 0;
}

static int queue_len(void)
{
   struct list_head *p;
   int n = 0;

   for (p = vm.freed.next; p != &vm.freed; p = p->next)
      n++;
   return n;
}

static u64 queue_head_start(void)
{
   struct loonggpu_bo_va_mapping *m;

   if (!vm.freed.next || vm.freed.next == &vm.freed)
      return 0;
   m = (struct loonggpu_bo_va_mapping *)vm.freed.next;
   return m->start;
}

/* Three queued mappings, pages 0x10, 0x20 and 0x30. */
static void queue_three(void)
{
   static const u64 pages[3] = { 0x10, 0x20, 0x30 };
   int i;

   for (i = 0; i < 3; i++)
      harness_list_add_tail(&mapping_new(pages[i], pages[i] + 1)->list,
                            &vm.freed);
}

int main(void)
{
   struct dma_fence *fence;
   int r;

   reset();
   /* C1: a healthy drain publishes every entry once, in queue order. */
   queue_three();
   fence = NULL;
   r = loonggpu_vm_clear_freed(&adev, &vm, &fence);
   check(r == 0 && queue_len() == 0, "drains", "every queued mapping leaves the queue");
   check(update_calls == 3 && freed_count == 3,
         "published-once", "one clear and one free per mapping");
   check(published_start[0] == 0x10 && published_start[1] == 0x20 &&
         published_start[2] == 0x30,
         "queue-order", "clears are published in queue order");
   check(fence && fence->seq == 3, "prefix-fence",
         "the returned fence is the last published clear");
   check(vm.clear_error == 0, "no-error-latch", "a drained queue clears the latch");
   check(publish_calls == 3 && last_publish_op == LOONGGPU_PT_OP_CLEAR,
         "clear-publishes",
         "every published clear advances the generation, and it says CLEAR");
   dma_fence_put(fence);
   check(fences_live == 0, "no-fence-leak", "no fence outlives the call");

   /* C2: the first clear fails - the record must stay queued, at the head,
    * and the caller's fence must not be replaced by nothing. */
   reset();
   queue_three();
   update_fail_at = 0;
   fence = NULL;
   r = loonggpu_vm_clear_freed(&adev, &vm, &fence);
   check(r == -12, "error-returned", "the clear error reaches the caller");
   check(queue_len() == 3 && queue_head_start() == 0x10,
         "record-kept", "a failed clear keeps its record at the queue head");
   check(freed_count == 0 && update_calls == 1, "no-free",
         "a failed clear neither frees the record nor publishes anything");
   check(fence == NULL, "caller-fence-untouched",
         "nothing was published, so the caller's fence is unchanged");
   check(vm.clear_error == -12, "latch-set",
         "the failure is recorded on the VM");
   check(error_messages == 1, "reported-once", "the failure is reported once");
   check(fences_live == 0, "no-fence-leak", "the failed clear leaks no fence");

   /* C3: the second clear fails - the first one is published, the remaining
    * two stay queued and the returned fence covers the published prefix. */
   reset();
   queue_three();
   update_fail_at = 1;
   fence = NULL;
   r = loonggpu_vm_clear_freed(&adev, &vm, &fence);
   check(r == -12 && queue_len() == 2 && queue_head_start() == 0x20,
         "middle-failure", "only the failed range and what follows stay queued");
   check(freed_count == 1 && freed_start[0] == 0x10,
         "prefix-freed", "the published mapping is the only one freed");
   check(fence && fence->seq == 1, "prefix-fence",
         "the returned fence is the published clear, not the dropped previous one");
   dma_fence_put(fence);
   check(fences_live == 0, "no-fence-leak", "no fence outlives the failed call");

   /* C4: the retry publishes the rest, exactly once each - the published
    * range is not cleared again and the failed one is not forgotten. */
   update_fail_at = -1;
   fence = NULL;
   r = loonggpu_vm_clear_freed(&adev, &vm, &fence);
   check(r == 0 && queue_len() == 0, "retry-drains",
         "the retry finishes the queue");
   check(update_calls == 4 && published_count == 3 && freed_count == 3,
         "no-repeat",
         "three published clears plus the failed attempt: nothing is published twice");
   check(published_start[1] == 0x20 && published_start[2] == 0x30,
         "retry-from-head", "the retry starts at the failed range");
   dma_fence_put(fence);

   /* C5: a device that cannot submit defers, and the caller that needs a
    * published clear is told so instead of being told 0. */
   reset();
   queue_three();
   cannot_submit = 1;
   fence = NULL;
   r = loonggpu_vm_clear_freed(&adev, &vm, &fence);
   check(r == 0 && queue_len() == 3 && update_calls == 0,
         "defer-keeps-queue", "a device that cannot submit keeps the queue");
   check(info_messages == 1, "says-once", "the deferral is reported once");
   r = loonggpu_vm_clear_freed_published(&adev, &vm, &fence);
   check(r == -11 && queue_len() == 3 && update_calls == 0,
         "published-says-pending",
         "-EAGAIN says postponed, and nothing was removed");
   cannot_submit = 0;
   r = loonggpu_vm_clear_freed_published(&adev, &vm, &fence);
   check(r == 0 && queue_len() == 0, "published-after-recovery",
         "once the device can submit again the wrapper drains the queue");
   dma_fence_put(fence);

   /* C6: an empty queue needs no publication at all. */
   reset();
   cannot_submit = 1;
   fence = NULL;
   r = loonggpu_vm_clear_freed_published(&adev, &vm, &fence);
   check(r == 0 && update_calls == 0 && info_messages == 0,
         "empty-queue", "an empty queue is already published");

   /* C7: the debug knob still discards deliberately. */
   reset();
   queue_three();
   loonggpu_vm_skip_clear_freed = 1;
   r = loonggpu_vm_clear_freed(&adev, &vm, NULL);
   check(r == 0 && queue_len() == 0 && update_calls == 0 && freed_count == 3,
         "skip-knob", "the debug knob drops the clear and the record on purpose");

   /* C8: one grace per call, not one per mapping. */
   reset();
   queue_three();
   loonggpu_vm_clear_grace_us = 50;
   r = loonggpu_vm_clear_freed(&adev, &vm, NULL);
   check(r == 0 && sleep_calls == 1 && queue_len() == 0,
         "grace-once", "the grace delay runs once per call");

   /* C9: the counter pair that proves nothing was lost: the clear and the
    * diagnostic note always see the same range. */
   reset();
   queue_three();
   r = loonggpu_vm_clear_freed(&adev, &vm, NULL);
   check(r == 0 && note_inflight_calls == 3 && note_cleared_calls == 3,
         "notes-per-clear", "each published clear is noted exactly once");

   /* C10-C16: the per-operation range contract. */
   reset();
   check(loonggpu_vm_verify_parameters(&adev, NULL, 0x2000, 0, 0x1000) == 0,
         "params-valid", "an aligned, non-zero, in-range request passes");
   check(loonggpu_vm_verify_parameters(&adev, NULL, 0x2000, 0, 0) == -22,
         "params-size-zero", "size 0 is rejected, not turned into start-1");
   check(loonggpu_vm_verify_parameters(&adev, NULL, 0x2000, 0, 0x1800) == -22,
         "params-size-unaligned", "an unaligned size is rejected");
   check(loonggpu_vm_verify_parameters(&adev, NULL, 0x2800, 0, 0x1000) == -22,
         "params-addr-unaligned", "an unaligned address is rejected");
   check(loonggpu_vm_verify_parameters(&adev, NULL, ~0ULL - 0xfff, 0, 0x2000) == -22,
         "params-wrap", "a range that wraps the address space is rejected");
   check(loonggpu_vm_verify_parameters(&adev, NULL,
                                       (adev.vm_manager.max_pfn - 1) << 12, 0,
                                       0x1000) == 0,
         "params-last-page", "the last page of the device VA space is allowed");
   check(loonggpu_vm_verify_parameters(&adev, NULL,
                                       adev.vm_manager.max_pfn << 12, 0,
                                       0x1000) == -22,
         "params-beyond-limit", "a range past the device VA limit is rejected");

   /* C17: UNMAP keeps its size-0 form but needs an aligned address. */
   check(loonggpu_vm_verify_unmap_address(&adev, 0x3000) == 0,
         "unmap-aligned", "an aligned unmap address passes");
   check(loonggpu_vm_verify_unmap_address(&adev, 0x3800) == -22,
         "unmap-unaligned", "an unaligned unmap address is rejected");
   check(loonggpu_vm_verify_unmap_address(&adev,
                                          adev.vm_manager.max_pfn << 12) == -22,
         "unmap-beyond-limit", "an unmap past the device VA limit is rejected");

   /*
    * A clear must carry the submissions that were in flight when the mapping
    * was unmapped.  These cases hand it captured fences and check that they
    * reach the page-table job and are released exactly once.
    */
   reset();
   {
      struct loonggpu_bo_va_mapping *m = mapping_new(0x40, 0x41);
      struct dma_fence *g[2];
      int seq0, seq1;

      g[0] = fence_new();
      g[1] = fence_new();
      seq0 = g[0]->seq;
      seq1 = g[1]->seq;
      m->gate_fences = calloc(2, sizeof(*m->gate_fences));
      m->gate_fences[0] = g[0];
      m->gate_fences[1] = g[1];
      m->gate_fence_count = 2;
      harness_list_add_tail(&m->list, &vm.freed);
      r = loonggpu_vm_clear_freed(&adev, &vm, NULL);
      check(r == 0 && published_count == 1 && queue_len() == 0,
            "clears-with-gate", "the clear is published");
      check(last_gate_count == 2 && last_gate_seq[0] == seq0 &&
            last_gate_seq[1] == seq1,
            "gate-reaches-job", "the page-table job carries both fences");
      check(gate_puts == 2 && fences_live == 0,
            "gate-released-once", "the captured references are dropped exactly once");
   }

   reset();
   {
      struct loonggpu_bo_va_mapping *m = mapping_new(0x50, 0x51);

      harness_list_add_tail(&m->list, &vm.freed);
      r = loonggpu_vm_clear_freed(&adev, &vm, NULL);
      check(r == 0 && published_count == 1 && last_gate_count == 0,
            "no-gate-plain-clear",
            "a mapping with nothing in flight is cleared ungated");
   }

   reset();
   {
      struct loonggpu_bo_va_mapping *m = mapping_new(0x60, 0x61);
      struct dma_fence *g[1];

      g[0] = fence_new();
      m->gate_fences = calloc(1, sizeof(*m->gate_fences));
      m->gate_fences[0] = g[0];
      m->gate_fence_count = 1;
      harness_list_add_tail(&m->list, &vm.freed);
      cannot_submit = 1;
      r = loonggpu_vm_clear_freed(&adev, &vm, NULL);
      check(r == 0 && published_count == 0 && queue_len() == 1 &&
            fences_live == 1 && gate_puts == 0,
            "dead-device-keeps-gate",
            "a postponed clear keeps both the record and its fences");
   }

   printf("{\"case\":\"va-clear-retry\",\"result\":\"%s\",\"failures\":%d}\n",
          failures ? "fail" : "pass", failures);
   return failures ? 1 : 0;
}
