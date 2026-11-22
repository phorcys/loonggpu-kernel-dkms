/* SPDX-License-Identifier: MIT */
/*
 * LG2XX interrupt ring.
 *
 * The controller writes 16-byte interrupt vectors into a GART-mapped ring; the
 * host reads the write pointer out of HOST_INT, walks the vectors and writes
 * the consumption pointer back into the same register.  The IH is what turns a
 * fence writeback into a dma_fence signal and remains the completion path.  If
 * a vector is lost while the engine is healthy, each submitted job's one-shot
 * writeback check (struct loonggpu_fence_fallback) covers the gap; it never
 * polls and never replaces this handler.
 *
 * Fault handling bans the VM named by an MMU fault vector.  VMID 0 is the
 * kernel's GART: a fault naming it is logged but can not be attributed to a
 * user VM until the PASID-keyed queues exist, so it bans nothing.
 */
#ifndef _LOONGGPU_IH_H_
#define _LOONGGPU_IH_H_

#include <linux/types.h>
#include <generated/loonggpu_spec.h>

struct loonggpu_device;

#define LOONGGPU_IH_RING_SIZE	(8 * 4096)
#define LOONGGPU_IH_IV_BYTES	16
#define LOONGGPU_CPIPE_EVENT_ID_MASK	GENMASK(27, 0)
/* Host-only receipt bit above the 16-bit PASID and 28-bit firmware ID. */
#define LOONGGPU_CPIPE_EVENT_RECEIVED	BIT_ULL(63)

_Static_assert(LOONGGPU_IH_RING_SIZE == LOONGGPU_SPEC_IH_RING_SIZE_BYTES,
	       "IH ring allocation agreement");
_Static_assert(LOONGGPU_IH_IV_BYTES == LOONGGPU_SPEC_IH_IV_BYTES &&
	       LOONGGPU_IH_IV_BYTES == LOONGGPU_SPEC_IH_IV_DWORDS * sizeof(u32),
	       "IH vector stride agreement");

struct loonggpu_iv {
	u32 src_id;
	u32 pasid;
	u32 vmid;
	u32 src_data[4];
};

/* Software storage outlives all hardware reset/sleep cycles. */
int loonggpu_ih_sw_init(struct loonggpu_device *adev);
void loonggpu_ih_sw_fini(struct loonggpu_device *adev);
int loonggpu_ih_init(struct loonggpu_device *adev);
/* Disable host processing; this does not stop controller DMA. */
void loonggpu_ih_quiesce(struct loonggpu_device *adev);

/* Drain the ring; callable from the hardirq handler and from process context. */
int loonggpu_ih_process(struct loonggpu_device *adev);

#endif /* _LOONGGPU_IH_H_ */
