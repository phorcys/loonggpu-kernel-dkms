// SPDX-License-Identifier: MIT
typedef struct fixture_atomic_commit loonggpu_atomic_commit;
/* Extracted atomic check: independent flips must not enlist another CRTC. */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint8_t u8;
typedef uint32_t u32;
#define BIT(n) (1u << (n))
#define DRM_PLANE_TYPE_PRIMARY 1
#define IS_ERR(p) ((intptr_t)(p) < 0)
#define PTR_ERR(p) ((int)(intptr_t)(p))
#include "../gpu/loonggpu_dc_reg.h"
struct drm_crtc { int index; };
struct drm_crtc_state { bool enable, mode_changed; };
struct drm_plane { int type; };
struct format { u32 format; };
struct drm_framebuffer { u32 pitches[1]; struct format *format; };
struct drm_plane_state { struct drm_framebuffer *fb; struct drm_crtc *crtc; };
struct loonggpu_display_link { struct drm_crtc crtc; u32 link; };
struct loonggpu_display { u32 count; struct loonggpu_display_link link[2]; };
struct loonggpu_dc_hw { u8 link_type[2]; };
struct loonggpu_device { struct loonggpu_display *display; struct loonggpu_dc_hw *dc_hw; };
struct drm_device { struct loonggpu_device *adev; };
struct fixture_atomic_commit {
	bool allow_modeset, legacy_cursor_update;
	unsigned int present;
	struct drm_crtc_state cs[2];
	int planes;
	struct drm_plane plane;
	struct drm_plane_state old, new;
};
#define for_each_oldnew_plane_in_state(s, p, o, n, i) \
	for ((i) = 0; (i) < (s)->planes && \
	     ((p) = &(s)->plane, (o) = &(s)->old, (n) = &(s)->new, 1); (i)++)
static int requests, fail_crtc = -1;
static struct loonggpu_device *to_loonggpu(struct drm_device *drm) { return drm->adev; }
static struct drm_crtc_state *drm_atomic_get_crtc_state(struct fixture_atomic_commit *s,
						      struct drm_crtc *crtc)
{
	requests++;
	if (crtc->index == fail_crtc)
		return (void *)(intptr_t)-EDEADLK;
	s->present |= BIT(crtc->index);
	return &s->cs[crtc->index];
}
static int drm_atomic_helper_check(struct drm_device *drm, struct fixture_atomic_commit *s)
{
	return !s->allow_modeset && (s->cs[0].mode_changed || s->cs[1].mode_changed) ?
		-EINVAL : 0;
}
#include "atomic.inc"

int main(void)
{
	struct loonggpu_dc_hw hw = { .link_type = { 3, 1 } }; /* eDP, HDMI */
	struct loonggpu_display disp = { .count = 2, .link = {{{0}, 0}, {{1}, 1}} };
	struct loonggpu_device adev = { &disp, &hw };
	struct drm_device drm = { &adev };
	struct fixture_atomic_commit state;
	struct format format = { 1 };
	struct drm_framebuffer old = {{7680}, &format}, new = {{7936}, &format};

	for (int target = 0; target < 2; target++) {
		state = (struct fixture_atomic_commit) { .present = BIT(target),
			.cs = {{true, false}, {true, false}} };
		requests = 0;
		assert(!loonggpu_display_atomic_check(&drm, &state));
		assert(state.present == BIT(target) && !requests);
		/* Legacy cursor ioctls must retain normal commit synchronization. */
		state.legacy_cursor_update = true;
		assert(!loonggpu_display_atomic_check(&drm, &state));
		assert(!state.legacy_cursor_update);
		assert(state.present == BIT(target) && !requests);
	}
	state.allow_modeset = true;
	assert(!loonggpu_display_atomic_check(&drm, &state) && state.present == 3);
	hw.link_type[0] = 2; /* external DP and HDMI contend for DC1 */
	assert(loonggpu_display_atomic_check(&drm, &state) == -EINVAL);
	state.cs[0].enable = false;
	assert(!loonggpu_display_atomic_check(&drm, &state));
	fail_crtc = 0;
	assert(loonggpu_display_atomic_check(&drm, &state) == -EDEADLK);
	fail_crtc = -1;
	hw.link_type[0] = 3;
	state = (struct fixture_atomic_commit) { .present = 2, .planes = 1,
		.plane = { DRM_PLANE_TYPE_PRIMARY }, .old = { &old, &disp.link[1].crtc },
		.new = { &new, &disp.link[1].crtc }, .cs = {{true, false}, {true, false}} };
	assert(loonggpu_display_atomic_check(&drm, &state) == -EINVAL);
	assert(state.cs[1].mode_changed && state.present == 2);
	state.allow_modeset = true;
	assert(!loonggpu_display_atomic_check(&drm, &state));
	puts("Atomic: flips, cursor sync, DC exclusion, lock failure, stride modeset PASS");
	return 0;
}
