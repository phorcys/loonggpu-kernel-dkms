// SPDX-License-Identifier: MIT
typedef struct fixture_atomic_commit loonggpu_atomic_commit;
/* Production plane validation; DRM core geometry results are scripted. */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

typedef unsigned int u32;
typedef unsigned long long u64;
#define BIT(n) (1u << (n))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#include "dc-limits.inc"
#define LOONGGPU_CRTC_STRIDE_ALIGN 256
#define DRM_PLANE_NO_SCALING BIT(16)
#define DRM_FORMAT_MOD_LINEAR 0
#define drm_dbg_kms(...) ((void)0)
struct drm_crtc { int unused; };

struct drm_crtc_state { struct { u32 hdisplay, vdisplay; } mode; };

struct drm_plane { int unused; };

struct drm_format_info { u32 cpp[4]; };

struct drm_framebuffer {
	u32 width, height, pitches[4];
	u64 modifier;
	struct drm_format_info *format;
	void *obj[4];
};

struct drm_plane_state {
	struct drm_crtc *crtc;
	struct drm_framebuffer *fb;
	int crtc_x, crtc_y;
	u32 crtc_w, crtc_h, src_x, src_y, src_w, src_h;
};

struct fixture_atomic_commit { struct drm_plane_state plane; struct drm_crtc_state crtc; };

static int helper_error, helper_calls;
static bool missing_crtc;

static struct drm_plane_state *
drm_atomic_get_new_plane_state(struct fixture_atomic_commit *s, struct drm_plane *p)
{
	return &s->plane;
}

static struct drm_crtc_state *
drm_atomic_get_new_crtc_state(struct fixture_atomic_commit *s, struct drm_crtc *c)
{
	return missing_crtc ? NULL : &s->crtc;
}

static int drm_atomic_helper_check_plane_state(struct drm_plane_state *p,
					       struct drm_crtc_state *c, int min, int max,
					       bool position, bool disabled)
{
	assert(min == DRM_PLANE_NO_SCALING && max == min && !position && disabled);
	helper_calls++;
	return helper_error;
}

#include "plane-check.inc"

int main(void)
{
	struct drm_plane plane = {};
	struct drm_crtc crtc = {};
	struct drm_format_info format = { .cpp = { 4 } };
	struct drm_framebuffer fb = { .width = 3840, .height = 1200,
		.pitches = { 15360 }, .format = &format, .obj = { &crtc } };
	struct fixture_atomic_commit state = {
		.plane = { .crtc = &crtc, .fb = &fb, .crtc_w = 1920, .crtc_h = 1080,
			.src_w = 1920 << 16, .src_h = 1080 << 16 },
		.crtc.mode = { 1920, 1080 },
	};
	struct drm_plane_state *p = &state.plane;
	const u32 origins[][2] = {
		{ 0, 0 }, { 1, 1 }, { 31, 17 }, { 32, 18 }, { 63, 19 },
		{ 64, 20 }, { 65, 21 }, { 1920, 120 },
	};

	for (unsigned int cpp = 2; cpp <= 4; cpp += 2) {
		format.cpp[0] = cpp;
		fb.pitches[0] = fb.width * cpp;
		for (unsigned int i = 0; i < ARRAY_SIZE(origins); i++) {
			p->src_x = origins[i][0] << 16;
			p->src_y = origins[i][1] << 16;
			assert(!loonggpu_plane_atomic_check(&plane, &state));
			/* Subpixel sampling is unavailable even inside a valid window. */
			p->src_x++;
			assert(loonggpu_plane_atomic_check(&plane, &state) == -EINVAL);
			p->src_x--;
			p->src_y++;
			assert(loonggpu_plane_atomic_check(&plane, &state) == -EINVAL);
			p->src_y--;
		}
	}
	helper_error = -ERANGE;
	assert(loonggpu_plane_atomic_check(&plane, &state) == -ERANGE);
	helper_error = 0;
	assert(helper_calls == 49);
	/* Internal 1920x1200 above HDMI 1920x1080 in one desktop framebuffer. */
	fb.width = 1920;
	fb.height = 2280;
	fb.pitches[0] = 7680;
	p->src_x = 0;
	p->src_y = 1200 << 16;
	assert(!loonggpu_plane_atomic_check(&plane, &state));
	/* The new source window must not relax destination or layout limits. */
	p->crtc_x = 1;
	assert(loonggpu_plane_atomic_check(&plane, &state) == -EINVAL);
	p->crtc_x = 0;
	p->crtc_h--;
	assert(loonggpu_plane_atomic_check(&plane, &state) == -EINVAL);
	p->crtc_h++;
	p->src_w++;
	assert(loonggpu_plane_atomic_check(&plane, &state) == -EINVAL);
	p->src_w--;
	fb.pitches[0]--;
	assert(loonggpu_plane_atomic_check(&plane, &state) == -EINVAL);
	fb.pitches[0]++;
	fb.modifier = 1;
	assert(loonggpu_plane_atomic_check(&plane, &state) == -EINVAL);
	fb.modifier = 0;
	fb.obj[0] = NULL;
	assert(loonggpu_plane_atomic_check(&plane, &state) == -EINVAL);
	missing_crtc = true;
	assert(loonggpu_plane_atomic_check(&plane, &state) == -EINVAL);
	p->crtc = NULL;
	assert(!loonggpu_plane_atomic_check(&plane, &state));
	puts("Primary plane: integer windows, fractional rejection and layout controls PASS");
	return 0;
}
