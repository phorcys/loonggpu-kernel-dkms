/* SPDX-License-Identifier: MIT */
/* Frozen snapshot of the vendor XDMA encoders (commit 6708b03).
 * Differential reference for tests/xdma-v2.c only; not a build input. */
static void xdma_emit_copy_buffer(struct loonggpu_ib *ib,
					u64 src_offset,
					u64 dst_offset,
					u32 byte_count)
{
	struct loonggpu_bo *bo = ib->sa_bo->manager->bo;
	struct loonggpu_device *adev = loonggpu_ttm_adev(bo->tbo.bdev);
	uint32_t cpp = 8;
	uint32_t width, height;
	uint32_t dst_umap, src_umap;

	dst_umap = (dst_offset >= adev->gmc.vram_start &&
		    dst_offset < adev->gmc.vram_end) ?
			   LOONGGPU_XDMA_FLAG_UMAP :
			   0;
	src_umap = (src_offset >= adev->gmc.vram_start &&
		    src_offset < adev->gmc.vram_end) ?
			   LOONGGPU_XDMA_FLAG_UMAP :
			   0;
	height = 1;
	width = byte_count / cpp;

	/* hardware limit 2^16 pixels per line */
	while (width >= 0x10000) {
		width = width / 2;
		height = height * 2;
	}

	/* XDMA copy: L2L is 1 << 24, RGBA16 is 1 << 8. */
	if (XDMA_IP_VERSION(adev) == LOONGGPU_IP_VERSION_LG100_XDMA)
		ib->ptr[ib->length_dw++] = GSPKT(GSPKT_XDMA_COPY, 8) | (0x1 << 24) | (1 << 8);
	else if (XDMA_IP_VERSION(adev) >= LOONGGPU_IP_VERSION_LG200_XDMA) {
		ib->ptr[ib->length_dw++] = LG2XX_SCMD32(LG2XX_SCMD32_OP_STSCFG, 0) | (8 << 20);
		ib->ptr[ib->length_dw++] = (1 << 0 | 1 << 8);
	} else
		DRM_ERROR("%s: unexpected XDMA IP version 0x%08x\n",
			  __func__, XDMA_IP_VERSION(adev));

	ib->ptr[ib->length_dw++] =  (height << 16) | width;
	ib->ptr[ib->length_dw++] = lower_32_bits(src_offset);
	ib->ptr[ib->length_dw++] = upper_32_bits(src_offset) | src_umap;
	ib->ptr[ib->length_dw++] = lower_32_bits(dst_offset);
	ib->ptr[ib->length_dw++] = upper_32_bits(dst_offset) | dst_umap;
	ib->ptr[ib->length_dw++] = (width ? width : 1) * cpp;
	ib->ptr[ib->length_dw++] = (width ? width : 1) * cpp;

	if (XDMA_IP_VERSION(adev) == LOONGGPU_IP_VERSION_LG100_XDMA)
		ib->ptr[ib->length_dw++] = 0;
	else if (XDMA_IP_VERSION(adev) >= LOONGGPU_IP_VERSION_LG200_XDMA)
		ib->ptr[ib->length_dw++] = LG2XX_SCMD32(LG2XX_SCMD32_OP_SBMT, 0);
}

static void xdma_emit_fill_buffer(struct loonggpu_ib *ib,
					u32 src_data,
					u64 dst_offset,
					u32 byte_count)
{
	struct loonggpu_bo *bo = ib->sa_bo->manager->bo;
	struct loonggpu_device *adev = loonggpu_ttm_adev(bo->tbo.bdev);
	uint32_t width, height;
	uint32_t dst_umap;

	height = 1;
	dst_umap = (dst_offset >= adev->gmc.vram_start &&
		    dst_offset < adev->gmc.vram_end) ?
			   LOONGGPU_XDMA_FLAG_UMAP :
			   0;

	/*RGBA8 == 4 bytes per pixles*/
	width = byte_count / 4;

	/* hardware limit 2^16 pixels per line */
	while (width >= 0x10000) {
		width = width / 2;
		height = height * 2;
	}

	/* XDMA copy: MEMSET is 7 << 24, RGBA8 is 0 << 8. */
	if (XDMA_IP_VERSION(adev) == LOONGGPU_IP_VERSION_LG100_XDMA)
		ib->ptr[ib->length_dw++] = GSPKT(GSPKT_XDMA_COPY, 8) | (0x7 << 24) | (0 << 8);
	else if (XDMA_IP_VERSION(adev) >= LOONGGPU_IP_VERSION_LG200_XDMA) {
		ib->ptr[ib->length_dw++] = LG2XX_SCMD32(LG2XX_SCMD32_OP_STSCFG, 0) | (8 << 20);
		ib->ptr[ib->length_dw++] = (7 << 8);
	} else
		DRM_ERROR("%s: unexpected XDMA IP version 0x%08x\n",
			  __func__, XDMA_IP_VERSION(adev));

	ib->ptr[ib->length_dw++] =  (height << 16) | width;
	ib->ptr[ib->length_dw++] = lower_32_bits(src_data);
	ib->ptr[ib->length_dw++] = 0;
	ib->ptr[ib->length_dw++] = lower_32_bits(dst_offset);
	ib->ptr[ib->length_dw++] = upper_32_bits(dst_offset) | dst_umap;
	ib->ptr[ib->length_dw++] = 0;
	ib->ptr[ib->length_dw++] = (width ? width : 1) * 4;

	if (XDMA_IP_VERSION(adev) == LOONGGPU_IP_VERSION_LG100_XDMA)
		ib->ptr[ib->length_dw++] = 0;
	else if (XDMA_IP_VERSION(adev) >= LOONGGPU_IP_VERSION_LG200_XDMA)
		ib->ptr[ib->length_dw++] = LG2XX_SCMD32(LG2XX_SCMD32_OP_SBMT, 0);
}
