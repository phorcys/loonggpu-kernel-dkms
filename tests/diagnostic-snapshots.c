/* SPDX-License-Identifier: MIT
 * Host shim for the stale-fault window and the frame-owner snapshot.
 *
 * Three production functions are extracted into production.inc:
 *   loonggpu_vm_note_cleared()       (loonggpu/loonggpu_vm.c)
 *   loonggpu_vm_clear_window_hit()   (loonggpu/loonggpu_mmu.c)
 *   loonggpu_ring_publish_owner() / loonggpu_ring_owner_snapshot()
 *                                    (loonggpu/loonggpu_ring.c)
 *
 * The cases pin what the diagnostic may claim: an exact cleared range is
 * evidence, a hole between two ranges is not, and the frame-owner identity is
 * read from a published copy rather than from a task_struct the watchdog does
 * not hold.
 *
 * Run with tests/verify-diagnostic-snapshots.py.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint8_t u8;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int32_t pid_t;

#define TASK_COMM_LEN 16
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, v) ((x) = (v))

static u64 fake_now;
static u64 utc_now(void) { return fake_now; }
#define ktime_get_ns() utc_now()

#define max(a, b) ((a) > (b) ? (a) : (b))
#define min(a, b) ((a) < (b) ? (a) : (b))

unsigned int loonggpu_fault_stale_window_ms = 1000;

struct loonggpu_ring_owner { pid_t pid; char comm[TASK_COMM_LEN]; bool valid; };
struct task_struct { pid_t pid; const char *comm; };

#define LOONGGPU_VM_CLEAR_WIN_RANGES 8

struct loonggpu_vm {
   u64 clear_win_lo[LOONGGPU_VM_CLEAR_WIN_RANGES];
   u64 clear_win_hi[LOONGGPU_VM_CLEAR_WIN_RANGES];
   unsigned int clear_win_count;
   unsigned int clear_win_dropped;
   u64 clear_win_ts;
};

/* The hit test walks the PASID idr; the shim has exactly one VM. */
struct idr { struct loonggpu_vm *vm; };
struct loonggpu_device {
   struct {
      struct idr pasid_idr;
      int pasid_lock;
   } vm_manager;
};
static struct loonggpu_device adev;

static void *idr_find(struct idr *idr, int id)
{
   (void)id;
   return idr->vm;
}

#define spin_lock_irqsave(lock, flags) do { (void)(lock); (void)(flags); } while (0)
#define spin_unlock_irqrestore(lock, flags) do { (void)(lock); (void)(flags); } while (0)

struct loonggpu_ring {
   unsigned int frame_owner_seq;
   struct loonggpu_ring_owner frame_owner_snapshot;
};

static void get_task_comm(char *buf, struct task_struct *task)
{
   snprintf(buf, TASK_COMM_LEN, "%s", task->comm);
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

static struct loonggpu_vm vm;
static struct loonggpu_ring ring;

static void reset_vm(void)
{
   memset(&vm, 0, sizeof(vm));
   adev.vm_manager.pasid_idr.vm = &vm;
   fake_now = 1000000000ull;
}

int main(void)
{
   /* A clear is recorded as an exact range and hit-tested exactly. */
   reset_vm();
   loonggpu_vm_note_cleared(&vm, 0x1000, 0x1fff);
   check(vm.clear_win_count == 1 && vm.clear_win_lo[0] == 0x1000 &&
            vm.clear_win_hi[0] == 0x1fff,
         "record-range", "a clear is recorded as an exact range");
   check(loonggpu_vm_clear_window_hit((struct loonggpu_device *)&adev, 1, 0x1800),
         "hit-inside", "an address inside the cleared range is a hit");

   /* A second range far away must not turn the hole between the two into
    * evidence. */
   loonggpu_vm_note_cleared(&vm, 0x9000, 0x9fff);
   check(vm.clear_win_count == 2, "two-ranges",
         "a distant clear becomes its own range");
   check(!loonggpu_vm_clear_window_hit((struct loonggpu_device *)&adev, 1, 0x5000),
         "hole-is-not-evidence",
         "an address between two clears is not evidence (the old bounding box "
         "called this a hit)");
   check(loonggpu_vm_clear_window_hit((struct loonggpu_device *)&adev, 1, 0x9050),
         "second-range-hits", "the second range still hits");

   /* Overlapping and adjacent clears merge instead of growing the list. */
   reset_vm();
   loonggpu_vm_note_cleared(&vm, 0x1000, 0x1fff);
   loonggpu_vm_note_cleared(&vm, 0x1800, 0x2fff);
   check(vm.clear_win_count == 1 && vm.clear_win_hi[0] == 0x2fff,
         "merge-overlap", "an overlapping clear extends the range");
   loonggpu_vm_note_cleared(&vm, 0x3000, 0x3fff);
   check(vm.clear_win_count == 1 && vm.clear_win_hi[0] == 0x3fff,
         "merge-adjacent", "an adjacent clear extends the range");

   /* A full list drops the oldest range and counts it; a hit still means a hit. */
   reset_vm();
   for (unsigned i = 0; i < LOONGGPU_VM_CLEAR_WIN_RANGES + 1; i++)
      loonggpu_vm_note_cleared(&vm, 0x100000ull * (i + 1), 0x100000ull * (i + 1) + 0xff);
   check(vm.clear_win_count == LOONGGPU_VM_CLEAR_WIN_RANGES &&
            vm.clear_win_dropped == 1,
         "overflow-drops-oldest",
         "a ninth range drops the oldest and counts it");
   check(!loonggpu_vm_clear_window_hit((struct loonggpu_device *)&adev, 1, 0x100040),
         "dropped-range-no-hit", "the dropped range no longer hits");
   check(loonggpu_vm_clear_window_hit((struct loonggpu_device *)&adev, 1, 0x800040),
         "kept-range-hits", "the kept ranges still hit");

   /* The window expires: a stale clear is not evidence either. */
   fake_now += 2000ull * 1000000ull;
   check(!loonggpu_vm_clear_window_hit((struct loonggpu_device *)&adev, 1, 0x800040),
         "window-expires", "a clear older than the window is not evidence");
   loonggpu_vm_note_cleared(&vm, 0x2000, 0x2fff);
   check(vm.clear_win_count == 1, "window-resets",
         "a new clear after the window starts a fresh list");

   /* The frame owner is read from the published copy. */
   memset(&ring, 0, sizeof(ring));
   {
      struct loonggpu_ring_owner owner;
      struct task_struct task = { .pid = 4242, .comm = "glxgears" };

      check(!loonggpu_ring_owner_snapshot(&ring, &owner),
            "no-owner", "nothing is published before the first alloc");
      loonggpu_ring_publish_owner(&ring, &task);
      check(loonggpu_ring_owner_snapshot(&ring, &owner) && owner.pid == 4242 &&
               strcmp(owner.comm, "glxgears") == 0,
            "owner-published",
            "the owner identity is a copy taken while the task was alive");
      task.pid = 77;
      task.comm = "kwin_x11";
      loonggpu_ring_publish_owner(&ring, &task);
      check(loonggpu_ring_owner_snapshot(&ring, &owner) && owner.pid == 77 &&
               strcmp(owner.comm, "kwin_x11") == 0,
            "owner-replaced", "a later frame replaces the identity");

      /* A reader that catches the update half way says so instead of reporting a
       * torn copy as if it were consistent. */
      ring.frame_owner_seq = 1;
      check(!loonggpu_ring_owner_snapshot(&ring, &owner) &&
               strcmp(owner.comm, "(changing)") == 0,
            "torn-read-flagged",
            "a snapshot caught mid-update is reported as changing, not as fact");
      ring.frame_owner_seq = 0;
   }

   printf("{\"case\":\"diagnostic-snapshots\",\"result\":\"%s\",\"failures\":%d}\n",
          failures ? "fail" : "pass", failures);
   return failures ? 1 : 0;
}
