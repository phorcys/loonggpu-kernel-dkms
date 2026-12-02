// SPDX-License-Identifier: MIT
/* Fixed XDMA cases only; no external packet input. */
#include "loonggpu-bpipe-smoke-common.h"
#include "loonggpu_xdma.h"

#define TRANSFER_VALUE 0xa1b2c3d4u

struct transfer_case {
	const char *name;
	uint32_t bytes, src_offset, dst_offset, value;
	bool fill;
};

static const struct transfer_case cases[] = {
#ifdef LOONGGPU_XDMA_BOUNDARY
	{ "copy-unit", 8, 256, 512, 0, false },
	{ "copy-page-end", 8, 16376, 32760, 0, false },
	{ "copy-page-cross", 24, 16376, 32760, 0, false },
	{ "copy-page", 16384, 256, 512, 0, false },
	{ "copy-row-minus1", 65534 * 8, 256, 512, 0, false },
	{ "copy-row", 65535 * 8, 256, 512, 0, false },
	{ "copy-row-plus1", 65536 * 8, 256, 512, 0, false },
	{ "copy-row-plus2", 65537 * 8, 256, 512, 0, false },
	{ "fill-unit", 4, 256, 512, 0, true },
	{ "fill-page-end", 4, 16380, 32764, 0xffffffffu, true },
	{ "fill-page-cross", 12, 16380, 32764, TRANSFER_VALUE, true },
	{ "fill-page", 16384, 256, 512, TRANSFER_VALUE, true },
	{ "fill-row-minus1", 65534 * 4, 256, 512, TRANSFER_VALUE, true },
	{ "fill-row", 65535 * 4, 256, 512, TRANSFER_VALUE, true },
	{ "fill-row-plus1", 65536 * 4, 256, 512, TRANSFER_VALUE, true },
	{ "fill-row-plus2", 65537 * 4, 256, 512, TRANSFER_VALUE, true },
	{ "fill-two-rows-plus1", 131071 * 4, 256, 512, TRANSFER_VALUE, true },
#else
	{ "copy", 4096, SRC_OFFSET, DST_OFFSET, 0, false },
	{ "fill", 4096, SRC_OFFSET, DST_OFFSET, TRANSFER_VALUE, true },
#endif
};

static int prepare(const struct transfer_case *test, struct buffer *b,
		   uint8_t expected[3][BO_SIZE], int dir)
{
	uint32_t element = test->fill ? 4 : 8;
	uint32_t packets = (test->bytes / element + 65534) / 65535;
	int count;

	if (!test->bytes || test->src_offset > BO_SIZE || test->dst_offset > BO_SIZE ||
	    test->bytes > BO_SIZE - test->src_offset ||
	    test->bytes > BO_SIZE - test->dst_offset ||
	    IB_VA % 16384 || BO_SIZE > DST_VA - SRC_VA || BO_SIZE > IB_VA - DST_VA) {
		errno = EINVAL;
		fail("sealed case resource bounds");
	}
	memset(expected[0], 0xa5, BO_SIZE);
	memset(expected[1], 0x5a, BO_SIZE);
	memset(expected[2], 0xc3, BO_SIZE);
	for (unsigned int i = 0; i < test->bytes; i++)
		expected[0][test->src_offset + i] =
			(i * 13 + (i >> 5) * 7 + (i >> 14) * 31 + 29) & 255;
	if (test->fill)
		count = loonggpu_xdma_encode_fill((u32 *)expected[2], BO_SIZE / 4,
						 DST_VA + test->dst_offset, test->bytes,
						 test->value);
	else
		count = loonggpu_xdma_encode_copy((u32 *)expected[2], BO_SIZE / 4,
						 SRC_VA + test->src_offset,
						 DST_VA + test->dst_offset, test->bytes);
	if (count != (int)(packets * LOONGGPU_XDMA_PACKET_DW)) {
		errno = EINVAL;
		fail("native encoder");
	}
	for (unsigned int i = 0; i < 3; i++)
		memcpy(b[i].map, expected[i], BO_SIZE);
	dump(dir, "source-before.bin", expected[0], BO_SIZE);
	dump(dir, "destination-before.bin", expected[1], BO_SIZE);
	dump(dir, "ib.bin", expected[2], count * 4);
	for (unsigned int i = 0; i < test->bytes; i++)
		expected[1][test->dst_offset + i] = test->fill ?
			(test->value >> (8 * (i % 4))) & 255 :
			expected[0][test->src_offset + i];
	dump(dir, "destination-expected.bin", expected[1], BO_SIZE);
	printf("transfer: bytes=%u src_offset=%u dst_offset=%u packets=%u bo_bytes=%u\n",
	       test->bytes, test->src_offset, test->dst_offset, packets, BO_SIZE);
	return count;
}

int main(int argc, char **argv)
{
	struct drm_loonggpu_vm_create vm = {0};
	struct drm_loonggpu_queue_create q = { .type = DRM_LOONGGPU_QUEUE_XDMA };
	struct drm_loonggpu_queue_destroy qd;
	struct drm_loonggpu_vm_destroy vd;
	struct drm_loonggpu_exec_ib ib = { .addr = IB_VA, .size_dw = LOONGGPU_XDMA_PACKET_DW };
	struct drm_loonggpu_exec ex = {0};
	struct buffer b[3] = { { .va = SRC_VA }, { .va = DST_VA }, { .va = IB_VA } };
	_Alignas(uint32_t) uint8_t expected[3][BO_SIZE];
	uint64_t features;
	uint32_t sync[2];
	const struct transfer_case *test = NULL;
	bool work, probe;
	int fd, dir, mismatch = 0;

	setvbuf(stdout, NULL, _IONBF, 0);
	if (argc != 4) {
		fprintf(stderr, "usage: %s NODE CASE ARTIFACT_DIR\n", argv[0]);
		return 2;
	}
	for (unsigned int i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
		if (!strcmp(argv[2], cases[i].name))
			test = &cases[i];
	probe = !strcmp(argv[2], "probe");
	work = !probe && strcmp(argv[2], "control");
	if (work && !test) {
		fprintf(stderr, "REFUSED: case is not in this binary's fixed allowlist\n");
		return 2;
	}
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
	if ((features & (DRM_LOONGGPU_FEATURE_VM_BIND | DRM_LOONGGPU_FEATURE_XDMA_QUEUE)) !=
	    (DRM_LOONGGPU_FEATURE_VM_BIND | DRM_LOONGGPU_FEATURE_XDMA_QUEUE)) {
		fprintf(stderr, "REFUSED: required VM_BIND/XDMA_QUEUE capability absent\n");
		return 77;
	}
	call(fd, DRM_IOCTL_LOONGGPU_VM_CREATE, &vm, "VM_CREATE");
	if (vm.va_gpu_base || vm.va_size < IB_VA + BO_SIZE) {
		errno = EOPNOTSUPP;
		fail("requires client page tables and fixed VA range");
	}
	q.vm_id = vm.vm_id;
	call(fd, DRM_IOCTL_LOONGGPU_QUEUE_CREATE, &q, "QUEUE_CREATE XDMA");
	sync[0] = sync_create(fd);
	sync[1] = sync_create(fd);
	printf("vm=%u queue=%u gpu_base=0x%llx va_size=0x%llx\n", vm.vm_id, q.queue_id,
	       (unsigned long long)vm.va_gpu_base, (unsigned long long)vm.va_size);
	if (work) {
		for (unsigned int i = 0; i < 3; i++)
			create_buffer(fd, &b[i]);
		ib.size_dw = prepare(test, b, expected, dir);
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
