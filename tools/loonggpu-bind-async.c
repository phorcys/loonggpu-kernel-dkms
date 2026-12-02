// SPDX-License-Identifier: MIT
/* Fixed LG200 asynchronous mapping/EXEC order; no new GPU packet encoding. */
#define BO_SIZE 65536
#include <signal.h>
#include <sys/wait.h>
#include <time.h>
#include "loonggpu-bpipe-smoke-common.h"
#include "loonggpu_xdma.h"

#define PAGE_BYTES 16384
static const char * const cases[] = {
	"pending-map", "ordered-replace", "queued-unmap-map", "late-bind-error", "close-bind",
	"reclaim-pipeline",
};
enum test_case {
	PENDING_MAP, ORDERED_REPLACE, QUEUED_UNMAP_MAP, LATE_BIND_ERROR,
	CLOSE_BIND, RECLAIM_PIPELINE,
};
static const char * const names[] = {
	"source", "old-destination", "ib", "alternate", "new-destination",
};
enum sync_index { MAP, INPUT0, INPUT1, BIND0, BIND1, EXEC0, EXEC1, SYNC_COUNT };
struct sw_sync_create_fence_data { uint32_t value; char name[32]; int32_t fence; };
#define SW_SYNC_IOC_CREATE_FENCE _IOWR('W', 0, struct sw_sync_create_fence_data)
#define SW_SYNC_IOC_INC _IOW('W', 1, uint32_t)
struct gate { pid_t pid; int command, report, fence; };
struct gate_result { int forced, error; };

static int64_t now_ms(void)
{
	struct timespec t;

	if (clock_gettime(CLOCK_MONOTONIC, &t))
		fail("clock");
	return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static int fence_status(int fd)
{
	struct sync_file_info info = {0};

	call(fd, SYNC_IOC_FILE_INFO, &info, "fence status");
	return info.status;
}

static int export_fence(int fd, uint32_t handle)
{
	struct drm_syncobj_handle h = { .handle = handle,
		.flags = DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE };

	call(fd, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &h, "export output");
	return h.fd;
}

/* Fork before creating GEM mappings: a producer must not keep the DRM file alive. */
static struct gate gate_start(int fd, uint32_t sync)
{
	struct sw_sync_create_fence_data c = { .value = 1, .name = "async-bind-input" };
	struct drm_syncobj_handle h = { .handle = sync,
		.flags = DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_IMPORT_SYNC_FILE };
	struct gate g;
	int timeline = open("/sys/kernel/debug/sync/sw_sync", O_RDWR | O_CLOEXEC);
	int command[2], report[2];

	if (timeline < 0 || pipe(command) || pipe(report))
		fail("gate setup");
	call(timeline, SW_SYNC_IOC_CREATE_FENCE, &c, "create gate");
	h.fd = c.fence;
	call(fd, DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE, &h, "import gate");
	g.pid = fork();
	if (g.pid < 0)
		fail("fork producer");
	if (!g.pid) {
		struct gate_result result = {0};
		struct pollfd p = { .fd = command[0], .events = POLLIN };
		uint32_t increment = 1;
		char token = 0;

		close(fd);
		close(command[1]);
		close(report[0]);
		alarm(8);
		if (poll(&p, 1, 5000) != 1 || read(command[0], &token, 1) != 1 ||
		    (token != 'g' && token != 'e')) {
			result.forced = 1;
			token = 'g';
		}
		if (token == 'g' && ioctl(timeline, SW_SYNC_IOC_INC, &increment))
			result.error = errno;
		close(timeline); /* 'e' produces the documented sw_sync -ENOENT. */
		if (write(report[1], &result, sizeof(result)) != sizeof(result))
			_exit(2);
		_exit(0);
	}
	close(timeline);
	close(command[0]);
	close(report[1]);
	g.command = command[1];
	g.report = report[0];
	g.fence = c.fence;
	return g;
}

static void gate_finish(struct gate *g, char token)
{
	struct pollfd p = { .fd = g->report, .events = POLLIN };
	struct gate_result result;
	int status;

	if (write(g->command, &token, 1) != 1 || poll(&p, 1, 6000) != 1 ||
	    read(g->report, &result, sizeof(result)) != sizeof(result) ||
	    waitpid(g->pid, &status, 0) != g->pid || !WIFEXITED(status) || WEXITSTATUS(status))
		fail("producer report");
	printf("producer pid=%d action=%c forced=%d error=%d\n", g->pid, token,
	       result.forced, result.error);
	if (result.forced || result.error) {
		errno = EPROTO;
		fail("producer forced release or failed");
	}
	close(g->command);
	close(g->report);
}

static void pending(const int *fences, unsigned int count, const char *label)
{
	struct pollfd p[6];

	if (!count || count > 6)
		abort();
	for (unsigned int i = 0; i < count; i++)
		p[i] = (struct pollfd){ .fd = fences[i], .events = POLLIN };
	if (poll(p, count, 150) != 0) {
		errno = EPROTO;
		fail("completion before gate release");
	}
	for (unsigned int i = 0; i < count; i++)
		if (fence_status(fences[i])) {
			errno = EPROTO;
			fail("pending fence changed");
		}
	printf("%s: %u fences pending 150 ms\n", label, count);
}

static void completed_status(int fence, int expected, int alternative, const char *label)
{
	struct pollfd p = { .fd = fence, .events = POLLIN };
	int ready = poll(&p, 1, 10000);
	int actual = fence_status(fence);

	printf("%s: status=%d expected=%d poll=%d\n", label, actual, expected, ready);
	if (ready != 1 || (actual != expected && (!alternative || actual != alternative))) {
		errno = EPROTO;
		fail("completion status");
	}
}

static void completed(int fence, int expected, const char *label)
{
	completed_status(fence, expected, 0, label);
}

static void prepare(struct buffer b[5], uint8_t expected[5][BO_SIZE])
{
	u32 words[LOONGGPU_XDMA_PACKET_DW];

	for (unsigned int i = 0; i < BO_SIZE; i++) {
		expected[0][i] = (i * 13 + (i >> 8) * 7 + (i / PAGE_BYTES) * 19 + 29) & 255;
		expected[3][i] = (i * 3 + (i >> 7) * 11 + (i / PAGE_BYTES) * 41 + 137) & 255;
	}
	memset(expected[1], 0x5a, BO_SIZE);
	memset(expected[2], 0xc3, BO_SIZE);
	memset(expected[4], 0x6b, BO_SIZE);
	if (loonggpu_xdma_encode_copy(words, LOONGGPU_XDMA_PACKET_DW,
				      SRC_VA, DST_VA, BO_SIZE) != LOONGGPU_XDMA_PACKET_DW)
		abort();
	memcpy(expected[2], words, sizeof(words));
	for (unsigned int i = 0; i < 5; i++)
		memcpy(b[i].map, expected[i], BO_SIZE);
}

static void snapshot(int dir, struct buffer b[5], uint8_t expected[5][BO_SIZE],
		     const char *tag)
{
	for (unsigned int i = 0; i < 5; i++) {
		char name[80];

		snprintf(name, sizeof(name), "%s-%s.bin", names[i], tag);
		dump(dir, name, b[i].map, BO_SIZE);
		if (compare(name, b[i].map, expected[i])) {
			errno = EIO;
			fail("complete BO oracle");
		}
	}
}

static void snapshot_pt(int dir, const char *tag)
{
	char bytes[65536], name[80];
	int fd = open("/sys/kernel/debug/dri/0000:00:06.0/loonggpu/pt", O_RDONLY);
	size_t count = 0;
	ssize_t n;

	if (fd < 0)
		fail("open PT diagnostics");
	while ((n = read(fd, bytes + count, sizeof(bytes) - count)) > 0) {
		count += n;
		if (count == sizeof(bytes)) {
			errno = EOVERFLOW;
			fail("PT diagnostics too large");
		}
	}
	if (n < 0)
		fail("read PT diagnostics");
	close(fd);
	snprintf(name, sizeof(name), "pt-%s.txt", tag);
	dump(dir, name, bytes, count);
}

static unsigned int make_ops(struct drm_loonggpu_vm_bind_op ops[4], struct buffer b[5],
			     unsigned int stage)
{
	memset(ops, 0, 4 * sizeof(*ops));
	/* Same 32 MiB leaf: add an unused mapping, remove it, then remove users. */
	if (stage >= 3) {
		unsigned int count = stage == 3 ? 4 : stage == 4 ? 1 : 3;

		if (stage > 5)
			abort();
		for (unsigned int i = 0; i < count; i++) {
			unsigned int slot = stage == 4 ? 3 : i;

			ops[i].addr = b[slot].va;
			ops[i].range = BO_SIZE;
			ops[i].op = stage == 3 ? DRM_LOONGGPU_VM_BIND_OP_MAP :
				DRM_LOONGGPU_VM_BIND_OP_UNMAP;
			if (stage == 3) {
				ops[i].bo_handle = b[slot].handle;
				ops[i].flags = DRM_LOONGGPU_VM_BIND_READ |
					(slot == 1 ? DRM_LOONGGPU_VM_BIND_WRITE : 0) |
					(slot == 2 ? DRM_LOONGGPU_VM_BIND_EXEC : 0);
			}
		}
		return count;
	}
	unsigned int count = stage == 0 ? 3 : stage == 1 ? 2 : 4;

	for (unsigned int i = 0; i < count; i++) {
		unsigned int slot = stage == 2 ? i % 2 : i;
		unsigned int bo = stage == 1 ? (slot ? 4 : 3) : slot;

		ops[i].addr = b[slot].va;
		ops[i].range = BO_SIZE;
		ops[i].op = stage == 1 ? DRM_LOONGGPU_VM_BIND_OP_REPLACE :
			(stage == 2 && i < 2) ? DRM_LOONGGPU_VM_BIND_OP_UNMAP :
			DRM_LOONGGPU_VM_BIND_OP_MAP;
		if (ops[i].op == DRM_LOONGGPU_VM_BIND_OP_UNMAP)
			continue;
		ops[i].bo_handle = b[bo].handle;
		ops[i].flags = DRM_LOONGGPU_VM_BIND_READ |
			(slot == 1 ? DRM_LOONGGPU_VM_BIND_WRITE : 0) |
			(slot == 2 ? DRM_LOONGGPU_VM_BIND_EXEC : 0);
	}
	return count;
}

static int bind_submit(int fd, uint32_t vm, struct buffer b[5], unsigned int stage,
		       uint32_t input, uint32_t output)
{
	struct drm_loonggpu_vm_bind_op ops[4];
	struct drm_loonggpu_vm_bind bind = { .vm_id = vm, .ops = (uintptr_t)ops,
		.flags = DRM_LOONGGPU_VM_BIND_ASYNC,
		.op_count = make_ops(ops, b, stage), .in_syncobjs = (uintptr_t)&input,
		.in_syncobj_count = !!input, .out_syncobjs = (uintptr_t)&output,
		.out_syncobj_count = 1 };
	int64_t start = now_ms();

	call(fd, DRM_IOCTL_LOONGGPU_VM_BIND, &bind, "asynchronous VM_BIND");
	int64_t elapsed = now_ms() - start;

	submitted = true;
	printf("bind stage=%u returned in %" PRId64 " ms\n", stage, elapsed);
	if (elapsed >= 1000) {
		errno = ETIMEDOUT;
		fail("bind did not return promptly");
	}
	return export_fence(fd, output);
}

static int exec_submit(int fd, uint32_t queue, uint32_t input, uint32_t output)
{
	struct drm_loonggpu_exec_ib ib = { .addr = IB_VA, .size_dw = LOONGGPU_XDMA_PACKET_DW };
	struct drm_loonggpu_exec exec = { .queue_id = queue, .ibs = (uintptr_t)&ib,
		.ib_count = 1, .in_syncobjs = (uintptr_t)&input, .in_syncobj_count = !!input,
		.out_syncobjs = (uintptr_t)&output, .out_syncobj_count = 1 };
	int64_t start = now_ms();

	call(fd, DRM_IOCTL_LOONGGPU_EXEC, &exec, "logical-view EXEC");
	int64_t elapsed = now_ms() - start;

	submitted = true;
	printf("EXEC returned in %" PRId64 " ms\n", elapsed);
	if (elapsed >= 1000) {
		errno = ETIMEDOUT;
		fail("EXEC blocked on pending bind");
	}
	return export_fence(fd, output);
}

static void check_vmid_pool(const char *node)
{
	struct drm_loonggpu_vm_create vms[7] = {0};
	int fd = open(node, O_RDWR | O_CLOEXEC);

	if (fd < 0)
		fail("reopen after close");
	for (unsigned int i = 0; i < 7; i++)
		call(fd, DRM_IOCTL_LOONGGPU_VM_CREATE, &vms[i], "post-close VM_CREATE");
	for (unsigned int i = 0; i < 7; i++) {
		struct drm_loonggpu_vm_destroy d = { .vm_id = vms[i].vm_id };

		call(fd, DRM_IOCTL_LOONGGPU_VM_DESTROY, &d, "post-close VM_DESTROY");
	}
	close(fd);
	puts("seven logical VMs created and destroyed after cancellation");
}

int main(int argc, char **argv)
{
	struct drm_loonggpu_vm_create vm = {0};
	struct drm_loonggpu_queue_create queue = { .type = DRM_LOONGGPU_QUEUE_XDMA };
	struct buffer b[5] = {
		{.va = SRC_VA}, {.va = DST_VA}, {.va = IB_VA}, {.va = 0x20300000}, {0},
	};
	_Alignas(uint32_t) uint8_t expected[5][BO_SIZE];
	uint32_t sync[SYNC_COUNT];
	struct gate gate[2];
	int outputs[6], count = 0, fd, dir;
	unsigned int mode, gate_count;

	setvbuf(stdout, NULL, _IONBF, 0);
	for (mode = 0; argc == 4 && mode < sizeof(cases) / sizeof(cases[0]); mode++)
		if (!strcmp(argv[2], cases[mode]))
			break;
	if (argc != 4 || mode == sizeof(cases) / sizeof(cases[0]))
		return 2;
	alarm(25);
	fd = open(argv[1], O_RDWR | O_CLOEXEC);
	dir = open(argv[3], O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd < 0 || dir < 0)
		fail("open device/artifacts");
	uint64_t needed = DRM_LOONGGPU_FEATURE_VM_BIND | DRM_LOONGGPU_FEATURE_XDMA_QUEUE |
		DRM_LOONGGPU_FEATURE_ASYNC_BIND;

	if ((query(fd, DRM_LOONGGPU_PARAM_FEATURES) & needed) != needed ||
	    query(fd, DRM_LOONGGPU_PARAM_FAMILY) != 1 ||
	    query(fd, DRM_LOONGGPU_PARAM_GPU_PAGE_SIZE) != PAGE_BYTES)
		fail("requires LG200/16KiB/XDMA");
	call(fd, DRM_IOCTL_LOONGGPU_VM_CREATE, &vm, "VM_CREATE");
	if (vm.va_gpu_base || vm.va_size < IB_VA + BO_SIZE)
		fail("requires client page tables");
	queue.vm_id = vm.vm_id;
	call(fd, DRM_IOCTL_LOONGGPU_QUEUE_CREATE, &queue, "QUEUE_CREATE");
	for (unsigned int i = 0; i < SYNC_COUNT; i++)
		sync[i] = sync_create(fd);
	/* The first producer holds the old EXEC. A distinct second producer
	 * preserves the intermediate view after that EXEC completes: it gates
	 * REPLACE itself or the middle EXEC, according to the case. */
	gate_count = (mode == ORDERED_REPLACE || mode == QUEUED_UNMAP_MAP ||
		      mode == RECLAIM_PIPELINE) ? 2 : 1;
	for (unsigned int i = 0; i < gate_count; i++)
		gate[i] = gate_start(fd, sync[INPUT0 + i]);
	for (unsigned int i = 0; i < 5; i++)
		create_buffer(fd, &b[i]);
	prepare(b, expected);
	snapshot(dir, b, expected, "before");
	snapshot_pt(dir, "before");
	if (mode == PENDING_MAP || mode == LATE_BIND_ERROR) {
		bind_buffers(fd, vm.vm_id, b, sync[MAP], false);
		outputs[count++] = exec_submit(fd, queue.queue_id, sync[INPUT0],
					       sync[EXEC0]);
		outputs[count++] = bind_submit(fd, vm.vm_id, b, 1, 0, sync[BIND0]);
	} else if (mode == RECLAIM_PIPELINE) {
		int initial = bind_submit(fd, vm.vm_id, b, 3, 0, sync[MAP]);

		completed(initial, 1, "initial four mappings");
		close(initial);
		outputs[count++] = exec_submit(fd, queue.queue_id, sync[INPUT0],
					       sync[EXEC1]);
		outputs[count++] = bind_submit(fd, vm.vm_id, b, 4, 0, sync[BIND0]);
		outputs[count++] = exec_submit(fd, queue.queue_id, sync[INPUT1], sync[EXEC0]);
		outputs[count++] = bind_submit(fd, vm.vm_id, b, 5, 0, sync[BIND1]);
	} else {
		bind_buffers(fd, vm.vm_id, b, sync[MAP], false);
		if (mode == ORDERED_REPLACE || mode == QUEUED_UNMAP_MAP)
			outputs[count++] = exec_submit(fd, queue.queue_id,
						       sync[INPUT0], sync[EXEC0]);
		if (mode != CLOSE_BIND)
			outputs[count++] = bind_submit(fd, vm.vm_id, b, 1,
				mode == ORDERED_REPLACE ? sync[INPUT1] : 0, sync[BIND0]);
		if (mode != CLOSE_BIND)
			outputs[count++] = exec_submit(fd, queue.queue_id,
				mode == QUEUED_UNMAP_MAP ? sync[INPUT1] : 0,
				mode == ORDERED_REPLACE ? sync[EXEC1] : sync[EXEC0]);
		if (mode == QUEUED_UNMAP_MAP) {
			outputs[count++] = bind_submit(fd, vm.vm_id, b, 2, 0, sync[BIND1]);
			outputs[count++] = exec_submit(fd, queue.queue_id, 0, sync[EXEC1]);
		} else if (mode == CLOSE_BIND) {
			outputs[count++] = exec_submit(fd, queue.queue_id, sync[INPUT0], sync[EXEC0]);
			outputs[count++] = bind_submit(fd, vm.vm_id, b, 1, 0, sync[BIND0]);
		}
	}
	pending(outputs, count, "all outputs");
	for (unsigned int i = 0; i < gate_count; i++)
		if (fence_status(gate[i].fence))
			fail("input unexpectedly signaled");
	snapshot(dir, b, expected, "pending");
	snapshot_pt(dir, "pending");
	if (mode == CLOSE_BIND) {
		for (unsigned int i = 0; i < 5; i++)
			if (munmap(b[i].map, BO_SIZE))
				fail("close munmap");
		int64_t start = now_ms();

		if (close(fd))
			fail("DRM close");
		int64_t elapsed = now_ms() - start;

		printf("DRM close returned in %" PRId64 " ms\n", elapsed);
		if (elapsed >= 1000) {
			errno = ETIMEDOUT;
			fail("close waited for unresolved internal dependency");
		}
		/* Bind cancellation can retire before the queued EXEC's external
		 * producer. Scheduler kill work keeps that dependency alive until
		 * it completes; waiting for EXEC here would deadlock the test's gate. */
		completed(outputs[1], -ECANCELED, "cancelled VM_BIND");
		int exec_status = fence_status(outputs[0]);

		if (exec_status && exec_status != -ESRCH && exec_status != -ECANCELED) {
			errno = EPROTO;
			fail("closed EXEC status before producer release");
		}
		printf("closed EXEC before producer release: status=%d\n", exec_status);
		if (fence_status(gate[0].fence))
			fail("close signaled external producer");
		puts("closed input still pending; releasing producer");
		gate_finish(&gate[0], 'g');
		/* Core entity kill reports ESRCH; already-relayed cancellation may
		 * instead report ECANCELED. Neither authorizes dropping dependencies. */
		completed_status(outputs[0], -ESRCH, -ECANCELED, "cancelled EXEC");
		check_vmid_pool(argv[1]);
		snapshot_pt(dir, "after-close");
	} else {
		gate_finish(&gate[0], mode == LATE_BIND_ERROR ? 'e' : 'g');
		if (mode == ORDERED_REPLACE) {
			completed(outputs[0], 1, "old EXEC");
			pending(outputs + 1, 2, "new view still gated");
			memcpy(expected[1], expected[0], BO_SIZE);
			snapshot(dir, b, expected, "after-first");
			snapshot_pt(dir, "after-first");
		} else if (mode == QUEUED_UNMAP_MAP || mode == RECLAIM_PIPELINE) {
			completed(outputs[0], 1, "old EXEC");
			completed(outputs[1], 1, "first mapping update");
			pending(outputs + 2, count - 2, "middle EXEC and later view gated");
			memcpy(expected[1], expected[0], BO_SIZE);
			snapshot(dir, b, expected, "after-first");
			snapshot_pt(dir, "after-first");
		}
		if (gate_count == 2) {
			if (fence_status(gate[1].fence))
				fail("second producer released before intermediate observation");
			puts("intermediate observation complete; releasing second producer");
			gate_finish(&gate[1], 'g');
		}
		for (int i = 0; i < count; i++)
			completed(outputs[i], mode == LATE_BIND_ERROR ? -ENOENT : 1, "output");
		if (mode == PENDING_MAP || mode == ORDERED_REPLACE ||
		    mode == QUEUED_UNMAP_MAP || mode == RECLAIM_PIPELINE)
			memcpy(expected[1], expected[0], BO_SIZE);
		if (mode == ORDERED_REPLACE || mode == QUEUED_UNMAP_MAP)
			memcpy(expected[4], expected[3], BO_SIZE);
		snapshot(dir, b, expected, "actual");
		snapshot_pt(dir, "actual");
		if (mode == RECLAIM_PIPELINE) {
			/* Recreate a freed leaf and require the same known copy to work. */
			bind_buffers(fd, vm.vm_id, b, sync[MAP], false);
			memset(b[1].map, 0x57, BO_SIZE);
			int copy = exec_submit(fd, queue.queue_id, 0, sync[EXEC1]);

			completed(copy, 1, "copy through recreated leaf");
			close(copy);
			snapshot(dir, b, expected, "recreated");
			snapshot_pt(dir, "recreated");
		}
		if (mode != LATE_BIND_ERROR)
			bind_buffers(fd, vm.vm_id, b, sync[MAP], true);
		struct drm_loonggpu_queue_destroy qd = { .queue_id = queue.queue_id };
		struct drm_loonggpu_vm_destroy vd = { .vm_id = vm.vm_id };

		call(fd, DRM_IOCTL_LOONGGPU_QUEUE_DESTROY, &qd, "QUEUE_DESTROY");
		call(fd, DRM_IOCTL_LOONGGPU_VM_DESTROY, &vd, "VM_DESTROY");
		for (unsigned int i = 0; i < SYNC_COUNT; i++) {
			struct drm_syncobj_destroy sd = { .handle = sync[i] };

			call(fd, DRM_IOCTL_SYNCOBJ_DESTROY, &sd, "SYNCOBJ_DESTROY");
		}
		for (unsigned int i = 0; i < 5; i++) {
			struct drm_gem_close gc = { .handle = b[i].handle };

			if (munmap(b[i].map, BO_SIZE))
				fail("munmap");
			call(fd, DRM_IOCTL_GEM_CLOSE, &gc, "GEM_CLOSE");
		}
		close(fd);
	}
	for (int i = 0; i < count; i++)
		close(outputs[i]);
	for (unsigned int i = 0; i < gate_count; i++)
		close(gate[i].fence);
	close(dir);
	alarm(0);
	printf("PASS: %s ordered mapping, readback and retirement\n", cases[mode]);
	return 0;
}
