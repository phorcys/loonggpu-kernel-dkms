// SPDX-License-Identifier: MIT
/* Empty VMs/queues, optionally native idle GTT handles. Never submits work. */
#include <signal.h>
#include <stdint.h>

typedef uint32_t u32;
typedef uint64_t u64;

#include "loonggpu-bpipe-smoke-common.h"

#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

static void expect_unplugged(int fd, unsigned long request, void *data)
{
	errno = 0;
	if (ioctl(fd, request, data) != -1 || errno != ENODEV) {
		errno = EPROTO;
		fail("unplugged ioctl must return ENODEV");
	}
}

int main(int argc, char **argv)
{
	struct drm_loonggpu_vm_create vm[2] = {0};
	struct drm_loonggpu_queue_create queue[2] = {0};
	struct pollfd command = {.fd = STDIN_FILENO, .events = POLLIN};
	int fd[2], dir;
	char token;
	bool idle_gtt;
	static const char result[] = "{\"files\":2,\"rejected_ioctls\":6,\"closed\":true}\n";
	static const char gtt_result[] =
		"{\"files\":2,\"rejected_ioctls\":6,\"gtt_bos\":6,\"closed\":true}\n";

	setvbuf(stdout, NULL, _IONBF, 0);
	alarm(60);
	if (argc != 3 && (argc != 4 || strcmp(argv[3], "idle-gtt")))
		return 2;
	idle_gtt = argc == 4;
	dir = open(argv[2], O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (dir < 0)
		fail("open artifact directory");
	for (unsigned int i = 0; i < ARRAY_SIZE(fd); i++) {
		fd[i] = open(argv[1], O_RDWR | O_CLOEXEC);
		if (fd[i] < 0)
			fail("open render file");
		if (query(fd[i], DRM_LOONGGPU_PARAM_FAMILY) != 1) {
			errno = EOPNOTSUPP;
			fail("LG200 only");
		}
		call(fd[i], DRM_IOCTL_LOONGGPU_VM_CREATE, &vm[i], "VM_CREATE");
		queue[i].vm_id = vm[i].vm_id;
		queue[i].type = DRM_LOONGGPU_QUEUE_XDMA;
		call(fd[i], DRM_IOCTL_LOONGGPU_QUEUE_CREATE, &queue[i], "QUEUE_CREATE");
		if (idle_gtt) {
			static const uint64_t sizes[] = {16384, 32768, 262144};

			for (unsigned int j = 0; j < ARRAY_SIZE(sizes); j++) {
				/* flags=0 selects native GTT; no mmap/export/VM_BIND. */
				struct drm_loonggpu_gem_create gem = {.size = sizes[j]};

				call(fd[i], DRM_IOCTL_LOONGGPU_GEM_CREATE, &gem, "GEM_CREATE");
				if (!gem.handle) {
					errno = EPROTO;
					fail("missing native GTT handle");
				}
				printf("GTT: file=%u handle=%u size=%" PRIu64 "\n",
				       i, gem.handle, sizes[j]);
			}
		}
	}
	puts(idle_gtt ?
	     "READY: two idle files, empty VMs/queues, six native GTT BOs, no submissions" :
	     "READY: two idle files, empty VMs/queues, no user BOs or submissions");
	if (poll(&command, 1, 45000) != 1 || read(STDIN_FILENO, &token, 1) != 1 ||
	    token != 'q') {
		errno = ETIMEDOUT;
		fail("bounded supervisor wait");
	}
	for (unsigned int i = 0; i < ARRAY_SIZE(fd); i++) {
		struct drm_loonggpu_device_query query = {.param = DRM_LOONGGPU_PARAM_FAMILY};
		struct drm_loonggpu_vm_destroy destroy_vm = {.vm_id = vm[i].vm_id};
		struct drm_loonggpu_queue_destroy destroy_queue = {.queue_id = queue[i].queue_id};

		expect_unplugged(fd[i], DRM_IOCTL_LOONGGPU_DEVICE_QUERY, &query);
		expect_unplugged(fd[i], DRM_IOCTL_LOONGGPU_VM_DESTROY, &destroy_vm);
		expect_unplugged(fd[i], DRM_IOCTL_LOONGGPU_QUEUE_DESTROY, &destroy_queue);
		if (close(fd[i]))
			fail("late close");
	}
	if (idle_gtt)
		dump(dir, "result.json", gtt_result, sizeof(gtt_result) - 1);
	else
		dump(dir, "result.json", result, sizeof(result) - 1);
	close(dir);
	puts("PASS: unplugged ioctls rejected; both files closed after removal");
	return 0;
}
