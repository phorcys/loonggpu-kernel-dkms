// SPDX-License-Identifier: MIT
/*
 * Two live dumb BOs, distinct patterns, bounded page-flip event waits.
 * This checks userspace/event plumbing; a human must verify the new image.
 * The r command retires and replaces the inactive BO after a flip event.
 *
 * Build: cc -O2 -Wall -Wextra -Werror tools/loonggpu-kms-flip.c \
 *           $(pkg-config --cflags --libs libdrm) -o /tmp/loonggpu-kms-flip
 * Run: loonggpu-kms-flip CARD HD HS HE HT VD VS VE VT CLOCK_KHZ
 *      [SYNC [CONNECTOR_ID [rgb565|xrgb8888 [X,Y]]]] [--cursor-dma-heap PATH]
 * SYNC: p/n selects VSync with positive HSync; pp/pn/np/nn selects HSync/VSync.
 * Commands: 0/1 selects a buffer, p/n sets VSync polarity, r retires the
 * inactive buffer and replaces it with green-bordered magenta, q exits.
 * P/N sets HSync polarity, preserving VSync and the current buffer.
 * c shows a 64x64 cursor in the center, m moves it to the top-right, h hides it.
 * l clips it at (-32,-32), b clips the bottom-right, o moves it fully offscreen.
 * x replaces a visible cursor with a yellow border/red cross, frees the old BO,
 * and allocates an undisplayed green/magenta cursor-sized BO (once per run).
 * Optional final arguments: xrgb8888|rgb565 X,Y. Allocate a larger canvas and
 * initially show an offset FB alias of its window. Commands a/s select that
 * alias or the full FB with SRC_X/Y, using the same BO, pitch and mode.
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <time.h>
#include <unistd.h>

#include <xf86drm.h>
#include <xf86drmMode.h>
#include <drm_fourcc.h>

static unsigned int primary_bpp = 32;
static unsigned int source_x, source_y;
static bool window_test;
static int cursor_heap = -1;
static bool cursor_alpha;

struct surface {
	uint32_t handle;
	uint32_t fb;
	uint32_t alias;
	uint32_t pitch;
	uint64_t size;
	bool imported;
};

/* Premultiplied white/red/green/blue rows, transparent/25%/50%/opaque columns. */
static uint32_t alpha_pixel(unsigned int x, unsigned int y)
{
	static const unsigned int alpha[] = { 0, 64, 128, 255 };
	unsigned int a = alpha[x / 16];
	unsigned int row = y / 16;

	return (a << 24) | ((row == 0 || row == 1 ? a : 0) << 16) |
		((row == 0 || row == 2 ? a : 0) << 8) |
		(row == 0 || row == 3 ? a : 0);
}

static uint32_t alpha_background(unsigned int x, unsigned int y)
{
	return ((x / 8) ^ (y / 8)) & 1 ? 0xc0c0c0 : 0x404040;
}

/* Encoded-channel DRM premultiplied blend; allow one LSB rounding in hardware. */
static uint32_t alpha_composite(uint32_t fg, uint32_t bg)
{
	uint32_t out = 0;
	unsigned int inverse = 255 - (fg >> 24);

	for (unsigned int shift = 0; shift < 24; shift += 8)
		out |= (((fg >> shift) & 255) +
			(((bg >> shift) & 255) * inverse + 127) / 255) << shift;
	return out;
}

static uint32_t alpha_chart(unsigned int width, unsigned int height,
			    unsigned int x, unsigned int y)
{
	int cy = (height - 64) / 2;
	int right = (width - 64) / 2;
	int yy = (int)y - cy;

	for (unsigned int panel = 0; panel < 2; panel++) {
		int xx = (int)x - (right - (panel ? 0 : 128));

		if (xx >= 0 && xx < 64 && yy >= 0 && yy < 64) {
			uint32_t bg = alpha_background(xx, yy);

			return panel ? bg : alpha_composite(alpha_pixel(xx, yy), bg);
		}
		if (xx >= -4 && xx < 68 && yy >= -4 && yy < 68)
			return 0xffffff;
	}
	return 0x202020;
}

static uint32_t cursor_pixel(unsigned int index, unsigned int x, unsigned int y)
{
	bool edge = x < 4 || y < 4 || x >= 60 || y >= 60;
	bool cross = (x >= 28 && x < 36) || (y >= 28 && y < 36);

	if (cursor_alpha)
		return alpha_pixel(x, y);
	if (index == 5)
		return edge ? 0xff00ff00 : 0xffff00ff;
	if (index == 4)
		return edge ? 0xffffff00 : cross ? 0xffff0000 : 0xff000000;
	return edge ? 0xffffffff : cross ? 0xff00ffff : 0xff000000;
}

/* Legacy cursor ioctl builds its own FB at offset zero, with a 256-byte pitch. */
static int make_imported_cursor(int fd, struct surface *s, unsigned int index)
{
	struct dma_heap_allocation_data alloc = {
		.len = 64 * 256, .fd_flags = O_RDWR | O_CLOEXEC,
	};
	struct dma_buf_sync sync = { .flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE };
	uint32_t *map;
	int ret = -1, saved;

	if (index < 3 || index > 5 || cursor_heap < 0) {
		errno = EINVAL;
		return -1;
	}
	if (ioctl(cursor_heap, DMA_HEAP_IOCTL_ALLOC, &alloc))
		return -1;
	map = mmap(NULL, alloc.len, PROT_READ | PROT_WRITE, MAP_SHARED, alloc.fd, 0);
	if (map == MAP_FAILED)
		goto close_buffer;
	if (ioctl(alloc.fd, DMA_BUF_IOCTL_SYNC, &sync))
		goto unmap;
	for (unsigned int y = 0; y < 64; y++)
		for (unsigned int x = 0; x < 64; x++)
			map[y * 64 + x] = cursor_pixel(index, x, y);
	sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE;
	if (ioctl(alloc.fd, DMA_BUF_IOCTL_SYNC, &sync))
		goto unmap;
	ret = drmPrimeFDToHandle(fd, alloc.fd, &s->handle);
	if (!ret) {
		s->imported = true;
		s->pitch = 256;
		s->size = alloc.len;
	}
unmap:
	saved = errno;
	if (munmap(map, alloc.len) && !ret) {
		ret = -1;
		saved = errno;
	}
	errno = saved;
close_buffer:
	/* The imported GEM handle now owns the exporter; retain no producer FD. */
	saved = errno;
	close(alloc.fd);
	errno = saved;
	return ret;
}

static int make_surface(int fd, const drmModeModeInfo *mode,
			struct surface *s, unsigned int index)
{
	struct drm_mode_create_dumb create = {
		.width = mode->hdisplay, .height = mode->vdisplay,
		.bpp = index >= 3 ? 32 : primary_bpp,
	};
	struct drm_mode_map_dumb map = { 0 };
	const uint32_t colors[2][4] = {
		{ 0x0000ff, 0xff00ff, 0x00ffff, 0xffff00 },
		{ 0xff0000, 0x00ff00, 0x0000ff, 0xffffff },
	};
	uint8_t *base;
	unsigned int origin_x = index < 3 && window_test ? source_x : 0;
	unsigned int origin_y = index < 3 && window_test ? source_y : 0;
	uint32_t handles[4] = {}, pitches[4] = {}, offsets[4] = {};
	uint32_t format = create.bpp == 16 ? DRM_FORMAT_RGB565 :
		index >= 3 ? DRM_FORMAT_ARGB8888 : DRM_FORMAT_XRGB8888;
	uint64_t offset;

	if (index > 5) {
		errno = EINVAL;
		return -1;
	}
	create.width += origin_x;
	create.height += origin_y;
	if (drmIoctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &create))
		return -1;
	s->handle = create.handle;
	s->pitch = create.pitch;
	s->size = create.size;
	map.handle = s->handle;
	if (drmIoctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &map))
		return -1;
	base = mmap(NULL, s->size, PROT_READ | PROT_WRITE, MAP_SHARED,
		    fd, map.offset);
	if (base == MAP_FAILED)
		return -1;
	/* Gray surrounds the requested window so a wrong origin stays visible. */
	memset(base, origin_x || origin_y ? 0x44 : 0, s->size);
	for (unsigned int y = 0; y < mode->vdisplay; y++) {
		uint8_t *row = base + (size_t)(y + origin_y) * s->pitch +
			(size_t)origin_x * (create.bpp / 8);

		for (unsigned int x = 0; x < mode->hdisplay; x++) {
			bool border = x < 24 || y < 24 ||
				x >= mode->hdisplay - 24u || y >= mode->vdisplay - 24u;
			unsigned int quadrant = (y >= mode->vdisplay / 2) * 2 +
				(x >= mode->hdisplay / 2);
			uint32_t color;

			if (index >= 3) {
				color = cursor_pixel(index, x, y);
			} else if (cursor_alpha)
				color = alpha_chart(mode->hdisplay, mode->vdisplay, x, y);
			else if (index == 2)
				color = border ? 0x00ff00 : 0xff00ff;
			else
				color = border ? (index ? 0xffff00 : 0xffffff) :
					colors[index][quadrant];
			if (create.bpp == 16)
				((uint16_t *)row)[x] = ((color >> 8) & 0xf800) |
					((color >> 5) & 0x07e0) | ((color >> 3) & 0x001f);
			else
				((uint32_t *)row)[x] = color;
		}
	}
	munmap(base, s->size);
	handles[0] = s->handle;
	pitches[0] = s->pitch;
	if (drmModeAddFB2(fd, create.width, create.height, format,
			  handles, pitches, offsets, &s->fb, 0))
		return -1;
	if (!window_test || index >= 3)
		return 0;
	offset = (uint64_t)origin_y * s->pitch + origin_x * (create.bpp / 8);
	if (offset > UINT32_MAX) {
		errno = EOVERFLOW;
		return -1;
	}
	offsets[0] = offset;
	return drmModeAddFB2(fd, mode->hdisplay, mode->vdisplay, format,
			     handles, pitches, offsets, &s->alias, 0);
}

static int make_cursor(int fd, struct surface *s, unsigned int index)
{
	drmModeModeInfo size = { .hdisplay = 64, .vdisplay = 64 };

	return cursor_heap >= 0 ? make_imported_cursor(fd, s, index) :
				  make_surface(fd, &size, s, index);
}

static int destroy_surface(int fd, struct surface *s)
{
	struct drm_mode_destroy_dumb destroy = { .handle = s->handle };

	if (s->alias && drmModeRmFB(fd, s->alias))
		return -1;
	s->alias = 0;
	if (s->fb && drmModeRmFB(fd, s->fb))
		return -1;
	s->fb = 0;
	if (s->handle) {
		struct drm_gem_close gem = { .handle = s->handle };

		if (s->imported ? drmIoctl(fd, DRM_IOCTL_GEM_CLOSE, &gem) :
				  drmIoctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy))
			return -1;
	}
	memset(s, 0, sizeof(*s));
	return 0;
}

static uint32_t primary_plane(int fd, unsigned int crtc_index)
{
	drmModePlaneRes *planes = drmModeGetPlaneResources(fd);
	uint32_t result = 0;

	if (!planes)
		return 0;
	for (uint32_t i = 0; i < planes->count_planes && !result; i++) {
		drmModePlane *p = drmModeGetPlane(fd, planes->planes[i]);
		drmModeObjectProperties *props;

		if (!p)
			break;
		if (!(p->possible_crtcs & (1u << crtc_index))) {
			drmModeFreePlane(p);
			continue;
		}
		props = drmModeObjectGetProperties(fd, p->plane_id, DRM_MODE_OBJECT_PLANE);
		if (props) {
			for (uint32_t j = 0; j < props->count_props; j++) {
				drmModePropertyRes *prop = drmModeGetProperty(fd, props->props[j]);

				if (!prop)
					continue;
				if (!strcmp(prop->name, "type") &&
				    props->prop_values[j] == DRM_PLANE_TYPE_PRIMARY)
					result = p->plane_id;
				drmModeFreeProperty(prop);
			}
			drmModeFreeObjectProperties(props);
		}
		drmModeFreePlane(p);
	}
	drmModeFreePlaneResources(planes);
	return result;
}

static int show_window(int fd, uint32_t plane, uint32_t crtc,
		       const struct surface *s, const drmModeModeInfo *mode, bool alias)
{
	return drmModeSetPlane(fd, plane, crtc, alias ? s->alias : s->fb,
			       0, 0, 0, mode->hdisplay, mode->vdisplay,
			       alias ? 0 : source_x << 16, alias ? 0 : source_y << 16,
			       (uint32_t)mode->hdisplay << 16, (uint32_t)mode->vdisplay << 16);
}

static void flip_done(int fd, unsigned int sequence, unsigned int sec,
		      unsigned int usec, void *data)
{
	bool *done = data;

	(void)fd;
	*done = true;
	printf("event sequence=%u timestamp=%u.%06u (not visual proof)\n",
	       sequence, sec, usec);
}

static int flip(int fd, uint32_t crtc, uint32_t fb)
{
	drmEventContext ctx = { .version = 2, .page_flip_handler = flip_done };
	struct pollfd pfd = { .fd = fd, .events = POLLIN };
	bool done = false;
	struct timespec begin, now;

	if (drmModePageFlip(fd, crtc, fb, DRM_MODE_PAGE_FLIP_EVENT, &done))
		return -1;
	clock_gettime(CLOCK_MONOTONIC, &begin);
	while (!done) {
		int ms, ret;

		clock_gettime(CLOCK_MONOTONIC, &now);
		ms = 2000 - (now.tv_sec - begin.tv_sec) * 1000 -
			(now.tv_nsec - begin.tv_nsec) / 1000000;
		if (ms <= 0) {
			errno = ETIMEDOUT;
			return -1;
		}
		ret = poll(&pfd, 1, ms);
		if (ret < 0 && errno == EINTR)
			continue;
		if (ret < 0)
			return -1;
		if (!ret)
			continue;
		if (!(pfd.revents & POLLIN)) {
			errno = EIO;
			return -1;
		}
		if (drmHandleEvent(fd, &ctx))
			return -1;
	}
	return 0;
}

int main(int argc, char **argv)
{
	drmModeRes *res = NULL;
	drmModeConnector *conn = NULL;
	drmModeModeInfo mode = { 0 };
	struct surface surfaces[2] = { 0 };
	struct surface cursor = { 0 };
	struct surface replacement = { 0 }, poison = { 0 };
	struct surface *owned[] = { &surfaces[0], &surfaces[1], &cursor, &replacement, &poison };
	bool cursor_active = false;
	bool cursor_replaced = false;
	uint32_t crtc = 0, connector_id = 0;
	uint32_t plane = 0;
	unsigned int args[9];
	int fd = -1, result = 1;
	const char *heap_path = NULL;
	bool configured = false;
	bool alias_mode = false;
	unsigned int current = 0;
	unsigned int patterns[2] = { 0, 1 };
	static const char * const pattern_names[] = {
		"white border", "yellow border", "green border, magenta",
	};

	setvbuf(stdout, NULL, _IONBF, 0);
	if (argc >= 2 && !strcmp(argv[argc - 1], "--cursor-alpha")) {
		cursor_alpha = true;
		argc--;
	}
	if (argc >= 3 && !strcmp(argv[argc - 2], "--cursor-dma-heap")) {
		heap_path = argv[argc - 1];
		argc -= 2;
	}
	if (argc < 11 || argc > 15) {
		fprintf(stderr,
			"usage: %s CARD HD HS HE HT VD VS VE VT CLOCK [SYNC [CONNECTOR [rgb565|xrgb8888 [X,Y]]]] [--cursor-dma-heap PATH] [--cursor-alpha]\n",
			argv[0]);
		return 2;
	}
	for (unsigned int i = 0; i < 9; i++) {
		char *end;
		unsigned long value = strtoul(argv[i + 2], &end, 10);

		if (!*argv[i + 2] || *end || !value ||
		    value > (i == 8 ? 1000000ul : 65535ul))
			return 2;
		args[i] = value;
	}
	if (args[0] < 48 || args[4] < 48)
		return 2;
	mode.hdisplay = args[0];
	mode.hsync_start = args[1];
	mode.hsync_end = args[2];
	mode.htotal = args[3];
	mode.vdisplay = args[4];
	mode.vsync_start = args[5];
	mode.vsync_end = args[6];
	mode.vtotal = args[7];
	mode.clock = args[8];
	mode.flags = DRM_MODE_FLAG_PHSYNC | DRM_MODE_FLAG_PVSYNC;
	if (argc >= 12) {
		const char *sync = argv[11];
		size_t len = strlen(sync);

		if ((len != 1 && len != 2) ||
		    (sync[0] != 'p' && sync[0] != 'n') ||
		    (len == 2 && sync[1] != 'p' && sync[1] != 'n'))
			return 2;
		mode.flags = len == 2 && sync[0] == 'n' ?
			DRM_MODE_FLAG_NHSYNC : DRM_MODE_FLAG_PHSYNC;
		mode.flags |= sync[len - 1] == 'n' ?
			DRM_MODE_FLAG_NVSYNC : DRM_MODE_FLAG_PVSYNC;
	}
	if (argc >= 13) {
		char *end;
		unsigned long value = strtoul(argv[12], &end, 10);

		if (!*argv[12] || *end || !value || value > UINT32_MAX)
			return 2;
		connector_id = value;
	}
	if (argc >= 14) {
		if (strcmp(argv[13], "rgb565") && strcmp(argv[13], "xrgb8888"))
			return 2;
		primary_bpp = !strcmp(argv[13], "rgb565") ? 16 : 32;
	}
	if (argc == 15) {
		char *end, *y;
		unsigned long xval, yval;

		errno = 0;
		xval = strtoul(argv[14], &end, 10);
		if (errno || end == argv[14] || *end != ',' || xval > 4096)
			return 2;
		y = end + 1;
		yval = strtoul(y, &end, 10);
		if (errno || end == y || *end || yval > 2160)
			return 2;
		source_x = xval;
		source_y = yval;
		window_test = true;
		alias_mode = true;
	}
	if (cursor_alpha && (heap_path || window_test || primary_bpp != 32 ||
			     mode.hdisplay < 384 || mode.vdisplay < 128))
		return 2;
	mode.type = DRM_MODE_TYPE_USERDEF;
	snprintf(mode.name, sizeof(mode.name), "%ux%u", args[0], args[4]);
	fd = open(argv[1], O_RDWR | O_CLOEXEC);
	if (fd < 0)
		goto out;
	if (heap_path) {
		cursor_heap = open(heap_path, O_RDWR | O_CLOEXEC);
		if (cursor_heap < 0)
			goto out;
	}
	res = drmModeGetResources(fd);
	if (!res)
		goto out;
	if (window_test && (mode.hdisplay + source_x > res->max_width ||
			    mode.vdisplay + source_y > res->max_height)) {
		errno = EINVAL;
		goto out;
	}
	if (window_test && drmSetClientCap(fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1))
		goto out;
	for (int i = 0; i < res->count_connectors && !conn; i++) {
		drmModeConnector *c = drmModeGetConnector(fd, res->connectors[i]);

		if (c && c->connection == DRM_MODE_CONNECTED &&
		    (!connector_id || c->connector_id == connector_id))
			conn = c;
		else if (c)
			drmModeFreeConnector(c);
	}
	if (!conn) {
		errno = ENODEV;
		goto out;
	}
	for (int i = 0; i < conn->count_encoders && !crtc; i++) {
		drmModeEncoder *enc = drmModeGetEncoder(fd, conn->encoders[i]);

		if (!enc)
			continue;
		for (int j = 0; j < res->count_crtcs; j++)
			if (enc->possible_crtcs & (1u << j)) {
				crtc = res->crtcs[j];
				if (window_test)
					plane = primary_plane(fd, j);
				break;
			}
		drmModeFreeEncoder(enc);
	}
	if (!crtc || (window_test && !plane)) {
		errno = ENODEV;
		goto out;
	}
	printf("connector=%u crtc=%u\n", conn->connector_id, crtc);
	for (unsigned int i = 0; i < 2; i++) {
		if (make_surface(fd, &mode, &surfaces[i], i))
			goto out;
		printf("buffer %u handle=%u fb=%u alias=%u pitch=%u size=%llu\n", i,
		       surfaces[i].handle, surfaces[i].fb, surfaces[i].alias, surfaces[i].pitch,
		       (unsigned long long)surfaces[i].size);
	}
	if (drmModeSetCrtc(fd, crtc, alias_mode ? surfaces[0].alias : surfaces[0].fb, 0, 0,
			   &conn->connector_id, 1, &mode))
		goto out;
	configured = true;
	printf("buffer 0: white border, flags=%#x\n", mode.flags);
	if (window_test)
		printf("window=(%u,%u) initial=FB-offset alias; commands a=alias, s=source\n",
		       source_x, source_y);
	puts("commands 0/1/p/n/P/N/r/c/m/l/b/o/h/x/a/s/q, timeout 300s");
	if (cursor_alpha)
		puts("ALPHA: left=CPU reference, right=hardware cursor; c=show h=hide q=exit only");
	for (unsigned int step = 0; step < 16; step++) {
		struct pollfd input = { .fd = STDIN_FILENO, .events = POLLIN };
		char command[32];
		ssize_t count;
		int ret = poll(&input, 1, 300000);

		if (!ret) {
			errno = ETIMEDOUT;
			goto out;
		}
		if (ret < 0)
			goto out;
		if (!(input.revents & POLLIN))
			break;
		count = read(STDIN_FILENO, command, sizeof(command));
		if (count <= 0 || command[0] == 'q')
			break;
		if (cursor_alpha && command[0] != 'c' && command[0] != 'h') {
			puts("alpha comparison accepts only c/h/q");
			continue;
		}
		if (command[0] == 'a' || command[0] == 's') {
			bool alias = command[0] == 'a';

			if (!window_test) {
				puts("a/s require the optional X,Y window argument");
				continue;
			}
			if (show_window(fd, plane, crtc, &surfaces[current], &mode, alias))
				goto out;
			alias_mode = alias;
			printf("BO %u, %s: SETPLANE returned; image unverified\n",
			       current, alias ? "FB-offset alias" : "SRC_X/Y window");
			continue;
		}
		if (command[0] == 'x') {
			struct surface old;
			struct timespec begin, end;
			uint32_t old_handle = cursor.handle;

			if (!cursor_active || cursor_replaced) {
				puts("x requires a visible cursor and is allowed once per run");
				continue;
			}
			if (make_cursor(fd, &replacement, 4))
				goto out;
			clock_gettime(CLOCK_MONOTONIC, &begin);
			if (drmModeSetCursor(fd, crtc, replacement.handle, 64, 64))
				goto out;
			clock_gettime(CLOCK_MONOTONIC, &end);
			old = cursor;
			cursor = replacement;
			replacement = old;
			cursor_replaced = true;
			if (destroy_surface(fd, &replacement) ||
			    make_cursor(fd, &poison, 5))
				goto out;
			printf("cursor replaced: old handle=%u freed, new handle=%u; "
			       "undisplayed green/magenta handle=%u; ioctl=%lld ns\n",
			       old_handle, cursor.handle, poison.handle,
			       (long long)(end.tv_sec - begin.tv_sec) * 1000000000 +
			       end.tv_nsec - begin.tv_nsec);
			puts("cursor: black square, yellow border, red cross (same position)");
			continue;
		}
		if (command[0] == 'h') {
			if (drmModeSetCursor(fd, crtc, 0, 0, 0))
				goto out;
			cursor_active = false;
			puts("cursor hidden (BO retained)");
			continue;
		}
		if (command[0] == 'c' || command[0] == 'm' ||
		    command[0] == 'l' || command[0] == 'b' || command[0] == 'o') {
			int x, y;

			if (mode.hdisplay < 64 || mode.vdisplay < 64) {
				errno = EINVAL;
				goto out;
			}
			if (!cursor.handle && make_cursor(fd, &cursor, 3))
				goto out;
			x = command[0] == 'c' ? (mode.hdisplay - 64) / 2 : mode.hdisplay - 64;
			y = command[0] == 'c' ? (mode.vdisplay - 64) / 2 : 0;
			if (command[0] == 'l') {
				x = -32;
				y = -32;
			} else if (command[0] == 'b') {
				x = mode.hdisplay - 32;
				y = mode.vdisplay - 32;
			} else if (command[0] == 'o') {
				x = -64;
				y = -64;
			}
			if (drmModeSetCursor(fd, crtc, cursor.handle, 64, 64))
				goto out;
			cursor_active = true;
			if (drmModeMoveCursor(fd, crtc, x, y))
				goto out;
			printf("cursor: %s at %d,%d\n",
			       cursor_alpha ? "premultiplied alpha comparison" :
			       cursor_replaced ? "yellow border, red cross" :
					 "white border, cyan cross",
			       x, y);
			continue;
		}
		if (command[0] == 'r') {
			unsigned int retired = current ^ 1;
			struct surface *s = &surfaces[retired];

			if (destroy_surface(fd, s))
				goto out;
			if (make_surface(fd, &mode, s, 2))
				goto out;
			patterns[retired] = 2;
			printf("retired/replaced buffer %u: handle=%u fb=%u; still displaying %u\n",
			       retired, s->handle, s->fb, current);
			continue;
		}
		if (command[0] == 'p' || command[0] == 'n' ||
		    command[0] == 'P' || command[0] == 'N') {
			const struct surface *s = &surfaces[current];
			bool horizontal = command[0] == 'P' || command[0] == 'N';
			uint32_t positive = horizontal ? DRM_MODE_FLAG_PHSYNC : DRM_MODE_FLAG_PVSYNC;
			uint32_t negative = horizontal ? DRM_MODE_FLAG_NHSYNC : DRM_MODE_FLAG_NVSYNC;

			mode.flags &= ~(positive | negative);
			mode.flags |= command[0] == 'p' || command[0] == 'P' ? positive : negative;
			if (drmModeSetCrtc(fd, crtc, alias_mode ? s->alias : s->fb,
					   alias_mode ? 0 : source_x, alias_mode ? 0 : source_y,
					   &conn->connector_id, 1, &mode))
				goto out;
			printf("same buffer %u, %cSync %c, flags=%#x\n",
			       current, horizontal ? 'H' : 'V', command[0], mode.flags);
			continue;
		}
		if (command[0] != '0' && command[0] != '1')
			continue;
		if (flip(fd, crtc, alias_mode ? surfaces[command[0] - '0'].alias :
			 surfaces[command[0] - '0'].fb))
			goto out;
		current = command[0] - '0';
		printf("showing buffer %c: %s\n", command[0], pattern_names[patterns[current]]);
	}
	result = 0;
out:
	if (result)
		fprintf(stderr, "FAIL: %s\n", strerror(errno));
	if (cursor_active && drmModeSetCursor(fd, crtc, 0, 0, 0)) {
		perror("cursor disable");
		result = 1;
	}
	if (configured && drmModeSetCrtc(fd, crtc, 0, 0, 0, NULL, 0, NULL)) {
		perror("disable");
		result = 1;
	}
	for (unsigned int i = 0; i < sizeof(owned) / sizeof(owned[0]); i++) {
		if (destroy_surface(fd, owned[i])) {
			perror("surface cleanup");
			result = 1;
		}
	}
	if (conn)
		drmModeFreeConnector(conn);
	if (res)
		drmModeFreeResources(res);
	if (cursor_heap >= 0)
		close(cursor_heap);
	if (fd >= 0)
		close(fd);
	return result;
}
