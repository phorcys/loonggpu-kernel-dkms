// SPDX-License-Identifier: MIT
/* Exercise both allocation policies under every native-compute gate. */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <pthread.h>

#define LOONGGPU_FAMILY_LG200 1
#define LOONGGPU_GART_WINDOW (256u << 20)
#define DECLARE_BITMAP(name, n) unsigned int name[1]
#define bitmap_zero(b, n) (*(b) = 0)
#define set_bit(i, b) (*(b) |= 1u << (i))
#define clear_bit(i, b) (*(b) &= ~(1u << (i)))
#define test_bit(i, b) (*(b) & (1u << (i)))
typedef int atomic_t;
struct mutex { pthread_mutex_t m; };
#define mutex_init(l) pthread_mutex_init(&(l)->m, NULL)
#define mutex_lock(l) pthread_mutex_lock(&(l)->m)
#define mutex_unlock(l) pthread_mutex_unlock(&(l)->m)
#define mutex_destroy(l) pthread_mutex_destroy(&(l)->m)
struct chip { bool mq_software_doorbell; };
struct loonggpu_device { const struct chip *chip; };
static bool loonggpu_enable_cpipe, loonggpu_skip_ih, private_vm;
static unsigned int loonggpu_vm_gtt_end(void)
{
	return private_vm ? LOONGGPU_GART_WINDOW : 0;
}
static int find_first_zero_bit(unsigned int *bits, unsigned int n)
{
	unsigned int i;

	for (i = 0; i < n && test_bit(i, bits); i++) {}
	return i;
}
#include "production.inc"

int main(void)
{
	for (unsigned int config = 0; config < 32; config++) {
		const struct chip chip = { .mq_software_doorbell = config & 1 };
		struct loonggpu_device dev = { .chip = &chip };
		struct loonggpu_vmid_mgr mgr = { .rotate = !!(config & 16) };
		unsigned int limit = (config & 15) == 11 ? 4 : 8;

		loonggpu_enable_cpipe = config & 2;
		loonggpu_skip_ih = config & 4;
		private_vm = config & 8;
		loonggpu_vmid_mgr_init(&mgr, loonggpu_native_compute_configured(&dev));
		assert(mgr.host_limit == limit);
		for (unsigned int i = 1; i < limit; i++)
			assert(loonggpu_vmid_alloc(&mgr) == (int)i);
		loonggpu_vmid_free(&mgr, 0);
		loonggpu_vmid_free(&mgr, limit);
		assert(loonggpu_vmid_alloc(&mgr) == -ENOSPC);
		for (unsigned int i = 1; i < limit; i++)
			loonggpu_vmid_free(&mgr, i);
		for (unsigned int i = 0; i < 32; i++) {
			int id = loonggpu_vmid_alloc(&mgr);
			assert(id == (int)(mgr.rotate ? 1 + i % (limit - 1) : 1));
			loonggpu_vmid_free(&mgr, id);
		}
		loonggpu_vmid_mgr_fini(&mgr);
	}
	puts("PASS: VMID reservation, exhaustion and reuse across 32 configurations");
}
