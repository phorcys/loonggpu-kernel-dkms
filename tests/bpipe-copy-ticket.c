/* SPDX-License-Identifier: MIT
 * Host shim for the BPIPE copy ticket.
 *
 * The ticket functions are lifted out of loonggpu/loonggpu_bpipe.c, never
 * re-typed.  They decide, after a copy has been handed to the engine, whether
 * the source and the destination may go back to the allocator.  Every arm but
 * one answers "not yet", and the arm that answers "yes" has to be a terminal,
 * successful fence - not a timeout, not a failed wait, not a signalled error.
 *
 * Run with tests/verify-copy-ticket.py.
 */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

typedef unsigned long long u64;

struct loonggpu_bo {
	int refs;
};

static int unreffed;
static int errors;

static struct loonggpu_bo *loonggpu_bo_ref(struct loonggpu_bo *bo)
{
	bo->refs++;
	return bo;
}

static void loonggpu_bo_unref(struct loonggpu_bo **bo)
{
	(*bo)->refs--;
	assert((*bo)->refs >= 0);
	*bo = NULL;
}

#define DRM_ERROR(fmt, ...) do { errors++; printf("  [error] " fmt, ##__VA_ARGS__); } while (0)

#include "production.inc"

static struct loonggpu_bo src = {.refs = 1};
static struct loonggpu_bo dst = {.refs = 1};

static void reset_objects(void)
{
	src.refs = 1;
	dst.refs = 1;
	unreffed = 0;
	errors = 0;
}

int main(void)
{
	struct bpipe_copy_ticket t;

	/* 1. A ticket that never reached the scheduler owns nothing it may not
	 * release: the objects were the caller's all along. */
	reset_objects();
	bpipe_copy_ticket_begin(&t, &src, 0, &dst, 0);
	assert(src.refs == 2 && dst.refs == 2);
	assert(bpipe_copy_ticket_may_free(&t));
	bpipe_copy_ticket_end(&t);
	assert(src.refs == 1 && dst.refs == 1);
	assert(!t.held);

	/* 2. Pre-publish failure after the references were taken: still free-able,
	 * and the references go back. */
	reset_objects();
	bpipe_copy_ticket_begin(&t, &src, 0, &dst, 0);
	bpipe_copy_ticket_end(&t);
	assert(src.refs == 1 && dst.refs == 1 && errors == 0);

	/* 3. Submitted and timed out (wait returns 0): no terminal answer, so the
	 * memory stays - freeing it here would hand back a destination the engine
	 * may still be writing. */
	reset_objects();
	bpipe_copy_ticket_begin(&t, &src, 0, &dst, 0);
	bpipe_copy_ticket_note_submit(&t);
	bpipe_copy_ticket_note_terminal(&t, 0, false, 0);
	assert(!bpipe_copy_ticket_may_free(&t));
	bpipe_copy_ticket_end(&t);
	assert(src.refs == 2 && dst.refs == 2);   /* deliberately kept */
	assert(errors == 1);

	/* 4. The wait itself failed (negative): same answer. */
	reset_objects();
	bpipe_copy_ticket_begin(&t, &src, 0, &dst, 0);
	bpipe_copy_ticket_note_submit(&t);
	bpipe_copy_ticket_note_terminal(&t, -EINTR, false, 0);
	assert(!bpipe_copy_ticket_may_free(&t));
	bpipe_copy_ticket_end(&t);
	assert(src.refs == 2 && dst.refs == 2);

	/* 5. Woke up without a terminal fence: a missing answer, not a success. */
	reset_objects();
	bpipe_copy_ticket_begin(&t, &src, 0, &dst, 0);
	bpipe_copy_ticket_note_submit(&t);
	bpipe_copy_ticket_note_terminal(&t, 1, false, 0);
	assert(!bpipe_copy_ticket_may_free(&t));

	/* 6. Signalled with an error: terminal, but it does not say the writes
	 * stopped - only that the copy did not complete. */
	reset_objects();
	bpipe_copy_ticket_begin(&t, &src, 0, &dst, 0);
	bpipe_copy_ticket_note_submit(&t);
	bpipe_copy_ticket_note_terminal(&t, 1, true, -EIO);
	assert(t.finished && t.error);
	assert(!bpipe_copy_ticket_may_free(&t));
	bpipe_copy_ticket_end(&t);
	assert(src.refs == 2 && dst.refs == 2);

	/* 7. The one arm that authorises: signalled, no error. */
	reset_objects();
	bpipe_copy_ticket_begin(&t, &src, 0, &dst, 0);
	bpipe_copy_ticket_note_submit(&t);
	bpipe_copy_ticket_note_terminal(&t, 1, true, 0);
	assert(bpipe_copy_ticket_may_free(&t));
	bpipe_copy_ticket_end(&t);
	assert(src.refs == 1 && dst.refs == 1 && errors == 0);

	/* 8. Exactly once: a second end() must not release anything again, whatever
	 * the first one decided. */
	reset_objects();
	bpipe_copy_ticket_begin(&t, &src, 0, &dst, 0);
	bpipe_copy_ticket_note_submit(&t);
	bpipe_copy_ticket_note_terminal(&t, 1, true, 0);
	bpipe_copy_ticket_end(&t);
	bpipe_copy_ticket_end(&t);
	assert(src.refs == 1 && dst.refs == 1);

	reset_objects();
	bpipe_copy_ticket_begin(&t, &src, 0, &dst, 0);
	bpipe_copy_ticket_note_submit(&t);
	bpipe_copy_ticket_note_terminal(&t, 0, false, 0);
	bpipe_copy_ticket_end(&t);
	bpipe_copy_ticket_end(&t);          /* the leak must not become a double put */
	assert(src.refs == 2 && dst.refs == 2);

	/* 9. A NULL ticket is "unowned": nothing to keep, nothing to release. */
	assert(bpipe_copy_ticket_may_free(NULL));
	bpipe_copy_ticket_end(NULL);

	printf("{\"case\":\"copy-ticket\",\"result\":\"pass\"}\n");
	return 0;
}
