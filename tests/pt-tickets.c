/* SPDX-License-Identifier: MIT
 * Host shim for the page-table change tickets.
 *
 * The production functions are extracted from loonggpu/loonggpu_vm.c into
 * production.inc.  The cases are about what a consumer may conclude:
 * terminal_gen only advances over generations that were actually completed, a
 * failure stops it, and a reused ring slot cannot resurrect an old generation.
 *
 * Run with tests/verify-pt-tickets.py.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

typedef uint64_t u64;

#define LOONGGPU_VM_PT_TICKETS 16
#define WRITE_ONCE(x, v) ((x) = (v))

enum loonggpu_pt_op {
   LOONGGPU_PT_OP_WRITE = 0,
   LOONGGPU_PT_OP_CLEAR,
   LOONGGPU_PT_OP_RELOCATE,
   LOONGGPU_PT_OP_CPU_UPDATE,
   LOONGGPU_PT_OP_MOVE,
   LOONGGPU_PT_OP_RESET,
   LOONGGPU_PT_OP_MAX,
};

enum loonggpu_pt_ticket_state {
   LOONGGPU_PT_TICKET_FREE = 0,
   LOONGGPU_PT_TICKET_PREPARED,
   LOONGGPU_PT_TICKET_PUBLISHED,
   LOONGGPU_PT_TICKET_COMPLETED,
   LOONGGPU_PT_TICKET_FAILED,
};

struct loonggpu_vm_pt_ticket {
   u64 gen;
   enum loonggpu_pt_op op;
   enum loonggpu_pt_ticket_state state;
};

struct loonggpu_vm {
   u64 pt_gen;
   struct loonggpu_vm_pt_ticket pt_tickets[LOONGGPU_VM_PT_TICKETS];
   u64 pt_ticket_gen;
   u64 pt_completed_gen;
   u64 pt_ticket_evicted;
   int flush_lock;
};

#define spin_lock_irqsave(lock, flags) do { (void)(lock); (void)(flags); } while (0)
#define spin_unlock_irqrestore(lock, flags) do { (void)(lock); (void)(flags); } while (0)

#include "production.inc"

static int failures;

static void check(bool ok, const char *name, const char *detail)
{
   printf("{\"case\":\"%s\",\"result\":\"%s\",\"detail\":\"%s\"}\n",
          name, ok ? "pass" : "fail", detail ? detail : "");
   if (!ok)
      failures++;
}

int main(void)
{
   struct loonggpu_vm vm;
   u64 gen[24];
   u64 pending_gen = 0;

   memset(&vm, 0, sizeof(vm));

   /* Publishing advances the generation and names the operation. */
   gen[1] = loonggpu_vm_pt_publish(&vm, LOONGGPU_PT_OP_WRITE);
   gen[2] = loonggpu_vm_pt_publish(&vm, LOONGGPU_PT_OP_CLEAR);
   gen[3] = loonggpu_vm_pt_publish(&vm, LOONGGPU_PT_OP_MOVE);
   check(gen[1] == 1 && gen[2] == 2 && gen[3] == 3 && vm.pt_gen == 3,
         "publish", "three changes take generations 1..3");
   check(loonggpu_vm_pt_terminal_gen(&vm) == 0,
         "nothing-completed",
         "no generation is visible before its invalidation");
   check(loonggpu_vm_pt_pending_op(&vm, &pending_gen) == LOONGGPU_PT_OP_WRITE &&
            pending_gen == 1,
         "pending-names-the-op",
         "the oldest unfinished change is named, not just counted");

   /* Out-of-order completion must not claim a prefix. */
   loonggpu_vm_pt_complete(&vm, gen[2]);
   check(loonggpu_vm_pt_terminal_gen(&vm) == 0,
         "gap-blocks-terminal",
         "completing 2 before 1 leaves the terminal generation at 0");
   loonggpu_vm_pt_complete(&vm, gen[1]);
   check(loonggpu_vm_pt_terminal_gen(&vm) == 2,
         "prefix-advances", "filling the gap advances the terminal generation");
   loonggpu_vm_pt_complete(&vm, gen[3]);
   check(loonggpu_vm_pt_terminal_gen(&vm) == 3,
         "all-complete", "the whole prefix is visible");

   /* A failure stops the terminal generation and is reported as the pending op. */
   gen[4] = loonggpu_vm_pt_publish(&vm, LOONGGPU_PT_OP_RELOCATE);
   loonggpu_vm_pt_fail(&vm, gen[4]);
   check(loonggpu_vm_pt_terminal_gen(&vm) == 3,
         "failure-blocks",
         "a failed change never becomes visible");
   check(loonggpu_vm_pt_pending_op(&vm, &pending_gen) == LOONGGPU_PT_OP_RELOCATE &&
            pending_gen == 4,
         "pending-op-is-the-failure",
         "the pending operation names the failure's kind");
   loonggpu_vm_pt_complete(&vm, gen[4]);
   check(loonggpu_vm_pt_terminal_gen(&vm) == 3,
         "failure-is-sticky",
         "a late completion cannot clear a failure (that would claim visibility "
         "for a change that never landed)");

   /* Every operation kind has a name; the table covers all six. */
   {
      bool all = true;

      for (unsigned op = 0; op < LOONGGPU_PT_OP_MAX; op++)
         if (!loonggpu_pt_op_name((enum loonggpu_pt_op)op) ||
             strcmp(loonggpu_pt_op_name((enum loonggpu_pt_op)op), "?") == 0)
            all = false;
      check(all, "op-names", "all six kinds have a printable name");
      check(strcmp(loonggpu_pt_op_name(LOONGGPU_PT_OP_MAX), "?") == 0,
            "op-name-guard", "an out-of-range kind is reported as unknown");
   }

   /* A reused ring slot must not resurrect an old generation. */
   {
      struct loonggpu_vm fresh;

      memset(&fresh, 0, sizeof(fresh));
      for (unsigned i = 1; i <= 20; i++)
         gen[i] = loonggpu_vm_pt_publish(&fresh, LOONGGPU_PT_OP_CPU_UPDATE);
      check(gen[20] == 20 && fresh.pt_gen == 20, "wrap-publishes",
            "the generation keeps counting past the ring size");
      /* The slot for generation 4 now belongs to generation 20. */
      loonggpu_vm_pt_complete(&fresh, 4);
      check(loonggpu_vm_pt_terminal_gen(&fresh) == 0,
            "wrap-no-resurrection",
            "completing an overwritten generation claims nothing");
      for (unsigned i = 1; i <= 20; i++)
         if (i != 4)
            loonggpu_vm_pt_complete(&fresh, i);
      /* Generations 1..4 were evicted by 17..20 (the ring is 16 slots), so their
       * evidence is gone and the terminal generation can never pass them; the
       * eviction is counted so the stall is explicable. */
      check(loonggpu_vm_pt_terminal_gen(&fresh) == 0 &&
               fresh.pt_ticket_evicted == 4,
            "wrap-holds-at-the-holes",
            "an evicted generation stops the terminal generation, and the "
            "eviction is counted");
   }

   /* terminal_gen never moves backwards, even when an older ticket is failed
    * after a newer one completed. */
   {
      struct loonggpu_vm fresh;

      memset(&fresh, 0, sizeof(fresh));
      gen[1] = loonggpu_vm_pt_publish(&fresh, LOONGGPU_PT_OP_WRITE);
      gen[2] = loonggpu_vm_pt_publish(&fresh, LOONGGPU_PT_OP_CLEAR);
      loonggpu_vm_pt_complete(&fresh, gen[1]);
      loonggpu_vm_pt_complete(&fresh, gen[2]);
      check(loonggpu_vm_pt_terminal_gen(&fresh) == 2, "terminal-two",
            "both completed changes are visible");
      loonggpu_vm_pt_fail(&fresh, gen[1]);
      check(loonggpu_vm_pt_terminal_gen(&fresh) == 2,
            "terminal-monotonic",
            "failing an already completed generation does not un-see it");
   }

   /*
    * The flush path reports what its invalidation did, one range at a
    * time.  A success completes everything the flush covered; a failure
    * stops the terminal generation at the first affected change instead of
    * vouching for a table that was never invalidated.
    */
   {
      struct loonggpu_vm fresh;

      memset(&fresh, 0, sizeof(fresh));
      gen[1] = loonggpu_vm_pt_publish(&fresh, LOONGGPU_PT_OP_WRITE);
      gen[2] = loonggpu_vm_pt_publish(&fresh, LOONGGPU_PT_OP_CLEAR);
      gen[3] = loonggpu_vm_pt_publish(&fresh, LOONGGPU_PT_OP_MOVE);
      loonggpu_vm_pt_finish(&fresh, gen[3], true);
      check(loonggpu_vm_pt_terminal_gen(&fresh) == gen[3],
            "finish-ok",
            "a successful flush completes every change it covered");
      check(loonggpu_vm_pt_pending_op(&fresh, &gen[4]) == LOONGGPU_PT_OP_MAX,
            "finish-clears-pending",
            "nothing is left outstanding after the range is finished");
   }

   {
      struct loonggpu_vm fresh;
      u64 pending_gen = 0;

      memset(&fresh, 0, sizeof(fresh));
      gen[1] = loonggpu_vm_pt_publish(&fresh, LOONGGPU_PT_OP_WRITE);
      gen[2] = loonggpu_vm_pt_publish(&fresh, LOONGGPU_PT_OP_CLEAR);
      loonggpu_vm_pt_finish(&fresh, gen[2], false);
      check(loonggpu_vm_pt_terminal_gen(&fresh) == 0,
            "finish-fail-stops",
            "a failed flush leaves the terminal generation below the first change");
      check(loonggpu_vm_pt_pending_op(&fresh, &pending_gen) == LOONGGPU_PT_OP_WRITE &&
            pending_gen == gen[1],
            "finish-fail-pending-op",
            "the oldest unfinished change is still the one that was never invalidated");
   }

   {
      struct loonggpu_vm fresh;

      memset(&fresh, 0, sizeof(fresh));
      gen[1] = loonggpu_vm_pt_publish(&fresh, LOONGGPU_PT_OP_WRITE);
      gen[2] = loonggpu_vm_pt_publish(&fresh, LOONGGPU_PT_OP_CLEAR);
      gen[3] = loonggpu_vm_pt_publish(&fresh, LOONGGPU_PT_OP_MOVE);
      loonggpu_vm_pt_finish(&fresh, gen[1], true);
      check(loonggpu_vm_pt_terminal_gen(&fresh) == gen[1],
            "finish-partial",
            "only the covered part becomes visible");
      loonggpu_vm_pt_finish(&fresh, gen[3], true);
      check(loonggpu_vm_pt_terminal_gen(&fresh) == gen[3],
            "finish-rest",
            "the later flush completes the rest");
      loonggpu_vm_pt_finish(&fresh, 0, true);
      check(loonggpu_vm_pt_terminal_gen(&fresh) == gen[3],
            "finish-zero-noop",
            "finishing generation 0 changes nothing");
      /* A range that reaches past the published generations must not invent
       * tickets that were never published. */
      loonggpu_vm_pt_finish(&fresh, gen[3] + 5, true);
      check(loonggpu_vm_pt_terminal_gen(&fresh) == gen[3],
            "finish-beyond",
            "an upto past the last published generation does not move the terminal");
   }

   /*
    * The ticket ring is a window, so a scan of it must cost the window and
    * not the generation gap.
    *
    * "Nothing ever completes" is a state the machinery sits in by design: a
    * failed flush stops the terminal generation, and a VM whose submissions
    * never need a flush leaves the completed generation at zero while
    * page-table changes keep arriving.  A scan written as
    * "for (gen = completed + 1; gen <= newest; gen++)" then walks every
    * change since boot on every call - inside flush_lock, and through the
    * fault dump in interrupt context.  The gap below stands in for that:
    * 2^32 generations, of which at most LOONGGPU_VM_PT_TICKETS can still be
    * in the ring.
    *
    * The budget is a ratio, not a stopwatch: the clamped scan touches the
    * window (tens of slots) and an unclamped one touches 4.3e9.
    */
   {
      struct loonggpu_vm wide;
      const u64 gap = 1ull << 32;
      clock_t started, ended;
      double seconds;
      u64 pending_gen = 0;

      memset(&wide, 0, sizeof(wide));
      wide.pt_gen = gap;
      wide.pt_ticket_gen = gap;   /* 4.3e9 changes published, none completed */
      wide.pt_completed_gen = 0;

      started = clock();
      (void)loonggpu_vm_pt_terminal_gen(&wide);
      (void)loonggpu_vm_pt_pending_op(&wide, &pending_gen);
      loonggpu_vm_pt_finish(&wide, gap, true);
      ended = clock();
      seconds = (double)(ended - started) / (double)CLOCKS_PER_SEC;

      check(seconds < 1.0, "scan-is-bounded",
            "terminal_gen, pending_op and finish over a 2^32-generation gap each "
            "cost the window, not the gap");
      printf("{\"case\":\"scan-cost\",\"seconds\":%.6f,\"gap\":%llu}\n",
             seconds, (unsigned long long)gap);
      check(loonggpu_vm_pt_terminal_gen(&wide) == 0,
            "holed-window-stays-closed",
            "completing the newest window cannot vouch for the evicted generations "
            "below it: the terminal generation stops at the first one it cannot see");
      check(loonggpu_vm_pt_pending_op(&wide, &pending_gen) == LOONGGPU_PT_OP_MAX,
            "holed-window-names-no-phantom",
            "with every slot evicted the pending query reports nothing rather than "
            "inventing an operation for a generation it no longer holds");
   }

   printf("{\"case\":\"pt-tickets\",\"result\":\"%s\",\"failures\":%d}\n",
          failures ? "fail" : "pass", failures);
   return failures ? 1 : 0;
}
