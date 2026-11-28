// SPDX-License-Identifier: MIT
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

typedef uint32_t u32;
typedef uint64_t u64;
enum { LOONGGPU_RING_GPIPE, LOONGGPU_RING_CPIPE, LOONGGPU_RING_BPIPE, LOONGGPU_RING_XDMA };
struct loonggpu_device { struct { void *dev; } drm; unsigned char mmio[256]; };
struct fake_tt { void **pages; };
struct fake_bo { struct { struct fake_tt *ttm; } tbo; };
struct loonggpu_ring {
	struct loonggpu_device *adev;
	struct fake_bo *bo;
	u64 gpu_addr, wb_gpu_addr;
	u32 type, wptr, rptr, size_dw, *ring;
	int emit_lock;
	bool ready, bound;
};
static bool loonggpu_bgq_phys, loonggpu_ring_zero_before_bind;
static bool loonggpu_fence_vmid0 = true;
#define LOONGGPU_ICMD32(m, s) ((m) | ((s) << 8))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define LOONGGPU_SCMD32_OP_VM_BIND 0x84
#define LOONGGPU_SCMD32_OP_VMID 0x0f
#define LOONGGPU_SCMD32_OP_IB 0x80
#define LOONGGPU_SCMD32_OP_WB32 0x10
#define LOONGGPU_SCMD32_OP_DBAR 0x16
#define LOONGGPU_SCMD32_OP_INTR 0x14
#define LOONGGPU_SCMD32(op, arg) ((op) | ((arg) << 8))
#define LOONGGPU_MOP_SYNC 5
#define LOONGGPU_SOP_SYNC_CSYNC 3
#define lower_32_bits(x) ((u32)(x))
#define upper_32_bits(x) ((u32)((u64)(x) >> 32))
#define page_to_phys(x) ((u64)(uintptr_t)(x))
#define dev_info(...) ((void)0)
#define dev_warn(...) ((void)0)
#define mdelay(x) ((void)(x))
static u32 fail_cmd, commands[16], args_lo[16], args_hi[16], ncommands;
static u32 writes;
static void mutex_lock(int *lock) { assert(!*lock); ++*lock; }
static void mutex_unlock(int *lock) { assert(*lock == 1); --*lock; }
static void writel(u32 value, void *p)
{
	writes++;
	memcpy(p, &value, 4);
}
static u64 loonggpu_cmd_exec(struct loonggpu_device *adev, u32 cmd, u32 a, u32 b)
{
	assert(ncommands < ARRAY_SIZE(commands));
	args_lo[ncommands] = a;
	args_hi[ncommands] = b;
	commands[ncommands++] = cmd;
	return cmd == fail_cmd ? ~0ULL : 0;
}
static u32 emitted[7], emit_count, emitted_dw;
static int loonggpu_ring_emit(struct loonggpu_ring *ring, const u32 *words, u32 count)
{
	assert(count <= ARRAY_SIZE(emitted));
	emitted_dw = count;
	memcpy(emitted, words, count * sizeof(u32));
	emit_count++;
	return 0;
}
/* PRODUCTION */

static void trace_reset(u32 fail)
{
	fail_cmd = fail;
	ncommands = writes = 0;
}

static void queue_sentinel(struct loonggpu_ring *ring)
{
	memset(ring->ring, 0xa5, ring->size_dw * sizeof(u32));
	ring->wptr = 31;
	ring->rptr = 19;
}

static void queue_unchanged(struct loonggpu_ring *ring)
{
	assert(!writes && ring->wptr == 31 && ring->rptr == 19);
	for (u32 i = 0; i < ring->size_dw; i++)
		assert(ring->ring[i] == 0xa5a5a5a5);
}

static void lifecycle(struct loonggpu_ring *ring, u64 addr)
{
	u32 bind = loonggpu_ring_bind_cmd(ring);
	u32 unbind = loonggpu_ring_unbind_cmd(ring);
	u32 size = loonggpu_ring_size_cmd(ring);
	u32 sync = LOONGGPU_ICMD32(LOONGGPU_MOP_SYNC, LOONGGPU_SOP_SYNC_CSYNC);

	trace_reset(0);
	ring->ready = ring->bound = false;
	assert(!loonggpu_ring_enable(ring));
	assert(ring->ready && ring->bound && ncommands == 4);
	assert(commands[0] == sync && args_lo[0] == 1 && args_hi[0] == ~1u);
	assert(commands[1] == unbind && commands[2] == bind && commands[3] == size);
	assert(args_lo[1] == lower_32_bits(addr) && args_hi[1] == upper_32_bits(addr));
	assert(args_lo[2] == lower_32_bits(addr) && args_hi[2] == upper_32_bits(addr));
	assert(args_lo[3] == ring->size_dw && !args_hi[3]);

	/* A known queue cannot be overwritten after missing synchronization. */
	queue_sentinel(ring);
	trace_reset(sync);
	assert(loonggpu_ring_enable(ring) == -ETIMEDOUT);
	assert(ring->bound && !ring->ready && ncommands == 1);
	queue_unchanged(ring);
	trace_reset(unbind);
	assert(loonggpu_ring_enable(ring) == -ETIMEDOUT);
	assert(ring->bound && !ring->ready && ncommands == 2);
	queue_unchanged(ring);

	/* Failed readiness and missing unbind replies retain ownership. */
	trace_reset(unbind);
	assert(loonggpu_ring_disable(ring) == -ETIMEDOUT);
	assert(ring->bound && !ring->ready && ncommands == 1);
	assert(args_lo[0] == lower_32_bits(addr) && args_hi[0] == upper_32_bits(addr));
	trace_reset(0);
	assert(!loonggpu_ring_disable(ring));
	assert(!ring->bound && !ring->ready && ncommands == 1);
	assert(!loonggpu_ring_disable(ring) && ncommands == 1);

	/* Preserve initial unbound-queue probing, not known-binding failures. */
	trace_reset(unbind);
	assert(!loonggpu_ring_enable(ring));
	assert(ring->bound && ring->ready && ncommands == 4);
	trace_reset(0);
	assert(!loonggpu_ring_disable(ring));

	/* A bind may have taken effect even if its reply was lost. */
	trace_reset(bind);
	assert(loonggpu_ring_enable(ring) == -ETIMEDOUT);
	assert(ring->bound && !ring->ready && ncommands == 3);
	assert(!loonggpu_ring_disable(ring));
	assert(!ring->bound && ncommands == 4);

	trace_reset(size);
	assert(loonggpu_ring_enable(ring) == -ETIMEDOUT);
	assert(ring->bound && !ring->ready && ncommands == 4);
	assert(!loonggpu_ring_disable(ring) && !ring->bound);
	trace_reset(0);
}

int main(void)
{
	struct loonggpu_device dev = {0};
	struct fake_bo bo = {0};
	u32 data[512];
	struct loonggpu_ring ring = {
		.adev = &dev, .bo = &bo, .ring = data, .size_dw = 512,
		.gpu_addr = 0x10000,
	};
	const u32 ports[] = {0x18, 0x38, 0x30, 0x20};
	const u32 mops[] = {1, 3, 2, 4};
	u32 i;
	void *pages[] = {(void *)(uintptr_t)0x12345678000ULL};
	struct fake_tt tt = {.pages = pages};

	for (i = 0; i < 4; i++) {
		ring.type = i;
		assert(loonggpu_ring_wptr_reg(&ring) == ports[i]);
		assert(loonggpu_ring_rptr_reg(&ring) == ports[i] + 4);
		assert(loonggpu_ring_bind_cmd(&ring) == (0x100 | mops[i]));
		assert(loonggpu_ring_size_cmd(&ring) == (0x200 | mops[i]));
		assert(loonggpu_ring_unbind_cmd(&ring) == (0x300 | mops[i]));
		for (unsigned int phys = 0; phys < 2; phys++) {
			loonggpu_bgq_phys = phys;
			bo.tbo.ttm = &tt;
			for (unsigned int early = 0; early < 2; early++) {
				loonggpu_ring_zero_before_bind = early;
				lifecycle(&ring, phys ? page_to_phys(pages[0]) : ring.gpu_addr);
			}
		}

	}
	/* VM_BIND carries firmware engine IDs; unsupported engines emit nothing. */
	for (i = 0; i < 5; i++) {
		ring.type = i;
		emit_count = 0;
		memset(emitted, 0xa5, sizeof(emitted));
		if (i == LOONGGPU_RING_GPIPE || i == LOONGGPU_RING_BPIPE ||
		    i == LOONGGPU_RING_XDMA) {
			assert(!loonggpu_ring_emit_vm_bind(&ring, 3, 0x1234));
			assert(emit_count == 1 && emitted[0] == 0x84);
			assert(emitted[1] == (i == LOONGGPU_RING_GPIPE ? 0u :
					       i == LOONGGPU_RING_BPIPE ? 1u : 4u));
			assert(emitted[2] == 3 && emitted[3] == 0x1234);
		} else {
			assert(loonggpu_ring_emit_vm_bind(&ring, 3, 0x1234) == -EOPNOTSUPP);
			assert(!emit_count && emitted[0] == 0xa5a5a5a5);
		}
	}
	for (i = 0; i < 4; i++) {
		const u32 xdma_ib[] = {0x80, 0x45678000, 0x12, 0x03000010};
		const u32 xdma_fence[] = {0x10, 0x87654000, 0x23, 0x76543210, 0x14};
		const u32 pipe_ib[] = {0x30f, 0x80, 0x45678000, 0x12, 0x03000010};
		const u32 pipe_fence[] = {0xf, 0x10, 0x87654000, 0x23,
			0x76543210, 0x16, 0x14};
		bool xdma = i == LOONGGPU_RING_XDMA;

		ring.type = i;
		ring.wb_gpu_addr = 0x2387654000ULL;
		assert(!loonggpu_ring_emit_ib(&ring, 0x1245678000ULL, 16, 3));
		assert(emitted_dw == (xdma ? 4 : 5));
		assert(!memcmp(emitted, xdma ? xdma_ib : pipe_ib, emitted_dw * sizeof(u32)));
		assert(!loonggpu_ring_emit_fence(&ring, 0x76543210));
		assert(emitted_dw == (xdma ? 5 : 7));
		assert(!memcmp(emitted, xdma ? xdma_fence : pipe_fence,
			       emitted_dw * sizeof(u32)));
	}
	puts("PASS: XDMA vendor IB/fence packets have no GPIPE VMID or DBAR prefix/suffix");
	ring.type = LOONGGPU_RING_BPIPE;
	puts("PASS: firmware VM_BIND IDs, CPIPE/unknown rejection without emission");
	assert(!strcmp(loonggpu_ring_name(&ring), "bpipe"));
	puts("PASS: four rings, two address/pointer modes; errors retain ownership");
	return 0;
}
