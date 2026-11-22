// SPDX-License-Identifier: MIT
/*
 * LG2XX firmware queue encoders.
 *
 * Pure functions: no MMIO, no ring, no locks.  Each encoder writes into a
 * caller-provided dword buffer and returns the number of dwords written, or
 * -ENOSPC.  The selftest at the bottom is called once per probe so a wrong
 * layout fails loudly at load time instead of corrupting a queue later.
 */
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/string.h>

#include "loonggpu_fwq.h"
#include "loonggpu_pte.h"

static void loonggpu_mqd_put64(u32 *lo, u32 *hi, u64 value)
{
	*lo = lower_32_bits(value);
	*hi = upper_32_bits(value);
}

void loonggpu_mqd_init(struct loonggpu_mqd *mqd, u64 ring_va, u64 rd_ptr_va,
		       u64 wr_ptr_va, u32 length_dw, u32 pasid, u32 queue_id,
		       u32 queue_type, u32 doorbell_offset, u64 cwsr_va,
		       u32 cwsr_size)
{
	memset(mqd, 0, sizeof(*mqd));

	loonggpu_mqd_put64(&mqd->base_addr_lo, &mqd->base_addr_hi, ring_va);
	loonggpu_mqd_put64(&mqd->rd_ptr_lo, &mqd->rd_ptr_hi, rd_ptr_va);
	loonggpu_mqd_put64(&mqd->wr_ptr_lo, &mqd->wr_ptr_hi, wr_ptr_va);

	mqd->length = length_dw;
	mqd->pasid = pasid;
	mqd->queue_id = queue_id;
	mqd->queue_type = queue_type;
	mqd->doorbell_offset = doorbell_offset;

	if (cwsr_size) {
		loonggpu_mqd_put64(&mqd->cwsr_lo, &mqd->cwsr_hi, cwsr_va);
		mqd->cwsr_size = cwsr_size;
	}
}

bool loonggpu_mqd_valid(const struct loonggpu_mqd *mqd)
{
	u64 base = ((u64)mqd->base_addr_hi << 32) | mqd->base_addr_lo;
	u64 rd = ((u64)mqd->rd_ptr_hi << 32) | mqd->rd_ptr_lo;
	u64 wr = ((u64)mqd->wr_ptr_hi << 32) | mqd->wr_ptr_lo;

	if (!base || !rd || !wr)
		return false;
	if (base & (LOONGGPU_PAGE_SIZE - 1))
		return false;
	/* The two counters are adjacent in the index block, not the same word. */
	if (rd == wr || (rd & 7) || (wr & 7))
		return false;
	if (!mqd->length || !is_power_of_2(mqd->length))
		return false;
	if (mqd->length < LOONGGPU_FWQ_MIN_LENGTH_DW ||
	    (mqd->length > LOONGGPU_FWQ_MAX_LENGTH_DW &&
	     !(mqd->queue_type == loonggpu_fwq_queue_type(LOONGGPU_FWQ_TYPE_COMPUTE, true) &&
	       mqd->length == LOONGGPU_MQ_LENGTH_DW)))
		return false;
	/*
	 * A real PASID: the vendor allocator never returns 0 and starts in the
	 * high half of the 16-bit namespace (kcd_pasid.c:37-45).  A pasid-0
	 * queue is exactly what all the failed v2 bring-up runs used.
	 */
	if (!mqd->pasid || mqd->pasid > U16_MAX)
		return false;
	if (mqd->cwsr_size && !((mqd->cwsr_lo | mqd->cwsr_hi)))
		return false;

	return true;
}

int loonggpu_fwq_emit_map_process(u32 *buf, size_t bufsz_dw, u32 pasid,
				  u64 pgd_va, u64 tba, u64 tma, u32 dbg_flags)
{
	if (bufsz_dw < 10)
		return -ENOSPC;

	buf[0] = LOONGGPU_SCMD32(LOONGGPU_SCMD32_OP_MAP_PROCESS, 0);
	buf[1] = pasid;
	buf[2] = 0;
	loonggpu_mqd_put64(&buf[3], &buf[4], pgd_va);
	loonggpu_mqd_put64(&buf[5], &buf[6], tba);
	loonggpu_mqd_put64(&buf[7], &buf[8], tma);
	buf[9] = dbg_flags;

	return 10;
}

int loonggpu_fwq_emit_map_queue(u32 *buf, size_t bufsz_dw,
				const struct loonggpu_mqd *mqd)
{
	if (bufsz_dw < 15)
		return -ENOSPC;

	buf[0] = LOONGGPU_SCMD32(LOONGGPU_SCMD32_OP_MAP_QUEUE, 0);
	memcpy(&buf[1], mqd, sizeof(*mqd));

	return 15;
}

int loonggpu_fwq_emit_unmap_queue(u32 *buf, size_t bufsz_dw,
				  enum loonggpu_unmap_filter filter, u32 data)
{
	if (bufsz_dw < 3)
		return -ENOSPC;

	buf[0] = LOONGGPU_SCMD32(LOONGGPU_SCMD32_OP_UNMAP_QUEUE, 0);
	buf[1] = filter;
	buf[2] = data;

	return 3;
}

/* Fence writeback: the firmware writes @value to @addr. */
int loonggpu_fwq_emit_wb64(u32 *buf, size_t bufsz_dw, u64 addr, u64 value)
{
	if (bufsz_dw < 5)
		return -ENOSPC;

	buf[0] = LOONGGPU_SCMD32(LOONGGPU_SCMD32_OP_WB64, 0);
	buf[1] = lower_32_bits(addr);
	buf[2] = upper_32_bits(addr);
	buf[3] = lower_32_bits(value);
	buf[4] = upper_32_bits(value);

	return 5;
}

/* MCS WB32: header, addr lo, addr hi, value (EXP-09 executed shape). */
int loonggpu_fwq_emit_wb32(u32 *buf, size_t bufsz_dw, u64 addr, u32 value)
{
	if (bufsz_dw < 4)
		return -ENOSPC;

	buf[0] = LOONGGPU_SCMD32(LOONGGPU_SCMD32_OP_WB32, 0);
	buf[1] = lower_32_bits(addr);
	buf[2] = upper_32_bits(addr);
	buf[3] = value;

	return 4;
}

int loonggpu_fwq_emit_doorbell(u32 *buf, size_t bufsz_dw, u32 pasid,
			       u32 queue_id)
{
	if (bufsz_dw < 3)
		return -ENOSPC;

	buf[0] = LOONGGPU_SCMD32(LOONGGPU_SCMD32_OP_DOORBELL, 0);
	buf[1] = pasid;
	buf[2] = queue_id;

	return 3;
}

/*
 * Encode every packet once and check the layout the firmware will read.
 * Called from probe: a mismatch is a firmware ABI bug, not a hardware fault,
 * and must not wait for a device to misbehave.
 */
int loonggpu_fwq_selftest(void)
{
	struct loonggpu_mqd mqd;
	u32 buf[32];
	u32 type = loonggpu_fwq_queue_type(LOONGGPU_FWQ_TYPE_COMPUTE, true);
	int i, ret;

	/* The vendor's active compute MQD value is COMPUTE(0) | ACTIVE(0x10). */
	if (type != 0x10)
		return -EINVAL;

	loonggpu_mqd_init(&mqd, 0x100000, 0x200008, 0x200000,
			  LOONGGPU_FWQ_MAX_LENGTH_DW, 0x8000, 0, type, 0, 0,
			  0);
	if (!loonggpu_mqd_valid(&mqd))
		return -EINVAL;

	ret = loonggpu_fwq_emit_map_queue(buf, ARRAY_SIZE(buf), &mqd);
	if (ret != 15)
		return -EINVAL;
	if (buf[0] != LOONGGPU_SCMD32(LOONGGPU_SCMD32_OP_MAP_QUEUE, 0))
		return -EINVAL;
	if (buf[1] != 0x100000 || buf[2] != 0)
		return -EINVAL;
	if (buf[8] != 0x8000 || buf[9] != 0)
		return -EINVAL;
	if (buf[10] != type || buf[11] != 0)
		return -EINVAL;

	ret = loonggpu_fwq_emit_map_process(buf, ARRAY_SIZE(buf), 0x8000,
					    0x400000, 0, 0, 0);
	if (ret != 10 || buf[0] != LOONGGPU_SCMD32(LOONGGPU_SCMD32_OP_MAP_PROCESS, 0) ||
	    buf[1] != 0x8000 || buf[3] != 0x400000)
		return -EINVAL;

	ret = loonggpu_fwq_emit_unmap_queue(buf, ARRAY_SIZE(buf),
					    LOONGGPU_UNMAP_FILTER_BY_PASID,
					    0x8000);
	if (ret != 3 || buf[1] != 3 || buf[2] != 0x8000)
		return -EINVAL;

	ret = loonggpu_fwq_emit_wb64(buf, ARRAY_SIZE(buf), 0x500000, 1);
	if (ret != 5 || buf[1] != 0x500000 || buf[3] != 1)
		return -EINVAL;

	ret = loonggpu_fwq_emit_wb32(buf, ARRAY_SIZE(buf), 0x500000, 0x5eed1234);
	if (ret != 4 || buf[0] != LOONGGPU_SCMD32(LOONGGPU_SCMD32_OP_WB32, 0) ||
	    buf[1] != 0x500000 || buf[3] != 0x5eed1234)
		return -EINVAL;

	ret = loonggpu_fwq_emit_doorbell(buf, ARRAY_SIZE(buf), 0x8000, 3);
	if (ret != 3 || buf[0] != LOONGGPU_SCMD32(LOONGGPU_SCMD32_OP_DOORBELL, 0) ||
	    buf[1] != 0x8000 || buf[2] != 3)
		return -EINVAL;

	/* Every encoder must refuse a buffer that is too small. */
	for (i = 0; i < 6; i++) {
		switch (i) {
		case 0:
			ret = loonggpu_fwq_emit_map_process(buf, 9, 1, 0, 0, 0, 0);
			break;
		case 1:
			ret = loonggpu_fwq_emit_map_queue(buf, 14, &mqd);
			break;
		case 2:
			ret = loonggpu_fwq_emit_unmap_queue(buf, 2, 0, 0);
			break;
		case 3:
			ret = loonggpu_fwq_emit_wb64(buf, 4, 0, 0);
			break;
		case 4:
			ret = loonggpu_fwq_emit_wb32(buf, 3, 0, 0);
			break;
		default:
			ret = loonggpu_fwq_emit_doorbell(buf, 2, 0, 0);
			break;
		}
		if (ret != -ENOSPC)
			return -EINVAL;
	}

	return 0;
}
