// SPDX-License-Identifier: MIT
/* Real test producer, fork and libdrm decoding; DRM/DMA/SW_SYNC ioctls are shims. */
#include <assert.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <poll.h>
#include <fcntl.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

static int fake_ioctl(int fd, unsigned long request, ...);
static int fake_drm_ioctl(int fd, unsigned long request, void *arg);
static int fake_open(const char *path, int flags, ...);
static int fake_prime(int fd, int dma_buf, uint32_t *handle);
static int fake_addfb(int fd, uint32_t width, uint32_t height, uint32_t format,
		      const uint32_t handles[4], const uint32_t pitches[4],
		      const uint32_t offsets[4], uint32_t *fb, uint32_t flags);
static int fake_rmfb(int fd, uint32_t fb);
static void *fake_mmap(void *addr, size_t size, int prot, int flags, int fd, off_t offset);
static int fake_property(drmModeAtomicReq *req, uint32_t obj, uint32_t prop, uint64_t value);
static int fake_commit(int fd, drmModeAtomicReq *req, uint32_t flags, void *data);
#define ioctl fake_ioctl
#define drmIoctl fake_drm_ioctl
#define open fake_open
#define drmPrimeFDToHandle fake_prime
#define drmModeAddFB2 fake_addfb
#define drmModeRmFB fake_rmfb
#define mmap fake_mmap
#define drmModeAtomicAddProperty fake_property
#define drmModeAtomicCommit fake_commit
#define main desktop_main
#include "../tools/loonggpu-kms-desktop.c"
#undef main
#undef ioctl
#undef drmIoctl
#undef open
#undef drmPrimeFDToHandle
#undef drmModeAddFB2
#undef drmModeRmFB
#undef mmap
#undef drmModeAtomicAddProperty
#undef drmModeAtomicCommit

static int input_pipe[2], events[2], output_pipe[2][2], nullfd;
static int heap_fd = 991, drm_fd = 992, buffer_fd = -1;
static int allocation_error, map_error, import_error, fb_error, sync_error;
static int closes, removes, syncs, stage, properties;
static pid_t consumer;
static bool early, blocking, producer_fail;
static pid_t parent_pid;
static int *out_ptr[2];
static uint32_t expected_format, expected_pitch, expected_width, expected_height;
static bool native;

static int fake_open(const char *path, int flags, ...)
{
	if (!strcmp(path, "/test/sw_sync"))
		return dup(input_pipe[1]);
	return open(path, flags);
}

static int fake_ioctl(int fd, unsigned long request, ...)
{
	va_list args;
	void *arg;

	va_start(args, request);
	arg = va_arg(args, void *);
	va_end(args);
	if (request == DMA_HEAP_IOCTL_ALLOC) {
		struct dma_heap_allocation_data *a = arg;

		assert(fd == heap_fd && a->len == 256 + expected_pitch * expected_height);
		assert(a->fd_flags == (O_RDWR | O_CLOEXEC) && !a->heap_flags);
		if (allocation_error) {
			errno = ENOMEM;
			return -1;
		}
		buffer_fd = dup(nullfd);
		a->fd = buffer_fd;
		return 0;
	}
	if (request == DMA_BUF_IOCTL_SYNC) {
		struct dma_buf_sync *sync = arg;

		assert(fd == buffer_fd);
		if (sync_error == stage + 1 || (producer_fail && getpid() != parent_pid)) {
			errno = EIO;
			return -1;
		}
		assert(sync->flags == (DMA_BUF_SYNC_WRITE | (stage ? DMA_BUF_SYNC_END : 0)));
		stage ^= 1;
		syncs++;
		return 0;
	}
	if (request == SW_SYNC_IOC_CREATE_FENCE) {
		struct sw_sync_create_fence_data *f = arg;

		assert(f->value == 1 && !strcmp(f->name, "LG200-KMS-input"));
		f->fence = dup(input_pipe[0]);
		return 0;
	}
	if (request == SW_SYNC_IOC_INC) {
		assert(*(uint32_t *)arg == 1);
		return write(fd, "s", 1) == 1 ? 0 : -1;
	}
	if (request == SYNC_IOC_FILE_INFO) {
		struct sync_file_info *info = arg;
		struct pollfd p = { .fd = fd, .events = POLLIN };

		assert(poll(&p, 1, 0) >= 0);
		info->status = !!(p.revents & POLLIN);
		return 0;
	}
	assert(false);
	return -1;
}

static int fake_drm_ioctl(int fd, unsigned long request, void *arg)
{
	assert(fd == drm_fd);
	if (request == DRM_IOCTL_MODE_CREATE_DUMB) {
		struct drm_mode_create_dumb *create = arg;

		assert(native && create->width == expected_width);
		assert(create->height == expected_height +
		       (expected_format == DRM_FORMAT_ARGB8888));
		assert(create->bpp == (expected_format == DRM_FORMAT_RGB565 ? 16 : 32));
		create->handle = 43;
		create->pitch = expected_pitch;
		create->size = (uint64_t)expected_pitch * create->height;
	} else if (request == DRM_IOCTL_MODE_MAP_DUMB) {
		struct drm_mode_map_dumb *map = arg;

		assert(native && map->handle == 43);
		map->offset = 4096;
	} else if (request == DRM_IOCTL_MODE_DESTROY_DUMB) {
		struct drm_mode_destroy_dumb *destroy = arg;

		assert(native && destroy->handle == 43);
		closes++;
	} else {
		struct drm_gem_close *close = arg;

		assert(!native && request == DRM_IOCTL_GEM_CLOSE && close->handle == 43);
		closes++;
	}
	return 0;
}

static int fake_prime(int fd, int dma_buf, uint32_t *handle)
{
	assert(fd == drm_fd && dma_buf == buffer_fd && !stage && syncs);
	if (import_error) {
		errno = EIO;
		return -1;
	}
	*handle = 43;
	return 0;
}

static int fake_addfb(int fd, uint32_t width, uint32_t height, uint32_t format,
		      const uint32_t handles[4], const uint32_t pitches[4],
		      const uint32_t offsets[4], uint32_t *fb, uint32_t flags)
{
	assert(fd == drm_fd && width == expected_width && height == expected_height && !flags);
	assert(format == expected_format && handles[0] == 43);
	assert(pitches[0] == expected_pitch);
	assert(offsets[0] == (native && expected_format != DRM_FORMAT_ARGB8888 ? 0 : 256));
	if (fb_error) {
		errno = EINVAL;
		return -1;
	}
	*fb = 42;
	return 0;
}

static int fake_rmfb(int fd, uint32_t fb)
{
	assert(fd == drm_fd && fb == 42);
	removes++;
	return 0;
}

static void *fake_mmap(void *addr, size_t size, int prot, int flags, int fd, off_t offset)
{
	assert(flags == MAP_SHARED);
	assert(native ? fd == drm_fd && offset == 4096 : fd == buffer_fd && !offset);
	if (map_error) {
		errno = ENOMEM;
		return MAP_FAILED;
	}
	return mmap(addr, size, prot, flags | MAP_ANONYMOUS, -1, 0);
}

static int fake_property(drmModeAtomicReq *req, uint32_t obj, uint32_t prop, uint64_t value)
{
	assert(req);
	properties++;
	if (prop == 900 || prop == 901) {
		assert(obj == 10 + prop - 900);
		out_ptr[prop - 900] = (int *)(uintptr_t)value;
	}
	if (prop == 910 || prop == 911) {
		assert(obj == 20 + prop - 910);
		assert(fence_status(value) == 0);
	}
	return properties;
}

static int fake_commit(int fd, drmModeAtomicReq *req, uint32_t flags, void *data)
{
	struct completion *c = data;

	assert(fd == drm_fd && req && c);
	assert(flags == (DRM_MODE_ATOMIC_NONBLOCK | DRM_MODE_PAGE_FLIP_EVENT));
	assert(properties == 2 * (NPROPS + 3));
	for (int i = 0; i < 2; i++) {
		assert(out_ptr[i] == &c->fence[i]);
		*out_ptr[i] = dup(output_pipe[i][0]);
	}
	consumer = fork();
	assert(consumer >= 0);
	if (!consumer) {
		struct pollfd p = { .fd = input_pipe[0], .events = POLLIN };

		alarm(5);
		if (!early && poll(&p, 1, 4000) != 1)
			_exit(2);
		for (int i = 1; i >= 0; i--) {
			struct drm_event_vblank e = {
				.base = { DRM_EVENT_FLIP_COMPLETE, sizeof(e) },
				.user_data = (uintptr_t)c, .crtc_id = c->crtc[i],
			};

			assert(write(events[1], &e, sizeof(e)) == sizeof(e));
			assert(write(output_pipe[i][1], "f", 1) == 1);
		}
		_exit(0);
	}
	if (blocking) {
		struct pollfd p = { .fd = input_pipe[0], .events = POLLIN };

		assert(poll(&p, 1, 3500) == 1);
	}
	return 0;
}

static void test_format(uint32_t format)
{
	struct output out[2] = {
		{ .crtc = 10, .plane = 20, .width = 96, .height = 48,
		  .fence_property = 900, .input_property = 910 },
		{ .crtc = 11, .plane = 21, .width = 96, .height = 48, .x = 96,
		  .fence_property = 901, .input_property = 911 },
	};
	struct surface s = {};
	int saved_fd;
	bool rgb = format == DRM_FORMAT_RGB565;
	bool cursor = format == DRM_FORMAT_ARGB8888;

	expected_format = format;
	expected_pitch = cursor ? 256 : rgb ? 512 : 768;
	expected_width = cursor ? 64 : 192;
	expected_height = cursor ? 64 : 48;
	if (cursor) {
		for (unsigned int i = 0; i < OUTPUTS; i++) {
			out[i].width = out[i].height = 64;
			out[i].x = 0;
			out[i].dst_x = 928;
			out[i].dst_y = i ? 508 : 568;
		}
	}
	producer_fail = false;
	native = true;
	assert(!make_surface(drm_fd, expected_width, expected_height, out, 0, &s, expected_format));
	assert(s.format == expected_format && s.pitch == expected_pitch);
	assert(s.offset == (cursor ? 256 : 0));
	assert(!destroy_surface(drm_fd, &s));
	native = false;
	for (int failure = 0; failure < 7; failure++) {
		int old_closes = closes, old_removes = removes;

		allocation_error = failure == 1;
		map_error = failure == 2;
		import_error = failure == 3;
		fb_error = failure == 4;
		sync_error = failure == 5 ? 1 : failure == 6 ? 2 : 0;
		assert(make_imported_surface(drm_fd, heap_fd, expected_width, expected_height, out,
				    0, &s, expected_format) ==
		       (failure ? -1 : 0));
		saved_fd = s.dma_buf;
		if (!failure) {
			if (cursor) {
				assert(*(uint32_t *)((char *)s.map + 256) == 0xffffffff);
				assert(*(uint32_t *)((char *)s.map + 256 + 32 * 256 + 32 * 4) ==
				       0xff00ffff);
			} else if (rgb) {
				assert(*(uint16_t *)((char *)s.map + 256) == 0xffff);
				assert(*(uint16_t *)((char *)s.map + 256 + 96 * 2) == 0xffe0);
			} else {
				assert(*(uint32_t *)((char *)s.map + 256) == 0xffffff);
				assert(*(uint32_t *)((char *)s.map + 256 + 96 * 4) == 0xffff00);
			}
			assert(!release_import_source(drm_fd, &s));
			assert(!s.map && !s.handle && s.dma_buf == -1 && s.fb == 42);
		}
		assert(!destroy_surface(drm_fd, &s));
		assert(closes - old_closes == (!failure || failure == 4));
		assert(removes - old_removes == !failure);
		stage = 0;
		assert(saved_fd < 0 || fcntl(saved_fd, F_GETFD) == -1);
	}
	allocation_error = 0;
	map_error = 0;
	import_error = 0;
	fb_error = 0;
	sync_error = 0;
	/* Actual forked producer and pipes: accepted, early completion, blocking bug. */
	for (int test = 0; test < 4; test++) {
		struct completion c = { .fence = { -1, -1 } };
		int status;

		assert(!make_imported_surface(drm_fd, heap_fd, expected_width, expected_height, out,
				     0, &s, expected_format));
		assert(!pipe(input_pipe) && !pipe(events));
		for (int i = 0; i < 2; i++)
			assert(!pipe(output_pipe[i]));
		/* The real decoder needs a readable fd; ioctl identity follows it. */
		drm_fd = dup(events[0]);
		assert(drm_fd >= 0);
		early = test == 1;
		blocking = test == 2;
		producer_fail = test == 3;
		properties = 0;
		assert(delayed_flip(drm_fd, "/test/sw_sync", out, &s, 1, &c) ==
		       (test ? -1 : 0));
		assert(waitpid(consumer, &status, 0) == consumer && WIFEXITED(status));
		assert(!WEXITSTATUS(status));
		if (!test) {
			assert(s.phase == 1 && c.events == ALL_OUTPUTS);
			if (cursor) {
				assert(*(uint32_t *)((char *)s.map + 256) == 0xffffff00);
				assert(*(uint32_t *)((char *)s.map + 256 + 32 * 256 + 32 * 4) ==
				       0xffff0000);
			} else if (rgb)
				assert(*(uint16_t *)((char *)s.map + 256) == 0xffe0);
			else
				assert(*(uint32_t *)((char *)s.map + 256) == 0xffff00);
		}
		assert(c.fence[0] == -1 && c.fence[1] == -1);
		assert(!destroy_surface(drm_fd, &s));
		close(drm_fd);
		drm_fd = 992;
		for (int i = 0; i < 2; i++) {
			close(input_pipe[i]);
			close(events[i]);
			close(output_pipe[i][0]);
			close(output_pipe[i][1]);
		}
	}
}

int main(void)
{
	signal(SIGPIPE, SIG_IGN);
	nullfd = open("/dev/null", O_RDWR);
	assert(nullfd >= 0);
	parent_pid = getpid();
	test_format(DRM_FORMAT_XRGB8888);
	test_format(DRM_FORMAT_RGB565);
	test_format(DRM_FORMAT_ARGB8888);
	close(nullfd);
	puts("KMS import: formats, offsets, CPU sync, refs and delayed producers PASS");
	return 0;
}
