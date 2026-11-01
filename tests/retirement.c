/* SPDX-License-Identifier: MIT
 *
 * Retirement truth table: what a submission's completion proved, and what may
 * be done with the memory it named.
 *
 * The production decision functions are extracted verbatim by
 * verify-fence-retirement.py, and the LOONGGPU_FENCE_* values are generated
 * from the real UAPI header, so this test fails when either drifts.
 *
 * Every arm is a shape the driver produces:
 *
 *   - the pipe reported the submission          -> drained, reuse allowed
 *   - the 500 ms timer ended it (-ETIME)        -> failed, never retired: the
 *                                                  driver gave up observing, it
 *                                                  did not see the pipe finish
 *   - a reset or a skipped job ended it         -> failed, never retired
 *   - nothing yet                               -> pending, never retired
 *
 * and, for sequences that aged out of the bounded history, the watermarks that
 * stand in for the fences: 'confirmed' (a completion was observed at or above
 * this sequence) and first_evicted_unretired (an entry left that can never be
 * confirmed).  Getting their order wrong is the difference between reusing
 * memory the engine still reads and waiting one frame too long.
 *
 * Run with tests/verify-fence-retirement.py.
 */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

typedef uint64_t u64;
typedef uint32_t u32;

#define NEVER UINT64_MAX

#include "production.inc"

static void decide(const char *what, bool signalled, int error, bool has_access,
                   bool want)
{
    enum loonggpu_fence_evidence ev = loonggpu_fence_evidence(signalled, error);
    bool got = loonggpu_fence_retired(ev, has_access);

    if (got != want) {
        printf("FAIL %s: signalled=%d error=%d access=%d got=%d want=%d\n",
               what, (int)signalled, error, (int)has_access, (int)got, (int)want);
        assert(0);
    }
}

static void check(const char *what, u64 seq, u64 confirmed,
                  u64 first_unretired, u64 first_failure, int evicted_error,
                  u32 want_flags, int want_error)
{
    u32 flags = 0;
    int error = 0;

    loonggpu_retirement_evicted(seq, confirmed, first_unretired,
                                first_failure, evicted_error, &flags, &error);
    if (flags != want_flags || error != want_error) {
        printf("FAIL %s: seq=%llu flags=0x%x error=%d want flags=0x%x error=%d\n",
               what, (unsigned long long)seq, flags, error, want_flags,
               want_error);
        assert(0);
    }
}

int main(void)
{
    const u32 EV = LOONGGPU_FENCE_HISTORY_EVICTED;
    const u32 RET = LOONGGPU_FENCE_RETIRED;
    const u32 ERR = LOONGGPU_FENCE_ERROR;

    /* ---- the four shapes, in the history ------------------------------- */

    /* The pipe reported it: the submission's own proof is enough. */
    decide("drained", true, 0, true, true);
    /* ... and a producer with no access fence cannot prove anything, however
     * clean its result looks. */
    decide("drained without access", true, 0, false, false);

    /* The fallback timer ended it.  -ETIME is a timeout recorded by
     * force-completion, not an observation of the pipe, so it is a failure like
     * any other and no watermark makes it reusable. */
    decide("timeout", true, -ETIME, true, false);
    decide("timeout, watermark behind", true, -ETIME, true, false);
    decide("timeout, watermark ahead", true, -ETIME, true, false);
    decide("timeout, no access", true, -ETIME, false, false);

    /* A reset, a cancelled dependency, a skipped job: finishing is not
     * draining, and no amount of confirmation makes a failed submission
     * reusable. */
    decide("failed", true, -ECANCELED, true, false);
    decide("failed, stale epoch", true, -EAGAIN, true, false);

    /* Still running. */
    decide("pending", false, 0, true, false);

    /* ---- the same question once the fences are gone -------------------- */

    /* Nothing has been evicted yet: the query only reaches this helper for an
     * evicted sequence, and then no fence is left to prove anything.  It must
     * not invent retirement. */
    check("empty watermarks", 3, 0, NEVER, NEVER, 0, EV, 0);

    /* A clean eviction covers everything at or below it. */
    check("confirmed at the sequence", 5, 5, NEVER, NEVER, 0, EV | RET, 0);
    check("below the watermark", 4, 5, NEVER, NEVER, 0, EV | RET, 0);

    /* Above the watermark nothing is proven, even when the sequence is
     * smaller than the next one to be evicted. */
    check("above the watermark", 6, 5, NEVER, NEVER, 0, EV, 0);

    /* An evicted entry that left with no unretired mark and is covered by the
     * watermark drained before it aged out. */
    check("evicted, confirmed later", 6, 9, NEVER, NEVER, 0, EV | RET, 0);
    /* The same entry without a later completion: not retired. */
    check("evicted, unconfirmed", 9, 8, NEVER, NEVER, 0, EV, 0);

    /* An entry that can never be confirmed at 6, followed by a clean one at 7:
     * the later clean eviction must not vouch for 6, and 7 is not covered
     * either because the never-retired watermark sits below it. */
    check("never-retired dominates", 6, 7, 6, NEVER, 0, EV, 0);
    check("confirmed beyond never-retired", 7, 7, 6, NEVER, 0, EV, 0);
    check("below never-retired", 5, 7, 6, NEVER, 0, EV | RET, 0);

    /* A failure that aged out carries its error through, so a caller reports a
     * failed submission instead of silently waiting for a success. */
    check("failed and evicted", 4, 0, 4, 4, -ECANCELED, EV | ERR, -ECANCELED);
    /* ... while an entry that left with no mark is retired by a covering
     * watermark, and one above it is not. */
    check("evicted and covered, confirmed", 4, 7, NEVER, NEVER, 0, EV | RET, 0);
    check("evicted and above the watermark", 8, 7, NEVER, NEVER, 0, EV, 0);
    /* A failure at 3 says nothing about 5; 5 < first_unretired, so retirement
     * holds and no error is borrowed from an earlier sequence. */
    check("success after failure", 5, 5, NEVER, 3, -ECANCELED, EV | RET, 0);

    printf("retirement truth table: all arms pass\n");
    return 0;
}
