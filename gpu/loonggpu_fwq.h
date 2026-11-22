/* SPDX-License-Identifier: MIT */
/*
 * LG2XX firmware queue ABI: the memory queue descriptor (MQD) and the HIQ
 * control packets that create, destroy, kick and fence a firmware queue.
 *
 * These are pure encoders: no MMIO, no ring, no locks.  A caller supplies a
 * dword buffer, the encoder returns the number of dwords written or -ENOSPC.
 * That keeps the ABI unit-testable without a device, and lets the ring layer
 * stay the only place that touches hardware registers.
 *
 * Source (values, not guesses):
 *   vendor  lgkcd/kcd_mqd_manager_lg2xx.h:28-43   MQD field list
 *   vendor  lgkcd/kcd_mqd_manager_lg2xx.c:74-96   MQD fill rules
 *   vendor  lgkcd/kcd_pm_headers_lg2xx.h:29-65    HIQ packet layouts
 *   vendor  lgkcd/kcd_packet_manager_lg2xx.c:29-132  HIQ packet encoders
 *   vendor  lgkcd/kcd_priv.h:335-342,353-357      unmap filters, queue types
 */
#ifndef _LOONGGPU_FWQ_H_
#define _LOONGGPU_FWQ_H_

#include <linux/types.h>
#include <linux/stddef.h>

#include "loonggpu_scmd.h"

/*
 * Queue types, exactly the vendor enum (kcd_priv.h:353-357):
 * COMPUTE=0, SDMA=1, HIQ=2.  The "active" bit 0x10 is ORed by the caller when
 * the queue is made runnable (kcd_mqd_manager_lg2xx.c:91); its meaning beyond
 * "the firmware may schedule this queue" is UNRESOLVED, but the value comes
 * from a working reference and must not be invented per call site.
 */
#define LOONGGPU_FWQ_TYPE_COMPUTE	0
#define LOONGGPU_FWQ_TYPE_SDMA		1
#define LOONGGPU_FWQ_TYPE_HIQ		2

#define LOONGGPU_FWQ_ACTIVE		0x10u

static inline u32 loonggpu_fwq_queue_type(u32 type, bool active)
{
	return type | (active ? LOONGGPU_FWQ_ACTIVE : 0);
}

_Static_assert(LOONGGPU_FWQ_TYPE_COMPUTE == 0 &&
	       LOONGGPU_FWQ_TYPE_SDMA == 1 &&
	       LOONGGPU_FWQ_TYPE_HIQ == 2,
	       "queue type numbers are the vendor KCD enum values");

/*
 * UNMAP_QUEUE filters, exactly the vendor enum: ALL=1, DYNAMIC=2, BY_PASID=3
 * (data = p asid for BY_PASID).  There is no filter value 0, which is why the
 * values are pinned below; an earlier prototype shipped 0/1/2 here and asked
 * the firmware to unmap ALL queues while labelling the request by-pasid.
 *
 * The vendor definition itself is not in this tree: KCD was retired from the
 * active sources, and the frozen copy is retrievable from the
 * frozen-vendor-refs tag (lgkcd kcd_priv.h, unmap filter enum) rather than by
 * the line numbers a comment could not keep correct.
 */
enum loonggpu_unmap_filter {
	LOONGGPU_UNMAP_FILTER_ALL_QUEUES	= 1,
	LOONGGPU_UNMAP_FILTER_DYNAMIC_QUEUES	= 2,
	LOONGGPU_UNMAP_FILTER_BY_PASID		= 3,
};

_Static_assert(LOONGGPU_UNMAP_FILTER_ALL_QUEUES == 1 &&
	       LOONGGPU_UNMAP_FILTER_DYNAMIC_QUEUES == 2 &&
	       LOONGGPU_UNMAP_FILTER_BY_PASID == 3,
	       "unmap filter numbers are the vendor KCD enum values");

/*
 * The descriptor the firmware reads for MAP_QUEUE.  14 dwords, no padding:
 * the layout is a hardware ABI, so the struct is asserted instead of trusted.
 */
struct loonggpu_mqd {
	u32 base_addr_lo;
	u32 base_addr_hi;
	u32 rd_ptr_lo;
	u32 rd_ptr_hi;
	u32 wr_ptr_lo;
	u32 wr_ptr_hi;
	u32 length;		/* ring length in dwords, power of two */
	u32 pasid;
	u32 queue_id;
	u32 queue_type;		/* loonggpu_fwq_queue_type(type, active) */
	u32 doorbell_offset;	/* 0 on LG200: there is no doorbell aperture */
	u32 cwsr_lo;
	u32 cwsr_hi;
	u32 cwsr_size;
};

_Static_assert(sizeof(struct loonggpu_mqd) == 14 * sizeof(u32),
	       "MQD is a 14-dword firmware ABI");

_Static_assert(sizeof(struct loonggpu_mqd) == LOONGGPU_SPEC_MQD_DWORDS * sizeof(u32),
	       "MQD generated size agreement");
_Static_assert(offsetof(struct loonggpu_mqd, base_addr_lo) ==
	       LOONGGPU_SPEC_MQD_BASE_ADDR_LO * sizeof(u32), "MQD base_addr_lo offset agreement");
_Static_assert(offsetof(struct loonggpu_mqd, base_addr_hi) ==
	       LOONGGPU_SPEC_MQD_BASE_ADDR_HI * sizeof(u32), "MQD base_addr_hi offset agreement");
_Static_assert(offsetof(struct loonggpu_mqd, rd_ptr_lo) ==
	       LOONGGPU_SPEC_MQD_RD_PTR_LO * sizeof(u32), "MQD rd_ptr_lo offset agreement");
_Static_assert(offsetof(struct loonggpu_mqd, rd_ptr_hi) ==
	       LOONGGPU_SPEC_MQD_RD_PTR_HI * sizeof(u32), "MQD rd_ptr_hi offset agreement");
_Static_assert(offsetof(struct loonggpu_mqd, wr_ptr_lo) ==
	       LOONGGPU_SPEC_MQD_WR_PTR_LO * sizeof(u32), "MQD wr_ptr_lo offset agreement");
_Static_assert(offsetof(struct loonggpu_mqd, wr_ptr_hi) ==
	       LOONGGPU_SPEC_MQD_WR_PTR_HI * sizeof(u32), "MQD wr_ptr_hi offset agreement");
_Static_assert(offsetof(struct loonggpu_mqd, length) ==
	       LOONGGPU_SPEC_MQD_LENGTH * sizeof(u32), "MQD length offset agreement");
_Static_assert(offsetof(struct loonggpu_mqd, pasid) ==
	       LOONGGPU_SPEC_MQD_PASID * sizeof(u32), "MQD pasid offset agreement");
_Static_assert(offsetof(struct loonggpu_mqd, queue_id) ==
	       LOONGGPU_SPEC_MQD_QUEUE_ID * sizeof(u32), "MQD queue_id offset agreement");
_Static_assert(offsetof(struct loonggpu_mqd, queue_type) ==
	       LOONGGPU_SPEC_MQD_QUEUE_TYPE * sizeof(u32), "MQD queue_type offset agreement");
_Static_assert(offsetof(struct loonggpu_mqd, doorbell_offset) ==
	       LOONGGPU_SPEC_MQD_DOORBELL_OFFSET * sizeof(u32), "MQD doorbell_offset offset agreement");
_Static_assert(offsetof(struct loonggpu_mqd, cwsr_lo) ==
	       LOONGGPU_SPEC_MQD_CWSR_LO * sizeof(u32), "MQD cwsr_lo offset agreement");
_Static_assert(offsetof(struct loonggpu_mqd, cwsr_hi) ==
	       LOONGGPU_SPEC_MQD_CWSR_HI * sizeof(u32), "MQD cwsr_hi offset agreement");
_Static_assert(offsetof(struct loonggpu_mqd, cwsr_size) ==
	       LOONGGPU_SPEC_MQD_CWSR_SIZE * sizeof(u32), "MQD cwsr_size offset agreement");

/* HIQ uses a 512-dword ring. The historical LG200 compute MQ uses one
 * 16 KiB page; the MQD length is in dwords and its indices are in bytes. */
#define LOONGGPU_FWQ_MIN_LENGTH_DW	64u
#define LOONGGPU_FWQ_MAX_LENGTH_DW	512u
#define LOONGGPU_MQ_LENGTH_DW		4096u

void loonggpu_mqd_init(struct loonggpu_mqd *mqd, u64 ring_va, u64 rd_ptr_va,
		       u64 wr_ptr_va, u32 length_dw, u32 pasid, u32 queue_id,
		       u32 queue_type, u32 doorbell_offset, u64 cwsr_va,
		       u32 cwsr_size);
bool loonggpu_mqd_valid(const struct loonggpu_mqd *mqd);

int loonggpu_fwq_emit_map_process(u32 *buf, size_t bufsz_dw, u32 pasid,
				  u64 pgd_va, u64 tba, u64 tma, u32 dbg_flags);
int loonggpu_fwq_emit_map_queue(u32 *buf, size_t bufsz_dw,
				const struct loonggpu_mqd *mqd);
int loonggpu_fwq_emit_unmap_queue(u32 *buf, size_t bufsz_dw,
				  enum loonggpu_unmap_filter filter, u32 data);
int loonggpu_fwq_emit_wb64(u32 *buf, size_t bufsz_dw, u64 addr, u64 value);
/*
 * WB32 is the MCS write packet with hardware evidence on this part: the
 * EXP-09 user queue executed exactly this 4-dword shape and wrote its canary
 * (experiments/results/EXP-09-priv-invalid-.../run.log).  The compute
 * completion trailer uses it; WB64 and the MCS SBMT/WBDBAR forms are the
 * alternatives that still need the E4 experiment.
 */
int loonggpu_fwq_emit_wb32(u32 *buf, size_t bufsz_dw, u64 addr, u32 value);
int loonggpu_fwq_emit_doorbell(u32 *buf, size_t bufsz_dw, u32 pasid,
			       u32 queue_id);

int loonggpu_fwq_selftest(void);

#endif /* _LOONGGPU_FWQ_H_ */
