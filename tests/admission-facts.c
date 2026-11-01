/* SPDX-License-Identifier: MIT
 * Host shim for the admission facts.
 *
 * loonggpu_admission_facts() is production code extracted from
 * loonggpu/loonggpu_device.c into production.inc.  The shim supplies a fake
 * device and the two CPIPE predicates; the cases pin the answer that the four
 * consumers of it (submit gate, teardown predicate, QUERY_STATE2, STATE3) read
 * from this struct, so they cannot disagree about the same device.
 *
 * Run with tests/verify-admission-facts.py.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint8_t u8;
typedef uint32_t u32;
typedef uint64_t u64;

enum loonggpu_admission_state {
   LOONGGPU_ADMISSION_OPEN = 0,
   LOONGGPU_ADMISSION_CLOSED,
   LOONGGPU_ADMISSION_RESTORING,
   LOONGGPU_ADMISSION_OFFLINE,
};

#define LOONGGPU_CTX_QUERY2_FLAGS_DEVICE_LOST (1 << 3)
#define LOONGGPU_CTX_QUERY2_FLAGS_RECOVERY_PENDING (1 << 4)

#define atomic_read(x) (*(x))
#define READ_ONCE(x) (x)

struct loonggpu_device {
   int admission_state;
   bool device_failed;
};

struct loonggpu_admission_facts {
   enum loonggpu_admission_state state;
   bool quarantined;
   bool recovery_pending;
   bool device_failed;
   bool can_submit;
   bool can_query;
   bool terminal;
   u32 ctx_flags;
};

static bool quarantined;
static bool recovery_pending;

static bool loonggpu_cpipe_resources_quarantined(struct loonggpu_device *adev)
{
   (void)adev;
   return quarantined;
}

static bool loonggpu_cpipe_recovery_pending(struct loonggpu_device *adev)
{
   (void)adev;
   return recovery_pending;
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

static void set_state(enum loonggpu_admission_state state, bool failed,
                      bool quarantine, bool recovery)
{
   adev.admission_state = state;
   adev.device_failed = failed;
   quarantined = quarantine;
   recovery_pending = recovery;
}

int main(void)
{
   struct loonggpu_admission_facts facts;

   /* C1: an open, healthy device submits and reports nothing. */
   set_state(LOONGGPU_ADMISSION_OPEN, false, false, false);
   facts = loonggpu_admission_facts(&adev);
   check(facts.can_submit && facts.can_query && !facts.terminal &&
            facts.ctx_flags == 0,
         "open", "an open device admits work and reports no flag");

   /* C2: a closed gate refuses work and reports a pending recovery - not a
    * lost device: this is the state a client must retry through. */
   set_state(LOONGGPU_ADMISSION_CLOSED, false, false, false);
   facts = loonggpu_admission_facts(&adev);
   check(!facts.can_submit && facts.can_query && !facts.terminal &&
            facts.ctx_flags == LOONGGPU_CTX_QUERY2_FLAGS_RECOVERY_PENDING,
         "closed", "a closed gate is recoverable");

   set_state(LOONGGPU_ADMISSION_RESTORING, false, false, false);
   facts = loonggpu_admission_facts(&adev);
   check(!facts.can_submit && !facts.terminal &&
            facts.ctx_flags == LOONGGPU_CTX_QUERY2_FLAGS_RECOVERY_PENDING,
         "restoring", "the restore window is recoverable");

   /* C4: offline is terminal, and reads DEVICE_LOST rather than "pending". */
   set_state(LOONGGPU_ADMISSION_OFFLINE, false, false, false);
   facts = loonggpu_admission_facts(&adev);
   check(!facts.can_submit && facts.terminal &&
            facts.ctx_flags == LOONGGPU_CTX_QUERY2_FLAGS_DEVICE_LOST,
         "offline-terminal", "an offline gate is a terminal device");

   /* C5: the quarantine refuses work while admission still says OPEN.  The
    * struct is what makes that consistent: the submit gate refuses it, and so
    * now do the teardown predicate and the query flag. */
   set_state(LOONGGPU_ADMISSION_OPEN, false, true, false);
   facts = loonggpu_admission_facts(&adev);
   check(!facts.can_submit && !facts.terminal &&
            facts.ctx_flags == LOONGGPU_CTX_QUERY2_FLAGS_RECOVERY_PENDING,
         "quarantine-blocks",
         "a quarantined device refuses work and is not terminal");

   /* C6: a failure the reset chain gave up on is terminal even with the gate
    * open, and it is reported as lost. */
   set_state(LOONGGPU_ADMISSION_OPEN, true, false, false);
   facts = loonggpu_admission_facts(&adev);
   check(!facts.can_submit && facts.terminal &&
            facts.ctx_flags == LOONGGPU_CTX_QUERY2_FLAGS_DEVICE_LOST,
         "device-failed-terminal",
         "a failed device is lost even while the gate reads open");

   /* C7: an armed recovery worker does not stop admission on its own - the
    * writer closes the gate first - but the flag tells a client why. */
   set_state(LOONGGPU_ADMISSION_OPEN, false, false, true);
   facts = loonggpu_admission_facts(&adev);
   check(facts.can_submit && !facts.terminal &&
            facts.ctx_flags == LOONGGPU_CTX_QUERY2_FLAGS_RECOVERY_PENDING,
         "recovery-armed",
         "an armed recovery is reported without blocking admission by itself");

   /* C8: offline and failed together stay terminal (no accidental downgrade). */
   set_state(LOONGGPU_ADMISSION_OFFLINE, true, true, true);
   facts = loonggpu_admission_facts(&adev);
   check(facts.terminal && !facts.can_submit &&
            facts.ctx_flags == LOONGGPU_CTX_QUERY2_FLAGS_DEVICE_LOST,
         "worst-case", "the worst combination stays terminal");

   /* C9: no device at all fails closed. */
   facts = loonggpu_admission_facts(NULL);
   check(!facts.can_submit && facts.terminal &&
            facts.ctx_flags == LOONGGPU_CTX_QUERY2_FLAGS_DEVICE_LOST,
         "null-device", "a missing device is terminal");

   /* C10: every state can be queried - that is the client's only exit. */
   {
      const enum loonggpu_admission_state states[] = {
         LOONGGPU_ADMISSION_OPEN, LOONGGPU_ADMISSION_CLOSED,
         LOONGGPU_ADMISSION_RESTORING, LOONGGPU_ADMISSION_OFFLINE,
      };
      bool all = true;

      for (unsigned i = 0; i < sizeof(states) / sizeof(states[0]); i++) {
         set_state(states[i], false, true, true);
         if (!loonggpu_admission_facts(&adev).can_query)
            all = false;
      }
      check(all, "always-queryable", "every state can be queried");
   }

   printf("{\"case\":\"admission-facts\",\"result\":\"%s\",\"failures\":%d}\n",
          failures ? "fail" : "pass", failures);
   return failures ? 1 : 0;
}
