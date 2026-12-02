// SPDX-License-Identifier: MIT
/* Eight live logical VMs, identical VAs, private BOs, one bounded producer. */
#pragma push_macro("main")
#undef main
#define main loonggpu_async_runner_main
#include "loonggpu-bind-async.c"
#undef main
#pragma pop_macro("main")

#define CLIENTS 8
struct client {
	int fd;
	struct drm_loonggpu_vm_create vm;
	struct drm_loonggpu_queue_create queue;
	struct buffer b[5];
	uint32_t map, output;
	_Alignas(uint32_t) uint8_t expected[5][BO_SIZE];
};
static struct client clients[CLIENTS];

static void client_images(struct client *c, unsigned int slot, unsigned int epoch)
{
	prepare(c->b, c->expected);
	/* Distinct data behind identical virtual addresses detects wrong VM reuse. */
	for (unsigned int i = 0; i < BO_SIZE; i++)
		c->expected[0][i] ^= (slot + epoch * CLIENTS) * 17;
	memcpy(c->b[0].map, c->expected[0], BO_SIZE);
}

static void client_create(struct client *c, const char *node, unsigned int slot,
			  unsigned int epoch)
{
	if (c->fd < 0)
		c->fd = open(node, O_RDWR | O_CLOEXEC);
	if (c->fd < 0)
		fail("open client");
	call(c->fd, DRM_IOCTL_LOONGGPU_VM_CREATE, &c->vm, "capacity VM_CREATE");
	if (c->vm.va_gpu_base || c->vm.va_size < IB_VA + BO_SIZE)
		fail("requires client page tables");
	c->queue = (struct drm_loonggpu_queue_create){
		.type = DRM_LOONGGPU_QUEUE_XDMA, .vm_id = c->vm.vm_id };
	call(c->fd, DRM_IOCTL_LOONGGPU_QUEUE_CREATE, &c->queue, "capacity QUEUE_CREATE");
	c->map = sync_create(c->fd);
	c->output = sync_create(c->fd);
	c->b[0].va = SRC_VA;
	c->b[1].va = DST_VA;
	c->b[2].va = IB_VA;
	for (unsigned int i = 0; i < 5; i++)
		create_buffer(c->fd, &c->b[i]);
	client_images(c, slot, epoch);
	bind_buffers(c->fd, c->vm.vm_id, c->b, c->map, false);
	printf("client slot=%u epoch=%u mapped\n", slot, epoch);
}

static void client_snapshot(int dir, unsigned int slot, const char *stage)
{
	char tag[80];

	snprintf(tag, sizeof(tag), "client%u-%s", slot, stage);
	snapshot(dir, clients[slot].b, clients[slot].expected, tag);
}

static void client_copy(int dir, unsigned int slot, const char *stage)
{
	struct client *c = &clients[slot];
	int fence;

	memset(c->b[1].map, 0x57, BO_SIZE);
	fence = exec_submit(c->fd, c->queue.queue_id, 0, c->output);
	completed(fence, 1, "independent client copy");
	close(fence);
	memcpy(c->expected[1], c->expected[0], BO_SIZE);
	client_snapshot(dir, slot, stage);
	printf("client slot=%u stage=%s completed\n", slot, stage);
}

static void client_destroy(struct client *c)
{
	struct drm_loonggpu_queue_destroy q = { .queue_id = c->queue.queue_id };
	struct drm_loonggpu_vm_destroy v = { .vm_id = c->vm.vm_id };

	bind_buffers(c->fd, c->vm.vm_id, c->b, c->map, true);
	call(c->fd, DRM_IOCTL_LOONGGPU_QUEUE_DESTROY, &q, "capacity QUEUE_DESTROY");
	call(c->fd, DRM_IOCTL_LOONGGPU_VM_DESTROY, &v, "capacity VM_DESTROY");
	for (unsigned int i = 0; i < 5; i++) {
		struct drm_gem_close gc = { .handle = c->b[i].handle };

		if (munmap(c->b[i].map, BO_SIZE))
			fail("capacity munmap");
		call(c->fd, DRM_IOCTL_GEM_CLOSE, &gc, "capacity GEM_CLOSE");
	}
	close(c->fd);
	memset(c, 0, sizeof(*c));
	c->fd = -1;
}

int main(int argc, char **argv)
{
	struct gate producer;
	uint32_t input;
	int dir, held;

	if (argc != 4 || strcmp(argv[2], "live-capacity"))
		return 2;
	setvbuf(stdout, NULL, _IONBF, 0);
	alarm(25);
	dir = open(argv[3], O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (dir < 0)
		fail("open artifacts");
	for (unsigned int i = 0; i < CLIENTS; i++)
		clients[i].fd = -1;
	clients[0].fd = open(argv[1], O_RDWR | O_CLOEXEC);
	if (clients[0].fd < 0)
		fail("open first client");
	uint64_t needed = DRM_LOONGGPU_FEATURE_VM_BIND | DRM_LOONGGPU_FEATURE_XDMA_QUEUE;

	if ((query(clients[0].fd, DRM_LOONGGPU_PARAM_FEATURES) & needed) != needed ||
	    query(clients[0].fd, DRM_LOONGGPU_PARAM_FAMILY) != 1 ||
	    query(clients[0].fd, DRM_LOONGGPU_PARAM_GPU_PAGE_SIZE) != PAGE_BYTES)
		fail("requires LG200/16KiB/XDMA");
	input = sync_create(clients[0].fd);
	/* Before any VMAs or other DRM files exist, avoiding inherited owners. */
	producer = gate_start(clients[0].fd, input);
	for (unsigned int i = 0; i < CLIENTS; i++) {
		client_create(&clients[i], argv[1], i, 0);
		client_snapshot(dir, i, "before");
	}
	snapshot_pt(dir, "full");
	held = exec_submit(clients[0].fd, clients[0].queue.queue_id, input, clients[0].output);
	pending(&held, 1, "held client before peers");
	for (unsigned int i = 1; i < CLIENTS; i++)
		client_copy(dir, i, "first");
	pending(&held, 1, "held client after peers");
	client_snapshot(dir, 0, "held");
	client_destroy(&clients[CLIENTS - 1]);
	printf("client slot=%u retired while slot=0 pending\n", CLIENTS - 1);
	snapshot_pt(dir, "survivors");
	client_create(&clients[CLIENTS - 1], argv[1], CLIENTS - 1, 1);
	snapshot_pt(dir, "reused");
	client_copy(dir, CLIENTS - 1, "reused");
	for (unsigned int i = 1; i < CLIENTS - 1; i++)
		client_copy(dir, i, "after-reuse");
	pending(&held, 1, "held client after reuse");
	client_snapshot(dir, 0, "after-reuse");
	if (fence_status(producer.fence))
		fail("producer released before peers and reuse complete");
	puts("independent clients and reuse complete before producer release");
	gate_finish(&producer, 'g');
	completed(held, 1, "held client final copy");
	memcpy(clients[0].expected[1], clients[0].expected[0], BO_SIZE);
	client_snapshot(dir, 0, "actual");
	close(held);
	close(producer.fence);
	for (unsigned int i = 0; i < CLIENTS; i++)
		client_destroy(&clients[i]);
	snapshot_pt(dir, "empty");
	check_vmid_pool(argv[1]);
	close(dir);
	puts("PASS: eight mapped VMs; independent progress and live VMID reuse");
	return 0;
}
