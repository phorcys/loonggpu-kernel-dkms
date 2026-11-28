// SPDX-License-Identifier: MIT
/* Actual producer and libdrm event decoder, synthetic pipes instead of DRM. */
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <linux/sync_file.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

struct recorded_property {
	uint32_t object, property;
	uint64_t value;
};
static struct recorded_property properties[64];
static int property_count, fail_property = -1, commit_calls, commit_error;
static uint32_t commit_flags;
static int event_pipe[2], fence_pipe[2][2], sync_status = 1;
static bool sync_error;
static int record_property(drmModeAtomicReq *req, uint32_t object,
			   uint32_t property, uint64_t value);
static int submit(int fd, drmModeAtomicReq *req, uint32_t flags, void *data);
static int sync_ioctl(int fd, unsigned long request, ...);
static int remove_fb(int fd, uint32_t fb);
static int destroy_dumb(int fd, unsigned long request, void *arg);
static int unmap(void *addr, size_t size);
static int release_calls, release_fail;
static drmModeRes *cursor_resources(int fd);
static drmModePlaneRes *cursor_planes(int fd);
static drmModePlane *cursor_plane(int fd, uint32_t id);
static drmModeObjectProperties *cursor_properties(int fd, uint32_t id, uint32_t type);
static drmModePropertyRes *cursor_property(int fd, uint32_t id);
static unsigned int cursor_failure;

#define drmModeGetResources cursor_resources
#define drmModeGetPlaneResources cursor_planes
#define drmModeGetPlane cursor_plane
#define drmModeObjectGetProperties cursor_properties
#define drmModeGetProperty cursor_property
#define drmModeAtomicAddProperty record_property
#define drmModeAtomicCommit submit
#define ioctl sync_ioctl
#define drmModeRmFB remove_fb
#define drmIoctl destroy_dumb
#define munmap unmap
#define main desktop_main
#ifndef DESKTOP_SOURCE
#define DESKTOP_SOURCE "../tools/loonggpu-kms-desktop.c"
#endif
#include DESKTOP_SOURCE
#undef drmModeGetResources
#undef drmModeGetPlaneResources
#undef drmModeGetPlane
#undef drmModeObjectGetProperties
#undef drmModeGetProperty
#undef main
#undef drmModeRmFB
#undef drmIoctl
#undef munmap
#undef ioctl
#undef drmModeAtomicCommit
#undef drmModeAtomicAddProperty

static drmModeRes *cursor_resources(int fd)
{
	drmModeRes *r = calloc(1, sizeof(*r));

	(void)fd;
	assert(r);
	r->count_crtcs = cursor_failure == 7 ? 1 : 2;
	r->crtcs = malloc(2 * sizeof(*r->crtcs));
	assert(r->crtcs);
	r->crtcs[0] = 31;
	r->crtcs[1] = 50;
	return r;
}

static drmModePlaneRes *cursor_planes(int fd)
{
	drmModePlaneRes *r = calloc(1, sizeof(*r));

	(void)fd;
	assert(r);
	r->count_planes = 3;
	r->planes = malloc(3 * sizeof(*r->planes));
	assert(r->planes);
	for (unsigned int i = 0; i < 3; i++)
		r->planes[i] = 71 + i;
	return r;
}

static drmModePlane *cursor_plane(int fd, uint32_t id)
{
	drmModePlane *p;

	(void)fd;
	assert(id >= 71 && id <= 73);
	if (cursor_failure == 4) {
		errno = EIO;
		return NULL;
	}
	p = calloc(1, sizeof(*p));
	assert(p);
	p->plane_id = id;
	p->possible_crtcs = id == 72 ? 2 : 1;
	if (cursor_failure == 1 && id == 71)
		p->fb_id = 99;
	if (cursor_failure == 2)
		p->possible_crtcs = id == 71 ? 3 : 0;
	return p;
}

static drmModeObjectProperties *cursor_properties(int fd, uint32_t id, uint32_t type)
{
	drmModeObjectProperties *p;

	(void)fd;
	assert(type == DRM_MODE_OBJECT_PLANE && id >= 71 && id <= 73);
	if (cursor_failure == 5) {
		errno = EIO;
		return NULL;
	}
	p = calloc(1, sizeof(*p));
	assert(p);
	p->count_props = NPROPS + 1;
	p->props = calloc(p->count_props, sizeof(*p->props));
	p->prop_values = calloc(p->count_props, sizeof(*p->prop_values));
	assert(p->props && p->prop_values);
	for (unsigned int k = 0; k <= NPROPS; k++)
		p->props[k] = 100 + k;
	p->prop_values[NPROPS] = ((id == 73 && cursor_failure != 3) ||
				  (id == 72 && cursor_failure == 8)) ?
		DRM_PLANE_TYPE_PRIMARY : DRM_PLANE_TYPE_CURSOR;
	p->prop_values[X] = 17;
	p->prop_values[Y] = 23;
	p->prop_values[W] = p->prop_values[H] = 64;
	p->prop_values[SW] = p->prop_values[SH] = 64 << 16;
	return p;
}

static drmModePropertyRes *cursor_property(int fd, uint32_t id)
{
	drmModePropertyRes *p = calloc(1, sizeof(*p));

	(void)fd;
	assert(p && id >= 100 && id <= 100 + NPROPS);
	p->prop_id = id;
	snprintf(p->name, sizeof(p->name), "%s", id == 100 + NPROPS ? "type" : names[id - 100]);
	return p;
}

static int record_property(drmModeAtomicReq *req, uint32_t object,
			   uint32_t property, uint64_t value)
{
	assert(req);
	if (property_count == fail_property) {
		errno = ENOMEM;
		return -1;
	}
	assert(property_count < 64);
	properties[property_count++] =
		(struct recorded_property){ object, property, value };
	return property_count - 1;
}

static int sync_ioctl(int fd, unsigned long request, ...)
{
	struct sync_file_info *info;
	va_list args;

	assert(fd == fence_pipe[0][0] || fd == fence_pipe[1][0]);
	assert(request == SYNC_IOC_FILE_INFO);
	if (sync_error) {
		errno = ENOTTY;
		return -1;
	}
	va_start(args, request);
	info = va_arg(args, struct sync_file_info *);
	va_end(args);
	assert(!info->num_fences && !info->sync_fence_info);
	info->status = sync_status;
	return 0;
}

static void emit_event(struct completion *c, unsigned int crtc)
{
	struct drm_event_vblank event = {
		.base = { .type = DRM_EVENT_FLIP_COMPLETE,
			  .length = sizeof(event) },
		.user_data = (uintptr_t)c,
		.crtc_id = crtc,
		.sequence = 123,
		.tv_sec = 1,
		.tv_usec = 200,
	};

	assert(write(event_pipe[1], &event, sizeof(event)) == sizeof(event));
}

static void setup_completion(struct completion *c)
{
	assert(!pipe(event_pipe));
	for (int i = 0; i < OUTPUTS; i++) {
		assert(!pipe(fence_pipe[i]));
		c->fence[i] = fence_pipe[i][0];
		assert(write(fence_pipe[i][1], "x", 1) == 1);
	}
}

static void finish_completion(struct completion *c)
{
	close_fences(c);
	for (int i = 0; i < OUTPUTS; i++) {
		assert(fcntl(fence_pipe[i][0], F_GETFD) == -1 &&
		       errno == EBADF);
		close(fence_pipe[i][1]);
	}
	close(event_pipe[0]);
	close(event_pipe[1]);
}

static int submit(int fd, drmModeAtomicReq *req, uint32_t flags, void *data)
{
	struct completion *c = data;

	(void)fd;
	assert(req);
	commit_calls++;
	commit_flags = flags;
	if (commit_error) {
		errno = EIO;
		return -1;
	}
	if (flags & DRM_MODE_ATOMIC_TEST_ONLY) {
		assert(!data && property_count == OUTPUTS * (NPROPS + 1));
		return 0;
	}
	assert(c && property_count == OUTPUTS * (NPROPS + 2));
	for (int i = 0; i < OUTPUTS; i++) {
		struct recorded_property p =
			properties[i * (NPROPS + 2) + NPROPS + 1];

		assert(p.object == c->crtc[i] &&
		       p.value == (uintptr_t)&c->fence[i]);
		c->fence[i] = fence_pipe[i][0];
		assert(write(fence_pipe[i][1], "x", 1) == 1);
	}
	/* Different CRTCs can complete in either order. */
	emit_event(c, c->crtc[1]);
	emit_event(c, c->crtc[0]);
	return 0;
}

static int remove_fb(int fd, uint32_t fb)
{
	assert(fd == 123 && fb == 42 && release_calls++ == 0);
	errno = EBUSY;
	return release_fail & 1 ? -1 : 0;
}

static int unmap(void *addr, size_t size)
{
	assert(addr && size == 8192 && release_calls++ == 1);
	errno = EINVAL;
	return release_fail & 2 ? -1 : 0;
}

static int destroy_dumb(int fd, unsigned long request, void *arg)
{
	struct drm_mode_destroy_dumb *destroy = arg;

	assert(fd == 123 && request == DRM_IOCTL_MODE_DESTROY_DUMB &&
	       destroy->handle == 43);
	assert(release_calls++ == 2);
	errno = ENOENT;
	return release_fail & 4 ? -1 : 0;
}

static void test_release(void)
{
	for (int fail = 0; fail < 8; fail++) {
		char map;
		struct surface s = {
			.fb = 42, .handle = 43, .map = &map, .size = 8192
		};

		release_calls = 0;
		release_fail = fail;
		assert(destroy_surface(123, &s) == (fail ? -1 : 0));
		assert(release_calls == 3 && !s.fb && !s.handle && !s.map);
		if (fail)
			assert(errno == (fail & 1 ? EBUSY :
					 fail & 2 ? EINVAL :
						    ENOENT));
		assert(!destroy_surface(123, &s) && release_calls == 3);
	}
}

static void test_layout(void)
{
	struct output out[2] = { { .width = 1920, .height = 1200 },
				 { .width = 1920, .height = 1080 } };
	uint32_t w, h;

	assert(!desktop_layout(out, false, &w, &h));
	assert(w == 3840 && h == 1200 && out[1].x == 1920 && !out[1].y);
	assert(!desktop_layout(out, true, &w, &h));
	assert(w == 1920 && h == 2280 && !out[1].x && out[1].y == 1200);
	for (int i = 0; i < 2; i++) {
		out[i].width = 4096;
		out[i].height = 2160;
	}
	assert(!desktop_layout(out, false, &w, &h) && w == 8192 && h == 2160);
	assert(!desktop_layout(out, true, &w, &h) && w == 4096 && h == 4320);
	out[1].width = UINT32_MAX;
	assert(desktop_layout(out, false, &w, &h) == -1);
	out[1].width = 4097;
	assert(desktop_layout(out, false, &w, &h) == -1);
	out[1].width = 0;
	assert(desktop_layout(out, false, &w, &h) == -1);
	out[1].width = 1920;
	out[1].height = 2161;
	assert(desktop_layout(out, true, &w, &h) == -1);
}

static uint32_t pixel(const struct surface *s, uint32_t x, uint32_t y)
{
	const char *row = (char *)s->map + s->offset + (size_t)y * s->pitch;

	return s->format == DRM_FORMAT_RGB565 ? ((const uint16_t *)row)[x] :
					      ((const uint32_t *)row)[x];
}

static void test_paint(void)
{
	const uint32_t expected[2][2][5] = {
		{
			{ 0xffffff, 0x0000ff, 0xff00ff, 0x00ffff, 0xffff00 },
			{ 0xffff00, 0xff0000, 0x00ff00, 0x0000ff, 0xffffff },
		}, {
			{ 0xffff, 0x001f, 0xf81f, 0x07ff, 0xffe0 },
			{ 0xffe0, 0xf800, 0x07e0, 0x001f, 0xffff },
		},
	};

	for (int test = 0; test < 4; test++) {
		int vertical = test & 1, rgb = test >> 1;
		unsigned int cpp = rgb ? 2 : 4;
		struct output out[2] = { { .width = 64, .height = 48 },
					 { .width = 80, .height = 64 } };
		struct surface s = { .format = rgb ? DRM_FORMAT_RGB565 :
						    DRM_FORMAT_XRGB8888, .offset = 256 };
		uint32_t w, h;

		assert(!desktop_layout(out, vertical, &w, &h));
		s.pitch = (w * cpp + 255) & ~255;
		s.size = s.offset + s.pitch * h;
		s.map = malloc(s.size + 32);
		assert(s.map);
		memset((char *)s.map + s.size, 0xa5, 32);
		for (unsigned int phase = 0; phase < 2; phase++) {
			paint(out, &s, phase);
			for (int i = 0; i < 2; i++) {
				struct output *o = &out[i];
				const uint32_t *e = expected[rgb][i ^ phase];

				assert(pixel(&s, o->x, o->y) == e[0]);
				assert(pixel(&s, o->x + o->width - 1,
					     o->y + o->height - 1) == e[0]);
				assert(pixel(&s, o->x + 8, o->y + 8) == e[1]);
				assert(pixel(&s, o->x + o->width / 2,
					     o->y + 8) == e[2]);
				assert(pixel(&s, o->x + 8,
					     o->y + o->height / 2) == e[3]);
				assert(pixel(&s, o->x + o->width / 2,
					     o->y + o->height / 2) == e[4]);
			}
			for (uint32_t y = 0; y < h; y++) {
				for (uint32_t x = 0; x < s.pitch / cpp; x++) {
					bool inside = false;

					for (int i = 0; i < 2; i++)
						inside |=
							x >= out[i].x &&
							x < out[i].x + out[i].width &&
							y >= out[i].y &&
							y < out[i].y + out[i].height;
					if (!inside)
						assert(pixel(&s, x, y) ==
						       (rgb ? 0x2020 : 0x20202020));
				}
			}
			for (uint32_t i = 0; i < s.offset; i++)
				assert(((unsigned char *)s.map)[i] == 0x20);
			for (int i = 0; i < 32; i++)
				assert(((unsigned char *)s.map)[s.size + i] ==
				       0xa5);
		}
		free(s.map);
	}
}

static void test_requests(void)
{
	struct output out[2] = {
		{ .crtc = 31, .plane = 42, .width = 1920, .height = 1200 },
		{ .crtc = 50, .plane = 61, .width = 1920, .height = 1080 }
	};
	struct surface s = { .fb = 123 };
	struct completion c = {};
	uint32_t w, h;

	for (int i = 0; i < 2; i++) {
		out[i].active_property = 90 + i;
		out[i].fence_property = 92 + i;
		for (int k = 0; k < NPROPS; k++) {
			out[i].property[k] = 100 + i * NPROPS + k;
			out[i].saved[k] = 1000 + i * NPROPS + k;
		}
	}
	for (int vertical = 0; vertical < 2; vertical++) {
		assert(!desktop_layout(out, vertical, &w, &h));
		for (int restoring = 0; restoring < 2; restoring++) {
			property_count = 0;
			assert(!commit(-1, out, restoring ? NULL : &s,
				       DRM_MODE_ATOMIC_TEST_ONLY |
					       DRM_MODE_ATOMIC_ALLOW_MODESET,
				       NULL));
			assert(commit_flags == (DRM_MODE_ATOMIC_TEST_ONLY |
						DRM_MODE_ATOMIC_ALLOW_MODESET));
			for (int i = 0; i < 2; i++) {
				uint64_t expected[NPROPS] = {
					123,
					out[i].crtc,
					0,
					0,
					out[i].width,
					out[i].height,
					(uint64_t)(vertical ? 0 : i * 1920)
						<< 16,
					(uint64_t)(vertical ? i * 1200 : 0)
						<< 16,
					(uint64_t)out[i].width << 16,
					(uint64_t)out[i].height << 16
				};

				for (int k = 0; k < NPROPS; k++) {
					struct recorded_property p =
						properties[i * (NPROPS + 1) + k];

					assert(p.object == out[i].plane &&
					       p.property ==
						       out[i].property[k]);
					assert(p.value ==
					       (restoring ? out[i].saved[k] :
							    expected[k]));
				}
			}
		}
	}
	/* Construction failure cannot submit half of a dual-output state. */
	for (int fail = 0; fail < OUTPUTS * (NPROPS + 2); fail++) {
		property_count = 0;
		commit_calls = 0;
		fail_property = fail;
		assert(commit(-1, out, &s, DRM_MODE_PAGE_FLIP_EVENT, &c) == -1);
		assert(!commit_calls && c.fence[0] == -1 && c.fence[1] == -1);
	}
	fail_property = -1;
	for (int nonblock = 0; nonblock < 2; nonblock++) {
		uint32_t flags = DRM_MODE_PAGE_FLIP_EVENT |
				 (nonblock ? DRM_MODE_ATOMIC_NONBLOCK :
					     DRM_MODE_ATOMIC_ALLOW_MODESET);

		assert(!pipe(event_pipe));
		for (int i = 0; i < 2; i++)
			assert(!pipe(fence_pipe[i]));
		property_count = 0;
		commit_calls = 0;
		assert(!commit(event_pipe[0], out, &s, flags, &c));
		assert(commit_calls == 1 && commit_flags == flags &&
		       c.events == ALL_OUTPUTS);
		finish_completion(&c);
	}
	property_count = 0;
	commit_error = 1;
	assert(commit(-1, out, &s, DRM_MODE_PAGE_FLIP_EVENT, &c) == -1);
	assert(!c.events && c.fence[0] == -1 && c.fence[1] == -1);
	commit_error = 0;
}

static void test_completion(void)
{
	for (int test = 0; test < 7; test++) {
		struct completion c = { .crtc = { 31, 50 } };
		int ret;

		setup_completion(&c);
		emit_event(&c, 31);
		if (test != 3)
			emit_event(&c, 50);
		if (test == 1)
			emit_event(&c, 31);
		if (test == 2)
			emit_event(&c, 99);
		if (test == 4) {
			char byte;

			/* One event is not proof that its output fence completed. */
			assert(read(fence_pipe[1][0], &byte, 1) == 1);
		}
		sync_status = test == 5 ? -EIO : 1;
		sync_error = test == 6;
		ret = wait_completion(event_pipe[0], &c, 5);
		assert(ret == (test ? -1 : 0));
		if (test == 1 || test == 2)
			assert(errno == EPROTO);
		if (test == 3 || test == 4)
			assert(errno == ETIMEDOUT);
		if (test == 5)
			assert(errno == EIO);
		if (test == 6)
			assert(errno == ENOTTY);
		finish_completion(&c);
	}
}

static void test_options(void)
{
	struct options o;
	char *base[] = { "tool", "CARD", "horizontal" };
	static char *cursor[] = { "tool", "CARD", "cursor", "--dma-heap", "/heap",
				  "--sw-sync", "/sync" };
	char *all[] = { "tool", "CARD", "vertical", "--sw-sync", "/sync",
			"--rgb565", "--dma-heap", "/heap" };
	char *bad[][8] = {
		{ "tool", "CARD", "cursor", "--rgb565" },
		{ "tool", "CARD", "diagonal" },
		{ "tool", "CARD", "horizontal", "--rgb565", "--rgb565" },
		{ "tool", "CARD", "horizontal", "--dma-heap" },
		{ "tool", "CARD", "horizontal", "--sw-sync", "/sync" },
		{ "tool", "CARD", "horizontal", "--dma-heap", "--rgb565" },
		{ "tool", "CARD", "horizontal", "--dma-heap", "/a", "--dma-heap", "/b" },
		{ "tool", "CARD", "horizontal", "--unknown" },
		{ "tool", "CARD", "horizontal", "--sw-sync", "/a", "--sw-sync", "/b" },
	};

	assert(!parse_options(3, base, &o));
	assert(o.format == DRM_FORMAT_XRGB8888 && !o.heap && !o.sync);
	assert(!parse_options(3, cursor, &o) && o.cursor && o.format == DRM_FORMAT_ARGB8888);
	assert(!parse_options(7, cursor, &o) && o.cursor && o.heap && o.sync);
	assert(!parse_options(8, all, &o));
	assert(o.format == DRM_FORMAT_RGB565 && !strcmp(o.heap, "/heap") &&
	       !strcmp(o.sync, "/sync"));
	assert(parse_options(1, base, &o) == -1);
	for (unsigned int i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		int n = 0;

		while (n < 8 && bad[i][n])
			n++;
		assert(parse_options(n, bad[i], &o) == -1);
	}
}

static void test_cursor_pattern(void)
{
	struct output out[OUTPUTS] = {};
	struct surface s = { .format = DRM_FORMAT_ARGB8888, .offset = 256,
			     .pitch = 256, .size = 256 + 64 * 256 };

	s.map = malloc(s.size + 32);
	assert(s.map);
	memset((char *)s.map + s.size, 0xa5, 32);
	for (unsigned int phase = 0; phase < 2; phase++) {
		paint(out, &s, phase);
		for (unsigned int y = 0; y < 64; y++) {
			for (unsigned int x = 0; x < 64; x++) {
				uint32_t expected = 0xff000000;

				if (x == 30 || x == 31 || x == 32 || x == 33 ||
				    y == 30 || y == 31 || y == 32 || y == 33)
					expected = phase ? 0xffff0000 : 0xff00ffff;
				if (x <= 1 || x >= 62 || y <= 1 || y >= 62)
					expected = phase ? 0xffffff00 : 0xffffffff;
				assert(pixel(&s, x, y) == expected);
			}
		}
		for (unsigned int i = 0; i < 256; i++)
			assert(((unsigned char *)s.map)[i] == 0x20);
		for (unsigned int i = 0; i < 32; i++)
			assert(((unsigned char *)s.map)[s.size + i] == 0xa5);
	}
	free(s.map);
}

static void test_cursor_outputs(void)
{
	for (cursor_failure = 0; cursor_failure <= 8; cursor_failure++) {
		struct output out[OUTPUTS] = {
			{ .crtc = 31, .plane = 42, .width = 1920, .height = 1200,
			  .active_property = 90, .fence_property = 92 },
			{ .crtc = 50, .plane = 61, .width = 1920, .height = 1080,
			  .active_property = 91, .fence_property = 93 },
		};
		struct surface s = { .fb = 123, .format = DRM_FORMAT_ARGB8888 };

		if (cursor_failure == 6)
			out[0].width = 63;
		assert(cursor_outputs(-1, out) == (cursor_failure ? -1 : 0));
		if (cursor_failure)
			continue;
		for (unsigned int i = 0; i < OUTPUTS; i++) {
			assert(out[i].plane == 71 + i);
			assert(out[i].width == 64 && out[i].height == 64);
			assert(!out[i].x && !out[i].y);
			assert(out[i].dst_x == 928 && out[i].dst_y == (i ? 508 : 568));
		}
		for (unsigned int restore = 0; restore < 2; restore++) {
			property_count = 0;
			assert(!submit_commit(-1, out, restore ? NULL : &s,
					      DRM_MODE_ATOMIC_TEST_ONLY, NULL, -1));
			assert(property_count == 2 * (NPROPS + 1));
			for (unsigned int i = 0; i < OUTPUTS; i++) {
				const uint64_t expected[NPROPS] = {
					123, out[i].crtc, 928, i ? 508 : 568, 64, 64,
					0, 0, 64 << 16, 64 << 16,
				};

				for (unsigned int k = 0; k < NPROPS; k++) {
					struct recorded_property p =
						properties[i * (NPROPS + 1) + k];

					assert(p.object == 71 + i && p.property == 100 + k);
					assert(p.value == (restore ? out[i].saved[k] :
								    expected[k]));
				}
			}
		}
	}
}

int main(void)
{
	test_options();
	test_release();
	test_layout();
	test_paint();
	test_cursor_pattern();
	test_cursor_outputs();
	test_requests();
	test_completion();
	puts("KMS desktop: layout, patterns, dual requests, restoration, events and fences PASS");
	return 0;
}
