// SPDX-License-Identifier: MIT
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <limits.h>

typedef uint32_t u32;
typedef uint64_t u64;
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define BIT(x) (1u << (x))
#define lower_32_bits(x) ((u32)(x))
#define upper_32_bits(x) ((u32)((u64)(x) >> 32))
#define dev_warn_ratelimited(...) ((void)0)
#define lockdep_assert_held(p) assert(*(p))
#define is_power_of_2(x) ((x) && !((x) & ((x) - 1)))
#define barrier() ((void)0)
#define cpu_relax() ((void)0)
#define might_sleep_if(x) assert(x)
#define LOONGGPU_NUM_VMID 8
#define LOONGGPU_RING_XDMA 3
#include "constants.inc"
struct loonggpu_device { bool reset_access; };
struct loonggpu_ring {
	struct loonggpu_device *adev;
	bool ready, emit_lock;
	u32 size_dw, frame_size_dw, frame_dw, wptr, rptr, type, overflow_count;
	u32 frame[512];
	u64 wb_gpu_addr;
};
static bool loonggpu_fence_vmid0 = true;
static unsigned int reads;
static struct loonggpu_ring *active;
static void loonggpu_reset_assert_held(struct loonggpu_device *d)
{
	assert(d->reset_access);
}
static u32 loonggpu_ring_get_rptr(struct loonggpu_ring *r)
{
	assert(r == active && r->emit_lock && r->adev->reset_access);
	reads++;
	return r->rptr;
}
/* Routing is covered independently; this fixture verifies capacity, not PASID. */
static int loonggpu_ring_vm_bind_type(const struct loonggpu_ring *r) { return 0; }
#include "production.inc"

static void start(struct loonggpu_ring *r, u32 size, u32 wptr, u32 rptr, u32 staged)
{
	static struct loonggpu_device dev = {.reset_access = true};
	*r = (struct loonggpu_ring){.adev = &dev, .ready = true, .emit_lock = true,
		.size_dw = size, .frame_size_dw = size, .wptr = wptr, .rptr = rptr,
		.frame_dw = staged, .wb_gpu_addr = 0x12345678000ull};
	for (unsigned int i = 0; i < ARRAY_SIZE(r->frame); i++)
		r->frame[i] = 0xa5a5a5a5;
	active = r;
	reads = 0;
}

static void capacity_matrix(void)
{
	struct loonggpu_ring ring;
	const u32 sizes[] = {64, 128, 512};
	unsigned int cases = 0;

	for (unsigned int s = 0; s < ARRAY_SIZE(sizes); s++) {
		u32 size = sizes[s];
		const u32 counts[] = {1, 7, 10, 16, 23, 31, size / 2, size - 16, size - 1, size};
		for (u32 wptr = 0; wptr < size; wptr++) {
			for (unsigned int n = 0; n < ARRAY_SIZE(counts); n++) {
				for (u32 staged = 0; staged <= 3; staged += 3) {
					u32 need = staged + counts[n];
					/* Independent oracle: append NOPs until aligned. */
					while ((wptr + need) % 16)
						need++;
					for (int edge = -1; edge <= 1; edge++) {
						u32 free_dw = need + edge;
						if (free_dw >= size)
							free_dw = size - 1;
						u32 rptr = (wptr + free_dw + 1) % size;
						start(&ring, size, wptr, rptr, staged);
						int expected = need >= size ? -EINVAL :
							free_dw >= need ? 0 : -EAGAIN;
						assert(loonggpu_ring_check_space(&ring, counts[n]) == expected);
						assert(ring.wptr == wptr && ring.frame_dw == staged && !ring.overflow_count);
						for (unsigned int i = 0; i < ARRAY_SIZE(ring.frame); i++)
							assert(ring.frame[i] == 0xa5a5a5a5);
						if (expected == -EINVAL)
							assert(!reads);
						else
							assert(reads == 1);
						cases++;
					}
				}
			}
		}
	}
	printf("PASS: %u capacity boundaries cover alignment, every wptr, wrap, partial staging and the mandatory empty slot\n", cases);
}

static void progress_and_rejection(void)
{
	struct loonggpu_ring ring;
	start(&ring, 64, 48, 49, 0);
	assert(loonggpu_ring_check_space(&ring, 23) == -EAGAIN);
	ring.rptr = 32; /* Enough capacity, but not idle. */
	assert(!loonggpu_ring_check_space(&ring, 23));
	/* A competing producer consumed it; prior success is not a reservation
	 * once the publication lock was released. */
	ring.wptr = 16;
	assert(loonggpu_ring_check_space(&ring, 23) == -EAGAIN);
	assert(reads == 3 && !ring.frame_dw && !ring.overflow_count);
	puts("PASS: fresh capacity check observes both hardware progress and a producer consuming prior space without staging");
	for (unsigned int mode = 0; mode < 7; mode++) {
		start(&ring, 64, 0, 0, 0);
		u32 count = 1;
		int expected = -EINVAL;
		switch (mode) {
		case 0: count = 0; break;
		case 1: count = UINT_MAX; break;
		case 2: ring.frame_dw = UINT_MAX; break;
		case 3: ring.size_dw = 0; break;
		case 4: ring.size_dw = 96; break;
		case 5: ring.ready = false; expected = -ENODEV; break;
		case 6: ring.frame_size_dw = 15; break;
		}
		assert(loonggpu_ring_check_space(&ring, count) == expected);
		assert(!reads);
	}
	puts("PASS: unavailable ring, zero count, overflow and impossible staging reject before MMIO");
}

static void actual_maintenance_builders(void)
{
	struct loonggpu_ring ring;
	for (unsigned int program = 0; program < 2; program++) {
		for (unsigned int vmid0 = 0; vmid0 < 2; vmid0++) {
			for (u32 wptr = 0; wptr < 64; wptr++) {
				u32 budget = program ? LOONGGPU_VM_UPDATE_DW : LOONGGPU_VM_FLUSH_DW;
				start(&ring, 64, wptr, (wptr + 1) % 64, 0);
				loonggpu_fence_vmid0 = vmid0;
				assert(loonggpu_ring_check_space(&ring, budget) == -EAGAIN);
				ring.rptr = wptr; /* Consumer releases the old frame. */
				assert(!loonggpu_ring_check_space(&ring, budget));
				assert(!loonggpu_mmu_ring_flush(&ring, 0));
				if (program)
					assert(!loonggpu_mmu_ring_program_vmid(&ring, 1, 0x12345678000ull));
				assert(!loonggpu_ring_emit_fence(&ring, 17));
				assert(ring.frame_dw == budget - !vmid0);
				assert(!ring.overflow_count && ring.wptr == wptr);
				loonggpu_ring_undo(&ring);
				assert(!ring.frame_dw && ring.wptr == wptr);
			}
		}
	}
	puts("PASS: actual flush/VMID/fence builders fit both reserved bounds with VMID switch on/off at every alignment");
}

int main(void)
{
	capacity_matrix();
	progress_and_rejection();
	actual_maintenance_builders();
	return 0;
}
