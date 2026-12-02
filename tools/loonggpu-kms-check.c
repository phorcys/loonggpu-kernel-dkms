// SPDX-License-Identifier: MIT
/*
 * Bounded TEST_ONLY checks of the LG200 primary/cursor contract.
 * Requires active CRTCs with XRGB8888 primary buffers. Never submits a real
 * atomic commit or GPU command.
 * Build: cc -O2 -Wall -Wextra -Werror tools/loonggpu-kms-check.c \
 *           $(pkg-config --cflags --libs libdrm) -o loonggpu-kms-check
 * Run: timeout 30 ./loonggpu-kms-check /dev/dri/cardN
 */
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <drm_fourcc.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

enum property {
	FB, CRTC, X, Y, W, H, SX, SY, SW, SH, PROPERTY_COUNT,
};

static const char * const names[PROPERTY_COUNT] = {
	"FB_ID", "CRTC_ID", "CRTC_X", "CRTC_Y", "CRTC_W", "CRTC_H",
	"SRC_X", "SRC_Y", "SRC_W", "SRC_H",
};

struct plane {
	uint32_t id;
	uint32_t property[PROPERTY_COUNT];
};

struct surface {
	uint32_t handle, fb;
};

static unsigned int passes, failures;

static int find_plane(int fd, drmModePlaneRes *planes, unsigned int crtc_index,
		      uint64_t type, struct plane *result)
{
	for (uint32_t i = 0; i < planes->count_planes; i++) {
		drmModePlane *p = drmModeGetPlane(fd, planes->planes[i]);
		drmModeObjectProperties *props;
		bool match = false;

		if (!p)
			return -1;
		if (!(p->possible_crtcs & (1u << crtc_index))) {
			drmModeFreePlane(p);
			continue;
		}
		memset(result, 0, sizeof(*result));
		result->id = p->plane_id;
		drmModeFreePlane(p);
		props = drmModeObjectGetProperties(fd, result->id, DRM_MODE_OBJECT_PLANE);
		if (!props)
			return -1;
		for (uint32_t j = 0; j < props->count_props; j++) {
			drmModePropertyRes *prop = drmModeGetProperty(fd, props->props[j]);

			if (!prop) {
				drmModeFreeObjectProperties(props);
				return -1;
			}
			if (!strcmp(prop->name, "type"))
				match = props->prop_values[j] == type;
			for (unsigned int k = 0; k < PROPERTY_COUNT; k++)
				if (!strcmp(prop->name, names[k]))
					result->property[k] = prop->prop_id;
			drmModeFreeProperty(prop);
		}
		drmModeFreeObjectProperties(props);
		if (!match)
			continue;
		for (unsigned int k = 0; k < PROPERTY_COUNT; k++)
			if (!result->property[k]) {
				errno = ENOENT;
				return -1;
			}
		return 0;
	}
	errno = ENODEV;
	return -1;
}

static int make_surface(int fd, uint32_t width, uint32_t height,
			uint32_t storage_width, uint32_t format, struct surface *s)
{
	struct drm_mode_create_dumb create = {
		.width = storage_width, .height = height,
		.bpp = format == DRM_FORMAT_RGB565 ? 16 : 32,
	};
	uint32_t handles[4] = {}, pitches[4] = {}, offsets[4] = {};

	if (drmIoctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &create))
		return -1;
	s->handle = create.handle;
	handles[0] = create.handle;
	pitches[0] = create.pitch;
	return drmModeAddFB2(fd, width, height, format, handles, pitches, offsets, &s->fb, 0);
}

static void check(int fd, const char *id, const struct plane *p,
		  const uint64_t values[PROPERTY_COUNT], bool modeset, int expected_errno)
{
	drmModeAtomicReq *req = drmModeAtomicAlloc();
	int ret, error;
	bool pass;

	if (!req) {
		failures++;
		fprintf(stderr, "FAIL %s: allocation\n", id);
		return;
	}
	for (unsigned int i = 0; i < PROPERTY_COUNT; i++) {
		if (drmModeAtomicAddProperty(req, p->id, p->property[i], values[i]) < 0) {
			failures++;
			fprintf(stderr, "FAIL %s: add property %s\n", id, names[i]);
			drmModeAtomicFree(req);
			return;
		}
	}
	errno = 0;
	ret = drmModeAtomicCommit(fd, req, DRM_MODE_ATOMIC_TEST_ONLY |
				 (modeset ? DRM_MODE_ATOMIC_ALLOW_MODESET : 0), NULL);
	error = ret ? errno : 0;
	/* Check the exact validation error, not just any failed ioctl. */
	pass = error == expected_errno;
	printf("%s crtc=%llu plane=%u case=%s expected_errno=%d errno=%d\n",
	       pass ? "PASS" : "FAIL", (unsigned long long)values[CRTC], p->id,
	       id, expected_errno, error);
	if (pass)
		passes++;
	else
		failures++;
	drmModeAtomicFree(req);
}

static int check_crtc(int fd, drmModePlaneRes *planes, unsigned int index,
		      const drmModeCrtc *crtc)
{
	struct plane primary, cursor;
	struct surface s[8] = {};
	drmModeFB2 *current;
	uint64_t base[PROPERTY_COUNT] = {}, v[PROPERTY_COUNT];
	uint32_t width = crtc->mode.hdisplay, height = crtc->mode.vdisplay;
	uint32_t storage_width;
	int ret = -1;
	static const struct {
		const char *name;
		enum property property;
		int64_t value;
		int expected_errno;
	} cursor_cases[] = {
		{ "cursor-left-clip", X, -32, 0 },
		{ "cursor-top-clip", Y, -32, 0 },
		{ "cursor-fully-left", X, -64, 0 },
		{ "cursor-fully-above", Y, -64, 0 },
		{ "cursor-fully-right", X, 4096, 0 },
		{ "cursor-position-overflow", X, INT32_MAX, ERANGE },
		{ "cursor-fractional-source", SX, 1, ENOSPC },
		{ "cursor-source-crop", SW, 32 << 16, ERANGE },
		{ "cursor-scale", W, 32, ERANGE },
	};

	current = drmModeGetFB2(fd, crtc->buffer_id);
	if (!current)
		return -1;
	ret = current->pixel_format == DRM_FORMAT_XRGB8888 ? 0 : -1;
	storage_width = current->pitches[0] / 4;
	/* GETFB2 returns owned GEM handles to the master. This FB has one plane. */
	if (current->handles[0])
		drmCloseBufferHandle(fd, current->handles[0]);
	drmModeFreeFB2(current);
	if (ret) {
		errno = EOPNOTSUPP;
		return -1;
	}
	ret = -1;
	if (find_plane(fd, planes, index, DRM_PLANE_TYPE_PRIMARY, &primary) ||
	    find_plane(fd, planes, index, DRM_PLANE_TYPE_CURSOR, &cursor))
		return -1;
	if (make_surface(fd, width, height, storage_width, DRM_FORMAT_XRGB8888, &s[0]) ||
	    make_surface(fd, width, height, width, DRM_FORMAT_RGB565, &s[1]) ||
	    make_surface(fd, 64, 64, 64, DRM_FORMAT_ARGB8888, &s[2]) ||
	    make_surface(fd, 32, 32, 32, DRM_FORMAT_ARGB8888, &s[3]) ||
	    make_surface(fd, 128, 128, 128, DRM_FORMAT_ARGB8888, &s[4]) ||
	    make_surface(fd, 64, 64, 128, DRM_FORMAT_ARGB8888, &s[5]) ||
	    make_surface(fd, 64, 64, 64, DRM_FORMAT_XRGB8888, &s[6]) ||
	    make_surface(fd, width * 2, height * 2, width * 2,
			 DRM_FORMAT_XRGB8888, &s[7]))
		goto out;
	base[CRTC] = crtc->crtc_id;
	base[FB] = s[0].fb;
	base[W] = width;
	base[H] = height;
	base[SW] = (uint64_t)width << 16;
	base[SH] = (uint64_t)height << 16;
	check(fd, "primary-control", &primary, base, false, 0);
	memcpy(v, base, sizeof(v));
	v[X] = 1;
	check(fd, "primary-position", &primary, v, true, EINVAL);
	memcpy(v, base, sizeof(v));
	v[SX] = 1;
	check(fd, "primary-fractional-source", &primary, v, true, ENOSPC);
	memcpy(v, base, sizeof(v));
	v[W]--;
	v[SW] -= 1u << 16;
	check(fd, "primary-not-fullscreen", &primary, v, true, EINVAL);
	memcpy(v, base, sizeof(v));
	v[W] /= 2;
	check(fd, "primary-scale", &primary, v, true, ERANGE);
	memcpy(v, base, sizeof(v));
	v[FB] = s[1].fb;
	check(fd, "primary-format-needs-modeset", &primary, v, false, EINVAL);
	check(fd, "primary-rgb565", &primary, v, true, 0);

	memcpy(v, base, sizeof(v));
	v[FB] = s[7].fb;
	v[SX] = (uint64_t)width << 16;
	v[SY] = (uint64_t)height << 16;
	check(fd, "primary-desktop-bottom-right", &primary, v, true, 0);
	v[SX] += 1u << 16;
	check(fd, "primary-desktop-outside-x", &primary, v, true, ENOSPC);
	v[SX] = 0;
	v[SY] += 1u << 16;
	check(fd, "primary-desktop-outside-y", &primary, v, true, ENOSPC);
	v[SY] = 0;
	v[SX] = 1;
	check(fd, "primary-desktop-fractional-x", &primary, v, true, EINVAL);
	v[SX] = 0;
	v[SY] = 1;
	check(fd, "primary-desktop-fractional-y", &primary, v, true, EINVAL);

	base[FB] = s[2].fb;
	base[W] = base[H] = 64;
	base[SW] = base[SH] = 64u << 16;
	check(fd, "cursor-control", &cursor, base, false, 0);
	for (unsigned int i = 0; i < ARRAY_SIZE(cursor_cases); i++) {
		memcpy(v, base, sizeof(v));
		v[cursor_cases[i].property] = cursor_cases[i].value;
		check(fd, cursor_cases[i].name, &cursor, v, false, cursor_cases[i].expected_errno);
	}
	memcpy(v, base, sizeof(v));
	v[X] = width - 32;
	v[Y] = height - 32;
	check(fd, "cursor-bottom-right-clip", &cursor, v, false, 0);
	for (unsigned int i = 3; i < 6; i++) {
		static const char * const bad_images[] = {
			"cursor-small-image", "cursor-large-image", "cursor-wrong-pitch",
		};

		memcpy(v, base, sizeof(v));
		v[FB] = s[i].fb;
		if (i == 3) {
			v[W] = v[H] = 32;
			v[SW] = v[SH] = 32u << 16;
		}
		check(fd, bad_images[i - 3], &cursor, v, false, EINVAL);
	}
	memcpy(v, base, sizeof(v));
	v[FB] = s[6].fb;
	check(fd, "cursor-wrong-format", &cursor, v, false, EINVAL);
	check(fd, "cursor-control-after-rejections", &cursor, base, false, 0);
	ret = 0;
out:
	for (unsigned int i = 0; i < ARRAY_SIZE(s); i++) {
		struct drm_mode_destroy_dumb destroy = { .handle = s[i].handle };

		if (s[i].fb && drmModeRmFB(fd, s[i].fb))
			ret = -1;
		if (s[i].handle && drmIoctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy))
			ret = -1;
	}
	return ret;
}

int main(int argc, char **argv)
{
	drmModeRes *res = NULL;
	drmModePlaneRes *planes = NULL;
	unsigned int active = 0;
	int fd, result = 1;

	setvbuf(stdout, NULL, _IONBF, 0);
	if (argc != 2) {
		fprintf(stderr, "usage: %s /dev/dri/cardN\n", argv[0]);
		return 2;
	}
	fd = open(argv[1], O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		perror("open");
		return 1;
	}
	if (drmSetClientCap(fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1) ||
	    drmSetClientCap(fd, DRM_CLIENT_CAP_ATOMIC, 1) || drmSetMaster(fd))
		goto out;
	res = drmModeGetResources(fd);
	planes = drmModeGetPlaneResources(fd);
	if (!res || !planes)
		goto out;
	for (int i = 0; i < res->count_crtcs; i++) {
		drmModeCrtc *crtc = drmModeGetCrtc(fd, res->crtcs[i]);
		int ret;

		if (!crtc)
			goto out;
		if (!crtc->mode_valid) {
			drmModeFreeCrtc(crtc);
			continue;
		}
		active++;
		ret = check_crtc(fd, planes, i, crtc);
		drmModeFreeCrtc(crtc);
		if (ret)
			goto out;
	}
	printf("TEST_ONLY: active_crtcs=%u passes=%u failures=%u (no scanout proof)\n",
	       active, passes, failures);
	result = !active || failures;
out:
	if (result && !failures)
		fprintf(stderr, "FAIL: setup or cleanup error: %s\n", strerror(errno));
	if (planes)
		drmModeFreePlaneResources(planes);
	if (res)
		drmModeFreeResources(res);
	close(fd);
	return result;
}
