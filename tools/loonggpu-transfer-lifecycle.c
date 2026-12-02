// SPDX-License-Identifier: MIT
/* Fixed same-VM XDMA reuse and two-engine producer/consumer cases only. */
#include <sys/stat.h>
#include "loonggpu-bpipe-smoke-common.h"
#include "loonggpu_xdma.h"
#include "loonggpu-transfer-sync.h"

#define FINAL_OFFSET 16384
/* EXEC requires a GPU-page-aligned IB address, including the second stage. */
#define SECOND_IB_OFFSET 16384
#define SURFACE_BYTES (96 * 16 * 4)

enum test_case { REBIND, BPIPE_XDMA, XDMA_BPIPE };

static int encode_bpipe(uint8_t *ib, uint64_t src, uint64_t dst)
{
	struct loonggpu_bpipe_copy c = {
		.src = { src, SURFACE_BYTES, 64, 16, SRC_PITCH },
		.dst = { dst, SURFACE_BYTES, 64, 16, DST_PITCH },
		.src_x = 3, .src_y = 2, .dst_x = 5, .dst_y = 3,
		.width = COPY_WIDTH, .height = COPY_HEIGHT,
	};

	return loonggpu_bpipe_encode_copy((u32 *)ib, LOONGGPU_BPIPE_COPY_DW, &c);
}

static void copy_rectangle(uint8_t *dst, const uint8_t *src)
{
	for (unsigned int y = 0; y < COPY_HEIGHT; y++)
		memcpy(dst + ((y + 3) * DST_PITCH + 5) * 4,
		       src + ((y + 2) * SRC_PITCH + 3) * 4, COPY_WIDTH * 4);
}

static void prepare(struct buffer *b, uint8_t expected[3][BO_SIZE],
		    enum test_case mode, unsigned int phase, uint32_t *sizes)
{
	int first, second = 0;

	memset(expected[0], 0xa5, BO_SIZE);
	memset(expected[1], 0x5a, BO_SIZE);
	memset(expected[2], 0xc3, BO_SIZE);
	for (unsigned int y = 0; y < 16; y++)
		for (unsigned int x = 0; x < 64; x++)
			for (unsigned int k = 0; k < 4; k++)
				expected[0][SRC_OFFSET + (y * SRC_PITCH + x) * 4 + k] =
					(x * 13 + y * 29 + k * 67 + phase * 41) & 255;
	if (mode == BPIPE_XDMA)
		first = encode_bpipe(expected[2], SRC_VA + SRC_OFFSET, DST_VA + DST_OFFSET);
	else
		first = loonggpu_xdma_encode_copy((u32 *)expected[2], BO_SIZE / 4,
						 SRC_VA + SRC_OFFSET, DST_VA + DST_OFFSET,
						 mode == REBIND ? 4096 : SURFACE_BYTES);
	if (mode == BPIPE_XDMA)
		second = loonggpu_xdma_encode_copy((u32 *)(expected[2] + SECOND_IB_OFFSET),
						  (BO_SIZE - SECOND_IB_OFFSET) / 4,
						  DST_VA + DST_OFFSET, DST_VA + FINAL_OFFSET,
						  SURFACE_BYTES);
	else if (mode == XDMA_BPIPE)
		second = encode_bpipe(expected[2] + SECOND_IB_OFFSET,
				      DST_VA + DST_OFFSET, DST_VA + FINAL_OFFSET);
	if (first != (mode == BPIPE_XDMA ? LOONGGPU_BPIPE_COPY_DW : LOONGGPU_XDMA_PACKET_DW) ||
	    second != (mode == REBIND ? 0 : mode == BPIPE_XDMA ?
		       LOONGGPU_XDMA_PACKET_DW : LOONGGPU_BPIPE_COPY_DW)) {
		errno = EINVAL;
		fail("native encoders");
	}
	sizes[0] = first;
	sizes[1] = second;
	for (unsigned int i = 0; i < 3; i++)
		memcpy(b[i].map, expected[i], BO_SIZE);
	if (mode == BPIPE_XDMA) {
		copy_rectangle(expected[1] + DST_OFFSET, expected[0] + SRC_OFFSET);
		memcpy(expected[1] + FINAL_OFFSET, expected[1] + DST_OFFSET, SURFACE_BYTES);
	} else {
		memcpy(expected[1] + DST_OFFSET, expected[0] + SRC_OFFSET,
		       mode == REBIND ? 4096 : SURFACE_BYTES);
		if (mode == XDMA_BPIPE)
			copy_rectangle(expected[1] + FINAL_OFFSET, expected[1] + DST_OFFSET);
	}
}

static void save_check(int dir, struct buffer *b, const uint8_t expected[3][BO_SIZE])
{
	const char * const names[] = {
		"source-actual.bin", "destination-actual.bin", "ib-actual.bin"
	};
	int mismatch = 0;

	for (unsigned int i = 0; i < 3; i++) {
		dump(dir, names[i], b[i].map, BO_SIZE);
		mismatch |= compare(names[i], b[i].map, expected[i]);
	}
	if (mismatch) {
		errno = EIO;
		fail("complete BO comparison");
	}
}

int main(int argc, char **argv)
{
	struct drm_loonggpu_vm_create vm = {0};
	struct drm_loonggpu_queue_create queues[2] = {0};
	struct buffer buffers[2][3] = {0};
	_Alignas(uint32_t) uint8_t expected[2][3][BO_SIZE];
	const uint64_t va[] = {SRC_VA, DST_VA, IB_VA};
	uint32_t sync[4]; /* map, first, second, producer gate */
	unsigned int rounds, stages;
	uint64_t features, required;
	enum test_case mode;
	int fd, dir;

	setvbuf(stdout, NULL, _IONBF, 0);
	signal(SIGPIPE, SIG_IGN);
	if (argc != 4 || (strcmp(argv[2], "xdma-rebind") && strcmp(argv[2], "bpipe-xdma") &&
			  strcmp(argv[2], "xdma-bpipe"))) {
		fprintf(stderr, "usage: %s NODE {xdma-rebind|bpipe-xdma|xdma-bpipe} DIR\n",
			argv[0]);
		return 2;
	}
	mode = !strcmp(argv[2], "xdma-rebind") ? REBIND :
		!strcmp(argv[2], "bpipe-xdma") ? BPIPE_XDMA : XDMA_BPIPE;
	rounds = mode == REBIND ? 2 : 1;
	stages = mode == REBIND ? 1 : 2;
	dir = open(argv[3], O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	fd = open(argv[1], O_RDWR | O_CLOEXEC);
	if (dir < 0 || fd < 0)
		fail("open artifacts/device");
	required = DRM_LOONGGPU_FEATURE_VM_BIND | DRM_LOONGGPU_FEATURE_XDMA_QUEUE;
	if (mode != REBIND)
		required |= DRM_LOONGGPU_FEATURE_BPIPE_QUEUE;
	features = query(fd, DRM_LOONGGPU_PARAM_FEATURES);
	if ((features & required) != required || query(fd, DRM_LOONGGPU_PARAM_FAMILY) != 1 ||
	    query(fd, DRM_LOONGGPU_PARAM_GPU_PAGE_SIZE) != 16384) {
		errno = EOPNOTSUPP;
		fail("requires LG200/16KiB and requested engine capabilities");
	}
	call(fd, DRM_IOCTL_LOONGGPU_VM_CREATE, &vm, "VM_CREATE");
	if (vm.va_gpu_base || vm.va_size < IB_VA + BO_SIZE) {
		errno = EOPNOTSUPP;
		fail("requires client page tables");
	}
	queues[0].type = mode == BPIPE_XDMA ? DRM_LOONGGPU_QUEUE_BPIPE : DRM_LOONGGPU_QUEUE_XDMA;
	queues[1].type = mode == XDMA_BPIPE ? DRM_LOONGGPU_QUEUE_BPIPE : DRM_LOONGGPU_QUEUE_XDMA;
	for (unsigned int i = 0; i < stages; i++) {
		queues[i].vm_id = vm.vm_id;
		call(fd, DRM_IOCTL_LOONGGPU_QUEUE_CREATE, &queues[i], "QUEUE_CREATE");
	}
	for (unsigned int i = 0; i < 4; i++)
		sync[i] = sync_create(fd);
	printf("case=%s vm=%u stages=%u rounds=%u\n", argv[2], vm.vm_id, stages, rounds);
	/* Both generations remain allocated to rule out accidental backing reuse. */
	for (unsigned int round = 0; round < rounds; round++)
		for (unsigned int i = 0; i < 3; i++) {
			buffers[round][i].va = va[i];
			create_buffer(fd, &buffers[round][i]);
		}
	for (unsigned int round = 0; round < rounds; round++) {
		struct buffer *b = buffers[round];
		struct producer producer = {0};
		uint32_t sizes[2];
		int64_t start;
		char name[32];
		int output;

		snprintf(name, sizeof(name), "round-%u", round);
		if (mkdirat(dir, name, 0755))
			fail("round directory");
		output = openat(dir, name, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
		if (output < 0)
			fail("open round directory");
		prepare(b, expected[round], mode, round, sizes);
		dump(output, "source-before.bin", b[0].map, BO_SIZE);
		dump(output, "destination-before.bin", b[1].map, BO_SIZE);
		dump(output, "ib-before.bin", b[2].map, BO_SIZE);
		dump(output, "destination-expected.bin", expected[round][1], BO_SIZE);
		if (mode != REBIND) {
			memset(b[0].map, 0x17, BO_SIZE);
			dump(output, "source-pending.bin", b[0].map, BO_SIZE);
		}
		bind_buffers(fd, vm.vm_id, b, sync[0], false);
		if (mode != REBIND)
			producer = start_producer(fd, sync[3], &b[0], expected[round][0]);
		start = monotonic_ms();
		for (unsigned int stage = 0; stage < stages; stage++) {
			struct drm_loonggpu_exec_ib ib = {
				.addr = IB_VA + stage * SECOND_IB_OFFSET, .size_dw = sizes[stage],
			};
			uint32_t inputs[2] = {stage ? sync[1] : sync[0], sync[3]};
			struct drm_loonggpu_exec ex = {
				.queue_id = queues[stage].queue_id, .ib_count = 1,
				.ibs = (uintptr_t)&ib,
				.in_syncobj_count = !stage && mode != REBIND ? 2 : 1,
				.in_syncobjs = (uintptr_t)inputs,
				.out_syncobj_count = 1,
				.out_syncobjs = (uintptr_t)&sync[stage + 1],
			};

			call(fd, DRM_IOCTL_LOONGGPU_EXEC, &ex, "EXEC");
			submitted = true;
		}
		if (mode != REBIND)
			release_producer(fd, &sync[1], 2, &producer, &b[1], monotonic_ms() - start);
		for (unsigned int stage = 0; stage < stages; stage++)
			sync_wait_success(fd, sync[stage + 1], stage ? "consumer" : "producer");
		save_check(output, b, expected[round]);
		bind_buffers(fd, vm.vm_id, b, sync[0], true);
		close(output);
	}
	if (mode == REBIND) {
		int retired;

		if (mkdirat(dir, "retired-after-rebind", 0755))
			fail("retired directory");
		retired = openat(dir, "retired-after-rebind", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
		if (retired < 0)
			fail("open retired directory");
		save_check(retired, buffers[0], expected[0]);
		close(retired);
	}
	for (unsigned int stage = 0; stage < stages; stage++) {
		struct drm_loonggpu_queue_destroy q = { .queue_id = queues[stage].queue_id };

		call(fd, DRM_IOCTL_LOONGGPU_QUEUE_DESTROY, &q, "QUEUE_DESTROY");
	}
	struct drm_loonggpu_vm_destroy vd = { .vm_id = vm.vm_id };

	call(fd, DRM_IOCTL_LOONGGPU_VM_DESTROY, &vd, "VM_DESTROY");
	for (unsigned int i = 0; i < 4; i++) {
		struct drm_syncobj_destroy s = { .handle = sync[i] };

		call(fd, DRM_IOCTL_SYNCOBJ_DESTROY, &s, "SYNCOBJ_DESTROY");
	}
	for (unsigned int round = 0; round < rounds; round++)
		for (unsigned int i = 0; i < 3; i++) {
			struct drm_gem_close c = { .handle = buffers[round][i].handle };

			if (munmap(buffers[round][i].map, BO_SIZE))
				fail("munmap");
			call(fd, DRM_IOCTL_GEM_CLOSE, &c, "GEM_CLOSE");
		}
	close(fd);
	close(dir);
	printf("PASS: %s and explicit resource teardown\n", argv[2]);
	return 0;
}
