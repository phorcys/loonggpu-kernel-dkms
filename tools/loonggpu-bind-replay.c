// SPDX-License-Identifier: MIT
/* Fixed logical-batch/PTE replay checks, observed through a known XDMA copy. */
#define BO_SIZE 65536
#include <signal.h>
#include "loonggpu-bpipe-smoke-common.h"
#include "loonggpu_xdma.h"

#define PAGE_BYTES 16384
enum replay_case {
	SPLIT, CONFLICT, REMAP, DIRECTORIES, IB_OFFSET, IB_PAGES,
	PENDING_REPLACE, PENDING_CONFLICT, PENDING_NOOP, PENDING_ERROR,
};
static const char * const cases[] = {
	"split", "conflict", "remap", "directories", "ib-offset", "ib-pages",
	"pending-replace", "pending-conflict", "pending-noop", "pending-error",
};
static const char * const names[] = {"source", "destination", "ib", "alternate"};

static void set_layout(struct buffer b[4], enum replay_case mode)
{
	b[0].va = mode == DIRECTORIES ? (5ull << 36) + (13ull << 25) - PAGE_BYTES : SRC_VA;
	b[1].va = mode == DIRECTORIES ? (6ull << 36) : DST_VA;
	b[2].va = mode == DIRECTORIES ? (7ull << 36) : IB_VA;
}

static unsigned int make_ops(struct drm_loonggpu_vm_bind_op ops[4],
			     struct buffer b[4], enum replay_case mode)
{
	struct drm_loonggpu_vm_bind_op map = {
		.op = DRM_LOONGGPU_VM_BIND_OP_MAP, .flags = DRM_LOONGGPU_VM_BIND_READ,
		.bo_handle = b[3].handle, .addr = b[0].va, .range = BO_SIZE,
	};

	memset(ops, 0, 4 * sizeof(*ops));
	if (mode == IB_OFFSET || mode == IB_PAGES) {
		ops[0] = map;
		ops[0].op = DRM_LOONGGPU_VM_BIND_OP_REPLACE;
		ops[0].flags |= DRM_LOONGGPU_VM_BIND_EXEC;
		ops[0].addr = b[2].va;
		ops[0].range = PAGE_BYTES;
		ops[0].offset = PAGE_BYTES;
		ops[0].bo_handle = b[2].handle;
		ops[1] = ops[0];
		ops[1].addr += PAGE_BYTES;
		ops[1].offset = 2 * PAGE_BYTES;
		ops[1].bo_handle = b[3].handle;
		return mode == IB_OFFSET ? 1 : 2;
	}
	if (mode == PENDING_NOOP || mode == PENDING_ERROR)
		return 0;
	if (mode != REMAP) {
		ops[0] = map;
		ops[0].op = DRM_LOONGGPU_VM_BIND_OP_REPLACE;
		ops[0].addr += PAGE_BYTES;
		ops[0].range = 2 * PAGE_BYTES;
		ops[1] = ops[0];
		ops[1].op = DRM_LOONGGPU_VM_BIND_OP_MAP;
		return mode == CONFLICT || mode == PENDING_CONFLICT ? 2 : 1;
	}
	ops[0].op = DRM_LOONGGPU_VM_BIND_OP_UNMAP;
	ops[0].addr = b[0].va;
	ops[0].range = BO_SIZE;
	ops[1] = map;
	ops[2] = ops[0];
	ops[2].addr += PAGE_BYTES;
	ops[2].range = 2 * PAGE_BYTES;
	ops[3] = map;
	ops[3].bo_handle = b[0].handle;
	ops[3].addr += PAGE_BYTES;
	ops[3].offset = PAGE_BYTES;
	ops[3].range = 2 * PAGE_BYTES;
	return 4;
}

static void prepare(struct buffer b[4], uint8_t expected[4][BO_SIZE], enum replay_case mode)
{
	for (unsigned int i = 0; i < BO_SIZE; i++) {
		expected[0][i] = (i * 13 + (i >> 8) * 7 + (i / PAGE_BYTES) * 19 + 29) & 255;
		expected[3][i] = (i * 3 + (i >> 7) * 11 + (i / PAGE_BYTES) * 41 + 137) & 255;
	}
	memset(expected[1], 0x5a, BO_SIZE);
	memset(expected[2], 0xc3, BO_SIZE);
	u32 packet[LOONGGPU_XDMA_PACKET_DW];

	if (loonggpu_xdma_encode_copy(packet, LOONGGPU_XDMA_PACKET_DW,
				      b[0].va, b[1].va, BO_SIZE) != LOONGGPU_XDMA_PACKET_DW) {
		errno = EINVAL;
		fail("fixed copy encoder");
	}
	if (mode == IB_PAGES) {
		/* Each XDMA IB must be page-aligned and smaller than a page.
		 * Use two IBs from distinct BOs, each writing a different half.
		 */
		for (unsigned int i = 0; i < 2; i++) {
			unsigned int off = i * (BO_SIZE / 2);

			if (loonggpu_xdma_encode_copy(packet, LOONGGPU_XDMA_PACKET_DW,
						      b[0].va + off, b[1].va + off,
						      BO_SIZE / 2) != LOONGGPU_XDMA_PACKET_DW)
				fail("half copy encoder");
			memcpy(expected[2 + i] + (i + 1) * PAGE_BYTES, packet, sizeof(packet));
		}
	} else {
		memcpy(expected[2] + (mode == IB_OFFSET ? PAGE_BYTES : 0), packet, sizeof(packet));
	}
	for (unsigned int i = 0; i < 4; i++)
		memcpy(b[i].map, expected[i], BO_SIZE);
	memcpy(expected[1], expected[mode == REMAP ? 3 : 0], BO_SIZE);
	if (mode == SPLIT || mode == DIRECTORIES)
		memcpy(expected[1] + PAGE_BYTES, expected[3], 2 * PAGE_BYTES);
	if (mode == REMAP)
		memcpy(expected[1] + PAGE_BYTES, expected[0] + PAGE_BYTES, 2 * PAGE_BYTES);
	if (mode == PENDING_REPLACE || mode == PENDING_ERROR)
		memset(expected[1], 0x5a, BO_SIZE);
}

static void save(int dir, struct buffer b[4], const char *suffix)
{
	for (unsigned int i = 0; i < 4; i++) {
		char name[64];

		snprintf(name, sizeof(name), "%s-%s.bin", names[i], suffix);
		dump(dir, name, b[i].map, BO_SIZE);
	}
}

struct sw_sync_create_fence_data {
	uint32_t value;
	char name[32];
	int32_t fence;
};
#define SW_SYNC_IOC_CREATE_FENCE _IOWR('W', 0, struct sw_sync_create_fence_data)
#define SW_SYNC_IOC_INC _IOW('W', 1, uint32_t)

static int pending_status(int fd)
{
	struct sync_file_info info = {0};

	call(fd, SYNC_IOC_FILE_INFO, &info, "fence status");
	return info.status;
}

static int start_pending(int fd, uint32_t queue, struct buffer b[4], uint32_t sync[3],
			 int *timeline, int *input_fd)
{
	struct sw_sync_create_fence_data gate = { .value = 1, .name = "mapped-exec" };
	struct drm_syncobj_handle h = { .handle = sync[2],
		.flags = DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_IMPORT_SYNC_FILE };
	struct drm_loonggpu_exec_ib ib = { .addr = b[2].va,
		.size_dw = LOONGGPU_XDMA_PACKET_DW };
	struct drm_loonggpu_exec exec = { .queue_id = queue, .ibs = (uintptr_t)&ib,
		.ib_count = 1, .in_syncobjs = (uintptr_t)&sync[2], .in_syncobj_count = 1,
		.out_syncobjs = (uintptr_t)&sync[1], .out_syncobj_count = 1 };

	*timeline = open("/sys/kernel/debug/sync/sw_sync", O_RDWR | O_CLOEXEC);
	if (*timeline < 0)
		fail("open software gate");
	call(*timeline, SW_SYNC_IOC_CREATE_FENCE, &gate, "create gate");
	h.fd = *input_fd = gate.fence;
	call(fd, DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE, &h, "import gate");
	call(fd, DRM_IOCTL_LOONGGPU_EXEC, &exec, "pending mapped EXEC");
	submitted = true;
	h = (struct drm_syncobj_handle){ .handle = sync[1],
		.flags = DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE };
	call(fd, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &h, "export pending output");
	return h.fd;
}

/* Sample after bind maintenance, before release, so only EXEC is measured. */
static void save_state(int dir, const char *name)
{
	char bytes[65536];
	int fd = open("/sys/kernel/debug/dri/0000:00:06.0/loonggpu/state", O_RDONLY);
	ssize_t n;
	size_t total = 0;

	if (fd < 0)
		fail("open GPU state");
	while ((n = read(fd, bytes + total, sizeof(bytes) - total)) > 0) {
		total += n;
		if (total == sizeof(bytes)) {
			errno = EOVERFLOW;
			fail("GPU state too large");
		}
	}
	if (n < 0)
		fail("read GPU state");
	close(fd);
	dump(dir, name, bytes, total);
}

static void finish_pending(int dir, struct buffer b[4], enum replay_case mode,
			   int timeline, int input_fd, int output_fd)
{
	struct pollfd wait[] = {
		{ .fd = output_fd, .events = POLLIN },
		{ .fd = input_fd, .events = POLLIN },
	};
	uint32_t increment = 1;
	int expected = mode == PENDING_REPLACE ? -ESTALE : mode == PENDING_ERROR ? -ENOENT : 1;

	if (poll(wait, 2, 150) != 0 || pending_status(input_fd) || pending_status(output_fd)) {
		errno = EPROTO;
		fail("input/output must remain pending");
	}
	for (unsigned int i = 0; i < BO_SIZE; i++)
		if (b[1].map[i] != 0x5a) {
			errno = EIO;
			fail("destination changed before release");
		}
	save(dir, b, "pending");
	save_state(dir, "before-release-state.txt");
	if (mode != PENDING_ERROR)
		call(timeline, SW_SYNC_IOC_INC, &increment, "release gate");
	close(timeline);
	if (poll(wait, 1, 10000) != 1 || pending_status(output_fd) != expected) {
		errno = EPROTO;
		fail("mapped EXEC completion status");
	}
	save_state(dir, "after-completion-state.txt");
	printf("pending 150 ms; output status=%d; expected=%d\n", pending_status(output_fd), expected);
	close(input_fd);
	close(output_fd);
}

int main(int argc, char **argv)
{
	struct drm_loonggpu_vm_create vm = {0};
	struct drm_loonggpu_queue_create queue = {.type = DRM_LOONGGPU_QUEUE_XDMA};
	struct buffer b[4] = {{.va = SRC_VA}, {.va = DST_VA}, {.va = IB_VA}, {0}};
	_Alignas(uint32_t) uint8_t expected[4][BO_SIZE];
	struct drm_loonggpu_vm_bind_op ops[4];
	uint32_t sync[3];
	enum replay_case mode;
	uint64_t required = DRM_LOONGGPU_FEATURE_VM_BIND | DRM_LOONGGPU_FEATURE_XDMA_QUEUE;
	int fd, dir, ret, timeline = -1, input_fd = -1, output_fd = -1;
	unsigned int selected;

	setvbuf(stdout, NULL, _IONBF, 0);
	for (selected = 0; argc == 4 && selected < sizeof(cases) / sizeof(cases[0]); selected++)
		if (!strcmp(argv[2], cases[selected]))
			break;
	if (argc != 4 || selected == sizeof(cases) / sizeof(cases[0])) {
		fprintf(stderr, "usage: %s NODE CASE DIR (fixed replay/pending cases only)\n", argv[0]);
		return 2;
	}
	alarm(25);
	mode = selected;
	set_layout(b, mode);
	fd = open(argv[1], O_RDWR | O_CLOEXEC);
	dir = open(argv[3], O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd < 0 || dir < 0)
		fail("open device/artifacts");
	if ((query(fd, DRM_LOONGGPU_PARAM_FEATURES) & required) != required ||
	    query(fd, DRM_LOONGGPU_PARAM_FAMILY) != 1 ||
	    query(fd, DRM_LOONGGPU_PARAM_GPU_PAGE_SIZE) != PAGE_BYTES) {
		errno = EOPNOTSUPP;
		fail("requires LG200/16KiB/XDMA");
	}
	call(fd, DRM_IOCTL_LOONGGPU_VM_CREATE, &vm, "VM_CREATE");
	if (vm.va_gpu_base || vm.va_size < b[2].va + BO_SIZE) {
		errno = EOPNOTSUPP;
		fail("requires client page tables");
	}
	queue.vm_id = vm.vm_id;
	call(fd, DRM_IOCTL_LOONGGPU_QUEUE_CREATE, &queue, "QUEUE_CREATE");
	for (unsigned int i = 0; i < 3; i++)
		sync[i] = sync_create(fd);
	for (unsigned int i = 0; i < 4; i++)
		create_buffer(fd, &b[i]);
	prepare(b, expected, mode);
	save(dir, b, "before");
	dump(dir, "destination-expected.bin", expected[1], BO_SIZE);
	bind_buffers(fd, vm.vm_id, b, sync[0], false);
	if (mode >= PENDING_REPLACE)
		output_fd = start_pending(fd, queue.queue_id, b, sync, &timeline, &input_fd);
	struct drm_loonggpu_vm_bind bind = {
		.vm_id = vm.vm_id, .ops = (uintptr_t)ops, .op_count = make_ops(ops, b, mode),
		.out_syncobj_count = 1, .out_syncobjs = (uintptr_t)&sync[0],
	};

	ret = ioctl(fd, DRM_IOCTL_LOONGGPU_VM_BIND, &bind);
	if (mode == CONFLICT || mode == PENDING_CONFLICT) {
		if (ret != -1 || errno != EEXIST) {
			errno = EPROTO;
			fail("overlapping MAP must reject the entire batch");
		}
		puts("batch conflict rejected with EEXIST; copying original mapping");
	} else if (ret) {
		fail("logical batch");
	}
	sync_wait_success(fd, sync[0], "batch-or-preserved-map");
	if (mode >= PENDING_REPLACE) {
		finish_pending(dir, b, mode, timeline, input_fd, output_fd);
	} else {
		struct drm_loonggpu_exec_ib ib[2] = {
			{ .addr = b[2].va, .size_dw = LOONGGPU_XDMA_PACKET_DW },
			{ .addr = b[2].va + PAGE_BYTES, .size_dw = LOONGGPU_XDMA_PACKET_DW },
		};
		struct drm_loonggpu_exec exec = {
			.queue_id = queue.queue_id, .ibs = (uintptr_t)ib,
			.ib_count = mode == IB_PAGES ? 2 : 1,
			.in_syncobjs = (uintptr_t)&sync[0], .in_syncobj_count = 1,
			.out_syncobjs = (uintptr_t)&sync[1], .out_syncobj_count = 1,
		};

		call(fd, DRM_IOCTL_LOONGGPU_EXEC, &exec, "XDMA_EXEC");
		submitted = true;
		sync_wait_success(fd, sync[1], "copy");
	}
	save(dir, b, "actual");
	for (unsigned int i = 0; i < 4; i++)
		if (compare(names[i], b[i].map, expected[i])) {
			errno = EIO;
			fail("complete BO comparison");
		}
	bind_buffers(fd, vm.vm_id, b, sync[0], true);
	struct drm_loonggpu_queue_destroy qd = {.queue_id = queue.queue_id};
	struct drm_loonggpu_vm_destroy vd = {.vm_id = vm.vm_id};

	call(fd, DRM_IOCTL_LOONGGPU_QUEUE_DESTROY, &qd, "QUEUE_DESTROY");
	call(fd, DRM_IOCTL_LOONGGPU_VM_DESTROY, &vd, "VM_DESTROY");
	for (unsigned int i = 0; i < 3; i++) {
		struct drm_syncobj_destroy sd = {.handle = sync[i]};

		call(fd, DRM_IOCTL_SYNCOBJ_DESTROY, &sd, "SYNCOBJ_DESTROY");
	}
	for (unsigned int i = 0; i < 4; i++) {
		struct drm_gem_close gc = {.handle = b[i].handle};

		if (munmap(b[i].map, BO_SIZE))
			fail("munmap");
		call(fd, DRM_IOCTL_GEM_CLOSE, &gc, "GEM_CLOSE");
	}
	close(fd);
	close(dir);
	alarm(0);
	printf("PASS: %s full BO comparison and explicit resource teardown\n", argv[2]);
	return 0;
}
