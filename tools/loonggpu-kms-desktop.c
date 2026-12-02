// SPDX-License-Identifier: MIT
/* Two active CRTCs, one desktop BO, atomic flips and per-CRTC completion. */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <linux/sync_file.h>
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <drm_fourcc.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#define OUTPUTS 2
#define ALL_OUTPUTS ((1u << OUTPUTS) - 1)
#define COMPLETION_MS 2000
#define INPUT_MS 300000

enum plane_property { FB, CRTC, X, Y, W, H, SX, SY, SW, SH, NPROPS };
static const char *const names[NPROPS] = {
	"FB_ID",  "CRTC_ID", "CRTC_X", "CRTC_Y", "CRTC_W",
	"CRTC_H", "SRC_X",   "SRC_Y",  "SRC_W",	 "SRC_H",
};

struct output {
	uint32_t crtc, plane, active_property, fence_property, input_property;
	uint32_t property[NPROPS];
	uint64_t saved[NPROPS];
	uint32_t width, height, x, y;
	int32_t dst_x, dst_y;
};

struct surface {
	uint32_t handle, fb, pitch, offset, format;
	size_t size;
	void *map;
	bool imported;
	int dma_buf;
	unsigned int phase;
};

/* Keep this alive until fd close, including after an event timeout. */
struct completion {
	uint32_t crtc[OUTPUTS];
	int fence[OUTPUTS];
	unsigned int events;
	bool bad_event;
};

/* Userspace signal-handler communication requires sig_atomic_t. */
static volatile sig_atomic_t stopped;

static void stop(int sig)
{
	(void)sig;
	stopped = 1;
}

static int64_t monotonic_ms(void)
{
	struct timespec t;

	if (clock_gettime(CLOCK_MONOTONIC, &t))
		return -1;
	return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void flip_event(int fd, unsigned int sequence, unsigned int sec,
		       unsigned int usec, unsigned int crtc, void *data)
{
	struct completion *c = data;

	(void)fd;
	printf("EVENT crtc=%u seq=%u time=%u.%06u\n", crtc, sequence, sec, usec);
	for (unsigned int i = 0; i < OUTPUTS; i++) {
		if (c->crtc[i] != crtc)
			continue;
		if (c->events & (1u << i))
			c->bad_event = true;
		c->events |= 1u << i;
		return;
	}
	c->bad_event = true;
}

static void close_fences(struct completion *c)
{
	for (unsigned int i = 0; i < OUTPUTS; i++) {
		if (c->fence[i] >= 0)
			close(c->fence[i]);
		c->fence[i] = -1;
	}
}

static int wait_completion(int fd, struct completion *c, int timeout_ms)
{
	drmEventContext context = { .version = 3,
				    .page_flip_handler2 = flip_event };
	unsigned int fences = 0;
	int64_t start = monotonic_ms();

	if (start < 0)
		return -1;
	for (unsigned int i = 0; i < OUTPUTS; i++) {
		if (c->fence[i] < 0) {
			errno = EINVAL;
			return -1;
		}
	}
	while (c->events != ALL_OUTPUTS || fences != ALL_OUTPUTS) {
		struct pollfd p[OUTPUTS + 1] = { { .fd = fd,
						   .events = POLLIN } };
		int64_t now = monotonic_ms();
		int ret;

		if (c->bad_event) {
			errno = EPROTO;
			return -1;
		}
		if (now < 0)
			return -1;
		if (now - start >= timeout_ms) {
			errno = ETIMEDOUT;
			return -1;
		}
		for (unsigned int i = 0; i < OUTPUTS; i++) {
			p[i + 1].fd = fences & (1u << i) ? -1 : c->fence[i];
			p[i + 1].events = POLLIN;
		}
		ret = poll(p, OUTPUTS + 1, timeout_ms - (int)(now - start));
		if (ret < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		for (unsigned int i = 0; i < OUTPUTS + 1; i++) {
			if (p[i].revents & (POLLERR | POLLNVAL | POLLHUP)) {
				errno = EIO;
				return -1;
			}
		}
		if (p[0].revents & POLLIN) {
			if (drmHandleEvent(fd, &context))
				return -1;
		}
		for (unsigned int i = 0; i < OUTPUTS; i++) {
			struct sync_file_info info = {};

			if (!(p[i + 1].revents & POLLIN))
				continue;
			if (ioctl(c->fence[i], SYNC_IOC_FILE_INFO, &info))
				return -1;
			printf("FENCE crtc=%u status=%d\n", c->crtc[i], info.status);
			if (info.status != 1) {
				errno = EIO;
				return -1;
			}
			fences |= 1u << i;
		}
	}
	if (c->bad_event) {
		errno = EPROTO;
		return -1;
	}
	return 0;
}

static int get_property(int fd, uint32_t id, uint32_t type, const char *name,
			uint32_t *property, uint64_t *value)
{
	drmModeObjectProperties *props =
		drmModeObjectGetProperties(fd, id, type);
	int ret = -1;

	if (!props)
		return -1;
	for (uint32_t i = 0; i < props->count_props; i++) {
		drmModePropertyRes *p = drmModeGetProperty(fd, props->props[i]);

		if (!p)
			break;
		if (!strcmp(p->name, name)) {
			*property = p->prop_id;
			*value = props->prop_values[i];
			ret = 0;
		}
		drmModeFreeProperty(p);
		if (!ret)
			break;
	}
	drmModeFreeObjectProperties(props);
	if (ret)
		errno = ENOENT;
	return ret;
}

static int get_outputs(int fd, struct output out[OUTPUTS])
{
	drmModeRes *res = drmModeGetResources(fd);
	drmModePlaneRes *planes = NULL;
	unsigned int count = 0;
	int ret = -1;

	if (!res)
		return -1;
	planes = drmModeGetPlaneResources(fd);
	if (!planes)
		goto done;
	for (int i = 0; i < res->count_crtcs; i++) {
		struct output candidate = { .crtc = res->crtcs[i] };
		drmModeCrtc *crtc;
		uint64_t value;

		if (get_property(fd, candidate.crtc, DRM_MODE_OBJECT_CRTC,
				 "ACTIVE", &candidate.active_property, &value))
			goto done;
		if (!value)
			continue;
		if (count == OUTPUTS) {
			errno = E2BIG;
			goto done;
		}
		if (get_property(fd, candidate.crtc, DRM_MODE_OBJECT_CRTC,
				 "OUT_FENCE_PTR", &candidate.fence_property,
				 &value))
			goto done;
		crtc = drmModeGetCrtc(fd, candidate.crtc);
		if (!crtc)
			goto done;
		candidate.width = crtc->mode_valid ? crtc->mode.hdisplay : 0;
		candidate.height = crtc->mode_valid ? crtc->mode.vdisplay : 0;
		drmModeFreeCrtc(crtc);
		for (uint32_t j = 0; j < planes->count_planes; j++) {
			drmModePlane *p =
				drmModeGetPlane(fd, planes->planes[j]);
			uint32_t id, property;
			bool attached;

			if (!p)
				goto done;
			id = p->plane_id;
			attached = p->crtc_id == candidate.crtc && p->fb_id;
			drmModeFreePlane(p);
			if (!attached)
				continue;
			if (get_property(fd, id, DRM_MODE_OBJECT_PLANE, "type",
					 &property, &value))
				goto done;
			/* Console-only baseline: do not conceal another active plane. */
			if (value != DRM_PLANE_TYPE_PRIMARY ||
			    candidate.plane) {
				errno = EBUSY;
				goto done;
			}
			candidate.plane = id;
			for (unsigned int k = 0; k < NPROPS; k++) {
				if (get_property(fd, id, DRM_MODE_OBJECT_PLANE,
						 names[k],
						 &candidate.property[k],
						 &candidate.saved[k]))
					goto done;
			}
		}
		if (!candidate.plane || !candidate.width || !candidate.height) {
			errno = ENODEV;
			goto done;
		}
		out[count++] = candidate;
	}
	if (count != OUTPUTS)
		errno = ENODEV;
	else
		ret = 0;
done:
	drmModeFreePlaneResources(planes);
	drmModeFreeResources(res);
	return ret;
}

static int desktop_layout(struct output out[OUTPUTS], bool vertical,
			  uint32_t *width, uint32_t *height)
{
	for (unsigned int i = 0; i < OUTPUTS; i++) {
		if (!out[i].width || !out[i].height || out[i].width > 4096 ||
		    out[i].height > 2160) {
			errno = EINVAL;
			return -1;
		}
		out[i].x = 0;
		out[i].y = 0;
	}
	out[1].x = vertical ? 0 : out[0].width;
	out[1].y = vertical ? out[0].height : 0;
	*width = out[0].width > out[1].x + out[1].width ?
			 out[0].width :
			 out[1].x + out[1].width;
	*height = out[0].height > out[1].y + out[1].height ?
			  out[0].height :
			  out[1].y + out[1].height;
	return 0;
}

/* Keep both console primaries; replace only previously disabled cursor planes. */
static int cursor_outputs(int fd, struct output out[OUTPUTS])
{
	drmModeRes *res = drmModeGetResources(fd);
	drmModePlaneRes *planes = NULL;
	int ret = -1;

	if (!res)
		return -1;
	planes = drmModeGetPlaneResources(fd);
	if (!planes)
		goto done;
	for (unsigned int i = 0; i < OUTPUTS; i++) {
		struct output *o = &out[i];
		uint32_t selected = 0, mask = 0;

		if (o->width < 64 || o->height < 64) {
			errno = EINVAL;
			goto done;
		}
		for (int j = 0; j < res->count_crtcs && j < 32; j++)
			if (res->crtcs[j] == o->crtc)
				mask = 1u << j;
		for (uint32_t j = 0; j < planes->count_planes; j++) {
			drmModePlane *p = drmModeGetPlane(fd, planes->planes[j]);
			uint32_t id, property;
			uint64_t type;
			bool usable, busy;

			if (!p)
				goto done;
			id = p->plane_id;
			usable = p->possible_crtcs & mask;
			busy = p->fb_id || p->crtc_id;
			drmModeFreePlane(p);
			if (!usable)
				continue;
			if (get_property(fd, id, DRM_MODE_OBJECT_PLANE, "type",
					 &property, &type))
				goto done;
			if (type != DRM_PLANE_TYPE_CURSOR)
				continue;
			if (busy || selected || (i && id == out[0].plane)) {
				errno = EBUSY;
				goto done;
			}
			selected = id;
		}
		if (!selected) {
			errno = ENODEV;
			goto done;
		}
		for (unsigned int k = 0; k < NPROPS; k++)
			if (get_property(fd, selected, DRM_MODE_OBJECT_PLANE, names[k],
					 &o->property[k], &o->saved[k]))
				goto done;
		o->plane = selected;
		o->dst_x = (o->width - 64) / 2;
		o->dst_y = (o->height - 64) / 2;
		o->width = 64;
		o->height = 64;
		o->x = 0;
		o->y = 0;
	}
	ret = 0;
done:
	drmModeFreePlaneResources(planes);
	drmModeFreeResources(res);
	return ret;
}

static unsigned int format_cpp(uint32_t format)
{
	switch (format) {
	case DRM_FORMAT_ARGB8888:
	case DRM_FORMAT_XRGB8888:
		return 4;
	case DRM_FORMAT_RGB565:
		return 2;
	default:
		return 0;
	}
}

static uint16_t rgb565(uint32_t color)
{
	return ((color >> 8) & 0xf800) | ((color >> 5) & 0x07e0) |
	       ((color >> 3) & 0x001f);
}

static void paint(const struct output out[OUTPUTS], struct surface *s,
		  unsigned int phase)
{
	static const uint32_t colors[2][4] = {
		{ 0x0000ff, 0xff00ff, 0x00ffff, 0xffff00 },
		{ 0xff0000, 0x00ff00, 0x0000ff, 0xffffff },
	};

	memset(s->map, 0x20, s->size);
	if (s->format == DRM_FORMAT_ARGB8888) {
		/* Both cursor planes share one image, with an unused prefix row. */
		for (unsigned int y = 0; y < 64; y++) {
			uint32_t *row = (void *)((char *)s->map + s->offset + y * s->pitch);

			for (unsigned int x = 0; x < 64; x++) {
				bool edge = x < 2 || y < 2 || x >= 62 || y >= 62;
				bool cross = (x >= 30 && x < 34) || (y >= 30 && y < 34);

				row[x] = edge ? (phase ? 0xffffff00 : 0xffffffff) :
					 cross ? (phase ? 0xffff0000 : 0xff00ffff) : 0xff000000;
			}
		}
		return;
	}
	for (unsigned int i = 0; i < OUTPUTS; i++) {
		const struct output *o = &out[i];
		unsigned int pattern = (i ^ phase) & 1;

		for (uint32_t y = 0; y < o->height; y++) {
			void *row = (char *)s->map + s->offset +
				    (size_t)(o->y + y) * s->pitch;

			for (uint32_t x = 0; x < o->width; x++) {
				bool border = x < 8 || y < 8 ||
					      o->width - x <= 8 ||
					      o->height - y <= 8;
				unsigned int q = (y >= o->height / 2) * 2 +
						 (x >= o->width / 2);

				uint32_t color = border ? (pattern ? 0xffff00 : 0xffffff) :
							 colors[pattern][q];

				if (s->format == DRM_FORMAT_RGB565)
					((uint16_t *)row)[o->x + x] = rgb565(color);
				else
					((uint32_t *)row)[o->x + x] = color;
			}
		}
	}
}

static int cpu_sync(int fd, uint64_t flags)
{
	struct dma_buf_sync sync = { .flags = flags };
	int ret;

	do {
		ret = ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync);
	} while (ret < 0 && (errno == EINTR || errno == EAGAIN));
	return ret;
}

static int paint_surface(const struct output out[OUTPUTS], struct surface *s,
			 unsigned int phase)
{
	if (!s->map) {
		errno = EBADF;
		return -1;
	}
	if (!format_cpp(s->format)) {
		errno = EINVAL;
		return -1;
	}
	if (s->imported && cpu_sync(s->dma_buf, DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE))
		return -1;
	paint(out, s, phase);
	if (s->imported && cpu_sync(s->dma_buf, DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE))
		return -1;
	s->phase = phase;
	return 0;
}

static int destroy_surface(int fd, struct surface *s)
{
	struct drm_mode_destroy_dumb destroy = { .handle = s->handle };
	int error = 0;

	if (s->fb && drmModeRmFB(fd, s->fb))
		error = errno;
	if (s->map && munmap(s->map, s->size) && !error)
		error = errno;
	if (s->handle) {
		struct drm_gem_close gem = { .handle = s->handle };
		int ret = s->imported ? drmIoctl(fd, DRM_IOCTL_GEM_CLOSE, &gem) :
			drmIoctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy);

		if (ret && !error)
			error = errno;
	}
	if (s->imported && s->dma_buf >= 0 && close(s->dma_buf) && !error)
		error = errno;
	memset(s, 0, sizeof(*s));
	if (error) {
		errno = error;
		return -1;
	}
	return 0;
}

static int make_surface(int fd, uint32_t width, uint32_t height,
			const struct output out[OUTPUTS], unsigned int phase,
			struct surface *s, uint32_t format)
{
	struct drm_mode_create_dumb create = { .width = width,
					       .height = height,
					       .bpp = format_cpp(format) * 8 };
	struct drm_mode_map_dumb map = {};
	uint32_t handles[4] = {}, pitches[4] = {}, offsets[4] = {};

	if (!create.bpp || !width || !height || width > 8192 || height > 4320) {
		errno = EINVAL;
		return -1;
	}
	if (format == DRM_FORMAT_ARGB8888) {
		if (width != 64 || height != 64) {
			errno = EINVAL;
			return -1;
		}
		create.height++;
		s->offset = 256;
	}
	s->format = format;
	if (drmIoctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &create))
		return -1;
	s->handle = create.handle;
	if (create.pitch < width * format_cpp(format) || create.pitch % 256 ||
	    create.size < s->offset + (uint64_t)create.pitch * height ||
	    (format == DRM_FORMAT_ARGB8888 && create.pitch != 256) ||
	    create.size > SIZE_MAX) {
		errno = EINVAL;
		return -1;
	}
	s->pitch = create.pitch;
	s->size = create.size;
	map.handle = create.handle;
	if (drmIoctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &map))
		return -1;
	s->map = mmap(NULL, s->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
		      map.offset);
	if (s->map == MAP_FAILED) {
		s->map = NULL;
		return -1;
	}
	if (paint_surface(out, s, phase))
		return -1;
	handles[0] = s->handle;
	pitches[0] = s->pitch;
	offsets[0] = s->offset;
	return drmModeAddFB2(fd, width, height, format, handles,
			     pitches, offsets, &s->fb, 0);
}

static int make_imported_surface(int fd, int heap, uint32_t width, uint32_t height,
				 const struct output out[OUTPUTS], unsigned int phase,
				 struct surface *s, uint32_t format)
{
	struct dma_heap_allocation_data alloc = { .fd_flags = O_RDWR | O_CLOEXEC };
	uint32_t handles[4] = {}, pitches[4] = {}, offsets[4] = {};

	if (!format_cpp(format) || !width || !height || width > 8192 || height > 4320 ||
	    (format == DRM_FORMAT_ARGB8888 && (width != 64 || height != 64))) {
		errno = EINVAL;
		return -1;
	}
	/* Exercise a nonzero FB offset as well as the DC byte-stride requirement. */
	s->offset = 256;
	s->format = format;
	s->imported = true;
	s->dma_buf = -1;
	s->pitch = (width * format_cpp(format) + 255) & ~255u;
	s->size = s->offset + (size_t)s->pitch * height;
	alloc.len = s->size;
	if (ioctl(heap, DMA_HEAP_IOCTL_ALLOC, &alloc))
		return -1;
	s->dma_buf = alloc.fd;
	s->map = mmap(NULL, s->size, PROT_READ | PROT_WRITE, MAP_SHARED, s->dma_buf, 0);
	if (s->map == MAP_FAILED) {
		s->map = NULL;
		return -1;
	}
	if (paint_surface(out, s, phase) || drmPrimeFDToHandle(fd, s->dma_buf, &s->handle))
		return -1;
	handles[0] = s->handle;
	pitches[0] = s->pitch;
	offsets[0] = s->offset;
	return drmModeAddFB2(fd, width, height, format, handles,
			     pitches, offsets, &s->fb, 0);
}

static int create_surface(int fd, int heap, uint32_t width, uint32_t height,
			  const struct output out[OUTPUTS], unsigned int phase,
			  struct surface *s, uint32_t format)
{
	if (heap >= 0)
		return make_imported_surface(fd, heap, width, height, out, phase, s, format);
	return make_surface(fd, width, height, out, phase, s, format);
}

static int release_import_source(int fd, struct surface *s)
{
	int error = 0;

	if (!s->imported) {
		errno = EOPNOTSUPP;
		return -1;
	}
	if (s->map) {
		if (munmap(s->map, s->size))
			error = errno;
		else
			s->map = NULL;
	}
	if (s->handle) {
		struct drm_gem_close gem = { .handle = s->handle };

		if (drmIoctl(fd, DRM_IOCTL_GEM_CLOSE, &gem)) {
			if (!error)
				error = errno;
		} else {
			s->handle = 0;
		}
	}
	if (s->dma_buf >= 0) {
		if (close(s->dma_buf) && !error)
			error = errno;
		s->dma_buf = -1;
	}
	if (error)
		errno = error;
	return error ? -1 : 0;
}

static int add_output(drmModeAtomicReq *req, const struct output *o,
		      const struct surface *s, int *fence, int input_fence)
{
	uint64_t values[NPROPS];

	memcpy(values, o->saved, sizeof(values));
	if (s) {
		values[FB] = s->fb;
		values[CRTC] = o->crtc;
		values[X] = (uint64_t)(int64_t)o->dst_x;
		values[Y] = (uint64_t)(int64_t)o->dst_y;
		values[W] = o->width;
		values[H] = o->height;
		values[SX] = (uint64_t)o->x << 16;
		values[SY] = (uint64_t)o->y << 16;
		values[SW] = (uint64_t)o->width << 16;
		values[SH] = (uint64_t)o->height << 16;
	}
	for (unsigned int i = 0; i < NPROPS; i++) {
		if (drmModeAtomicAddProperty(req, o->plane, o->property[i],
					     values[i]) < 0)
			return -1;
	}
	if (input_fence >= 0) {
		if (!o->input_property) {
			errno = ENOENT;
			return -1;
		}
		if (drmModeAtomicAddProperty(req, o->plane, o->input_property, input_fence) < 0)
			return -1;
	}
	if (drmModeAtomicAddProperty(req, o->crtc, o->active_property, 1) < 0)
		return -1;
	if (fence && drmModeAtomicAddProperty(req, o->crtc, o->fence_property,
					      (uintptr_t)fence) < 0)
		return -1;
	return 0;
}

static int submit_commit(int fd, const struct output out[OUTPUTS],
			 const struct surface *s, uint32_t flags,
			 struct completion *c, int input_fence)
{
	drmModeAtomicReq *req = drmModeAtomicAlloc();
	int ret = -1;

	if (!req)
		return -1;
	if (c) {
		memset(c, 0, sizeof(*c));
		for (unsigned int i = 0; i < OUTPUTS; i++) {
			c->crtc[i] = out[i].crtc;
			c->fence[i] = -1;
		}
	}
	for (unsigned int i = 0; i < OUTPUTS; i++) {
		if (add_output(req, &out[i], s, c ? &c->fence[i] : NULL, input_fence))
			goto done;
	}
	ret = drmModeAtomicCommit(fd, req, flags, c);
done:
	drmModeAtomicFree(req);
	return ret;
}

static int commit(int fd, const struct output out[OUTPUTS],
		  const struct surface *s, uint32_t flags, struct completion *c)
{
	int ret = submit_commit(fd, out, s, flags, c, -1);

	if (!ret && c)
		ret = wait_completion(fd, c, COMPLETION_MS);
	if (c)
		close_fences(c);
	return ret;
}

/* Linux drivers/dma-buf/sw_sync.c validation ABI (CONFIG_SW_SYNC). */
struct sw_sync_create_fence_data {
	uint32_t value;
	char name[32];
	int32_t fence;
};

#define SW_SYNC_IOC_CREATE_FENCE _IOWR('W', 0, struct sw_sync_create_fence_data)
#define SW_SYNC_IOC_INC _IOW('W', 1, uint32_t)

static int fence_status(int fd)
{
	struct sync_file_info info = {};

	if (ioctl(fd, SYNC_IOC_FILE_INFO, &info))
		return -2;
	return info.status;
}

static int make_input_fence(const char *path, int *timeline, int *fence)
{
	struct sw_sync_create_fence_data data = { .value = 1, .name = "LG200-KMS-input" };

	*timeline = open(path, O_RDWR | O_CLOEXEC);
	*fence = -1;
	if (*timeline < 0 || ioctl(*timeline, SW_SYNC_IOC_CREATE_FENCE, &data))
		return -1;
	*fence = data.fence;
	if (fence_status(*fence) != 0) {
		errno = EPROTO;
		return -1;
	}
	return 0;
}

static int signal_input(int timeline)
{
	uint32_t increment = 1;

	return ioctl(timeline, SW_SYNC_IOC_INC, &increment);
}

static int sync_self_test(const char *path)
{
	int timeline = -1, fence = -1, ret = EXIT_FAILURE;
	struct pollfd p;

	if (make_input_fence(path, &timeline, &fence))
		goto done;
	p = (struct pollfd) { .fd = fence, .events = POLLIN };
	if (poll(&p, 1, 100) != 0 || signal_input(timeline) ||
	    poll(&p, 1, 1000) != 1 || p.revents != POLLIN || fence_status(fence) != 1) {
		errno = EPROTO;
		goto done;
	}
	puts("PASS: kernel software sync_file pending then signaled; no DRM/GPU access");
	ret = EXIT_SUCCESS;
done:
	if (ret)
		perror("software fence self-test");
	if (timeline >= 0)
		close(timeline);
	if (fence >= 0)
		close(fence);
	return ret;
}

/* No event or output fence may complete before the producer is released. */
static int expect_pending(int fd, int input, const struct completion *c)
{
	struct pollfd p[OUTPUTS + 2] = {
		{ .fd = fd, .events = POLLIN }, { .fd = input, .events = POLLIN },
	};
	int64_t start = monotonic_ms();

	if (start < 0)
		return -1;
	for (unsigned int i = 0; i < OUTPUTS; i++) {
		if (c->fence[i] < 0) {
			errno = EINVAL;
			return -1;
		}
		p[i + 2] = (struct pollfd) { .fd = c->fence[i], .events = POLLIN };
	}
	for (;;) {
		int64_t now = monotonic_ms();
		int ret;

		if (now < 0)
			return -1;
		if (now - start >= 150)
			return 0;
		ret = poll(p, OUTPUTS + 2, 150 - (int)(now - start));
		if (ret < 0 && errno == EINTR)
			continue;
		if (ret) {
			if (ret > 0)
				errno = EPROTO;
			return -1;
		}
	}
}

struct producer_report { int error, forced; };

/* A bad blocking prepare cannot prevent this independent process signaling. */
static void delayed_producer(int drm, int timeline, int command, int report,
			     const struct output out[OUTPUTS], struct surface *s,
			     unsigned int phase)
{
	struct producer_report result = {};
	struct pollfd p = { .fd = command, .events = POLLIN };
	char token = 0;
	int ret;

	close(drm);
	/* This is a process bound, not recovery from an uninterruptible ioctl. */
	signal(SIGALRM, SIG_DFL);
	alarm(4);
	ret = poll(&p, 1, 2000);
	if (ret == 1 && (p.revents & POLLIN) && read(command, &token, 1) == 1 &&
	    token == 'g') {
		if (paint_surface(out, s, phase))
			result.error = errno;
	} else {
		result.forced = 1;
	}
	/* Even a failed producer releases the input dependency, never retrying. */
	if (signal_input(timeline) && !result.error)
		result.error = errno;
	if (write(report, &result, sizeof(result)) != sizeof(result))
		_exit(2);
	_exit(0);
}

static int delayed_flip(int fd, const char *sync_path, const struct output out[OUTPUTS],
			struct surface *s, unsigned int phase, struct completion *c)
{
	int timeline = -1, fence = -1, command[2] = { -1, -1 }, report[2] = { -1, -1 };
	struct producer_report result = {};
	pid_t child = -1;
	int ret = -1, saved = 0, status = 0;
	int64_t start, returned;
	char token;

	/* This stale pattern must not be copied during prepare_fb. */
	if (paint_surface(out, s, phase ^ 1) ||
	    make_input_fence(sync_path, &timeline, &fence) ||
	    pipe(command) || pipe(report))
		goto done;
	child = fork();
	if (child < 0)
		goto done;
	if (!child) {
		close(command[1]);
		close(report[0]);
		delayed_producer(fd, timeline, command[0], report[1], out, s, phase);
	}
	close(command[0]);
	command[0] = -1;
	close(report[1]);
	report[1] = -1;
	start = monotonic_ms();
	ret = submit_commit(fd, out, s, DRM_MODE_ATOMIC_NONBLOCK | DRM_MODE_PAGE_FLIP_EVENT,
			    c, fence);
	returned = monotonic_ms();
	printf("INPUT commit_return=%d elapsed_ms=%lld\n", ret,
	       (long long)(returned - start));
	if (!ret)
		ret = expect_pending(fd, fence, c);
	saved = ret ? errno : 0;
	if (!ret)
		puts("PENDING: no output completion for 150 ms; now painting and signaling input");
	token = ret ? 'x' : 'g';
	if (write(command[1], &token, 1) != 1 && !saved)
		saved = errno;
	close(command[1]);
	command[1] = -1;
	/* The child alarm also closes its report pipe if it cannot finish. */
	while (waitpid(child, &status, 0) < 0) {
		if (errno == EINTR)
			continue;
		if (!saved)
			saved = errno;
		break;
	}
	if (read(report[0], &result, sizeof(result)) != sizeof(result) ||
	    !WIFEXITED(status) || WEXITSTATUS(status) || result.error || result.forced) {
		if (!saved)
			saved = result.error ? result.error : ETIMEDOUT;
	}
	printf("PRODUCER error=%d forced=%d\n", result.error, result.forced);
	/* Closing the timeline also releases any unsignaled fence with an error. */
	close(timeline);
	timeline = -1;
	if (!ret && wait_completion(fd, c, COMPLETION_MS) && !saved)
		saved = errno;
	ret = saved ? -1 : 0;
	if (!ret)
		s->phase = phase;
done:
	if (!saved && ret)
		saved = errno;
	if (timeline >= 0)
		close(timeline);
	if (fence >= 0)
		close(fence);
	for (unsigned int i = 0; i < 2; i++) {
		if (command[i] >= 0)
			close(command[i]);
		if (report[i] >= 0)
			close(report[i]);
	}
	close_fences(c);
	if (saved)
		errno = saved;
	return ret;
}

static int check_driver(int fd)
{
	drmVersionPtr version = drmGetVersion(fd);
	bool valid;

	if (!version)
		return -1;
	valid = version->name && !strcmp(version->name, "loonggpu");
	drmFreeVersion(version);
	if (!valid)
		errno = ENODEV;
	return valid ? 0 : -1;
}

struct options {
	const char *heap, *sync;
	uint32_t format;
	bool cursor;
};

static int parse_options(int argc, char **argv, struct options *options)
{
	bool rgb_set = false;

	*options = (struct options) { .format = DRM_FORMAT_XRGB8888 };
	if (argc < 3 || (strcmp(argv[2], "horizontal") && strcmp(argv[2], "vertical") &&
			strcmp(argv[2], "cursor")))
		return -1;
	options->cursor = !strcmp(argv[2], "cursor");
	if (options->cursor)
		options->format = DRM_FORMAT_ARGB8888;
	for (int i = 3; i < argc; i++) {
		if (!strcmp(argv[i], "--rgb565") && !rgb_set && !options->cursor) {
			options->format = DRM_FORMAT_RGB565;
			rgb_set = true;
		} else if (!strcmp(argv[i], "--dma-heap") && !options->heap && i + 1 < argc &&
			   strncmp(argv[i + 1], "--", 2)) {
			options->heap = argv[++i];
		} else if (!strcmp(argv[i], "--sw-sync") && !options->sync && i + 1 < argc &&
			   strncmp(argv[i + 1], "--", 2)) {
			options->sync = argv[++i];
		} else {
			return -1;
		}
	}
	return options->sync && !options->heap ? -1 : 0;
}

int main(int argc, char **argv)
{
	struct output out[OUTPUTS] = {};
	struct surface surface[2] = {};
	struct completion update = { .fence = { -1, -1 } };
	struct completion restore = { .fence = { -1, -1 } };
	uint32_t width, height;
	unsigned int current = 0;
	bool changed = false;
	int fd, heap = -1, ret = EXIT_FAILURE;
	struct options options;

	if (argc == 3 && !strcmp(argv[1], "--sync-self-test"))
		return sync_self_test(argv[2]);
	if (parse_options(argc, argv, &options)) {
		fprintf(stderr,
			"Usage: %s CARD horizontal|vertical|cursor [--rgb565] [--dma-heap PATH] [--sw-sync PATH]\n",
			argv[0]);
		return EXIT_FAILURE;
	}
	fd = open(argv[1], O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		perror("open DRM");
		return EXIT_FAILURE;
	}
	signal(SIGINT, stop);
	signal(SIGTERM, stop);
	signal(SIGPIPE, SIG_IGN);
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (check_driver(fd) || drmSetClientCap(fd, DRM_CLIENT_CAP_ATOMIC, 1) || drmSetMaster(fd) ||
	    get_outputs(fd, out)) {
		perror("two active console outputs required");
		goto done;
	}
	if (options.cursor) {
		if (cursor_outputs(fd, out)) {
			perror("two disabled cursor planes required");
			goto done;
		}
		width = height = 64;
	} else if (desktop_layout(out, !strcmp(argv[2], "vertical"), &width, &height)) {
		perror("desktop layout");
		goto done;
	}
	if (options.heap) {
		heap = open(options.heap, O_RDWR | O_CLOEXEC);
		if (heap < 0) {
			perror("open DMA heap");
			goto done;
		}
	}
	if (options.sync) {
		for (unsigned int i = 0; i < OUTPUTS; i++) {
			uint64_t value;

			if (get_property(fd, out[i].plane, DRM_MODE_OBJECT_PLANE,
					 "IN_FENCE_FD", &out[i].input_property, &value)) {
				perror("input fence property");
				goto done;
			}
		}
	}
	for (unsigned int i = 0; i < OUTPUTS; i++)
		printf("output%u CRTC=%u plane=%u size=%ux%u source=%u,%u destination=%d,%d\n", i,
		       out[i].crtc, out[i].plane, out[i].width, out[i].height,
		       out[i].x, out[i].y, out[i].dst_x, out[i].dst_y);
	printf("%s %ux%u format=%s\n", options.cursor ? "cursor" : "desktop", width, height,
	       options.cursor ? "ARGB8888" :
	       options.format == DRM_FORMAT_RGB565 ? "RGB565" : "XRGB8888");
	puts("f=flip r=recreate-idle d=DIRTYFB g=delayed-flip c=close-source q=restore");
	for (unsigned int i = 0; i < 2; i++) {
		if (create_surface(fd, heap, width, height, out, i, &surface[i], options.format)) {
			perror("create desktop");
			goto done;
		}
	}
	if (commit(fd, out, &surface[0],
		   DRM_MODE_ATOMIC_TEST_ONLY | DRM_MODE_ATOMIC_ALLOW_MODESET,
		   NULL)) {
		perror("desktop TEST_ONLY");
		goto done;
	}
	if (stopped)
		goto done;
	changed = true;
	if (commit(fd, out, &surface[0],
		   DRM_MODE_ATOMIC_ALLOW_MODESET | DRM_MODE_PAGE_FLIP_EVENT,
		   &update)) {
		perror("initial desktop commit/completion");
		goto done;
	}
	printf("DISPLAY buffer0: two events and two successful fences\n");
	while (!stopped) {
		struct pollfd input = { .fd = STDIN_FILENO, .events = POLLIN };
		char command;
		int n = poll(&input, 1, INPUT_MS);

		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0) {
			perror("input poll");
			goto done;
		}
		if (!n) {
			printf("Input timeout; restoring original planes\n");
			break;
		}
		if (!(input.revents & POLLIN) ||
		    read(STDIN_FILENO, &command, 1) != 1) {
			printf("Input closed; restoring original planes\n");
			break;
		}
		if (command == 'q')
			break;
		if (command == 'r') {
			unsigned int idle = current ^ 1;

			if (destroy_surface(fd, &surface[idle])) {
				perror("release inactive FB/BO");
				goto done;
			}
			if (create_surface(fd, heap, width, height, out, idle,
					   &surface[idle], options.format)) {
				perror("recreate inactive BO");
				goto done;
			}
			printf("RECREATED buffer%u; buffer%u still displayed on both outputs\n",
			       idle, current);
		} else if (command == 'c' && heap >= 0) {
			if (release_import_source(fd, &surface[current])) {
				perror("release source handles/mapping while FB remains active");
				goto done;
			}
			printf("SOURCE-CLOSED buffer%u: FB retained; flip away then recreate\n",
			       current);
		} else if (command == 'd') {
			if (paint_surface(out, &surface[current], surface[current].phase ^ 1) ||
			    drmModeDirtyFB(fd, surface[current].fb, NULL, 0)) {
				perror("same-source DIRTYFB");
				goto done;
			}
			printf("DIRTYFB buffer%u phase%u returned; verify both screens\n",
			       current, surface[current].phase);
		} else if (command == 'g' && options.sync) {
			unsigned int next = current ^ 1;

			if (delayed_flip(fd, options.sync, out, &surface[next], next, &update)) {
				perror("delayed producer/atomic completion");
				goto done;
			}
			current = next;
			printf("DISPLAY delayed buffer%u phase%u: events/fences OK; check colors\n",
			       current, surface[current].phase);
		} else if (command == 'g') {
			puts("g requires --sw-sync; no delayed-input test performed");
		} else if (command == 'c') {
			puts("c requires --dma-heap; no source closed");
		} else if (command == 'f') {
			unsigned int next = current ^ 1;

			if (commit(fd, out, &surface[next],
				   DRM_MODE_ATOMIC_NONBLOCK |
					   DRM_MODE_PAGE_FLIP_EVENT,
				   &update)) {
				perror("dual flip/completion");
				goto done;
			}
			current = next;
			printf("DISPLAY buffer%u phase%u: two events and two successful fences\n",
			       current, surface[current].phase);
		}
	}
	ret = EXIT_SUCCESS;
done:
	if (changed &&
	    commit(fd, out, NULL,
		   DRM_MODE_ATOMIC_ALLOW_MODESET | DRM_MODE_PAGE_FLIP_EVENT,
		   &restore)) {
		perror("restore original planes/completion; output recovery required");
		ret = EXIT_FAILURE;
	}
	for (unsigned int i = 0; i < 2; i++) {
		if (destroy_surface(fd, &surface[i])) {
			perror("release test FB/BO");
			ret = EXIT_FAILURE;
		}
	}
	if (heap >= 0)
		close(heap);
	close(fd);
	return ret;
}
