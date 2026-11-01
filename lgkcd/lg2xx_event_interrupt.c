/*
 * Copyright 2014 Advanced Micro Devices, Inc.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE COPYRIGHT HOLDER(S) OR AUTHOR(S) BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 */

#include "kcd_priv.h"
#include "kcd_events.h"
#include "loonggpu_lgkcd.h"
#include "kcd_smi_events.h"
#include "kcd_debug.h"
#include "loonggpu_ids.h"

struct lg2xx_ih_ring_entry {
	union {
		struct {
			uint32_t source_id : 8;
			uint32_t pasid : 16;
			uint32_t reversed : 4;
			uint32_t vmid : 4;
		} bitfields0;
		uint32_t data0;
	};

	uint32_t data1; /* reserved */
	uint32_t data2; /* event id */
	uint32_t data3;
};

static bool lg2xx_event_interrupt_isr(struct kcd_node *dev,
					const uint32_t *ih_ring_entry,
					uint32_t *patched_ihre,
					bool *patched_flag)
{
	const struct lg2xx_ih_ring_entry *ihre =
			(const struct lg2xx_ih_ring_entry *)ih_ring_entry;

	/*
	 * A CPIPE IV arriving here is the only positive proof that the
	 * attribution above it is not dropping every interrupt.  Gated by the
	 * kcd_abi_trace parameter.
	 */
	if (unlikely(kcd_abi_trace) &&
	    ihre->bitfields0.source_id == LOONGGPU_LG200_SRCID_CPIPE)
		pr_info_ratelimited("kcd-abi CPIPE ISR reached: pasid=%u vmid=%u ctx=0x%x\n",
				    ihre->bitfields0.pasid,
				    ihre->bitfields0.vmid,
				    ihre->data2);

	/*
	 * MMU page faults are admitted in both retry modes: with retry enabled
	 * they take the graceful restore-and-retry path, and with retry
	 * disabled they still have to be seen, because a fault that reaches no
	 * handler leaves the faulting engine waiting until its job times out
	 * with nothing in the log to say why.  The handler decides what a
	 * non-retryable fault means.
	 */
	return ihre->bitfields0.source_id == LOONGGPU_LG200_SRCID_CPIPE ||
	       ihre->bitfields0.source_id == LOONGGPU_LG200_SRCID_SQ_INTERRUPTMSG ||
	       ihre->bitfields0.source_id == KCD_IRQ_FENCE_SOURCEID ||
	       ihre->bitfields0.source_id == LOONGGPU_LG200_SRCID_MMU_PAGE_FAULT;
}

static void lg2xx_event_interrupt_wq(struct kcd_node *dev,
					const uint32_t *ih_ring_entry)
{
	const struct lg2xx_ih_ring_entry *ihre =
			(const struct lg2xx_ih_ring_entry *)ih_ring_entry;
	uint32_t context_id = ihre->data2 & 0xfffffff;
	uint32_t pasid = ihre->bitfields0.pasid;
	uint32_t vmid = ihre->bitfields0.vmid;
	uint32_t queue_id, trap_mask;

	/*
	 * The LG200 event vector carries the VMID but not the PASID for MMU
	 * page faults, so a fault from a compute VM arrives as "vmid N pasid
	 * 0".  Recover the PASID from the VMID before using it: the KCD queue
	 * manager allocated the VMID and is the only place that knows which
	 * PASID it belongs to (kcd_dqm_vmid_to_pasid), while the KGD manager's
	 * table does not describe the KCD VMIDs and stays a fallback.  Passing
	 * the raw zero on made loonggpu_vm_handle_fault() look the VM up under
	 * PASID 0, find nothing, and report a handleable fault as unresolvable.
	 */
	if (!pasid)
		pasid = kcd_dqm_vmid_to_pasid(dev->dqm, vmid);
	if (!pasid)
		pasid = loonggpu_vmid_to_pasid(dev->adev, vmid);

	if (ihre->bitfields0.source_id == LOONGGPU_LG200_SRCID_CPIPE)
		kcd_signal_event_interrupt(pasid, context_id, 28);
	else if (ihre->bitfields0.source_id == LOONGGPU_LG200_SRCID_MMU_PAGE_FAULT) {
		loonggpu_lgkcd_gpuvm_fault(dev->adev, pasid, vmid, 0,
			(uint64_t)(ihre->data3 & 0xffff) << 32 | ihre->data2,
			ihre->data3 >> 28);
	} else if (ihre->bitfields0.source_id == LOONGGPU_LG200_SRCID_SQ_INTERRUPTMSG) {
		queue_id = ihre->data1 & 0xffff;
		trap_mask = ihre->data2;
		kcd_set_dbg_ev_from_interrupt(dev, pasid, queue_id, trap_mask, NULL, 0);
	} else if (KCD_IRQ_IS_FENCE(KCD_IRQ_FENCE_CLIENTID, ihre->bitfields0.source_id))
		kcd_process_close_interrupt_drain(ihre->data3);
}

const struct kcd_event_interrupt_class event_interrupt_class_lg2xx = {
	.interrupt_isr = lg2xx_event_interrupt_isr,
	.interrupt_wq = lg2xx_event_interrupt_wq,
};
