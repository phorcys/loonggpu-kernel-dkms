// SPDX-License-Identifier: MIT
#include <generated/loonggpu_spec.h>

#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/kernel.h>
#include <linux/io.h>
#include <linux/slab.h>

#include "loonggpu_cmd.h"
#include "loonggpu_drv.h"
#include "loonggpu_fence.h"
#include "loonggpu_hw.h"
#include "loonggpu_ih.h"
#include "loonggpu_mmu.h"
#include "loonggpu_pte.h"
#include "loonggpu_reset.h"
#include "loonggpu_ring.h"

#define LOONGGPU_REG_HOST_INT	0x88

#define LOONGGPU_INT_CLEAR	0x80000000u
#define LOONGGPU_INT_RPTR_MASK	0xfffu
#define LOONGGPU_INT_ACK_SHIFT	16
#define LOONGGPU_INT_AFULL	BIT(29)

#define LOONGGPU_ICMD32(mop, sop)	(((mop) & 0xFFu) | (((sop) & 0xFFu) << 8))
#define LOONGGPU_ICMD32I(mop, sop, cfg) \
	(LOONGGPU_ICMD32(mop, sop) | (((u32)(cfg) & 0xFFFFu) << 16))

#define LOONGGPU_MOP_EXC		9
#define LOONGGPU_SOP_EXC_HBEQ		4

#define LOONGGPU_INT_CFG0_ENABLE	BIT(0)
#define LOONGGPU_INT_CFG0_SIZE_2048	(0xbu << 4)
#define LOONGGPU_INT_CFG0_UMAP		BIT(8)
#define LOONGGPU_INT_CFG0_MAP		(0u << 8)
#define LOONGGPU_INT_CFG0_VMID		(0u << 9)

static void loonggpu_ih_set_rptr(struct loonggpu_device *adev, u32 rptr)
{
	u32 reg;

	/*
	 * The cursor is a dword index into the ring, so it is masked by the
	 * ring's dword count (13 bits at 32 KiB), not by the register field's
	 * 12 bits; shifting first would drop bit 12 of the index and publish a
	 * pointer that is 1024 vectors behind every second half-ring.
	 */
	reg = readl(adev->mmio + LOONGGPU_REG_HOST_INT);
	reg = (reg & ~LOONGGPU_INT_RPTR_MASK) |
	      ((rptr & (adev->ih.size / sizeof(u32) - 1)) >> 2);
	writel(reg, adev->mmio + LOONGGPU_REG_HOST_INT);

	/*
	 * Read the accepted pointer back.  The controller's copy - not ours - is
	 * what the next walk resumes from, and the prototype reads it back for
	 * exactly that reason: a value that lags the published one means the
	 * controller has not taken the cursor yet, which is the state that ends
	 * in a dropped fence vector.  Diagnostic only: the walk stays bounded and
	 * the next interrupt retries it.
	 */
	reg = readl(adev->mmio + LOONGGPU_REG_HOST_INT);
	if (((reg >> LOONGGPU_INT_ACK_SHIFT) & LOONGGPU_INT_RPTR_MASK) !=
	    ((rptr >> 2) & LOONGGPU_INT_RPTR_MASK))
		dev_warn_ratelimited(adev->drm.dev,
				     "ih: controller cursor 0x%x lags the published 0x%x\n",
				     (reg >> LOONGGPU_INT_ACK_SHIFT) & LOONGGPU_INT_RPTR_MASK,
				     (rptr >> 2) & LOONGGPU_INT_RPTR_MASK);
}

/* Allocate once; reset and system sleep keep the firmware's target alive. */
int loonggpu_ih_sw_init(struct loonggpu_device *adev)
{
	struct loonggpu_ih *ih = &adev->ih;
	struct loonggpu_bo *bo;
	int ret;

	spin_lock_init(&ih->lock);
	ih->size = LOONGGPU_IH_RING_SIZE;
	if (loonggpu_native_compute_configured(adev)) {
		/* HBEQ UMAP addresses the controller's ring directly by DMA.
		 * Keep this completion source outside the process page tables.
		 */
		ih->ring = dma_alloc_coherent(adev->drm.dev, ih->size, &ih->dma_addr,
					      GFP_KERNEL);
		return ih->ring ? 0 : -ENOMEM;
	}
	bo = loonggpu_bo_create(adev, ih->size, LOONGGPU_PAGE_SIZE,
				LOONGGPU_GEM_DOMAIN_GART);
	if (IS_ERR(bo))
		return PTR_ERR(bo);
	ret = loonggpu_bo_pin(bo);
	if (ret)
		goto err_free;
	ret = loonggpu_bo_kmap_noresv(bo);
	if (ret)
		goto err_unpin;
	ret = loonggpu_bo_bind_gart(bo);
	if (ret)
		goto err_unmap;

	ih->ring_bo = bo;
	ih->ring = bo->kptr;
	return 0;

err_unmap:
	loonggpu_bo_kunmap(bo);
err_unpin:
	loonggpu_bo_unpin(bo);
err_free:
	loonggpu_bo_free(bo);
	return ret;
}

/* Firmware has been restarted and the Linux IRQ handler is not installed. */
int loonggpu_ih_init(struct loonggpu_device *adev)
{
	struct loonggpu_ih *ih = &adev->ih;
	u64 gpu_addr, ret;
	u32 flags, reg;
	unsigned int count;

	if (!ih->ring)
		return -EINVAL;
	memset(ih->ring, 0, ih->size);
	ih->rptr = 0;
	flags = LOONGGPU_INT_CFG0_ENABLE | LOONGGPU_INT_CFG0_VMID |
		LOONGGPU_INT_CFG0_SIZE_2048;
	if (ih->ring_bo) {
		gpu_addr = loonggpu_bo_gpu_offset(ih->ring_bo);
		flags |= LOONGGPU_INT_CFG0_MAP;
	} else {
		dma_wmb();
		gpu_addr = ih->dma_addr;
		flags |= LOONGGPU_INT_CFG0_UMAP;
	}

	ret = loonggpu_cmd_exec(adev,
				LOONGGPU_ICMD32I(LOONGGPU_MOP_EXC,
						 LOONGGPU_SOP_EXC_HBEQ, flags),
				lower_32_bits(gpu_addr),
				upper_32_bits(gpu_addr));
	if (ret == ~0ULL)
		return -ETIMEDOUT;

	/* Clear the controller state, then start from the published pointer. */
	writel(readl(adev->mmio + LOONGGPU_REG_HOST_INT) | LOONGGPU_INT_CLEAR,
	       adev->mmio + LOONGGPU_REG_HOST_INT);

	/*
	 * The clear is a handshake: the controller drops the bit when it has
	 * drained.  Without waiting, the interrupt output stays gated even
	 * though HOST_INT itself moves.
	 */
	for (count = 0; count < 1000000; count++) {
		reg = readl(adev->mmio + LOONGGPU_REG_HOST_INT);
		if (!(reg & LOONGGPU_INT_CLEAR))
			break;
		udelay(1);
	}
	if (count == 1000000) {
		dev_err(adev->drm.dev, "IH: clear handshake timed out\n");
		return -ETIMEDOUT;
	}

	ih->rptr = ((reg >> LOONGGPU_INT_ACK_SHIFT) & LOONGGPU_INT_RPTR_MASK) * 4;
	WRITE_ONCE(adev->mq_faulted, false);
	ih->enabled = true;

	return 0;
}

/* Stop host draining only; the controller can still write the retained BO. */
void loonggpu_ih_quiesce(struct loonggpu_device *adev)
{
	unsigned long flags;

	spin_lock_irqsave(&adev->ih.lock, flags);
	adev->ih.enabled = false;
	spin_unlock_irqrestore(&adev->ih.lock, flags);
}

/* Called after IRQ removal and hardware shutdown, never from reset/sleep. */
void loonggpu_ih_sw_fini(struct loonggpu_device *adev)
{
	struct loonggpu_ih *ih = &adev->ih;
	struct loonggpu_bo *bo;
	void *ring;
	unsigned long flags;

	spin_lock_irqsave(&ih->lock, flags);
	ih->enabled = false;
	bo = ih->ring_bo;
	ring = ih->ring;
	ih->ring_bo = NULL;
	ih->ring = NULL;
	spin_unlock_irqrestore(&ih->lock, flags);

	if (bo) {
		loonggpu_bo_kunmap(bo);
		loonggpu_bo_unpin(bo);
		loonggpu_bo_free(bo);
	} else if (ring) {
		dma_free_coherent(adev->drm.dev, ih->size, ring, ih->dma_addr);
	}
}

static void loonggpu_ih_decode(const u32 *dw, struct loonggpu_iv *iv)
{
	iv->src_id = dw[0] & 0xFF;
	iv->pasid = (dw[0] >> 8) & 0xFFFF;
	iv->vmid = (dw[0] >> 28) & 0xF;
	iv->src_data[0] = dw[2];
	iv->src_data[1] = dw[3];
	iv->src_data[2] = dw[1];
	iv->src_data[3] = dw[0];
}

/* MMU fault sources, from the prototype's fault prescreen. */
#define LOONGGPU_SRCID_MMU_PAGE_FAULT	0x20
#define LOONGGPU_SRCID_MMU_PORT_FAULT	0x21
#define LOONGGPU_SRCID_CPIPE		0x22

static void loonggpu_ih_dispatch(struct loonggpu_device *adev,
				 const struct loonggpu_iv *iv)
{
	if (iv->src_id == LOONGGPU_SRCID_CPIPE) {
		u64 event = ((u64)iv->pasid << 32) |
			    (iv->src_data[0] & LOONGGPU_CPIPE_EVENT_ID_MASK);

		if (event)
			atomic64_cmpxchg(&adev->mq_dispatch_event, event,
					 event | LOONGGPU_CPIPE_EVENT_RECEIVED);
	}
	if (iv->src_id == LOONGGPU_SRCID_MMU_PAGE_FAULT ||
	    iv->src_id == LOONGGPU_SRCID_MMU_PORT_FAULT) {
		/*
		 * A fault bans the VM the vector names: its page tables are
		 * not trustworthy any more and the next bind/exec must fail
		 * with -ENOENT instead of reusing them.
		 */
		/*
		 * Fault words, in the layout the reference's KCD decodes
		 * (lgkcd/lg2xx_event_interrupt.c:71-74, refactor mmu.c:1426-1435):
		 *
		 *   dw0: [7:0] src_id, [23:8] pasid, [31:28] vmid
		 *   dw2: address[31:0]
		 *   dw3: [15:0] address[47:32], [27:16] status, [31:28] retry domain
		 *
		 * The prototype's KGD prints the whole of dw3 as the address high
		 * half (loonggpu_mmu.c:605-607), which is why its fault addresses
		 * look wrong; decode the fields instead of copying that.
		 */
		u32 dw3 = iv->src_data[1];
		u64 addr = ((u64)(dw3 & 0xFFFFu) << 32) | iv->src_data[0];
		u32 status = (dw3 >> 16) & 0xFFFu;
		u32 domain = dw3 >> 28;

		dev_warn_ratelimited(adev->drm.dev,
				     "MMU fault: src_id 0x%02x pasid %u vmid %u status 0x%03x retry domain %u addr 0x%llx\n",
				     iv->src_id, iv->pasid, iv->vmid, status,
				     domain, (unsigned long long)addr);
		/*
		 * A reported fault is first offered a resume: with retry
		 * reporting enabled the engine is waiting for one, and the
		 * reference only calls a fault unresolvable after the retry
		 * failed.  The resume sleeps, so it runs in work context and
		 * bans the VM itself if the port will not take it.
		 */
		loonggpu_mmu_fault_retry(adev, iv->vmid, domain, addr);
		/* Firmware owns the VMIDs above the probed host allocation
		 * limit. A fault there can have PASID zero. Quarantine the
		 * shared native backend before the asynchronous recovery;
		 * the host VM table cannot attribute it to a process.
		 */
		if (iv->vmid >= adev->vmid_mgr.host_limit && iv->vmid < LOONGGPU_NUM_VMID) {
			WRITE_ONCE(adev->mq_faulted, true);
			loonggpu_reset_schedule(adev);
		} else if (iv->vmid == LOONGGPU_KERNEL_VMID) {
			dev_warn_ratelimited(adev->drm.dev,
					     "MMU fault in VMID 0, scheduling a GPU reset\n");
			loonggpu_reset_schedule(adev);
		}
	}

	/* Every vector is also progress: walk all rings' writeback words. */
	loonggpu_fence_process(&adev->gpipe);
	loonggpu_fence_process(&adev->cpipe);
	loonggpu_fence_process(&adev->bpipe);
	loonggpu_fence_process(&adev->xdma);
}

int loonggpu_ih_process(struct loonggpu_device *adev)
{
	struct loonggpu_ih *ih = &adev->ih;
	u32 wptr, rptr, mask;
	u32 handled = 0;

	/*
	 * HOST_INT[11:0] counts interrupt vectors, not dwords.  The driver's
	 * own cursor is a dword index (each vector is four dwords), which is
	 * also the unit the register write-back expects after >> 2.
	 */
	unsigned long flags;
	u32 pending;

	spin_lock_irqsave(&ih->lock, flags);
	if (!ih->enabled || !ih->ring) {
		spin_unlock_irqrestore(&ih->lock, flags);
		return 0;
	}

	mask = ih->size / sizeof(u32) - 1;
	{
		/*
		 * One register read for both halves: the write pointer in bits
		 * 11..0, the controller's own flags above it.
		 *
		 * AFULL (bit 29) is counted, not alarmed on: the controller also
		 * asserts it while the ring is full in the normal wrapped state,
		 * so a nonzero count alone is not evidence of a lost vector - it
		 * only becomes interesting next to a missing fence.
		 */
		u32 int_reg = readl(adev->mmio + LOONGGPU_REG_HOST_INT);

		if (int_reg & LOONGGPU_INT_AFULL)
			ih->afull_seen++;

		wptr = (int_reg & LOONGGPU_INT_RPTR_MASK) * 4 & mask;
	}
	rptr = ih->rptr & mask;

	/*
	 * The controller's write pointer is a free-running count of vectors.
	 * More than half a ring pending means the host lost the race, but the
	 * next vectors are still valid: moving the read pointer to a guessed
	 * position would discard them (the prototype tried exactly that on
	 * hardware).  The walk is therefore bounded per drain and whatever is
	 * left stays pending for the next interrupt.
	 */
	pending = (wptr - rptr) & mask;
	if (pending > mask / 2) {
		u32 lost = (u32)((pending - mask / 2) /
				 (LOONGGPU_IH_IV_BYTES / sizeof(u32)));

		ih->overruns++;
		/*
		 * "lost" here means the drain stopped short of the write pointer
		 * and left vectors for the next interrupt, not that they were
		 * discarded: the count is an upper bound on what was deferred.
		 */
		ih->lost_ivs += lost;
		dev_warn_ratelimited(adev->drm.dev,
				     "IH overrun: %u dwords pending, draining at most half a ring (%u vectors may be lost, %u total)\n",
				     pending, lost, ih->lost_ivs);
	}

	u32 limit = mask / 2;

	/* The controller publishes the vector before advancing HOST_INT. */
	dma_rmb();
	while (rptr != wptr && handled < limit) {
		struct loonggpu_iv iv;
		u32 *dw = (u32 *)((u8 *)ih->ring + rptr * sizeof(u32));

		loonggpu_ih_decode(dw, &iv);
		loonggpu_ih_dispatch(adev, &iv);

		rptr = (rptr + LOONGGPU_IH_IV_BYTES / sizeof(u32)) & mask;
		handled++;
	}

	ih->rptr = rptr;
	loonggpu_ih_set_rptr(adev, rptr);
	spin_unlock_irqrestore(&ih->lock, flags);

	return handled;
}

/* Shared host facts: disagreement is a build failure, not a new encoding. */
_Static_assert(LOONGGPU_REG_HOST_INT == LOONGGPU_SPEC_HOST_INT,
	       "HOST_INT source agreement");
_Static_assert(LOONGGPU_INT_CLEAR == LOONGGPU_SPEC_HOST_INT_CLEAR_MASK,
	       "HOST_INT_CLEAR_MASK source agreement");
_Static_assert(LOONGGPU_INT_RPTR_MASK == LOONGGPU_SPEC_HOST_INT_RPTR_MASK,
	       "HOST_INT_RPTR_MASK source agreement");

_Static_assert(LOONGGPU_INT_ACK_SHIFT == LOONGGPU_SPEC_HOST_INT_ACK_SHIFT &&
	       (LOONGGPU_INT_RPTR_MASK << LOONGGPU_INT_ACK_SHIFT) ==
	       LOONGGPU_SPEC_HOST_INT_ACK_MASK, "IH accepted pointer agreement");
_Static_assert(LOONGGPU_INT_AFULL == LOONGGPU_SPEC_HOST_INT_AFULL_MASK,
	       "IH full status agreement");
