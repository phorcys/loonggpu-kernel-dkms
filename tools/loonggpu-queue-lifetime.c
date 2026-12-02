// SPDX-License-Identifier: MIT
/* Known XDMA copy plus a bounded foreign input; no unplug or hardware fault. */
#define main loonggpu_binary_async_main
#include "loonggpu-bind-async.c"
#undef main

#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

static const char * const lifetime_cases[] = {
	"queue-close", "queue-close-error", "queue-destroy", "queue-destroy-close",
};

/* A second DRM file observes BOs without retaining the submitting file's VMA. */
static void observer_import(int fd, int observer, struct buffer b[5])
{
	for (unsigned int i = 0; i < 5; i++) {
		struct drm_prime_handle share = { .handle = b[i].handle,
			.flags = DRM_CLOEXEC | DRM_RDWR };
		struct drm_prime_handle import = {0};
		struct drm_loonggpu_gem_mmap m;
		void *map;

		call(fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &share, "export observation BO");
		import.fd = share.fd;
		call(observer, DRM_IOCTL_PRIME_FD_TO_HANDLE, &import, "import observation BO");
		close(share.fd);
		m = (struct drm_loonggpu_gem_mmap){ .handle = import.handle };
		call(observer, DRM_IOCTL_LOONGGPU_GEM_MMAP, &m, "observer GEM_MMAP");
		map = mmap(NULL, BO_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, observer, m.offset);
		if (map == MAP_FAILED || munmap(b[i].map, BO_SIZE))
			fail("move CPU observation to independent file");
		b[i].map = map;
	}
}

int main(int argc, char **argv)
{
	struct drm_loonggpu_vm_create vm = {0};
	struct drm_loonggpu_queue_create queue = { .type = DRM_LOONGGPU_QUEUE_XDMA };
	struct buffer b[5] = {
		{ .va = SRC_VA }, { .va = DST_VA }, { .va = IB_VA },
		{ .va = 0x20300000 }, {0},
	};
	_Alignas(uint32_t) uint8_t expected[5][BO_SIZE];
	struct gate producer;
	uint32_t map_sync, input, output;
	unsigned int mode;
	int fd, dir, observer, fence, status;
	int64_t start, elapsed;

	setvbuf(stdout, NULL, _IONBF, 0);
	for (mode = 0; argc == 4 && mode < ARRAY_SIZE(lifetime_cases); mode++)
		if (!strcmp(argv[2], lifetime_cases[mode]))
			break;
	if (argc != 4 || mode == ARRAY_SIZE(lifetime_cases))
		return 2;
	alarm(25);
	fd = open(argv[1], O_RDWR | O_CLOEXEC);
	dir = open(argv[3], O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd < 0 || dir < 0)
		fail("open device/artifacts");
	uint64_t needed = DRM_LOONGGPU_FEATURE_VM_BIND | DRM_LOONGGPU_FEATURE_XDMA_QUEUE;

	if ((query(fd, DRM_LOONGGPU_PARAM_FEATURES) & needed) != needed ||
	    query(fd, DRM_LOONGGPU_PARAM_FAMILY) != 1 ||
	    query(fd, DRM_LOONGGPU_PARAM_GPU_PAGE_SIZE) != PAGE_BYTES)
		fail("requires LG200/16KiB/XDMA");
	call(fd, DRM_IOCTL_LOONGGPU_VM_CREATE, &vm, "VM_CREATE");
	if (vm.va_gpu_base || vm.va_size < IB_VA + BO_SIZE)
		fail("requires client page tables");
	queue.vm_id = vm.vm_id;
	call(fd, DRM_IOCTL_LOONGGPU_QUEUE_CREATE, &queue, "QUEUE_CREATE");
	map_sync = sync_create(fd);
	input = sync_create(fd);
	output = sync_create(fd);
	producer = gate_start(fd, input);
	observer = open(argv[1], O_RDWR | O_CLOEXEC);
	if (observer < 0)
		fail("open independent observer");
	for (unsigned int i = 0; i < 5; i++)
		create_buffer(fd, &b[i]);
	prepare(b, expected);
	bind_buffers(fd, vm.vm_id, b, map_sync, false);
	observer_import(fd, observer, b);
	snapshot(dir, b, expected, "before");
	fence = exec_submit(fd, queue.queue_id, input, output);
	pending(&fence, 1, "before teardown");
	if (mode >= 2) {
		struct drm_loonggpu_queue_destroy d = { .queue_id = queue.queue_id };

		start = now_ms();
		call(fd, DRM_IOCTL_LOONGGPU_QUEUE_DESTROY, &d, "destroy pending queue handle");
		elapsed = now_ms() - start;
		printf("queue destroy returned in %" PRId64 " ms\n", elapsed);
		if (elapsed >= 1000)
			fail("queue destroy waited for producer");
	}
	if (mode != 2) {
		start = now_ms();
		if (close(fd))
			fail("close submitting DRM file");
		fd = -1;
		elapsed = now_ms() - start;
		printf("file close returned in %" PRId64 " ms\n", elapsed);
		if (elapsed >= 1000)
			fail("file close waited for producer");
	}
	pending(&fence, 1, "after teardown before producer");
	snapshot(dir, b, expected, "pending");
	snapshot_pt(dir, "after-teardown");
	gate_finish(&producer, mode == 1 ? 'e' : 'g');
	status = mode == 2 ? 1 : mode == 3 ? -ENODEV : -ESRCH;
	completed(fence, status, "queued EXEC after producer");
	if (mode == 2)
		memcpy(expected[1], expected[0], BO_SIZE);
	snapshot(dir, b, expected, "actual");
	if (mode == 2) {
		struct drm_loonggpu_vm_destroy d = { .vm_id = vm.vm_id };

		bind_buffers(fd, vm.vm_id, b, map_sync, true);
		call(fd, DRM_IOCTL_LOONGGPU_VM_DESTROY, &d, "destroy retired VM");
		close(fd);
	}
	close(fence);
	close(producer.fence);
	for (unsigned int i = 0; i < 5; i++)
		if (munmap(b[i].map, BO_SIZE))
			fail("observer munmap");
	close(observer);
	check_vmid_pool(argv[1]);
	snapshot_pt(dir, "after-close");
	printf("PASS: %s queue lifetime and full BO observation\n", lifetime_cases[mode]);
	close(dir);
	return 0;
}
