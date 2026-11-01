/* SPDX-License-Identifier: MIT
 * Host shim for the moved-BO unwind and the PDE dependency path.
 *
 * loonggpu_vm_handle_moved() and loonggpu_vm_wait_pd() are production code
 * extracted from loonggpu/loonggpu_vm.c into production.inc.  The shim supplies
 * a real doubly-linked list, counting reservation locks and a scripted
 * loonggpu_vm_bo_update().  No DRM node, no device, no MMIO.
 *
 * Run with tests/verify-vm-moved-locks.py.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint64_t u64;

/* --- kernel list, trimmed to what the functions use -------------------- */
struct list_head {
   struct list_head *next, *prev;
};

#define container_of(ptr, type, member) \
   ((type *)((char *)(ptr) - offsetof(type, member)))
#define list_entry(ptr, type, member) container_of(ptr, type, member)
#define list_for_each_entry_safe(pos, n, head, member)                     \
   for (pos = list_entry((head)->next, __typeof__(*pos), member),           \
       n = list_entry(pos->member.next, __typeof__(*pos), member);          \
        &pos->member != (head);                                             \
        pos = n, n = list_entry(n->member.next, __typeof__(*n), member))
#define list_empty(head) ((head)->next == (head))

static void INIT_LIST_HEAD(struct list_head *list)
{
   list->next = list;
   list->prev = list;
}

static void __list_add(struct list_head *new, struct list_head *prev,
                       struct list_head *next)
{
   next->prev = new;
   new->next = next;
   new->prev = prev;
   prev->next = new;
}

static void list_add_tail(struct list_head *new, struct list_head *head)
{
   __list_add(new, head->prev, head);
}

static void list_splice(struct list_head *list, struct list_head *head)
{
   struct list_head *first, *last;

   if (list_empty(list))
      return;
   first = list->next;
   last = list->prev;
   first->prev = head;
   head->next->prev = last;
   last->next = head->next;
   head->next = first;
}

static void list_splice_init(struct list_head *list, struct list_head *head)
{
   list_splice(list, head);
   INIT_LIST_HEAD(list);
}

/* --- environment -------------------------------------------------------- */

typedef struct { int held; int id; } lg_dma_resv_t;

struct loonggpu_bo {
   lg_dma_resv_t resv;
};

struct loonggpu_vm_bo_base {
   struct loonggpu_bo *bo;
   struct list_head vm_status;
};

struct loonggpu_bo_va {
   struct loonggpu_vm_bo_base base;
};

typedef struct { int unused; } spinlock_t;

struct loonggpu_vm_pt {
   struct loonggpu_vm_bo_base base;
};

struct loonggpu_vm {
   struct list_head moved;
   spinlock_t moved_lock;
   struct loonggpu_vm_pt root;
};

struct loonggpu_device { int unused; };
struct loonggpu_sync { int unused; };

static void spin_lock(spinlock_t *lock) { (void)lock; }
static void spin_unlock(spinlock_t *lock) { (void)lock; }

static bool loonggpu_vm_debug;

static lg_dma_resv_t *to_dma_resv(struct loonggpu_bo *bo) { return &bo->resv; }

static int trylock_fail_for = -1;      /* resv id whose trylock fails */
static int trylock_calls, unlock_calls;
static int unlocked_ids[16];
static int update_fail_index = -1;     /* 0-based call index that fails */
static int update_calls;
static int last_clear = -1;

static int lg_dma_resv_trylock(lg_dma_resv_t *resv)
{
   trylock_calls++;
   if (resv->id == trylock_fail_for)
      return 0;
   resv->held++;
   return 1;
}

static void lg_dma_resv_unlock(lg_dma_resv_t *resv)
{
   unlock_calls++;
   if (unlock_calls <= 16)
      unlocked_ids[unlock_calls - 1] = resv->id;
   resv->held--;
}

static int loonggpu_vm_bo_update(struct loonggpu_device *adev,
                                 struct loonggpu_bo_va *bo_va, bool clear)
{
   (void)adev;
   (void)bo_va;
   last_clear = clear ? 1 : 0;
   if (update_calls++ == update_fail_index)
      return -5;
   return 0;
}

/* --- sync helpers used by loonggpu_vm_wait_pd --------------------------- */
static int sync_create_calls, sync_free_calls, sync_wait_calls;
static int sync_resv_error;

static void loonggpu_sync_create(struct loonggpu_sync *sync) { sync_create_calls++; (void)sync; }
static void loonggpu_sync_free(struct loonggpu_sync *sync) { sync_free_calls++; (void)sync; }
static int loonggpu_sync_resv(struct loonggpu_device *adev, struct loonggpu_sync *sync,
                              lg_dma_resv_t *resv, int mode, void *owner, bool ignore)
{
   (void)adev; (void)sync; (void)resv; (void)mode; (void)owner; (void)ignore;
   return sync_resv_error;
}
static int loonggpu_sync_wait(struct loonggpu_sync *sync, bool wait)
{
   (void)sync; (void)wait;
   sync_wait_calls++;
   return 0;
}

#define LOONGGPU_SYNC_ALWAYS 0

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

static struct loonggpu_device adev;
static struct loonggpu_vm vm;
static struct loonggpu_bo root_bo;

static void reset(void)
{
   memset(&vm, 0, sizeof(vm));
   INIT_LIST_HEAD(&vm.moved);
   /* The page-table functions always resolve the root reservation; give them
    * one instead of a NULL BO. */
   root_bo.resv.id = 0;
   root_bo.resv.held = 0;
   vm.root.base.bo = &root_bo;
   trylock_calls = unlock_calls = update_calls = 0;
   trylock_fail_for = -1;
   update_fail_index = -1;
   last_clear = -1;
   memset(unlocked_ids, -1, sizeof(unlocked_ids));
   sync_create_calls = sync_free_calls = sync_wait_calls = 0;
   sync_resv_error = 0;
}

static void queue_bo(struct loonggpu_bo_va *bo_va, struct loonggpu_bo *bo, int id)
{
   bo->resv.id = id;
   bo->resv.held = 0;
   bo_va->base.bo = bo;
   INIT_LIST_HEAD(&bo_va->base.vm_status);
   list_add_tail(&bo_va->base.vm_status, &vm.moved);
}

int main(void)
{
   struct loonggpu_bo_va a, b;
   struct loonggpu_bo bo_a, bo_b;
   int r, i, moved_count;

   /* C1: a reserved non-root BO is updated and released once. */
   reset();
   queue_bo(&a, &bo_a, 1);
   r = loonggpu_vm_handle_moved(&adev, &vm);
   check(r == 0 && unlock_calls == 1 && bo_a.resv.held == 0,
         "reserved-released", "the trylock is given back after the update");
   check(last_clear == 0, "clear-false",
         "a BO this call reserved is not cleared in the page tables");

   /* C2: the update fails - and the lock still comes back. */
   reset();
   queue_bo(&a, &bo_a, 1);
   update_fail_index = 0;
   r = loonggpu_vm_handle_moved(&adev, &vm);
   check(r == -5, "error-propagates", "the update error is returned");
   check(unlock_calls == 1 && bo_a.resv.held == 0, "no-lock-leak",
         "the error path releases the reservation this call took");
   moved_count = 0;
   for (struct list_head *p = vm.moved.next; p != &vm.moved; p = p->next)
      moved_count++;
   check(moved_count == 1, "moved-restored",
         "the BO is put back on the moved list for the next attempt");

   /* C3: the root BO is never locked and never cleared. */
   reset();
   root_bo.resv.id = 0;
   vm.root.base.bo = &root_bo;
   queue_bo(&a, &root_bo, 0);
   r = loonggpu_vm_handle_moved(&adev, &vm);
   check(r == 0 && trylock_calls == 0 && unlock_calls == 0,
         "root-not-locked", "the per-VM root BO is not trylocked");
   check(last_clear == 0, "root-not-cleared", "and it is not cleared");

   /* C4: somebody else holds the BO - no lock, and the PTEs are cleared. */
   reset();
   queue_bo(&a, &bo_a, 1);
   trylock_fail_for = 1;
   r = loonggpu_vm_handle_moved(&adev, &vm);
   check(r == 0 && unlock_calls == 0 && bo_a.resv.held == 0,
         "contended-unlocked", "a BO this call did not lock is not unlocked");
   check(last_clear == 1, "contended-clears",
         "a BO somebody else is using has its PTEs cleared");

   /* C5: two BOs, the second update fails - both locks come back. */
   reset();
   queue_bo(&a, &bo_a, 1);
   queue_bo(&b, &bo_b, 2);
   update_fail_index = 1;
   r = loonggpu_vm_handle_moved(&adev, &vm);
   check(r == -5 && unlock_calls == 2 && bo_a.resv.held == 0 && bo_b.resv.held == 0,
         "two-bo-unwind", "each reserved BO is released exactly once");

   /* C6: the root reservation is never among the unlocks. */
   for (i = 0; i < unlock_calls && i < 16; i++)
      if (unlocked_ids[i] == 0)
         break;
   check(i == unlock_calls || unlock_calls == 0, "root-never-unlocked",
         "no path unlocks the root BO's reservation");

   /* C7: wait_pd propagates a dependency-collection error instead of waiting
    * on whatever happened to be collected. */
   reset();
   root_bo.resv.id = 0;
   vm.root.base.bo = &root_bo;   /* wait_pd resolves the root reservation */
   sync_resv_error = -12;
   r = loonggpu_vm_wait_pd(&adev, &vm, NULL);
   check(r == -12 && sync_wait_calls == 0 && sync_free_calls == 1,
         "wait-pd-propagates",
         "a failed dependency collection returns the error and waits on nothing");

   reset();
   r = loonggpu_vm_wait_pd(&adev, &vm, NULL);
   check(r == 0 && sync_wait_calls == 1, "wait-pd-normal",
         "the normal path still waits");

   printf("{\"case\":\"vm-moved-locks\",\"result\":\"%s\",\"failures\":%d}\n",
          failures ? "fail" : "pass", failures);
   return failures ? 1 : 0;
}
