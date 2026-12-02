// SPDX-License-Identifier: MIT
/* Known zero-IB XDMA control; retain only its completed sync_file across reload. */
#include <signal.h>
#include <stdint.h>

typedef uint32_t u32;
typedef uint64_t u64;

#include "loonggpu-bpipe-smoke-common.h"

static void check_detached(int fd, int dir, const char *name)
{
	struct sync_fence_info detail = {0};
	struct sync_file_info info = {
		.num_fences = 1,
		.sync_fence_info = (uintptr_t)&detail,
	};
	char result[256];
	int length;

	call(fd, SYNC_IOC_FILE_INFO, &info, "retained SYNC_FILE_INFO");
	if (info.status != 1 || info.num_fences != 1 || detail.status != 1 ||
	    !detail.timestamp_ns || strcmp(detail.driver_name, "detached-driver") ||
	    strcmp(detail.obj_name, "signaled-timeline")) {
		errno = EPROTO;
		fail("completed EXEC fence must have detached ops before reload");
	}
	length = snprintf(result, sizeof(result),
		"{\"status\":1,\"driver\":\"%s\",\"timeline\":\"%s\",\"timestamp\":%" PRIu64 "}\n",
		detail.driver_name, detail.obj_name, (uint64_t)detail.timestamp_ns);
	if (length < 0 || (size_t)length >= sizeof(result)) {
		errno = EOVERFLOW;
		fail("result length");
	}
	dump(dir, name, result, length);
}

int main(int argc, char **argv)
{
	struct drm_loonggpu_vm_create vm = {0};
	struct drm_loonggpu_queue_create q = {.type = DRM_LOONGGPU_QUEUE_XDMA};
	struct drm_loonggpu_exec exec = {0};
	struct drm_loonggpu_queue_destroy qd;
	struct drm_loonggpu_vm_destroy vd;
	struct drm_syncobj_destroy sd;
	struct drm_syncobj_handle exported = {
		.flags = DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE,
	};
	struct pollfd command = {.fd = STDIN_FILENO, .events = POLLIN};
	uint32_t sync;
	uint64_t required = DRM_LOONGGPU_FEATURE_VM_BIND | DRM_LOONGGPU_FEATURE_XDMA_QUEUE;
	int fd, dir;
	char token;

	setvbuf(stdout, NULL, _IONBF, 0);
	alarm(60);
	if (argc != 3)
		return 2;
	dir = open(argv[2], O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	fd = open(argv[1], O_RDWR | O_CLOEXEC);
	if (fd < 0 || dir < 0)
		fail("open");
	if (query(fd, DRM_LOONGGPU_PARAM_FAMILY) != 1 ||
	    (query(fd, DRM_LOONGGPU_PARAM_FEATURES) & required) != required) {
		errno = EOPNOTSUPP;
		fail("requires LG200 XDMA control");
	}
	call(fd, DRM_IOCTL_LOONGGPU_VM_CREATE, &vm, "VM_CREATE");
	q.vm_id = vm.vm_id;
	call(fd, DRM_IOCTL_LOONGGPU_QUEUE_CREATE, &q, "QUEUE_CREATE");
	sync = sync_create(fd);
	exec.queue_id = q.queue_id;
	exec.out_syncobjs = (uintptr_t)&sync;
	exec.out_syncobj_count = 1;
	call(fd, DRM_IOCTL_LOONGGPU_EXEC, &exec, "EXEC control");
	submitted = true;
	sync_wait_success(fd, sync, "control");
	exported.handle = sync;
	call(fd, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &exported, "export completed output");
	qd = (struct drm_loonggpu_queue_destroy){.queue_id = q.queue_id};
	vd = (struct drm_loonggpu_vm_destroy){.vm_id = vm.vm_id};
	sd = (struct drm_syncobj_destroy){.handle = sync};
	call(fd, DRM_IOCTL_LOONGGPU_QUEUE_DESTROY, &qd, "QUEUE_DESTROY");
	call(fd, DRM_IOCTL_LOONGGPU_VM_DESTROY, &vd, "VM_DESTROY");
	call(fd, DRM_IOCTL_SYNCOBJ_DESTROY, &sd, "SYNCOBJ_DESTROY");
	if (close(fd))
		fail("close DRM file");
	check_detached(exported.fd, dir, "before.json");
	puts("READY: only completed sync_file retained; DRM file/queue/VM closed");
	if (poll(&command, 1, 45000) != 1 || read(STDIN_FILENO, &token, 1) != 1 ||
	    token != 'q') {
		errno = ETIMEDOUT;
		fail("bounded supervisor command");
	}
	check_detached(exported.fd, dir, "after.json");
	close(exported.fd);
	close(dir);
	puts("PASS: completed external fence survived module reload and late final put");
	return 0;
}
