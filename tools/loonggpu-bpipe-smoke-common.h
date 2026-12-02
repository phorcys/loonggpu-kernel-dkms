/* SPDX-License-Identifier: MIT */
#ifndef LOONGGPU_BPIPE_SMOKE_COMMON_H
#define LOONGGPU_BPIPE_SMOKE_COMMON_H

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/sync_file.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <drm/loonggpu_drm.h>
#include "loonggpu_bpipe.h"

#ifndef BO_SIZE
#define BO_SIZE 32768
#endif
#define SRC_VA UINT64_C(0x20000000)
#define DST_VA UINT64_C(0x20100000)
#define IB_VA  UINT64_C(0x20200000)
#define SRC_OFFSET 256
#define DST_OFFSET 512
#define SRC_PITCH 80
#define DST_PITCH 96
#define COPY_WIDTH 31
#define COPY_HEIGHT 9
#define FILL_PIXEL UINT32_C(0xddbb7733)

struct buffer {
	uint32_t handle;
	uint8_t *map;
	uint64_t va;
};

static bool submitted;

static void fail(const char *what)
{
	fprintf(stderr, "FAIL: %s: %s; submitted=%d\n", what, strerror(errno), submitted);
	/* Do not unmap GPU VAs after uncertain completion. File close uses VM quarantine. */
	exit(1);
}

static void call(int fd, unsigned long request, void *arg, const char *name)
{
	if (ioctl(fd, request, arg))
		fail(name);
}

static uint64_t query(int fd, uint64_t param)
{
	struct drm_loonggpu_device_query q = { .param = param };

	call(fd, DRM_IOCTL_LOONGGPU_DEVICE_QUERY, &q, "DEVICE_QUERY");
	return q.value;
}

static uint32_t sync_create(int fd)
{
	struct drm_syncobj_create s = {0};

	call(fd, DRM_IOCTL_SYNCOBJ_CREATE, &s, "SYNCOBJ_CREATE");
	return s.handle;
}

static void sync_wait_success(int fd, uint32_t handle, const char *label)
{
	struct drm_syncobj_handle h = { .handle = handle,
		.flags = DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE };
	struct sync_file_info info = {0};
	struct pollfd p;
	int ret;

	call(fd, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &h, "export sync_file");
	p = (struct pollfd){ .fd = h.fd, .events = POLLIN };
	ret = poll(&p, 1, 10000);
	if (ret != 1) {
		if (!ret)
			errno = ETIMEDOUT;
		fail("sync_file poll");
	}
	call(h.fd, SYNC_IOC_FILE_INFO, &info, "SYNC_IOC_FILE_INFO");
	printf("fence %s status=%d revents=0x%x\n", label, info.status, p.revents);
	close(h.fd);
	if (info.status != 1 || (p.revents & (POLLERR | POLLNVAL))) {
		errno = info.status < 0 ? -info.status : EIO;
		fail("completion is not successful");
	}
}

static void dump(int dir, const char *name, const void *data, size_t size)
{
	const uint8_t *p = data;
	int fd = openat(dir, name, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);

	if (fd < 0)
		fail(name);
	while (size) {
		ssize_t n = write(fd, p, size);

		if (n <= 0)
			fail("artifact write");
		p += n;
		size -= n;
	}
	if (fsync(fd) || close(fd))
		fail("artifact sync");
}

static inline void create_buffer(int fd, struct buffer *b)
{
	struct drm_loonggpu_gem_create c = { .size = BO_SIZE, .alignment = 16384 };
	struct drm_loonggpu_gem_mmap m;

	call(fd, DRM_IOCTL_LOONGGPU_GEM_CREATE, &c, "GEM_CREATE");
	b->handle = c.handle;
	m = (struct drm_loonggpu_gem_mmap){ .handle = c.handle };
	call(fd, DRM_IOCTL_LOONGGPU_GEM_MMAP, &m, "GEM_MMAP");
	b->map = mmap(NULL, BO_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, m.offset);
	if (b->map == MAP_FAILED)
		fail("mmap");
}

/* Source, destination, IB, followed by up to two writable observation BOs. */
static void bind_buffer_count(int fd, uint32_t vm, struct buffer *b, unsigned int count,
			      uint32_t sync, bool unmap)
{
	struct drm_loonggpu_vm_bind_op ops[5] = {0};
	struct drm_loonggpu_vm_bind bind = { .vm_id = vm, .op_count = count,
		.ops = (uintptr_t)ops, .out_syncobj_count = 1, .out_syncobjs = (uintptr_t)&sync };

	if (count < 3 || count > 5) {
		errno = EINVAL;
		fail("fixed transfer buffer count");
	}
	for (unsigned int i = 0; i < count; i++) {
		ops[i].op = unmap ? DRM_LOONGGPU_VM_BIND_OP_UNMAP : DRM_LOONGGPU_VM_BIND_OP_MAP;
		ops[i].addr = b[i].va;
		ops[i].range = BO_SIZE;
		if (!unmap) {
			ops[i].bo_handle = b[i].handle;
			ops[i].flags = DRM_LOONGGPU_VM_BIND_READ;
			if (i == 1 || i >= 3)
				ops[i].flags |= DRM_LOONGGPU_VM_BIND_WRITE;
			if (i == 2)
				ops[i].flags |= DRM_LOONGGPU_VM_BIND_EXEC;
		}
	}
	call(fd, DRM_IOCTL_LOONGGPU_VM_BIND, &bind, unmap ? "VM_UNMAP" : "VM_MAP");
	sync_wait_success(fd, sync, unmap ? "unmap" : "map");
}

static inline void bind_buffers(int fd, uint32_t vm, struct buffer *b,
				uint32_t sync, bool unmap)
{
	bind_buffer_count(fd, vm, b, 3, sync, unmap);
}

static int compare(const char *name, const uint8_t *actual, const uint8_t *expected)
{
	size_t count = 0, first = BO_SIZE;

	for (size_t i = 0; i < BO_SIZE; i++) {
		if (actual[i] != expected[i]) {
			if (!count)
				first = i;
			count++;
		}
	}
	printf("buffer %s bytes=%u mismatches=%zu first=%zu\n", name, BO_SIZE, count, first);
	return count ? -1 : 0;
}

#endif
