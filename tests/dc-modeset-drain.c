// SPDX-License-Identifier: MIT
typedef struct fixture_atomic_commit loonggpu_atomic_commit;
/* An event may complete before the preceding tail's final vblank wait. */
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>

#define HZ 100
struct completion { int pipe; bool done, timeout; };
struct drm_crtc_commit { struct completion cleanup_done; };
struct drm_crtc { struct { int id; } base; const char *name; };
struct drm_crtc_state {
	bool active, modeset;
	struct drm_crtc_commit *commit;
	/* A commit may still hold its vblank event when the tail reaches hw_done. */
	bool event;
};
struct fixture_atomic_commit {
	void *dev;
	unsigned int mask;
	struct drm_crtc crtc[2];
	struct drm_crtc_state old[2], new[2];
};
static bool next_crtc(struct fixture_atomic_commit *s, struct drm_crtc **c,
		      struct drm_crtc_state **o, struct drm_crtc_state **n,
		      int *i)
{
	while (*i < 2 && !(s->mask & (1u << *i)))
		(*i)++;
	if (*i == 2)
		return false;
	*c = &s->crtc[*i];
	*o = &s->old[*i];
	*n = &s->new[*i];
	return true;
}
#define for_each_oldnew_crtc_in_state(s, c, o, n, i) \
	for ((i) = 0; next_crtc(s, &(c), &(o), &(n), &(i)); (i)++)
static bool next_new_crtc(struct fixture_atomic_commit *s, struct drm_crtc **c,
			  struct drm_crtc_state **n, int *i)
{
	while (*i < 2 && !(s->mask & (1u << *i)))
		(*i)++;
	if (*i == 2)
		return false;
	*c = &s->crtc[*i];
	*n = &s->new[*i];
	return true;
}
#define for_each_new_crtc_in_state(s, c, n, i) \
	for ((i) = 0; next_new_crtc(s, &(c), &(n), &(i)); (i)++)
static bool clock_on[2], pending[2];
static int waits[2], warnings, missed, tails, stage, flushed;
static void drm_err(void *dev, const char *fmt, ...)
{
	warnings++;
}
static bool drm_atomic_crtc_needs_modeset(struct drm_crtc_state *s)
{
	return s->modeset;
}
static unsigned long wait_for_completion_timeout(struct completion *c,
						unsigned long timeout)
{
	assert(timeout == 10 * HZ);
	waits[c->pipe]++;
	if (c->timeout)
		return 0;
	/* A preceding flip's cleanup can progress while its clock stays on. */
	if (!c->done) {
		assert(clock_on[c->pipe]);
		pending[c->pipe] = false;
		c->done = true;
	}
	return 1;
}
static void drm_atomic_helper_commit_modeset_disables(void *dev, struct fixture_atomic_commit *s)
{
	assert(stage == 0);
	stage++;
	tails++;
	for (int i = 0; i < 2; i++) {
		if (!(s->mask & (1u << i)) || !s->new[i].modeset)
			continue;
		clock_on[i] = false;
		/* The old tail cannot get its next vblank once this pipe stops. */
		if (pending[i])
			missed++;
	}
}
static void drm_atomic_helper_commit_planes(void *dev, struct fixture_atomic_commit *s, int flags)
{
	assert(flags == 0 && stage++ == 1);
}
#define STEP2(name, expected) \
static void name(void *dev, struct fixture_atomic_commit *s) { assert(stage++ == expected); }
#define STEP1(name, expected) \
static void name(struct fixture_atomic_commit *s) { assert(stage++ == expected); }
STEP2(drm_atomic_helper_commit_encoder_bridge_pre_enable, 2)
STEP2(drm_atomic_helper_commit_crtc_enable, 3)
STEP2(drm_atomic_helper_commit_encoder_bridge_enable, 4)
STEP2(drm_atomic_helper_commit_writebacks, 5)
STEP1(drm_atomic_helper_fake_vblank, 6)
STEP1(drm_atomic_helper_commit_hw_done, 7)
STEP2(drm_atomic_helper_wait_for_vblanks, 8)
static void drm_crtc_vblank_atomic_flush(struct drm_crtc *crtc,
					  struct fixture_atomic_commit *s)
{
	/* The tail hands over any event the flush deferred before hw_done. */
	assert(stage == 7);
	assert(crtc >= s->crtc && crtc < s->crtc + 2);
	assert(s->new[crtc - s->crtc].event);
	s->new[crtc - s->crtc].event = false;
	flushed++;
}
static void drm_atomic_helper_cleanup_planes(void *dev, struct fixture_atomic_commit *s)
{
	assert(stage == 9);
	stage = 0;
}
#include "modeset-drain.inc"

int main(void)
{
	/* Each output; cleanup before/after event, disable/retrain, other pipe. */
	for (int target = 0; target < 2; target++) {
		for (int ready = 0; ready < 2; ready++) {
			for (int enabled = 0; enabled < 2; enabled++) {
				struct drm_crtc_commit commit[2] = {
					{{0, ready, false}}, {{1, ready, false}},
				};
				struct fixture_atomic_commit s = { .mask = 3 };

				for (int i = 0; i < 2; i++) {
					s.old[i].active = clock_on[i] = true;
					s.old[i].commit = &commit[i];
					pending[i] = !ready;
					waits[i] = 0;
				}
				s.new[target].modeset = true;
				s.new[target].active = enabled;
				missed = tails = 0;
				loonggpu_atomic_commit_tail(&s);
				assert(!missed && tails == 1);
				assert(waits[target] == 1 && !waits[1 - target]);
				assert(pending[1 - target] == !ready);
			}
		}
	}
	/* Null/inactive old state and ordinary flips never wait for cleanup. */
	for (int which = 0; which < 3; which++) {
		struct drm_crtc_commit c = {{0, false, false}};
		struct fixture_atomic_commit s = { .mask = 1 };

		s.old[0].active = which != 0;
		s.old[0].commit = which == 1 ? NULL : &c;
		s.new[0].modeset = which != 2;
		pending[0] = false;
		waits[0] = tails = 0;
		loonggpu_atomic_commit_tail(&s);
		assert(!waits[0] && tails == 1);
	}
	/* Match core's bounded timeout policy, with a visible error. */
	{
		struct drm_crtc_commit c = {{0, false, true}};
		struct fixture_atomic_commit s = { .mask = 1 };

		s.old[0] = (struct drm_crtc_state) { true, false, &c, false };
		s.new[0].modeset = true;
		warnings = 0;
		loonggpu_atomic_commit_tail(&s);
		assert(warnings == 1);
	}
	/*
	 * An event that no enable path completed (the fbdev client restore) must
	 * be flushed before hw_done, otherwise the next commit waits 10 s on it.
	 */
	{
		struct fixture_atomic_commit s = { .mask = 1 };

		s.new[0].event = true;
		flushed = tails = 0;
		loonggpu_atomic_commit_tail(&s);
		assert(flushed == 1 && tails == 1);
	}
	puts("Modeset drain: pending cleanup, independent flips and timeout PASS");
	return 0;
}
