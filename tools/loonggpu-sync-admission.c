// SPDX-License-Identifier: MIT
/* Fixed admission negatives only: no mappings, IBs or raw packets. */
#include <errno.h>
#include <fcntl.h>
#include <linux/sync_file.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <drm/loonggpu_drm.h>

struct sw_sync_create_fence_data {
	uint32_t value;
	char name[32];
	int32_t fence;
};
#define SW_SYNC_IOC_CREATE_FENCE _IOWR('W', 0, struct sw_sync_create_fence_data)
#define SW_SYNC_IOC_INC _IOW('W', 1, uint32_t)

static void check(int ok, const char *what)
{
	if (!ok) {
		fprintf(stderr, "FAIL %s (errno=%d)\n", what, errno);
		exit(1);
	}
}

static void call(int fd, unsigned long request, void *arg, const char *name)
{
	check(ioctl(fd, request, arg) == 0, name);
}

static uint32_t create_sync(int fd)
{
	struct drm_syncobj_create arg = {0};

	call(fd, DRM_IOCTL_SYNCOBJ_CREATE, &arg, "create syncobj");
	return arg.handle;
}

static int create_fence(int *timeline)
{
	struct sw_sync_create_fence_data arg = { .value = 1, .name = "admission-marker" };

	*timeline = open("/sys/kernel/debug/sync/sw_sync", O_RDWR | O_CLOEXEC);
	check(*timeline >= 0, "open sw_sync");
	call(*timeline, SW_SYNC_IOC_CREATE_FENCE, &arg, "create software fence");
	return arg.fence;
}

static int status(int fd)
{
	struct sync_file_info arg = {0};

	call(fd, SYNC_IOC_FILE_INFO, &arg, "read fence status");
	return arg.status;
}

static void import_fence(int fd, uint32_t handle, int fence)
{
	struct drm_syncobj_handle arg = {
		.handle = handle, .fd = fence,
		.flags = DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_IMPORT_SYNC_FILE,
	};

	call(fd, DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE, &arg, "import software fence");
}

int main(int argc, char **argv)
{
	struct drm_loonggpu_vm_create vm = {0};
	struct drm_loonggpu_queue_create q = {0};
	struct drm_loonggpu_vm_destroy vd;
	struct drm_loonggpu_queue_destroy qd;
	struct drm_syncobj_handle export;
	uint32_t input, output, outputs[2];
	int fd, marker, marker_timeline, expected, rc, saved;
	int bind, error, xdma, bad_output, late;
	int input_timeline = -1, input_fence = -1;

	setvbuf(stdout, NULL, _IONBF, 0);
	if (argc != 3 || (strcmp(argv[2], "bind-empty") && strcmp(argv[2], "bind-error") &&
	    strcmp(argv[2], "bpipe-empty") && strcmp(argv[2], "bpipe-error") &&
	    strcmp(argv[2], "xdma-empty") && strcmp(argv[2], "xdma-error") &&
	    strcmp(argv[2], "bind-output") && strcmp(argv[2], "bpipe-output") &&
	    strcmp(argv[2], "xdma-output") && strcmp(argv[2], "bpipe-late-error") &&
	    strcmp(argv[2], "xdma-late-error"))) {
		fprintf(stderr, "usage: %s NODE {bind|bpipe|xdma}-{empty|error|output}\n"
			"       %s NODE {bpipe|xdma}-late-error\n", argv[0], argv[0]);
		return 2;
	}
	bind = !strncmp(argv[2], "bind-", 5);
	xdma = !strncmp(argv[2], "xdma-", 5);
	error = strstr(argv[2], "-error") != NULL;
	bad_output = strstr(argv[2], "-output") != NULL;
	late = strstr(argv[2], "-late-error") != NULL;
	signal(SIGALRM, SIG_DFL);
	alarm(10);
	fd = open(argv[1], O_RDWR | O_CLOEXEC);
	check(fd >= 0, "open DRM");
	call(fd, DRM_IOCTL_LOONGGPU_VM_CREATE, &vm, "create VM");
	if (!bind) {
		q.vm_id = vm.vm_id;
		q.type = xdma ? DRM_LOONGGPU_QUEUE_XDMA : DRM_LOONGGPU_QUEUE_BPIPE;
		call(fd, DRM_IOCTL_LOONGGPU_QUEUE_CREATE, &q, "create queue");
	}
	input = create_sync(fd);
	output = create_sync(fd);
	outputs[0] = output;
	outputs[1] = 0; /* A valid first lookup followed by an invalid handle. */
	marker = create_fence(&marker_timeline);
	check(status(marker) == 0, "output marker pending");
	import_fence(fd, output, marker);
	expected = EINVAL;
	if (error || bad_output) {
		uint32_t increment = 1;

		input_fence = create_fence(&input_timeline);
		check(status(input_fence) == 0, "input pending before release");
		if (bad_output)
			call(input_timeline, SW_SYNC_IOC_INC, &increment, "signal valid input");
		if (!late) {
			close(input_timeline);
			input_timeline = -1;
			check(status(input_fence) == (bad_output ? 1 : -ENOENT),
			      "input has expected admission status");
		}
		import_fence(fd, input, input_fence);
		expected = ENOENT;
	}
	errno = 0;
	if (bind) {
		struct drm_loonggpu_vm_bind arg = {
			.vm_id = vm.vm_id,
			.in_syncobjs = (uintptr_t)&input, .in_syncobj_count = 1,
			.out_syncobjs = (uintptr_t)outputs, .out_syncobj_count = bad_output ? 2 : 1,
		};

		rc = ioctl(fd, DRM_IOCTL_LOONGGPU_VM_BIND, &arg);
	} else {
		struct drm_loonggpu_exec arg = {
			.queue_id = q.queue_id,
			.in_syncobjs = (uintptr_t)&input, .in_syncobj_count = 1,
			.out_syncobjs = (uintptr_t)outputs, .out_syncobj_count = bad_output ? 2 : 1,
		};

		rc = ioctl(fd, DRM_IOCTL_LOONGGPU_EXEC, &arg);
	}
	saved = errno;
	printf("case=%s ioctl=%d errno=%d expected_errno=%d\n",
	       argv[2], rc, saved, late ? 0 : expected);
	check(late ? rc == 0 : rc == -1 && saved == expected,
	      "admission has expected result");
	export = (struct drm_syncobj_handle) {
		.handle = output, .flags = DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE,
	};
	call(fd, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &export, "export preserved marker");
	check(status(export.fd) == 0 && status(marker) == 0, "output pending");
	if (late) {
		struct pollfd pending[] = {
			{ .fd = export.fd, .events = POLLIN },
			{ .fd = input_fence, .events = POLLIN },
		};

		check(poll(pending, 2, 150) == 0, "input and output pending before late error");
		close(input_timeline);
		input_timeline = -1;
		check(status(input_fence) == -ENOENT, "input failed after admission");
		check(poll(pending, 1, 3000) == 1 && status(export.fd) == -ENOENT,
		      "output propagates late input error");
		check(status(marker) == 0, "old output marker unaffected");
		puts("late dependency: pending 150 ms; output error=-ENOENT");
	} else {
		uint32_t increment = 1;

		call(marker_timeline, SW_SYNC_IOC_INC, &increment, "release original marker");
		check(status(export.fd) == 1 && status(marker) == 1,
		      "output still follows original marker");
	}
	close(export.fd);
	if (input_fence >= 0)
		close(input_fence);
	for (unsigned int i = 0; i < 2; i++) {
		struct drm_syncobj_destroy arg = { .handle = i ? output : input };

		call(fd, DRM_IOCTL_SYNCOBJ_DESTROY, &arg, "destroy syncobj");
	}
	close(marker);
	close(marker_timeline);
	if (!bind) {
		qd = (struct drm_loonggpu_queue_destroy){ .queue_id = q.queue_id };
		call(fd, DRM_IOCTL_LOONGGPU_QUEUE_DESTROY, &qd, "destroy queue");
	}
	vd = (struct drm_loonggpu_vm_destroy){ .vm_id = vm.vm_id };
	call(fd, DRM_IOCTL_LOONGGPU_VM_DESTROY, &vd, "destroy VM");
	close(fd);
	puts(late ? "PASS: late input error propagated; explicit cleanup completed" :
	     "PASS: admission rejected; original output preserved; explicit cleanup completed");
	return 0;
}
