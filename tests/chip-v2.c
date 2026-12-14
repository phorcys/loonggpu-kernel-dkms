// SPDX-License-Identifier: MIT
#include <assert.h>
#include <errno.h>
#include <stdint.h>
typedef uint32_t u32;
#define BIT(n) (1U << (n))
#include "production.inc"

int main(void)
{
	assert(!loonggpu_check_hwinf(0x20200));
	assert(!loonggpu_check_hwinf(0x200));
	assert(loonggpu_check_hwinf(0x20211) == -ENODEV);
	assert(loonggpu_check_hwinf(0x210) == -ENODEV);
	assert(loonggpu_check_hwinf(0) == -ENODEV);
	assert(loonggpu_check_hwinf(UINT32_MAX) == -ENODEV);
	assert(loonggpu_mmuen_value(-1) == 1);
	assert(loonggpu_mmuen_value(0) == 1);
	assert(loonggpu_mmuen_value(1) == 0x7fff0001);
	return 0;
}
