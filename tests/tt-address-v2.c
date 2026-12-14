// SPDX-License-Identifier: MIT
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

typedef uint64_t u64;
#define LOONGGPU_PAGE_SIZE 16384
#define PAGE_SHIFT 14
#define LOONGGPU_VRAM_WINDOW (1ULL << 48)
#define TTM_PL_TT 1
#define TTM_PL_VRAM 2
struct ttm_resource { unsigned int mem_type, start; };
struct ttm_tt { bool populated; u64 *dma_address; unsigned int num_pages; };
struct loonggpu_bo {
	u64 size;
	struct { struct ttm_resource *resource; struct ttm_tt *ttm; } tbo;
};
#define ttm_tt_is_populated(tt) ((tt)->populated)
#include "production.inc"

int main(void)
{
	u64 dma[] = { 0x4000, (1ULL << 40) - LOONGGPU_PAGE_SIZE }, addr;
	struct ttm_resource res = { TTM_PL_TT, 0 };
	struct ttm_tt tt = { true, dma, 2 };
	struct loonggpu_bo bo = { 32768, { &res, &tt } };

	assert(!loonggpu_vm_pte_address(&bo, 16384, &addr) && addr == dma[1]);
	assert(loonggpu_vm_pte_address(&bo, 32768, &addr) == -EINVAL);
	assert(loonggpu_vm_pte_address(&bo, 1, &addr) == -EINVAL);
	tt.num_pages = 1;
	assert(loonggpu_vm_pte_address(&bo, 16384, &addr) == -EINVAL);
	tt.populated = false;
	assert(loonggpu_vm_pte_address(&bo, 0, &addr) == -EINVAL);
	tt.populated = true;
	tt.dma_address = NULL;
	assert(loonggpu_vm_pte_address(&bo, 0, &addr) == -EINVAL);
	res.mem_type = TTM_PL_VRAM;
	assert(!loonggpu_vm_pte_address(&bo, 0, &addr) && addr == LOONGGPU_VRAM_WINDOW);
	puts("PASS: populated DMA array required for TT, separate VRAM window");
}
