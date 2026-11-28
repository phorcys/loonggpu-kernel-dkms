// SPDX-License-Identifier: MIT
/* Run the real visual tool's surface/request builders without a DRM device. */
#define main kms_flip_main
#define drmIoctl mock_drm_ioctl
#define drmModeAddFB2 mock_add_fb
#define drmModeSetPlane mock_set_plane
#define drmModeRmFB mock_rm_fb
#define mmap mock_mmap
#define munmap mock_munmap
#include "../tools/loonggpu-kms-flip.c"
#undef main
#include <assert.h>
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

static unsigned char *memory;
static struct drm_mode_create_dumb allocation;
static unsigned int fb_count, removed;
static bool alias_fails, expect_alias;
static struct {
	uint32_t width, height, format, pitch, offset, handle;
} frames[2];

int mock_drm_ioctl(int fd, unsigned long request, void *arg)
{
	assert(fd == 10);
	if (request == DRM_IOCTL_MODE_CREATE_DUMB) {
		struct drm_mode_create_dumb *c = arg;

		assert(!memory && c->width < 1024 && c->height < 1024);
		c->handle = 7;
		c->pitch = (c->width * (c->bpp / 8) + 255) & ~255u;
		c->size = (uint64_t)c->pitch * c->height;
		allocation = *c;
		memory = malloc(c->size + 32);
		assert(memory);
		memset(memory, 0xa5, c->size + 32);
	} else if (request == DRM_IOCTL_MODE_MAP_DUMB) {
		struct drm_mode_map_dumb *m = arg;

		assert(m->handle == 7);
		m->offset = 0;
	} else {
		struct drm_mode_destroy_dumb *d = arg;

		assert(request == DRM_IOCTL_MODE_DESTROY_DUMB && d->handle == 7);
		free(memory);
		memory = NULL;
	}
	return 0;
}

void *mock_mmap(void *addr, size_t size, int prot, int flags, int fd, off_t offset)
{
	assert(!addr && size == allocation.size && prot == (PROT_READ | PROT_WRITE));
	assert(flags == MAP_SHARED && fd == 10 && !offset);
	return memory;
}

int mock_munmap(void *addr, size_t size)
{
	assert(addr == memory && size == allocation.size);
	for (unsigned int i = 0; i < 32; i++)
		assert(memory[size + i] == 0xa5);
	return 0;
}

int mock_add_fb(int fd, uint32_t width, uint32_t height, uint32_t format,
		const uint32_t handles[4], const uint32_t pitches[4],
		const uint32_t offsets[4], uint32_t *id, uint32_t flags)
{
	unsigned int i = fb_count;

	assert(fd == 10 && !flags && i < 2 && handles[0] == 7);
	assert(pitches[0] == allocation.pitch);
	assert((uint64_t)offsets[0] + (height - 1) * pitches[0] +
	       width * (allocation.bpp / 8) <= allocation.size);
	if (alias_fails && i == 1) {
		errno = ENOMEM;
		return -1;
	}
	frames[i].width = width;
	frames[i].height = height;
	frames[i].format = format;
	frames[i].pitch = pitches[0];
	frames[i].offset = offsets[0];
	frames[i].handle = handles[0];
	*id = 101 + fb_count++;
	return 0;
}

int mock_rm_fb(int fd, uint32_t id)
{
	assert(fd == 10 && id >= 101 && id < 101 + fb_count);
	removed++;
	return 0;
}

int mock_set_plane(int fd, uint32_t plane, uint32_t crtc, uint32_t fb, uint32_t flags,
		   int32_t x, int32_t y, uint32_t w, uint32_t h,
		   uint32_t sx, uint32_t sy, uint32_t sw, uint32_t sh)
{
	assert(fd == 10 && plane == 99 && crtc == 88 && !flags);
	assert(!x && !y && w == 128 && h == 96 && sw == 128u << 16 && sh == 96u << 16);
	assert(fb == (expect_alias ? 102u : 101u));
	assert(sx == (expect_alias ? 0 : source_x << 16));
	assert(sy == (expect_alias ? 0 : source_y << 16));
	return 0;
}

static uint32_t pixel(unsigned int x, unsigned int y)
{
	void *row = memory + (size_t)y * allocation.pitch;

	return allocation.bpp == 16 ? ((uint16_t *)row)[x] : ((uint32_t *)row)[x];
}

int main(void)
{
	drmModeModeInfo mode = { .hdisplay = 128, .vdisplay = 96 };
	const unsigned int origins[][2] = { {0, 0}, {1, 0}, {0, 1}, {65, 17} };

	for (unsigned int bpp = 16; bpp <= 32; bpp += 16) {
		for (unsigned int i = 0; i < ARRAY_SIZE(origins); i++) {
			struct surface surface = {};

			primary_bpp = bpp;
			source_x = origins[i][0];
			source_y = origins[i][1];
			window_test = true;
			fb_count = removed = 0;
			assert(!make_surface(10, &mode, &surface, 0));
			assert(fb_count == 2 && surface.handle == 7);
			assert(frames[0].width == 128 + source_x &&
			       frames[0].height == 96 + source_y);
			assert(!frames[0].offset &&
			       frames[1].width == 128 && frames[1].height == 96);
			assert(frames[1].offset ==
			       source_y * allocation.pitch + source_x * (bpp / 8));
			assert(frames[1].pitch == frames[0].pitch &&
			       frames[1].handle == frames[0].handle);
			assert(frames[1].format ==
			       (bpp == 16 ? DRM_FORMAT_RGB565 : DRM_FORMAT_XRGB8888));
			assert(pixel(source_x, source_y) == (bpp == 16 ? 0xffffu : 0xffffffu));
			assert(pixel(source_x + 127, source_y + 95) ==
			       (bpp == 16 ? 0xffffu : 0xffffffu));
			assert(pixel(source_x + 30, source_y + 30) == (bpp == 16 ? 0x1fu : 0xffu));
			assert(pixel(source_x + 90, source_y + 30) ==
			       (bpp == 16 ? 0xf81fu : 0xff00ffu));
			assert(pixel(source_x + 30, source_y + 60) ==
			       (bpp == 16 ? 0x7ffu : 0xffffu));
			assert(pixel(source_x + 90, source_y + 60) ==
			       (bpp == 16 ? 0xffe0u : 0xffff00u));
			if (source_x || source_y)
				assert(pixel(0, 0) == (bpp == 16 ? 0x4444u : 0x44444444u));
			for (unsigned int a = 0; a < 2; a++) {
				expect_alias = a;
				assert(!show_window(10, 99, 88, &surface, &mode, a));
			}
			assert(!destroy_surface(10, &surface));
			assert(removed == 2 && !memory);
		}
	}
	for (unsigned int index = 0; index <= 5; index++) {
		struct surface surface = {};
		drmModeModeInfo size = index >= 3 ?
			(drmModeModeInfo){ .hdisplay = 64, .vdisplay = 64 } : mode;

		/* Ordinary tests and cursor images retain their original dimensions. */
		window_test = index >= 3;
		fb_count = removed = 0;
		assert(!make_surface(10, &size, &surface, index));
		assert(fb_count == 1 && !surface.alias);
		assert(allocation.width == size.hdisplay && allocation.height == size.vdisplay);
		assert(!destroy_surface(10, &surface) && removed == 1 && !memory);
	}
	{
		struct surface surface = {};

		window_test = alias_fails = true;
		fb_count = removed = 0;
		assert(make_surface(10, &mode, &surface, 0) == -1 && errno == ENOMEM);
		assert(surface.handle && surface.fb && !surface.alias);
		assert(!destroy_surface(10, &surface) && removed == 1 && !memory);
	}
	puts("KMS window tool: patterns, BO/FB bounds, request equivalence and cleanup PASS");
	return 0;
}
