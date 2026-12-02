// SPDX-License-Identifier: MIT
/* Fixed foreign dma-buf transfers and pending handle-close cases. */
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include "loonggpu-bpipe-smoke-common.h"
#include "loonggpu-transfer-sync.h"
#include "loonggpu_xdma.h"

#define MIRROR_SOURCE_VA UINT64_C(0x20300000)
#define MIRROR_IB_VA UINT64_C(0x20400000)

static const char * const names[] = {
	"source", "destination", "ib", "source-mirror", "ib-mirror"
};

static void cpu_access(int fd, uint64_t flags)
{
	struct dma_buf_sync sync = { .flags = flags };
	int ret;

	do {
		ret = ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync);
	} while (ret < 0 && (errno == EINTR || errno == EAGAIN));
	if (ret)
		fail("DMA_BUF_IOCTL_SYNC");
}

static void close_handle(int fd, struct buffer *b)
{
	struct drm_gem_close close = { .handle = b->handle };

	call(fd, DRM_IOCTL_GEM_CLOSE, &close, "GEM_CLOSE");
	b->handle = 0;
}

static void create_import(int fd, int heap, struct buffer *b, int *exporter)
{
	struct dma_heap_allocation_data alloc = {
		.len = BO_SIZE, .fd_flags = O_RDWR | O_CLOEXEC,
	};
	struct drm_prime_handle import = {0};

	call(heap, DMA_HEAP_IOCTL_ALLOC, &alloc, "DMA_HEAP_ALLOC");
	*exporter = alloc.fd;
	b->map = mmap(NULL, BO_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, *exporter, 0);
	if (b->map == MAP_FAILED)
		fail("exporter mmap");
	import.fd = *exporter;
	call(fd, DRM_IOCTL_PRIME_FD_TO_HANDLE, &import, "PRIME import");
	b->handle = import.handle;
}

static void prepare(bool fill, uint8_t initial[5][BO_SIZE], uint8_t expected[5][BO_SIZE])
{
	int count[3];
	u32 *ib = (u32 *)initial[2];

	memset(initial, 0x5a, 5 * BO_SIZE);
	memset(initial[0], 0xa5, BO_SIZE);
	memset(initial[2], 0xc3, BO_SIZE);
	for (unsigned int i = 0; i < 4096; i++)
		initial[0][SRC_OFFSET + i] = (i * 13 + (i >> 5) * 7 + 29) & 255;
	if (fill)
		count[0] = loonggpu_xdma_encode_fill(ib, 16, DST_VA + DST_OFFSET,
						     4096, 0xa1b2c3d4);
	else
		count[0] = loonggpu_xdma_encode_copy(ib, 16, SRC_VA + SRC_OFFSET,
						     DST_VA + DST_OFFSET, 4096);
	/* Copy the entire source and IB to independent observation BOs. */
	count[1] = loonggpu_xdma_encode_copy(ib + 16, 16, SRC_VA, MIRROR_SOURCE_VA, BO_SIZE);
	count[2] = loonggpu_xdma_encode_copy(ib + 32, 16, IB_VA, MIRROR_IB_VA, BO_SIZE);
	if (count[0] != 16 || count[1] != 16 || count[2] != 16) {
		errno = EINVAL;
		fail("fixed native encoders");
	}
	memcpy(expected, initial, 5 * BO_SIZE);
	for (unsigned int i = 0; i < 4096; i++)
		expected[1][DST_OFFSET + i] = fill ?
			(0xa1b2c3d4u >> (8 * (i % 4))) & 255 : initial[0][SRC_OFFSET + i];
	memcpy(expected[3], initial[0], BO_SIZE);
	memcpy(expected[4], initial[2], BO_SIZE);
}

int main(int argc, char **argv)
{
	struct drm_loonggpu_vm_create vm = {0};
	struct drm_loonggpu_queue_create queue = { .type = DRM_LOONGGPU_QUEUE_XDMA };
	struct buffer b[5] = {
		{ .va = SRC_VA }, { .va = DST_VA }, { .va = IB_VA },
		{ .va = MIRROR_SOURCE_VA }, { .va = MIRROR_IB_VA }
	};
	struct buffer gate_only = {0};
	struct producer producer;
	_Alignas(uint32_t) uint8_t initial[5][BO_SIZE], expected[5][BO_SIZE];
	uint32_t sync[3];
	int exporter[5], fd, heap, dir, mismatch = 0;
	bool closing, fill;
	uint64_t required;
	int64_t start;
	char name[64];

	setvbuf(stdout, NULL, _IONBF, 0);
	signal(SIGPIPE, SIG_IGN);
	if (argc != 4 || (strcmp(argv[2], "import-copy") && strcmp(argv[2], "import-fill") &&
			  strcmp(argv[2], "close-copy") && strcmp(argv[2], "close-fill"))) {
		fprintf(stderr, "usage: %s NODE "
			"{import-copy|import-fill|close-copy|close-fill} DIR\n",
			argv[0]);
		return 2;
	}
	closing = !strncmp(argv[2], "close-", 6);
	fill = strstr(argv[2], "fill") != NULL;
	fd = open(argv[1], O_RDWR | O_CLOEXEC);
	heap = open("/dev/dma_heap/system", O_RDWR | O_CLOEXEC);
	dir = open(argv[3], O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd < 0 || heap < 0 || dir < 0)
		fail("open device/heap/artifacts");
	required = DRM_LOONGGPU_FEATURE_VM_BIND | DRM_LOONGGPU_FEATURE_XDMA_QUEUE;
	if (query(fd, DRM_LOONGGPU_PARAM_FAMILY) != 1 ||
	    query(fd, DRM_LOONGGPU_PARAM_GPU_PAGE_SIZE) != 16384 ||
	    (query(fd, DRM_LOONGGPU_PARAM_FEATURES) & required) != required) {
		errno = EOPNOTSUPP;
		fail("requires LG200/16KiB VM_BIND/XDMA");
	}
	call(fd, DRM_IOCTL_LOONGGPU_VM_CREATE, &vm, "VM_CREATE");
	if (vm.va_gpu_base || vm.va_size < MIRROR_IB_VA + BO_SIZE) {
		errno = EOPNOTSUPP;
		fail("requires client page tables");
	}
	queue.vm_id = vm.vm_id;
	call(fd, DRM_IOCTL_LOONGGPU_QUEUE_CREATE, &queue, "QUEUE_CREATE");
	for (unsigned int i = 0; i < 3; i++)
		sync[i] = sync_create(fd);
	prepare(fill, initial, expected);
	for (unsigned int i = 0; i < 5; i++) {
		create_import(fd, heap, &b[i], &exporter[i]);
		cpu_access(exporter[i], DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE);
		memcpy(b[i].map, initial[i], BO_SIZE);
		cpu_access(exporter[i], DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE);
		snprintf(name, sizeof(name), "%s-before.bin", names[i]);
		dump(dir, name, initial[i], BO_SIZE);
	}
	close(heap);
	dump(dir, "destination-expected.bin", expected[1], BO_SIZE);
	bind_buffer_count(fd, vm.vm_id, b, 5, sync[0], false);
	if (closing) {
		/* Do this before fork: the child must not inherit hidden subject refs. */
		for (unsigned int i = 0; i <= 2; i += 2) {
			if (munmap(b[i].map, BO_SIZE) || close(exporter[i]))
				fail("drop subject exporter references");
			b[i].map = NULL;
			exporter[i] = -1;
		}
	}
	producer = start_producer(fd, sync[2], &gate_only, NULL);
	struct drm_loonggpu_exec_ib ib = { .addr = IB_VA, .size_dw = 48 };
	uint32_t inputs[] = { sync[0], sync[2] };
	struct drm_loonggpu_exec exec = {
		.queue_id = queue.queue_id, .ib_count = 1, .ibs = (uintptr_t)&ib,
		.in_syncobj_count = 2, .in_syncobjs = (uintptr_t)inputs,
		.out_syncobj_count = 1, .out_syncobjs = (uintptr_t)&sync[1],
	};

	start = monotonic_ms();
	call(fd, DRM_IOCTL_LOONGGPU_EXEC, &exec, "EXEC");
	submitted = true;
	int64_t elapsed = monotonic_ms() - start;

	if (closing) {
		for (unsigned int i = 0; i < 5; i++)
			close_handle(fd, &b[i]);
		puts("pending close: all GEM handles closed; source/IB exporter FDs and VMAs gone");
	}
	wait_producer_pending(fd, &sync[1], 1, &producer, elapsed);
	for (unsigned int i = 1; i < 5; i++) {
		if (i == 2)
			continue;
		cpu_access(exporter[i], DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);
		snprintf(name, sizeof(name), "%s-pending.bin", names[i]);
		dump(dir, name, b[i].map, BO_SIZE);
		mismatch |= compare(name, b[i].map, initial[i]);
		cpu_access(exporter[i], DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ);
	}
	if (mismatch) {
		errno = EIO;
		fail("destination changed while input pending");
	}
	/* All exporter CPU access is ended before allowing device writes. */
	finish_producer(&producer);
	sync_wait_success(fd, sync[1], "exec");
	for (unsigned int i = 0; i < 5; i++) {
		if (!b[i].map)
			continue;
		cpu_access(exporter[i], DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);
		snprintf(name, sizeof(name), "%s-actual.bin", names[i]);
		dump(dir, name, b[i].map, BO_SIZE);
		mismatch |= compare(name, b[i].map, expected[i]);
		if (closing && (i == 3 || i == 4))
			dump(dir, i == 3 ? "source-actual.bin" : "ib-actual.bin",
			     b[i].map, BO_SIZE);
		cpu_access(exporter[i], DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ);
	}
	if (mismatch) {
		errno = EIO;
		fail("full BO readback mismatch");
	}
	bind_buffer_count(fd, vm.vm_id, b, 5, sync[0], true);
	struct drm_loonggpu_queue_destroy qd = { .queue_id = queue.queue_id };
	struct drm_loonggpu_vm_destroy vd = { .vm_id = vm.vm_id };

	call(fd, DRM_IOCTL_LOONGGPU_QUEUE_DESTROY, &qd, "QUEUE_DESTROY");
	call(fd, DRM_IOCTL_LOONGGPU_VM_DESTROY, &vd, "VM_DESTROY");
	for (unsigned int i = 0; i < 3; i++) {
		struct drm_syncobj_destroy s = { .handle = sync[i] };

		call(fd, DRM_IOCTL_SYNCOBJ_DESTROY, &s, "SYNCOBJ_DESTROY");
	}
	for (unsigned int i = 0; i < 5; i++) {
		if (b[i].map && munmap(b[i].map, BO_SIZE))
			fail("munmap observer");
		if (exporter[i] >= 0 && close(exporter[i]))
			fail("close exporter");
		if (b[i].handle)
			close_handle(fd, &b[i]);
	}
	close(fd);
	close(dir);
	printf("PASS: %s with five foreign BOs and explicit teardown\n", argv[2]);
	return 0;
}
