// SPDX-License-Identifier: MIT
typedef struct fixture_atomic_commit loonggpu_atomic_commit;
/* Production geometry validation with scripted core visibility results. */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

typedef uint8_t u8;
typedef uint32_t u32;
#define BIT(n) (1u << (n))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#include "../gpu/loonggpu_dc_reg.h"
#define LOONGGPU_CURSOR_SIZE 64
#define DRM_PLANE_NO_SCALING (1 << 16)
#define DRM_FORMAT_MOD_LINEAR 0
#define drm_dbg_kms(...) ((void)0)
struct drm_crtc { int unused; };
struct drm_crtc_state { int unused; };
struct drm_plane { int unused; };
struct drm_framebuffer {
	u32 width, height, pitches[4];
	uint64_t modifier;
	void *obj[4];
};
struct drm_plane_state {
	struct drm_crtc *crtc;
	struct drm_framebuffer *fb;
	int crtc_x, crtc_y;
	u32 crtc_w, crtc_h, src_x, src_y, src_w, src_h;
	bool visible;
};
struct fixture_atomic_commit { struct drm_plane_state plane; struct drm_crtc_state crtc; };
static bool visible;
static int helper_error;
static struct drm_plane_state *drm_atomic_get_new_plane_state(
	struct fixture_atomic_commit *s, struct drm_plane *p)
{
	return &s->plane;
}
static struct drm_crtc_state *drm_atomic_get_new_crtc_state(
	struct fixture_atomic_commit *s, struct drm_crtc *c)
{
	return &s->crtc;
}
static int drm_atomic_helper_check_plane_state(struct drm_plane_state *p,
	struct drm_crtc_state *c, int min, int max, bool position, bool disabled)
{
	assert(min == DRM_PLANE_NO_SCALING && max == min && position && disabled);
	/* Core clips derived rectangles, leaving these request fields intact. */
	p->visible = visible;
	return helper_error;
}
#include "cursor-check.inc"

int main(void)
{
	struct drm_plane plane = {};
	struct drm_crtc crtc = {};
	struct drm_framebuffer fb = { .width = 64, .height = 64,
		.pitches = { 256 }, .obj = { &crtc } };
	struct fixture_atomic_commit state = { .plane = { .crtc = &crtc, .fb = &fb,
		.crtc_w = 64, .crtc_h = 64, .src_w = 64 << 16, .src_h = 64 << 16 } };
	struct drm_plane_state *p = &state.plane;
	const int positions[][2] = { {0, 0}, {-1, 0}, {0, -63}, {-32, -32},
		{1888, 1048}, {4095, 0} };

	visible = true;
	for (unsigned int i = 0; i < ARRAY_SIZE(positions); i++) {
		p->crtc_x = positions[i][0];
		p->crtc_y = positions[i][1];
		assert(!loonggpu_cursor_atomic_check(&plane, &state));
	}
	p->crtc_x = 4096;
	assert(loonggpu_cursor_atomic_check(&plane, &state) == -EINVAL);
	visible = false;
	assert(!loonggpu_cursor_atomic_check(&plane, &state));
	p->crtc_x = p->crtc_y = -64;
	assert(!loonggpu_cursor_atomic_check(&plane, &state));
	p->crtc_x = INT32_MIN;
	assert(!loonggpu_cursor_atomic_check(&plane, &state));
	/* Invisible placement must not bypass buffer layout validation. */
	fb.pitches[0] = 512;
	assert(loonggpu_cursor_atomic_check(&plane, &state) == -EINVAL);
	fb.pitches[0] = 256;
	p->src_x = 1;
	assert(loonggpu_cursor_atomic_check(&plane, &state) == -EINVAL);
	p->src_x = 0;
	p->src_w++;
	assert(loonggpu_cursor_atomic_check(&plane, &state) == -EINVAL);
	p->src_w--;
	helper_error = -ERANGE;
	assert(loonggpu_cursor_atomic_check(&plane, &state) == -ERANGE);
	puts("Cursor check: partial/offscreen placement, image bounds, helper errors PASS");
	return 0;
}
