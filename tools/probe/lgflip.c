// SPDX-License-Identifier: MIT
/*
 * lgflip - drive the atomic commit the driver's helper arm handles.
 *
 * The private commit tail programs a plane only for a modeset commit
 * (allow_modeset).  A commit that changes a plane, carries no page-flip event
 * and does not ask for a modeset is the combination P4-04 S3c handed to the
 * helper arm: it runs drm_atomic_helper_commit_planes(), so only
 * dc_plane_atomic_update() writes the scanout address for it.
 *
 * Nothing else exercises that combination.  modetest -s is a modeset (private
 * arm), the desktop's page flips carry an event (private arm), cursor moves
 * are cursor planes (private arm).  So this tool does exactly the missing
 * thing: two dumb buffers of the active mode, alternate them with atomic
 * commits that ask for neither a modeset nor an event, then put the original
 * framebuffer back so the console keeps scanning out.
 *
 * Passing means: every commit was accepted, the driver did not warn, and the
 * console is back on the original buffer.  Enable DRM_DEBUG_DRIVER (bit 0x2 of
 * /sys/module/drm/parameters/debug) to make the driver say which arm each
 * commit took - look for "commit arm: helper".
 *
 *   sudo systemctl isolate multi-user.target
 *   sudo ./lgflip --iterations 10
 *   sudo systemctl isolate graphical.target
 */

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

static int fd;

static void die(const char *what)
{
	fprintf(stderr, "FAIL: %s: %s\n", what, strerror(errno));
	exit(1);
}

static void print_usage(void)
{
	fprintf(stderr, "usage: lgflip [--iterations N] [--device PATH]\n");
	exit(2);
}

static uint32_t solid_fb(unsigned int w, unsigned int h, uint32_t pixel)
{
	struct drm_mode_create_dumb create = { 0 };
	struct drm_mode_map_dumb map = { 0 };
	uint32_t handle, fb_id;
	uint32_t *ptr;
	unsigned int i;

	create.width = w;
	create.height = h;
	create.bpp = 32;
	if (drmIoctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &create))
		die("CREATE_DUMB");

	handle = create.handle;
	map.handle = handle;
	if (drmIoctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &map))
		die("MAP_DUMB");

	ptr = mmap(NULL, create.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
		   map.offset);
	if (ptr == MAP_FAILED)
		die("mmap");
	for (i = 0; i < create.size / 4; i++)
		ptr[i] = pixel;
	munmap(ptr, create.size);

	if (drmModeAddFB(fd, w, h, 24, 32, create.pitch, handle, &fb_id))
		die("AddFB");

	return fb_id;
}

/* Resolve a property id by name on any object. */
static uint32_t prop_id(uint32_t obj_id, uint32_t obj_type, const char *name)
{
	drmModeObjectProperties *props;
	drmModePropertyRes *prop;
	uint32_t id = 0;
	unsigned int i;

	props = drmModeObjectGetProperties(fd, obj_id, obj_type);
	if (!props)
		die("ObjectGetProperties");

	for (i = 0; i < (unsigned int)props->count_props && !id; i++) {
		prop = drmModeGetProperty(fd, props->props[i]);
		if (!prop)
			continue;
		if (!strcmp(prop->name, name))
			id = prop->prop_id;
		drmModeFreeProperty(prop);
	}
	drmModeFreeObjectProperties(props);

	if (!id) {
		fprintf(stderr, "FAIL: no %s property on object %u\n", name,
			obj_id);
		exit(1);
	}
	return id;
}

static int commit(uint32_t plane, uint32_t crtc, uint32_t fb,
		  uint32_t fb_prop, uint32_t crtc_prop)
{
	drmModeAtomicReq *req;
	int ret;

	req = drmModeAtomicAlloc();
	if (!req)
		die("AtomicAlloc");

	/* No ALLOW_MODESET and no PAGE_FLIP_EVENT: the helper arm's shape. */
	drmModeAtomicAddProperty(req, plane, fb_prop, fb);
	drmModeAtomicAddProperty(req, plane, crtc_prop, crtc);
	ret = drmModeAtomicCommit(fd, req, 0, NULL) ? -errno : 0;
	drmModeAtomicFree(req);

	return ret;
}

/*
 * A commit that touches no CRTC at all: one connector property, no modeset,
 * no event.  This is the other shape the driver's helper arm handles, and it
 * is worth producing because it says whether the arm decision can select the
 * helper at all on this kernel.
 */
static int commit_connector_prop(void)
{
	drmModeRes *res;
	drmModeConnector *conn = NULL;
	drmModeAtomicReq *req;
	uint32_t prop;
	int i, ret;

	res = drmModeGetResources(fd);
	if (!res)
		die("GetResources");
	for (i = 0; i < res->count_connectors; i++) {
		conn = drmModeGetConnector(fd, res->connectors[i]);
		if (conn && conn->connection == DRM_MODE_CONNECTED &&
		    conn->count_modes)
			break;
		drmModeFreeConnector(conn);
		conn = NULL;
	}
	if (!conn) {
		fprintf(stderr, "FAIL: no connected connector\n");
		drmModeFreeResources(res);
		return 1;
	}

	prop = prop_id(conn->connector_id, DRM_MODE_OBJECT_CONNECTOR,
		       "link-status");
	req = drmModeAtomicAlloc();
	if (!req)
		die("AtomicAlloc");
	drmModeAtomicAddProperty(req, conn->connector_id, prop, 0);
	ret = drmModeAtomicCommit(fd, req, 0, NULL) ? -errno : 0;
	drmModeAtomicFree(req);

	printf("connector %u link-status -> %d (%s)\n", conn->connector_id,
	       ret, ret ? strerror(-ret) : "ok");

	drmModeFreeConnector(conn);
	drmModeFreeResources(res);
	return ret ? 1 : 0;
}

int main(int argc, char **argv)
{
	unsigned int iterations = 10, i, w, h;
	uint32_t plane_id = 0, crtc_id = 0, fb_old = 0, fb_a, fb_b;
	uint32_t fb_prop, crtc_prop;
	drmModePlaneRes *pres;
	drmModePlane *plane = NULL;
	drmModeRes *res;
	drmModeCrtc *crtc = NULL;
	const char *device = "/dev/dri/card0";
	bool connector_only = false;
	int ret;

	for (i = 1; i < (unsigned int)argc; i++) {
		if (!strcmp(argv[i], "--iterations") && i + 1 < (unsigned int)argc)
			iterations = strtoul(argv[++i], NULL, 10);
		else if (!strcmp(argv[i], "--device") && i + 1 < (unsigned int)argc)
			device = argv[++i];
		else if (!strcmp(argv[i], "--connector-only"))
			connector_only = true;
		else
			print_usage();
	}

	fd = open(device, O_RDWR | O_CLOEXEC);
	if (fd < 0)
		die("open");
	drmSetMaster(fd); /* already master if nothing else holds the device */
	if (drmSetClientCap(fd, DRM_CLIENT_CAP_ATOMIC, 1))
		die("CLIENT_CAP_ATOMIC");
	drmSetClientCap(fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1);

	if (connector_only) {
		ret = commit_connector_prop();
		close(fd);
		return ret;
	}

	/* The CRTC that is scanning out right now: the one with a buffer. */
	res = drmModeGetResources(fd);
	if (!res)
		die("GetResources");
	for (i = 0; i < (unsigned int)res->count_crtcs; i++) {
		crtc = drmModeGetCrtc(fd, res->crtcs[i]);
		if (crtc && crtc->buffer_id && crtc->mode_valid)
			break;
		drmModeFreeCrtc(crtc);
		crtc = NULL;
	}
	if (!crtc) {
		fprintf(stderr, "FAIL: no CRTC is scanning out\n");
		return 1;
	}
	crtc_id = crtc->crtc_id;
	fb_old = crtc->buffer_id;
	w = crtc->mode.hdisplay;
	h = crtc->mode.vdisplay;
	printf("crtc %u %ux%u fb %u\n", crtc_id, w, h, fb_old);

	/* The primary plane is the one currently feeding that CRTC. */
	pres = drmModeGetPlaneResources(fd);
	if (!pres)
		die("GetPlaneResources");
	for (i = 0; i < (unsigned int)pres->count_planes; i++) {
		plane = drmModeGetPlane(fd, pres->planes[i]);
		if (plane && plane->crtc_id == crtc_id && plane->fb_id == fb_old) {
			plane_id = plane->plane_id;
			break;
		}
		drmModeFreePlane(plane);
		plane = NULL;
	}
	if (!plane_id) {
		fprintf(stderr, "FAIL: no plane feeds crtc %u\n", crtc_id);
		return 1;
	}
	printf("plane %u\n", plane_id);

	fb_prop = prop_id(plane_id, DRM_MODE_OBJECT_PLANE, "FB_ID");
	crtc_prop = prop_id(plane_id, DRM_MODE_OBJECT_PLANE, "CRTC_ID");

	fb_a = solid_fb(w, h, 0x00000000);
	fb_b = solid_fb(w, h, 0x000000ff);

	for (i = 0; i < iterations; i++) {
		uint32_t fb = (i & 1) ? fb_b : fb_a;

		ret = commit(plane_id, crtc_id, fb, fb_prop, crtc_prop);
		if (ret) {
			fprintf(stderr,
				"FAIL: iteration %u (fb %u) -> %d (%s)\n", i, fb,
				ret, strerror(-ret));
			return 1;
		}
		printf("iteration %u: fb %u ok\n", i, fb);
		usleep(50000);
	}

	/* Put the console's framebuffer back, through the same arm. */
	ret = commit(plane_id, crtc_id, fb_old, fb_prop, crtc_prop);
	if (ret) {
		fprintf(stderr, "FAIL: restore fb %u -> %d (%s)\n", fb_old, ret,
			strerror(-ret));
		return 1;
	}
	printf("restored fb %u\n", fb_old);
	printf("PASS: %u planes-only commits accepted\n", iterations + 1);

	drmModeFreePlane(plane);
	drmModeFreePlaneResources(pres);
	drmModeFreeCrtc(crtc);
	drmModeFreeResources(res);
	close(fd);
	return 0;
}
