// SPDX-License-Identifier: MIT
#include <assert.h>
#include <errno.h>
#include <stdint.h>
typedef uint32_t u32;
#include "production.inc"

int main(void)
{
	assert(!loonggpu_check_hwinf(0x20200));
	assert(!loonggpu_check_hwinf(0x200));
	assert(loonggpu_check_hwinf(0x20211) == -ENODEV);
	assert(loonggpu_check_hwinf(0x210) == -ENODEV);
	assert(loonggpu_check_hwinf(0) == -ENODEV);
	assert(loonggpu_check_hwinf(UINT32_MAX) == -ENODEV);
	return 0;
}
