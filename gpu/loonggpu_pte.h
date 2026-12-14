/* SPDX-License-Identifier: MIT */
/*
 * LG200 page-table geometry.
 *
 * Derived from spec/hardware/lg200-vm.yaml: 40-bit VA (manual ch.26), 16 KiB
 * GPU page, 8-byte PTEs, 2048 PTEs per table, three levels. The local
 * constants are checked against the generated spec as well as each other.
 *
 * Only the present bit (bit 0) has been observed on hardware; the other flag
 * bits are UNRESOLVED in the spec and must not be invented here.  The encoder
 * therefore takes @flags from the caller instead of defining them.
 */
#ifndef _LOONGGPU_PTE_H_
#define _LOONGGPU_PTE_H_

#include <linux/bits.h>
#include <linux/types.h>

#include "generated/loonggpu_spec.h"

#define LOONGGPU_VA_BITS		40
#define LOONGGPU_PAGE_SHIFT		14
#define LOONGGPU_PAGE_SIZE		(1ULL << LOONGGPU_PAGE_SHIFT)
#define LOONGGPU_PTE_INDEX_BITS	11
#define LOONGGPU_PTE_COUNT		(1u << LOONGGPU_PTE_INDEX_BITS)
#define LOONGGPU_PTE_SIZE		8
#define LOONGGPU_LEVELS		3

#define LOONGGPU_DIR2_SHIFT		LOONGGPU_PAGE_SHIFT
#define LOONGGPU_DIR1_SHIFT		(LOONGGPU_DIR2_SHIFT + LOONGGPU_PTE_INDEX_BITS)
#define LOONGGPU_DIR0_SHIFT		(LOONGGPU_DIR1_SHIFT + LOONGGPU_PTE_INDEX_BITS)
#define LOONGGPU_DIR0_BITS		(LOONGGPU_VA_BITS - LOONGGPU_DIR0_SHIFT)

/* Address bits a PTE stores: everything above the page shift, so the
 * non-RAM VRAM window in bit 48 survives the encode.  The prototype's
 * 0xFFFFFFFFFFFFF000 is the same mask at its 4 KiB page size; at 16 KiB the
 * low two address bits are also zero. */
#define LOONGGPU_PTE_ADDR_MASK	GENMASK_ULL(63, LOONGGPU_PAGE_SHIFT)

/* Present is observed; write is what the prototype programs for the same
 * UAPI flag (PTE_WRITEABLE, bit 3).  Exec and cache bits stay UNRESOLVED. */
#define LOONGGPU_PTE_VALID		BIT_ULL(0)
#define LOONGGPU_PTE_WRITEABLE		BIT_ULL(3)

#define LOONGGPU_VA_RANGE		(1ULL << LOONGGPU_VA_BITS)
#define LOONGGPU_LOW_VA_RANGE	(1ULL << 32)

/* Compare independent software geometry with the shared generated input. */
_Static_assert(LOONGGPU_VA_BITS == LOONGGPU_SPEC_VM_VA_BITS,
	       "spec VM_VA_BITS");
_Static_assert(LOONGGPU_PAGE_SHIFT == LOONGGPU_SPEC_VM_GPU_PAGE_SHIFT,
	       "spec VM_GPU_PAGE_SHIFT");
_Static_assert(LOONGGPU_PAGE_SIZE == LOONGGPU_SPEC_VM_GPU_PAGE_SIZE,
	       "spec VM_GPU_PAGE_SIZE");
_Static_assert(LOONGGPU_PTE_INDEX_BITS == LOONGGPU_SPEC_VM_PTE_INDEX_BITS,
	       "spec VM_PTE_INDEX_BITS");
_Static_assert(LOONGGPU_PTE_SIZE == LOONGGPU_SPEC_VM_PTE_SIZE_BYTES,
	       "spec VM_PTE_SIZE_BYTES");
_Static_assert(LOONGGPU_LEVELS == LOONGGPU_SPEC_VM_LEVELS,
	       "spec VM_LEVELS");
_Static_assert(LOONGGPU_DIR0_SHIFT == LOONGGPU_SPEC_VM_LEVEL0_SHIFT,
	       "spec VM_LEVEL0_SHIFT");
_Static_assert(LOONGGPU_DIR0_BITS == LOONGGPU_SPEC_VM_LEVEL0_BITS,
	       "spec VM_LEVEL0_BITS");
_Static_assert(LOONGGPU_DIR1_SHIFT == LOONGGPU_SPEC_VM_LEVEL1_SHIFT,
	       "spec VM_LEVEL1_SHIFT");
_Static_assert(LOONGGPU_PTE_INDEX_BITS == LOONGGPU_SPEC_VM_LEVEL1_BITS,
	       "spec VM_LEVEL1_BITS");
_Static_assert(LOONGGPU_DIR2_SHIFT == LOONGGPU_SPEC_VM_LEVEL2_SHIFT,
	       "spec VM_LEVEL2_SHIFT");
_Static_assert(LOONGGPU_PTE_INDEX_BITS == LOONGGPU_SPEC_VM_LEVEL2_BITS,
	       "spec VM_LEVEL2_BITS");
_Static_assert(LOONGGPU_PTE_VALID == BIT_ULL(LOONGGPU_SPEC_PTE_VALID_BIT),
	       "spec present flag");

_Static_assert(LOONGGPU_DIR0_SHIFT + LOONGGPU_DIR0_BITS ==
	       LOONGGPU_VA_BITS, "page-table levels must cover the VA space");
_Static_assert(LOONGGPU_PTE_SIZE == sizeof(u64), "PTE must be one u64");
_Static_assert(LOONGGPU_PTE_COUNT * LOONGGPU_PTE_SIZE ==
	       (1u << LOONGGPU_DIR2_SHIFT), "page table must fill one GPU page");
_Static_assert((LOONGGPU_PTE_ADDR_MASK & (LOONGGPU_PAGE_SIZE - 1)) == 0,
	       "PTE address mask must be page aligned");

/* The DMA API has already mapped these pages at populate time. Keep
 * address zero reserved by the LG200 TT paths even on platforms where
 * zero is a valid DMA mapping. VRAM uses a separate bit-48 window.
 */
static inline bool loonggpu_tt_dma_valid(u64 addr)
{
	return addr && addr < (1ULL << 40) &&
	       !(addr & (LOONGGPU_PAGE_SIZE - 1));
}

static inline u64 loonggpu_pte_encode(u64 gpu_addr, u64 flags)
{
	return (gpu_addr & LOONGGPU_PTE_ADDR_MASK) | flags;
}

static inline u64 loonggpu_pte_addr(u64 pte)
{
	return pte & LOONGGPU_PTE_ADDR_MASK;
}

static inline bool loonggpu_pte_present(u64 pte)
{
	return pte & LOONGGPU_PTE_VALID;
}

#endif /* _LOONGGPU_PTE_H_ */
