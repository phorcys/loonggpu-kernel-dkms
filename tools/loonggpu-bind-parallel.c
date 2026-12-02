// SPDX-License-Identifier: MIT
/* Two independent processes/VMs share input BOs and reverse reservation order. */
#define BO_SIZE 65536
#include <signal.h>
#include <sys/wait.h>
#include <time.h>
#include "loonggpu-bpipe-smoke-common.h"
#include "loonggpu_xdma.h"

#define ALT_VA UINT64_C(0x20300000)
#define WORKERS 2
static uint64_t timestamp(void)
{
	struct timespec t;

	if (clock_gettime(CLOCK_MONOTONIC, &t))
		fail("clock");
	return (uint64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

static void release_buffers(int fd, struct buffer b[7])
{
	for (unsigned int i = 0; i < 7; i++) {
		struct drm_gem_close gc = { .handle = b[i].handle };

		if (!b[i].map)
			continue;
		if (munmap(b[i].map, BO_SIZE))
			fail("release CPU mapping");
		call(fd, DRM_IOCTL_GEM_CLOSE, &gc, "release GEM handle");
		b[i] = (struct buffer){0};
	}
}

static int import_buffers(const char *device, int inherited, struct buffer b[7],
			  int prime[7], uint32_t marker, unsigned int worker)
{
	/* Drop inherited VMAs as well: a VMA can retain the original DRM file. */
	for (unsigned int i = 0; i < 7; i++) {
		if (munmap(b[i].map, BO_SIZE))
			fail("drop inherited mapping");
		b[i] = (struct buffer){0};
	}
	close(inherited);
	int fd = open(device, O_RDWR | O_CLOEXEC);

	if (fd < 0)
		fail("independent DRM open");
	/* The exporter still owns this syncobj. A dup of its file would find it. */
	struct drm_syncobj_handle probe = { .handle = marker };

	errno = 0;
	if (ioctl(fd, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &probe) != -1 || errno != EINVAL)
		fail("independent syncobj namespace");
	printf("namespace worker=%u original_sync_rejected=EINVAL\n", worker);
	for (unsigned int i = 0; i < 7; i++) {
		if (i < 3 || i == 3 + 2 * worker || i == 4 + 2 * worker) {
			struct drm_prime_handle imp = { .fd = prime[i] };
			struct drm_loonggpu_gem_mmap map;

			call(fd, DRM_IOCTL_PRIME_FD_TO_HANDLE, &imp, "PRIME import");
			b[i].handle = imp.handle;
			map = (struct drm_loonggpu_gem_mmap){ .handle = imp.handle };
			call(fd, DRM_IOCTL_LOONGGPU_GEM_MMAP, &map, "import GEM_MMAP");
			b[i].map = mmap(NULL, BO_SIZE, PROT_READ | PROT_WRITE,
				       MAP_SHARED, fd, map.offset);
			if (b[i].map == MAP_FAILED)
				fail("import mmap");
		}
		close(prime[i]);
	}
	printf("imported worker=%u buffers=5 dma_buf_fds_closed=7 ns=%" PRIu64 "\n",
	       worker, timestamp());
	return fd;
}

static void prepare_images(uint8_t images[7][BO_SIZE])
{
	u32 words[LOONGGPU_XDMA_PACKET_DW];

	for (unsigned int i = 0; i < BO_SIZE; i++) {
		images[0][i] = (i * 13 + (i >> 8) * 7 + (i / 16384) * 19 + 29) & 255;
		images[1][i] = (i * 3 + (i >> 7) * 11 + (i / 16384) * 41 + 137) & 255;
	}
	memset(images[2], 0xc3, BO_SIZE);
	if (loonggpu_xdma_encode_copy(words, LOONGGPU_XDMA_PACKET_DW,
				      SRC_VA, DST_VA, BO_SIZE) != LOONGGPU_XDMA_PACKET_DW)
		abort();
	memcpy(images[2], words, sizeof(words));
	for (unsigned int i = 3; i < 7; i++)
		memset(images[i], 0x50 + i, BO_SIZE);
}

static unsigned int make_ops(struct drm_loonggpu_vm_bind_op ops[4],
			     struct buffer b[7], unsigned int worker,
			     unsigned int round, unsigned int stage)
{
	unsigned int source = worker ^ (round & 1), destination = 3 + 2 * worker;
	unsigned int count = stage == 1 ? 2 : 4;
	uint64_t va[4] = { SRC_VA, ALT_VA, DST_VA, IB_VA };
	unsigned int slot[4] = { source, source ^ 1, destination, 2 };

	if (worker >= WORKERS || stage > 2)
		abort();
	if (stage == 1) {
		va[1] = DST_VA;
		slot[0] = source ^ 1;
		slot[1] = destination + 1;
	}
	memset(ops, 0, 4 * sizeof(*ops));
	for (unsigned int i = 0; i < count; i++) {
		ops[i].addr = va[i];
		ops[i].range = BO_SIZE;
		ops[i].op = stage == 0 ? DRM_LOONGGPU_VM_BIND_OP_MAP :
			stage == 1 ? DRM_LOONGGPU_VM_BIND_OP_REPLACE :
			DRM_LOONGGPU_VM_BIND_OP_UNMAP;
		if (stage == 2)
			continue;
		ops[i].bo_handle = b[slot[i]].handle;
		ops[i].flags = DRM_LOONGGPU_VM_BIND_READ |
			(va[i] == DST_VA ? DRM_LOONGGPU_VM_BIND_WRITE : 0) |
			(va[i] == IB_VA ? DRM_LOONGGPU_VM_BIND_EXEC : 0);
	}
	return count;
}

static void submit_bind(int fd, uint32_t vm, struct buffer b[7], unsigned int worker,
			unsigned int round, unsigned int stage, uint32_t output)
{
	struct drm_loonggpu_vm_bind_op ops[4];
	struct drm_loonggpu_vm_bind bind = { .vm_id = vm, .ops = (uintptr_t)ops,
		.op_count = make_ops(ops, b, worker, round, stage),
		.out_syncobjs = (uintptr_t)&output, .out_syncobj_count = 1 };

	printf("begin bind worker=%u round=%u stage=%u ns=%" PRIu64 "\n",
	       worker, round, stage, timestamp());
	call(fd, DRM_IOCTL_LOONGGPU_VM_BIND, &bind, "parallel bind");
	submitted = true;
	printf("end bind worker=%u round=%u stage=%u ns=%" PRIu64 "\n",
	       worker, round, stage, timestamp());
}

static void submit_exec(int fd, uint32_t queue, unsigned int worker,
			unsigned int round, unsigned int stage, uint32_t output)
{
	struct drm_loonggpu_exec_ib ib = { .addr = IB_VA, .size_dw = LOONGGPU_XDMA_PACKET_DW };
	struct drm_loonggpu_exec exec = { .queue_id = queue, .ibs = (uintptr_t)&ib,
		.ib_count = 1, .out_syncobjs = (uintptr_t)&output, .out_syncobj_count = 1 };

	printf("begin exec worker=%u round=%u stage=%u ns=%" PRIu64 "\n",
	       worker, round, stage, timestamp());
	call(fd, DRM_IOCTL_LOONGGPU_EXEC, &exec, "parallel EXEC");
	printf("end exec worker=%u round=%u stage=%u ns=%" PRIu64 "\n",
	       worker, round, stage, timestamp());
}

static void token_send(int fd, char token)
{
	if (write(fd, &token, 1) != 1)
		fail("barrier write");
}

static void token_read(int fd, char expected)
{
	struct pollfd p = { .fd = fd, .events = POLLIN };
	char token = 0;

	if (poll(&p, 1, 10000) != 1 || read(fd, &token, 1) != 1 || token != expected) {
		errno = EPROTO;
		fail("barrier timeout or peer failure");
	}
}

static void snapshot(int dir, struct buffer b[7], uint8_t initial[7][BO_SIZE],
		     unsigned int worker, unsigned int round)
{
	unsigned int old = 3 + 2 * worker, source = worker ^ (round & 1);
	unsigned int slots[] = {0, 1, 2, old, old + 1};

	for (unsigned int i = 0; i < 5; i++) {
		unsigned int slot = slots[i];
		char name[80];
		uint8_t *expected = initial[slot < 3 ? slot : slot == old ? source : source ^ 1];

		snprintf(name, sizeof(name), "round-%02u-bo%u.bin", round, slot);
		dump(dir, name, b[slot].map, BO_SIZE);
		if (compare(name, b[slot].map, expected)) {
			errno = EIO;
			fail("parallel full BO oracle");
		}
	}
}

static void worker_run(int fd, int dir, struct buffer b[7], uint8_t initial[7][BO_SIZE],
		       unsigned int worker, unsigned int rounds, int command, int report,
		       const char *device, int prime[7], uint32_t marker)
{
	struct drm_loonggpu_vm_create vm = {0};
	struct drm_loonggpu_queue_create queue = { .type = DRM_LOONGGPU_QUEUE_XDMA };
	uint32_t sync[5];
	char name[40];

	alarm(25);
	snprintf(name, sizeof(name), "worker%u.log", worker);
	int log = openat(dir, name, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);

	if (log < 0 || dup2(log, STDOUT_FILENO) < 0 || dup2(log, STDERR_FILENO) < 0)
		fail("worker log");
	close(log);
	setvbuf(stdout, NULL, _IONBF, 0);
	printf("worker=%u pid=%d\n", worker, getpid());
	if (prime)
		fd = import_buffers(device, fd, b, prime, marker, worker);
	call(fd, DRM_IOCTL_LOONGGPU_VM_CREATE, &vm, "VM_CREATE");
	if (vm.va_gpu_base || vm.va_size < ALT_VA + BO_SIZE)
		fail("requires per-VM page tables");
	queue.vm_id = vm.vm_id;
	call(fd, DRM_IOCTL_LOONGGPU_QUEUE_CREATE, &queue, "QUEUE_CREATE");
	for (unsigned int i = 0; i < 5; i++)
		sync[i] = sync_create(fd);
	snprintf(name, sizeof(name), "worker%u", worker);
	int images = openat(dir, name, O_DIRECTORY | O_RDONLY | O_CLOEXEC);

	if (images < 0)
		fail("worker artifact directory");
	for (unsigned int round = 0; round < rounds + (prime && worker == 1); round++) {
		unsigned int old = 3 + 2 * worker;
		bool survivor = prime && worker == 1 && round == rounds;

		memset(b[old].map, 0x50 + old, BO_SIZE);
		memset(b[old + 1].map, 0x51 + old, BO_SIZE);
		if (survivor) {
			submit_bind(fd, vm.vm_id, b, worker, round, 0, sync[0]);
			sync_wait_success(fd, sync[0], "survivor map");
			printf("survivor mapped worker=1 round=%u ns=%" PRIu64 "\n",
			       round, timestamp());
		}
		token_send(report, survivor ? 's' : 'r');
		token_read(command, 'g');
		if (!survivor)
			submit_bind(fd, vm.vm_id, b, worker, round, 0, sync[0]);
		submit_exec(fd, queue.queue_id, worker, round, 0, sync[1]);
		submit_bind(fd, vm.vm_id, b, worker, round, 1, sync[2]);
		submit_exec(fd, queue.queue_id, worker, round, 1, sync[3]);
		submit_bind(fd, vm.vm_id, b, worker, round, 2, sync[4]);
		/* No host wait between publication/EXEC/unmap; the driver orders them. */
		for (unsigned int i = 0; i < 5; i++) {
			sync_wait_success(fd, sync[i], "parallel phase");
			printf("fence worker=%u round=%u phase=%u success\n", worker, round, i);
		}
		snapshot(images, b, initial, worker, round);
		printf("round=%u complete ns=%" PRIu64 "\n", round, timestamp());
	}
	if (prime && worker == 0) {
		token_send(report, 'p');
		token_read(command, 'x');
		printf("peer teardown worker=0 ns=%" PRIu64 "\n", timestamp());
	}
	struct drm_loonggpu_queue_destroy qd = { .queue_id = queue.queue_id };
	struct drm_loonggpu_vm_destroy vd = { .vm_id = vm.vm_id };

	call(fd, DRM_IOCTL_LOONGGPU_QUEUE_DESTROY, &qd, "QUEUE_DESTROY");
	call(fd, DRM_IOCTL_LOONGGPU_VM_DESTROY, &vd, "VM_DESTROY");
	for (unsigned int i = 0; i < 5; i++) {
		struct drm_syncobj_destroy sd = { .handle = sync[i] };

		call(fd, DRM_IOCTL_SYNCOBJ_DESTROY, &sd, "SYNCOBJ_DESTROY");
	}
	close(images);
	if (prime)
		release_buffers(fd, b);
	close(fd);
	puts("PASS: worker completed all rounds and explicit teardown");
	token_send(report, 'd');
	_exit(0);
}

int main(int argc, char **argv)
{
	struct buffer b[7] = {0};
	_Alignas(uint32_t) uint8_t initial[7][BO_SIZE];
	int commands[2][2], reports[2][2], fd, dir, status;
	pid_t children[2];
	unsigned int rounds = 0;
	bool independent = false;
	int prime[7];
	uint32_t marker = 0;

	setvbuf(stdout, NULL, _IONBF, 0);
	if (argc == 4) {
		independent = !strncmp(argv[2], "prime-", 6);
		if (!strcmp(argv[2], "parallel-1") || !strcmp(argv[2], "prime-1"))
			rounds = 1;
		if (!strcmp(argv[2], "parallel-4") || !strcmp(argv[2], "prime-4"))
			rounds = 4;
		if (!strcmp(argv[2], "parallel-16") || !strcmp(argv[2], "prime-16"))
			rounds = 16;
	}
	if (!rounds)
		return 2;
	alarm(30);
	fd = open(argv[1], O_RDWR | O_CLOEXEC);
	dir = open(argv[3], O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd < 0 || dir < 0)
		fail("open device/artifacts");
	uint64_t required = DRM_LOONGGPU_FEATURE_VM_BIND | DRM_LOONGGPU_FEATURE_XDMA_QUEUE;

	if ((query(fd, DRM_LOONGGPU_PARAM_FEATURES) & required) != required ||
	    query(fd, DRM_LOONGGPU_PARAM_FAMILY) != 1 ||
	    query(fd, DRM_LOONGGPU_PARAM_GPU_PAGE_SIZE) != 16384)
		fail("requires LG200/16KiB/XDMA");
	prepare_images(initial);
	for (unsigned int i = 0; i < 7; i++) {
		create_buffer(fd, &b[i]);
		memcpy(b[i].map, initial[i], BO_SIZE);
		if (independent) {
			struct drm_prime_handle exp = {
				.handle = b[i].handle, .flags = DRM_CLOEXEC | DRM_RDWR };

			call(fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &exp, "PRIME export");
			prime[i] = exp.fd;
		}
	}
	if (independent) {
		marker = sync_create(fd);
		struct drm_syncobj_handle probe = { .handle = marker };

		call(fd, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &probe, "exporter namespace control");
		close(probe.fd);
		puts("exporter sync namespace control=success");
	}
	for (unsigned int i = 0; i < WORKERS; i++)
		if (pipe(commands[i]) || pipe(reports[i]))
			fail("worker pipes");
	for (unsigned int i = 0; i < WORKERS; i++) {
		children[i] = fork();
		if (children[i] < 0)
			fail("fork worker");
		if (!children[i]) {
			for (unsigned int j = 0; j < WORKERS; j++) {
				close(commands[j][1]);
				close(reports[j][0]);
				if (i != j) {
					close(commands[j][0]);
					close(reports[j][1]);
				}
			}
			worker_run(fd, dir, b, initial, i, rounds, commands[i][0], reports[i][1],
				   argv[1], independent ? prime : NULL, marker);
		}
		printf("child worker=%u pid=%d\n", i, children[i]);
	}
	for (unsigned int i = 0; i < WORKERS; i++) {
		close(commands[i][0]);
		close(reports[i][1]);
	}
	for (unsigned int round = 0; round < rounds; round++) {
		for (unsigned int i = 0; i < WORKERS; i++)
			token_read(reports[i][0], 'r');
		if (independent && !round) {
			struct drm_syncobj_destroy sd = { .handle = marker };

			release_buffers(fd, b);
			call(fd, DRM_IOCTL_SYNCOBJ_DESTROY, &sd, "exporter sync destroy");
			for (unsigned int i = 0; i < 7; i++)
				close(prime[i]);
			close(fd);
			fd = -1;
			printf("exporter released mappings=7 handles=7 dma_buf_fds=7 ns=%" PRIu64 "\n",
			       timestamp());
		}
		for (unsigned int i = 0; i < WORKERS; i++)
			token_send(commands[i][1], 'g');
	}
	if (independent) {
		token_read(reports[0][0], 'p');
		token_read(reports[1][0], 's');
		token_send(commands[0][1], 'x');
	}
	for (unsigned int i = 0; i < WORKERS; i++) {
		token_read(reports[i][0], 'd');
		if (waitpid(children[i], &status, 0) != children[i] || !WIFEXITED(status) ||
		    WEXITSTATUS(status))
			fail("worker exit");
		if (independent && !i) {
			printf("peer exited worker=0 ns=%" PRIu64 "\n", timestamp());
			token_send(commands[1][1], 'g');
		}
		close(commands[i][1]);
		close(reports[i][0]);
	}
	struct drm_loonggpu_vm_create vms[7] = {0};
	if (independent) {
		fd = open(argv[1], O_RDWR | O_CLOEXEC);
		if (fd < 0)
			fail("VMID reclaim DRM open");
	}

	for (unsigned int i = 0; i < 7; i++)
		call(fd, DRM_IOCTL_LOONGGPU_VM_CREATE, &vms[i], "all VMIDs available");
	for (unsigned int i = 0; i < 7; i++) {
		struct drm_loonggpu_vm_destroy vd = { .vm_id = vms[i].vm_id };

		call(fd, DRM_IOCTL_LOONGGPU_VM_DESTROY, &vd, "pool VM_DESTROY");
	}
	if (!independent)
		release_buffers(fd, b);
	close(fd);
	close(dir);
	puts("PASS: two processes, independent VMs, shared inputs, all seven VMIDs reclaimed");
	return 0;
}
