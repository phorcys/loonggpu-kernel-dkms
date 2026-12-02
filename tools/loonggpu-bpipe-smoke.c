// SPDX-License-Identifier: MIT
/* Fixed client-VM BPIPE cases only; no input packet file or raw opcode. */
#include "loonggpu-bpipe-smoke-common.h"

/* Only the sealed 4x4, pitch-eight source and exact 2x pattern are admitted. */
static unsigned int
scale2_byte(const uint8_t *src, unsigned int x, unsigned int y, unsigned int channel)
{
	unsigned int x0 = x / 2, y0 = y / 2;
	unsigned int x1 = x0 < 3 ? x0 + 1 : 3;
	unsigned int y1 = y0 < 3 ? y0 + 1 : 3;
	unsigned int fx = x % 2, fy = y % 2;
	unsigned int sum;

	src += SRC_OFFSET + channel;
	sum = src[(y0 * 8 + x0) * 4] * (2 - fx) * (2 - fy) +
	      src[(y0 * 8 + x1) * 4] * fx * (2 - fy) +
	      src[(y1 * 8 + x0) * 4] * (2 - fx) * fy +
	      src[(y1 * 8 + x1) * 4] * fx * fy;
	/* Multiples of 16 avoid assuming fractional color rounding. */
	if (sum % 4) {
		errno = EINVAL;
		fail("nonintegral oracle");
	}
	return sum / 4;
}

int main(int argc, char **argv)
{
	struct drm_loonggpu_vm_create vm = {0};
	struct drm_loonggpu_queue_create q = { .type = DRM_LOONGGPU_QUEUE_BPIPE };
	struct drm_loonggpu_queue_destroy qd;
	struct drm_loonggpu_vm_destroy vd;
	struct drm_loonggpu_exec_ib ib = { .addr = IB_VA, .size_dw = LOONGGPU_BPIPE_COPY_DW };
	struct drm_loonggpu_exec ex = {0};
	struct buffer b[3] = { { .va = SRC_VA }, { .va = DST_VA }, { .va = IB_VA } };
	_Alignas(uint32_t) uint8_t expected[3][BO_SIZE];
	uint64_t features;
	uint32_t sync[2];
	bool work, probe, fill, scale;
	int fd, dir, mismatch = 0;

	setvbuf(stdout, NULL, _IONBF, 0);
	if (argc != 4 ||
	    (strcmp(argv[2], "probe") && strcmp(argv[2], "control") && strcmp(argv[2], "copy") &&
	     strcmp(argv[2], "fill") && strcmp(argv[2], "scale2"))) {
		fprintf(stderr, "usage: %s NODE {probe|control|copy|fill|scale2} ARTIFACT_DIR\n",
			argv[0]);
		return 2;
	}
	probe = !strcmp(argv[2], "probe");
	fill = !strcmp(argv[2], "fill");
	scale = !strcmp(argv[2], "scale2");
	work = !probe && strcmp(argv[2], "control");
	dir = open(argv[3], O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (dir < 0)
		fail("artifact directory");
	fd = open(argv[1], O_RDWR | O_CLOEXEC);
	if (fd < 0)
		fail("DRM node");
	if (query(fd, DRM_LOONGGPU_PARAM_FAMILY) != 1 ||
	    query(fd, DRM_LOONGGPU_PARAM_GPU_PAGE_SIZE) != 16384) {
		errno = EOPNOTSUPP;
		fail("requires LG200 / 16KiB GPU page");
	}
	features = query(fd, DRM_LOONGGPU_PARAM_FEATURES);
	printf("features=0x%" PRIx64 " case=%s\n", features, argv[2]);
	if (probe)
		return 0;
	if ((features & (DRM_LOONGGPU_FEATURE_VM_BIND | DRM_LOONGGPU_FEATURE_BPIPE_QUEUE)) !=
	    (DRM_LOONGGPU_FEATURE_VM_BIND | DRM_LOONGGPU_FEATURE_BPIPE_QUEUE)) {
		fprintf(stderr, "REFUSED: required VM_BIND/BPIPE_QUEUE capability absent\n");
		return 77;
	}
	call(fd, DRM_IOCTL_LOONGGPU_VM_CREATE, &vm, "VM_CREATE");
	if (vm.va_gpu_base || vm.va_size < IB_VA + BO_SIZE) {
		errno = EOPNOTSUPP;
		fail("requires client page tables and fixed VA range");
	}
	q.vm_id = vm.vm_id;
	call(fd, DRM_IOCTL_LOONGGPU_QUEUE_CREATE, &q, "QUEUE_CREATE BPIPE");
	sync[0] = sync_create(fd);
	sync[1] = sync_create(fd);
	printf("vm=%u queue=%u gpu_base=0x%llx va_size=0x%llx\n", vm.vm_id, q.queue_id,
	       (unsigned long long)vm.va_gpu_base, (unsigned long long)vm.va_size);
	if (work) {
		struct loonggpu_bpipe_copy c = {
			.src = { SRC_VA + SRC_OFFSET, BO_SIZE - SRC_OFFSET, 64, 16, SRC_PITCH },
			.dst = { DST_VA + DST_OFFSET, BO_SIZE - DST_OFFSET, 64, 16, DST_PITCH },
			.src_x = 3, .src_y = 2, .dst_x = 5, .dst_y = 3,
			.width = COPY_WIDTH, .height = COPY_HEIGHT,
		};
		int count;

		if (scale) {
			c.src.width = 4;
			c.src.height = 4;
			c.src.pitch = 8;
			c.src_x = 0;
			c.src_y = 0;
			c.dst_x = 0;
			c.dst_y = 0;
			c.width = 8;
			c.height = 8;
		}

		for (unsigned int i = 0; i < 3; i++)
			create_buffer(fd, &b[i]);
		memset(expected[0], 0xa5, BO_SIZE);
		memset(expected[1], 0x5a, BO_SIZE);
		memset(expected[2], 0xc3, BO_SIZE);
		for (unsigned int y = 0; y < c.src.height; y++)
			for (unsigned int x = 0; x < c.src.width; x++)
				for (unsigned int k = 0; k < 4; k++)
					expected[0][SRC_OFFSET + (y * c.src.pitch + x) * 4 + k] =
						scale ? ((x * 3 + y * 5 + k * 7) % 16) * 16 :
						(x * 13 + y * 29 + k * 67) & 255;
		/* Same encoder exercised by kernel selftests; never read external commands. */
		if (fill) {
			struct loonggpu_bpipe_fill f = {
				.dst = c.dst, .x = c.dst_x, .y = c.dst_y,
				.width = c.width, .height = c.height, .pixel = FILL_PIXEL,
			};

			count = loonggpu_bpipe_encode_fill((u32 *)expected[2], BO_SIZE / 4, &f);
		} else if (scale) {
			struct loonggpu_bpipe_blit blit = {
				.src = c.src, .dst = c.dst,
				.src_width = 4, .src_height = 4, .dst_width = 8, .dst_height = 8,
			};

			count = loonggpu_bpipe_encode_blit((u32 *)expected[2], BO_SIZE / 4, &blit);
		} else {
			count = loonggpu_bpipe_encode_copy((u32 *)expected[2], BO_SIZE / 4, &c);
		}
		if (count != LOONGGPU_BPIPE_COPY_DW) {
			errno = EINVAL;
			fail("native encoder");
		}
		for (unsigned int i = 0; i < 3; i++)
			memcpy(b[i].map, expected[i], BO_SIZE);
		dump(dir, "source-before.bin", expected[0], BO_SIZE);
		dump(dir, "destination-before.bin", expected[1], BO_SIZE);
		dump(dir, "ib.bin", expected[2], LOONGGPU_BPIPE_COPY_DW * 4);
		for (unsigned int y = 0; y < c.height; y++) {
			for (unsigned int x = 0; x < c.width; x++) {
				for (unsigned int k = 0; k < 4; k++) {
					unsigned int value;

					if (fill) {
						value = (FILL_PIXEL >> (k * 8)) & 255;
					} else if (scale) {
						value = scale2_byte(expected[0], x, y, k);
					} else {
						value = expected[0][SRC_OFFSET +
							((y + c.src_y) * c.src.pitch +
							 x + c.src_x) * 4 + k];
					}
					expected[1][DST_OFFSET +
						((y + c.dst_y) * c.dst.pitch +
						 x + c.dst_x) * 4 + k] = value;
				}
			}
		}
		dump(dir, "destination-expected.bin", expected[1], BO_SIZE);
		bind_buffers(fd, vm.vm_id, b, sync[0], false);
		ex.ibs = (uintptr_t)&ib;
		ex.ib_count = 1;
		ex.in_syncobjs = (uintptr_t)&sync[0];
		ex.in_syncobj_count = 1;
	}
	ex.queue_id = q.queue_id;
	ex.out_syncobjs = (uintptr_t)&sync[1];
	ex.out_syncobj_count = 1;
	call(fd, DRM_IOCTL_LOONGGPU_EXEC, &ex, "EXEC");
	submitted = true;
	sync_wait_success(fd, sync[1], "exec");
	if (work) {
		dump(dir, "source-actual.bin", b[0].map, BO_SIZE);
		dump(dir, "destination-actual.bin", b[1].map, BO_SIZE);
		dump(dir, "ib-actual.bin", b[2].map, BO_SIZE);
		mismatch |= compare("source", b[0].map, expected[0]);
		mismatch |= compare("destination", b[1].map, expected[1]);
		mismatch |= compare("IB", b[2].map, expected[2]);
		if (mismatch) {
			errno = EIO;
			fail("pixel/canary mismatch");
		}
		bind_buffers(fd, vm.vm_id, b, sync[0], true);
	}
	qd = (struct drm_loonggpu_queue_destroy){ .queue_id = q.queue_id };
	call(fd, DRM_IOCTL_LOONGGPU_QUEUE_DESTROY, &qd, "QUEUE_DESTROY");
	vd = (struct drm_loonggpu_vm_destroy){ .vm_id = vm.vm_id };
	call(fd, DRM_IOCTL_LOONGGPU_VM_DESTROY, &vd, "VM_DESTROY");
	for (unsigned int i = 0; i < 2; i++) {
		struct drm_syncobj_destroy s = { .handle = sync[i] };

		call(fd, DRM_IOCTL_SYNCOBJ_DESTROY, &s, "SYNCOBJ_DESTROY");
	}
	if (work)
		for (unsigned int i = 0; i < 3; i++) {
			struct drm_gem_close c = { .handle = b[i].handle };

			if (munmap(b[i].map, BO_SIZE))
				fail("munmap");
			call(fd, DRM_IOCTL_GEM_CLOSE, &c, "GEM_CLOSE");
		}
	close(fd);
	close(dir);
	printf("PASS: %s and explicit resource teardown\n", argv[2]);
	return 0;
}
