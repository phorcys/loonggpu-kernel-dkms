/* SPDX-License-Identifier: MIT */
#ifndef _LOONGGPU_XDMA_H_
#define _LOONGGPU_XDMA_H_

#include <linux/types.h>

/* Eight state words + STSCFG/SBMT, padded to the vendor's eight-DW IB unit. */
#define LOONGGPU_XDMA_PACKET_DW 16

/*
 * Translated 40-bit GPU VAs only, no UMAP/physical-address flag inference.
 * Source/destination aliases must be excluded by the resource owner as well.
 * Return the used dwords, or an error with the entire output untouched.
 */
int loonggpu_xdma_encode_copy(u32 *ib, u32 capacity, u64 src, u64 dst, u32 bytes);
int loonggpu_xdma_encode_fill(u32 *ib, u32 capacity, u64 dst, u32 bytes, u32 value);

#endif
