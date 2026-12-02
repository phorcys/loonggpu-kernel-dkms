// SPDX-License-Identifier: MIT
/* Fixed zero-IB EXEC, canceled by file close while a software input is pending. */
#include <signal.h>
#include <stdint.h>

typedef uint32_t u32;
typedef uint64_t u64;

#include "loonggpu-bpipe-smoke-common.h"

struct sw_sync_create_fence_data { uint32_t value; char name[32]; int32_t fence; };
#define SW_SYNC_IOC_CREATE_FENCE _IOWR('W', 0, struct sw_sync_create_fence_data)
#define SW_SYNC_IOC_INC _IOW('W', 1, uint32_t)

static void check_pending(int fence)
{
	struct pollfd p = {.fd = fence, .events = POLLIN};
	struct sync_file_info info = {0};

	if (poll(&p, 1, 150) != 0) {
		errno = EPROTO;
		fail("output must remain pending before input release");
	}
	call(fence, SYNC_IOC_FILE_INFO, &info, "pending status");
	if (info.status) {
		errno = EPROTO;
		fail("premature completion");
	}
}

int main(int argc, char **argv)
{
	struct drm_loonggpu_vm_create vm = {0};
	struct drm_loonggpu_queue_create queue = {.type = DRM_LOONGGPU_QUEUE_XDMA};
	struct drm_loonggpu_exec exec = {0};
	struct sw_sync_create_fence_data input = {.value = 1, .name = "job-module-input"};
	struct drm_syncobj_handle import = {
		.flags = DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_IMPORT_SYNC_FILE,
	};
	struct drm_syncobj_handle output = {
		.flags = DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE,
	};
	struct pollfd command = {.fd = STDIN_FILENO, .events = POLLIN};
	struct sync_fence_info detail = {0};
	struct sync_file_info info = {.num_fences = 1, .sync_fence_info = (uintptr_t)&detail};
	uint32_t sync[2], increment = 1;
	int fd, dir, timeline;
	char token, expected;

	setvbuf(stdout, NULL, _IONBF, 0);
	alarm(60);
	if (argc != 4 || (strcmp(argv[2], "success") && strcmp(argv[2], "error")))
		return 2;
	expected = !strcmp(argv[2], "success") ? 'g' : 'e';
	dir = open(argv[3], O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	fd = open(argv[1], O_RDWR | O_CLOEXEC);
	timeline = open("/sys/kernel/debug/sync/sw_sync", O_RDWR | O_CLOEXEC);
	if (dir < 0 || fd < 0 || timeline < 0)
		fail("open");
	if (query(fd, DRM_LOONGGPU_PARAM_FAMILY) != 1 ||
	    !(query(fd, DRM_LOONGGPU_PARAM_FEATURES) & DRM_LOONGGPU_FEATURE_XDMA_QUEUE)) {
		errno = EOPNOTSUPP;
		fail("requires LG200 XDMA queue");
	}
	call(fd, DRM_IOCTL_LOONGGPU_VM_CREATE, &vm, "VM_CREATE");
	queue.vm_id = vm.vm_id;
	call(fd, DRM_IOCTL_LOONGGPU_QUEUE_CREATE, &queue, "QUEUE_CREATE");
	sync[0] = sync_create(fd);
	sync[1] = sync_create(fd);
	call(timeline, SW_SYNC_IOC_CREATE_FENCE, &input, "create software gate");
	import.handle = sync[0];
	import.fd = input.fence;
	call(fd, DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE, &import, "import input");
	exec.queue_id = queue.queue_id;
	exec.in_syncobjs = (uintptr_t)&sync[0];
	exec.in_syncobj_count = 1;
	exec.out_syncobjs = (uintptr_t)&sync[1];
	exec.out_syncobj_count = 1;
	call(fd, DRM_IOCTL_LOONGGPU_EXEC, &exec, "EXEC gated control");
	submitted = true;
	output.handle = sync[1];
	call(fd, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &output, "export output");
	check_pending(output.fd);
	if (close(fd))
		fail("close DRM file");
	check_pending(output.fd);
	puts("READY: DRM closed, canceled job still waits for its software input");
	if (poll(&command, 1, 45000) != 1 || read(STDIN_FILENO, &token, 1) != 1 ||
	    token != expected) {
		errno = ETIMEDOUT;
		fail("bounded supervisor release");
	}
	if (token == 'g')
		call(timeline, SW_SYNC_IOC_INC, &increment, "release software input");
	close(timeline); /* Error case signals -ENOENT in sw_sync. */
	command = (struct pollfd){.fd = output.fd, .events = POLLIN};
	if (poll(&command, 1, 10000) != 1) {
		errno = ETIMEDOUT;
		fail("canceled output timeout");
	}
	call(output.fd, SYNC_IOC_FILE_INFO, &info, "completed output status");
	if (info.status != -ESRCH || info.num_fences != 1 || detail.status != -ESRCH ||
	    strcmp(detail.driver_name, "detached-driver")) {
		errno = EPROTO;
		fail("canceled output error/detachment");
	}
	static const char result[] = "{\"output_status\":-3,\"driver\":\"detached-driver\"}\n";

	dump(dir, "result.json", result, sizeof(result) - 1);
	close(input.fence);
	close(output.fd);
	close(dir);
	printf("PASS: %s input release; canceled job completed after DRM close\n", argv[2]);
	return 0;
}
