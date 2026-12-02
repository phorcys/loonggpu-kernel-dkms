// SPDX-License-Identifier: MIT
/* Fixed same-VM VA reuse and delayed-input cases. No new GPU packet encoding. */
#include <sys/stat.h>

#include "loonggpu-bpipe-smoke-common.h"
#include "loonggpu-transfer-sync.h"

static void prepare_copy(struct buffer *b, uint8_t expected[3][BO_SIZE], unsigned int phase)
{
	struct loonggpu_bpipe_copy copy = {
		.src = { SRC_VA + SRC_OFFSET, BO_SIZE - SRC_OFFSET, 64, 16, SRC_PITCH },
		.dst = { DST_VA + DST_OFFSET, BO_SIZE - DST_OFFSET, 64, 16, DST_PITCH },
		.src_x = 3, .src_y = 2, .dst_x = 5, .dst_y = 3,
		.width = COPY_WIDTH, .height = COPY_HEIGHT,
	};

	memset(expected[0], 0xa5, BO_SIZE);
	memset(expected[1], 0x5a, BO_SIZE);
	memset(expected[2], 0xc3, BO_SIZE);
	for (unsigned int y = 0; y < 16; y++)
		for (unsigned int x = 0; x < 64; x++)
			for (unsigned int k = 0; k < 4; k++)
				expected[0][SRC_OFFSET + (y * SRC_PITCH + x) * 4 + k] =
					(x * 13 + y * 29 + k * 67 + phase * 41) & 255;
	if (loonggpu_bpipe_encode_copy((u32 *)expected[2], BO_SIZE / 4, &copy) !=
	    LOONGGPU_BPIPE_COPY_DW) {
		errno = EINVAL;
		fail("native encoder");
	}
	for (unsigned int i = 0; i < 3; i++)
		memcpy(b[i].map, expected[i], BO_SIZE);
}

static void save_check(int dir, struct buffer *b, const uint8_t expected[3][BO_SIZE])
{
	static const char *const names[] = {
		"source-actual.bin", "destination-actual.bin", "ib-actual.bin",
	};
	int mismatch = 0;

	for (unsigned int i = 0; i < 3; i++) {
		dump(dir, names[i], b[i].map, BO_SIZE);
		mismatch |= compare(names[i], b[i].map, expected[i]);
	}
	if (mismatch) {
		errno = EIO;
		fail("pixel/canary mismatch");
	}
}

int main(int argc, char **argv)
{
	struct drm_loonggpu_vm_create vm = {0};
	struct drm_loonggpu_queue_create q = { .type = DRM_LOONGGPU_QUEUE_BPIPE };
	struct drm_loonggpu_queue_destroy qd;
	struct drm_loonggpu_vm_destroy vd;
	struct buffer buffers[2][3] = {0};
	_Alignas(uint32_t) uint8_t expected[2][3][BO_SIZE];
	uint32_t sync[3];
	const uint64_t va[3] = { SRC_VA, DST_VA, IB_VA };
	uint64_t features;
	bool dependency;
	unsigned int rounds;
	int fd, dir;

	setvbuf(stdout, NULL, _IONBF, 0);
	signal(SIGPIPE, SIG_IGN);
	if (argc != 4 || (strcmp(argv[2], "rebind") && strcmp(argv[2], "dependency"))) {
		fprintf(stderr, "usage: %s NODE {rebind|dependency} ARTIFACT_DIR\n", argv[0]);
		return 2;
	}
	dependency = !strcmp(argv[2], "dependency");
	rounds = dependency ? 1 : 2;
	dir = open(argv[3], O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	fd = open(argv[1], O_RDWR | O_CLOEXEC);
	if (dir < 0 || fd < 0)
		fail("open artifacts/device");
	features = query(fd, DRM_LOONGGPU_PARAM_FEATURES);
	if (query(fd, DRM_LOONGGPU_PARAM_FAMILY) != 1 ||
	    query(fd, DRM_LOONGGPU_PARAM_GPU_PAGE_SIZE) != 16384 ||
	    (features & (DRM_LOONGGPU_FEATURE_VM_BIND | DRM_LOONGGPU_FEATURE_BPIPE_QUEUE)) !=
	    (DRM_LOONGGPU_FEATURE_VM_BIND | DRM_LOONGGPU_FEATURE_BPIPE_QUEUE)) {
		errno = EOPNOTSUPP;
		fail("requires LG200/16KiB and VM_BIND/BPIPE_QUEUE");
	}
	call(fd, DRM_IOCTL_LOONGGPU_VM_CREATE, &vm, "VM_CREATE");
	if (vm.va_gpu_base || vm.va_size < IB_VA + BO_SIZE) {
		errno = EOPNOTSUPP;
		fail("requires client page tables");
	}
	q.vm_id = vm.vm_id;
	call(fd, DRM_IOCTL_LOONGGPU_QUEUE_CREATE, &q, "QUEUE_CREATE BPIPE");
	for (unsigned int i = 0; i < 3; i++)
		sync[i] = sync_create(fd);
	printf("case=%s vm=%u queue=%u rounds=%u\n", argv[2], vm.vm_id, q.queue_id, rounds);
	/* Keep both sets alive so VA reuse must reach distinct backing storage. */
	for (unsigned int round = 0; round < rounds; round++) {
		for (unsigned int i = 0; i < 3; i++) {
			buffers[round][i].va = va[i];
			create_buffer(fd, &buffers[round][i]);
		}
	}
	for (unsigned int round = 0; round < rounds; round++) {
		struct buffer *b = buffers[round];
		struct drm_loonggpu_exec_ib ib = {
			.addr = IB_VA, .size_dw = LOONGGPU_BPIPE_COPY_DW,
		};
		uint32_t inputs[2] = { sync[0], sync[2] };
		struct drm_loonggpu_exec ex = {
			.queue_id = q.queue_id, .ib_count = 1, .ibs = (uintptr_t)&ib,
			.in_syncobj_count = dependency ? 2 : 1, .in_syncobjs = (uintptr_t)inputs,
			.out_syncobj_count = 1, .out_syncobjs = (uintptr_t)&sync[1],
		};
		struct producer producer = {0};
		int64_t start, elapsed;
		char name[32];
		int output;

		snprintf(name, sizeof(name), "round-%u", round);
		if (mkdirat(dir, name, 0755))
			fail("round directory");
		output = openat(dir, name, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
		if (output < 0)
			fail("open round directory");
		prepare_copy(b, expected[round], round);
		dump(output, "source-before.bin", expected[round][0], BO_SIZE);
		dump(output, "destination-before.bin", expected[round][1], BO_SIZE);
		dump(output, "ib.bin", expected[round][2], LOONGGPU_BPIPE_COPY_DW * 4);
		for (unsigned int y = 0; y < COPY_HEIGHT; y++)
			memcpy(expected[round][1] + DST_OFFSET + ((y + 3) * DST_PITCH + 5) * 4,
			       expected[round][0] + SRC_OFFSET + ((y + 2) * SRC_PITCH + 3) * 4,
			       COPY_WIDTH * 4);
		dump(output, "destination-expected.bin", expected[round][1], BO_SIZE);
		if (dependency) {
			memset(b[0].map, 0x17, BO_SIZE);
			dump(output, "source-pending.bin", b[0].map, BO_SIZE);
		}
		bind_buffers(fd, vm.vm_id, b, sync[0], false);
		if (dependency)
			producer = start_producer(fd, sync[2], &b[0], expected[round][0]);
		start = monotonic_ms();
		call(fd, DRM_IOCTL_LOONGGPU_EXEC, &ex, "EXEC");
		elapsed = monotonic_ms() - start;
		submitted = true;
		if (dependency)
			release_producer(fd, &sync[1], 1, &producer, &b[1], elapsed);
		sync_wait_success(fd, sync[1], "exec");
		save_check(output, b, expected[round]);
		bind_buffers(fd, vm.vm_id, b, sync[0], true);
		close(output);
	}
	if (!dependency) {
		int retired;

		if (mkdirat(dir, "retired-after-rebind", 0755))
			fail("retired directory");
		retired = openat(dir, "retired-after-rebind", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
		if (retired < 0)
			fail("open retired directory");
		save_check(retired, buffers[0], expected[0]);
		close(retired);
	}
	qd = (struct drm_loonggpu_queue_destroy){ .queue_id = q.queue_id };
	call(fd, DRM_IOCTL_LOONGGPU_QUEUE_DESTROY, &qd, "QUEUE_DESTROY");
	vd = (struct drm_loonggpu_vm_destroy){ .vm_id = vm.vm_id };
	call(fd, DRM_IOCTL_LOONGGPU_VM_DESTROY, &vd, "VM_DESTROY");
	for (unsigned int i = 0; i < 3; i++) {
		struct drm_syncobj_destroy s = { .handle = sync[i] };

		call(fd, DRM_IOCTL_SYNCOBJ_DESTROY, &s, "SYNCOBJ_DESTROY");
	}
	for (unsigned int round = 0; round < rounds; round++) {
		for (unsigned int i = 0; i < 3; i++) {
			struct drm_gem_close c = { .handle = buffers[round][i].handle };

			if (munmap(buffers[round][i].map, BO_SIZE))
				fail("munmap");
			call(fd, DRM_IOCTL_GEM_CLOSE, &c, "GEM_CLOSE");
		}
	}
	close(fd);
	close(dir);
	printf("PASS: %s and explicit resource teardown\n", argv[2]);
	return 0;
}
