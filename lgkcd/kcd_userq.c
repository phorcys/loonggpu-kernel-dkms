// SPDX-License-Identifier: MIT
/*
 * CPIPE user-mode compute queues: KCD-side bridge.
 *
 * Compute on LG200/LG210 is a user-queue engine: the kernel does not stream a
 * command ring at the CP.  Userspace owns an MCS ring, and the kernel's only
 * jobs are to hand the firmware the queue's MQD and to ring the doorbell after
 * new packets are published.
 *
 * This file owns the firmware ABI for that handoff, so no other file needs to
 * know the MQD layout.  It reuses the packet manager and HIQ of the /dev/kcd
 * compute path, so the DRM frontend emits the same MAP_QUEUE / DOORBELL /
 * UNMAP_QUEUE packets as that path.
 *
 * Two entry points are offered:
 *   kcd_userq_*            - takes struct kcd_dev *, callable inside lgkcd/
 *   loonggpu_lgkcd_userq_* - takes struct loonggpu_device *, for the DRM side
 */

#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/types.h>

#include "kcd_priv.h"
#include "kcd_kernel_queue.h"
#include "kcd_device_queue_manager.h"
#include "kcd_pm_headers_lg2xx.h"
#include "kcd_mqd_manager_lg2xx.h"
#include "loonggpu_lgkcd.h"

/*
 * Build the firmware MQD for one queue.  This is the image copied into the
 * MAP_QUEUE packet, so its layout is a hardware ABI and must stay identical to
 * struct lg2xx_mqd.
 */
static void kcd_userq_build_mqd(struct kcd_userq_mqd *mqd, u32 pasid,
				u32 queue_id, u64 queue_va, u64 queue_size)
{
	memset(mqd, 0, sizeof(*mqd));

	mqd->base_addr_lo = lower_32_bits(queue_va);
	mqd->base_addr_hi = upper_32_bits(queue_va);
	/*
	 * rd_ptr and wr_ptr are the ADDRESSES of the queue's own 64-bit index
	 * counters, not offsets inside the ring: the firmware reads the index to
		 * consume from through wr_ptr and writes the consumed position back
		 * through rd_ptr.  The counters are adjacent in a 64-byte block immediately
	 * before queue_va.  queue_va itself is the MCS ring base, so the stream
	 * starts at byte 0 and can wrap across the whole ring without traversing
	 * the index block.
	 */
	mqd->rd_ptr_lo = lower_32_bits(queue_va - LOONGGPU_USERQ_INDEX_SIZE + 8);
	mqd->rd_ptr_hi = upper_32_bits(queue_va - LOONGGPU_USERQ_INDEX_SIZE + 8);
	mqd->wr_ptr_lo = lower_32_bits(queue_va - LOONGGPU_USERQ_INDEX_SIZE);
	mqd->wr_ptr_hi = upper_32_bits(queue_va - LOONGGPU_USERQ_INDEX_SIZE);
	mqd->length = div_u64(queue_size, 4);
	mqd->pasid = pasid;
	mqd->queue_id = queue_id;
	/* Same encoding as the KCD compute MQD in kcd_mqd_manager_lg2xx.c. */
	mqd->queue_type = KCD_QUEUE_TYPE_COMPUTE | 0x10;
	/* LG200 has no doorbell aperture: has_doorbells is set on LG210 only.
	 * The doorbell is rung through the HIQ on both parts, so no aperture
	 * offset is programmed here. */
	mqd->doorbell_offset = 0;
}

/*
 * Send MAP_PROCESS for the owning process before MAP_QUEUE.
 *
 * The firmware needs the PASID's page directory before it can translate a
 * queue's virtual addresses; without one it never consumes the ring and never
 * raises a CPIPE interrupt.  The page directory is the VM's root PD, the same
 * value the KCD path programs through qpd->page_table_base.
 */
static int kcd_userq_map_process(struct kcd_dev *kcd, u32 pasid, u64 pgd_base)
{
	struct device_queue_manager *dqm;
	struct packet_manager *pm;
	struct pm_map_process *packet;
	unsigned int *buffer;
	int retval;
	int size = sizeof(*packet) / sizeof(u32);

	if (!kcd || !kcd->init_complete || !kcd->nodes[0])
		return -ENODEV;
	dqm = kcd->nodes[0]->dqm;
	if (!dqm)
		return -ENODEV;
	pm = &dqm->packet_mgr;

	dqm_lock(dqm);
	if (loonggpu_cpipe_resources_quarantined(dqm->dev->adev)) {
		retval = -EBUSY;
		goto out_dqm;
	}
	if (dqm->is_hws_hang || dqm->is_resetting) {
		retval = -EIO;
		goto out_dqm;
	}
	mutex_lock(&pm->lock);
	retval = kq_acquire_packet_buffer(pm->priv_queue, size, &buffer, false);
	if (retval) {
		mutex_unlock(&pm->lock);
		goto out_dqm;
	}

	packet = (struct pm_map_process *)buffer;
	memset(packet, 0, sizeof(*packet));
	packet->cmd32 = LG2XX_SCMD32(LG2XX_SCMD32_OP_MAP_PROCESS, 0);
	packet->pasid = pasid;
	packet->pgd_base_addr_lo = lower_32_bits(pgd_base);
	packet->pgd_base_addr_hi = upper_32_bits(pgd_base);
	kcd_abi_trace_packet("USERQ_MAP_PROCESS", packet, size);

	retval = kq_submit_packet(pm->priv_queue);
	if (retval)
		kq_rollback_packet(pm->priv_queue);
	mutex_unlock(&pm->lock);
out_dqm:
	dqm_unlock(dqm);

	if (!retval)
		pr_debug("userq: mapped process pasid=0x%x pgd=0x%llx\n",
			 pasid, pgd_base);
	return retval;
}

int kcd_userq_create(struct kcd_dev *kcd, u32 pasid, u32 queue_id,
		     u64 queue_va, u64 queue_size)
{
	struct device_queue_manager *dqm;
	struct packet_manager *pm;
	struct pm_map_queues *packet;
	struct kcd_userq_mqd mqd;
	unsigned int *buffer;
	int retval;
	int size = sizeof(*packet) / sizeof(u32);

	if (!kcd || !kcd->init_complete || !kcd->nodes[0])
		return -ENODEV;
	dqm = kcd->nodes[0]->dqm;
	if (!dqm)
		return -ENODEV;
	pm = &dqm->packet_mgr;

	kcd_userq_build_mqd(&mqd, pasid, queue_id, queue_va, queue_size);

	dqm_lock(dqm);
	if (loonggpu_cpipe_resources_quarantined(dqm->dev->adev)) {
		retval = -EBUSY;
		goto out_dqm;
	}
	if (dqm->is_hws_hang || dqm->is_resetting) {
		retval = -EIO;
		goto out_dqm;
	}
	mutex_lock(&pm->lock);
	retval = kq_acquire_packet_buffer(pm->priv_queue, size, &buffer, false);
	if (retval) {
		mutex_unlock(&pm->lock);
		goto out_dqm;
	}

	packet = (struct pm_map_queues *)buffer;
	memset(packet, 0, sizeof(*packet));
	packet->cmd32 = LG2XX_SCMD32(LG2XX_SCMD32_OP_MAP_QUEUE, 0);
	memcpy(&packet->mqd, &mqd, sizeof(mqd));
	kcd_abi_trace_packet("USERQ_MAP_QUEUE", packet, size);

	retval = kq_submit_packet(pm->priv_queue);
	if (retval)
		kq_rollback_packet(pm->priv_queue);
	mutex_unlock(&pm->lock);
out_dqm:
	dqm_unlock(dqm);

	if (!retval)
		pr_debug("userq: mapped queue id=%u pasid=0x%x size=0x%llx\n",
			 queue_id, pasid, queue_size);
	return retval;
}

int kcd_userq_doorbell(struct kcd_dev *kcd, u32 pasid, u32 queue_id)
{
	struct device_queue_manager *dqm;
	int retval;

	if (!kcd || !kcd->init_complete || !kcd->nodes[0])
		return -ENODEV;
	dqm = kcd->nodes[0]->dqm;
	if (!dqm)
		return -ENODEV;
	/* Publishing the write pointer is the whole submit step for a user
	 * queue: the packets are already in userspace memory and the firmware
	 * reads them after this doorbell. */
	dqm_lock(dqm);
	if (loonggpu_cpipe_resources_quarantined(dqm->dev->adev))
		retval = -EBUSY;
	else if (dqm->is_hws_hang || dqm->is_resetting)
		retval = -EIO;
	else
		retval = pm_submit_queue(&dqm->packet_mgr, pasid, queue_id);
	dqm_unlock(dqm);
	return retval;
}

int kcd_userq_destroy(struct kcd_dev *kcd, u32 pasid)
{
	struct device_queue_manager *dqm;
	struct mqd_manager *mqd_mgr;
	int retval;

	if (!kcd || !kcd->init_complete || !kcd->nodes[0])
		return -ENODEV;
	dqm = kcd->nodes[0]->dqm;
	if (!dqm)
		return -ENODEV;
	/*
	 * UNMAP_QUEUE is asynchronous on the HIQ, and the DRM frontend releases
	 * the ring BO and its VM mapping as soon as this function returns, so
	 * merely enqueueing it would leave the firmware able to dereference
	 * freed memory, and would let a later queue with the same PASID and
	 * queue id race the old mapping.  Wait for the completion fence.
	 */
	dqm_lock(dqm);
	if (loonggpu_cpipe_resources_quarantined(dqm->dev->adev)) {
		retval = -EBUSY;
		goto out_unlock;
	}
	if (dqm->is_hws_hang || dqm->is_resetting) {
		retval = -EIO;
		goto quarantine;
	}
	if (!dqm->fence_addr || !dqm->fence_gpu_addr) {
		retval = -ENODEV;
		goto quarantine;
	}

	retval = pm_send_unmap_queue(&dqm->packet_mgr,
				    KCD_UNMAP_QUEUES_FILTER_BY_PASID,
				    pasid, false);
	if (retval)
		goto quarantine;

	*dqm->fence_addr = KCD_FENCE_INIT;
	retval = pm_send_query_status(&dqm->packet_mgr, dqm->fence_gpu_addr,
				      KCD_FENCE_COMPLETED);
	if (!retval)
		retval = lgkcd_fence_wait_timeout(dqm->fence_addr,
						  KCD_FENCE_COMPLETED,
						  queue_preemption_timeout_ms);
	if (retval)
		goto quarantine;

	/* Firmware can abandon UNMAP_QUEUE after a queue stops responding while
	 * still completing the HIQ status query. Check its timeout marker too. */
	mqd_mgr = dqm->mqd_mgrs[KCD_MQD_TYPE_HIQ];
	if (dqm->dev->kcd->has_doorbells &&
	    (!mqd_mgr || !mqd_mgr->read_doorbell_id ||
	     mqd_mgr->read_doorbell_id(dqm->packet_mgr.priv_queue->queue->mqd))) {
		pr_err("userq: HIQ reports an unresponsive queue during unmap\n");
		retval = -ETIME;
		goto quarantine;
	}

	/* Keep the control IB allocated until the completion fence has retired. */
	pm_release_ib(&dqm->packet_mgr);
	goto out_unlock;

quarantine:
	loonggpu_cpipe_quarantine_resources(dqm->dev->adev);

out_unlock:
	dqm_unlock(dqm);
	return retval;
}

/*
 * DRM-facing wrappers.  These exist so loonggpu_drm_userq.c never has to see
 * kcd_priv.h; it only needs the opaque struct kcd_dev pointer that
 * adev->kcd.dev already is.
 */
int loonggpu_lgkcd_userq_create(struct loonggpu_device *adev, u32 pasid,
				u32 queue_id, u64 queue_va, u64 queue_size)
{
	if (!adev->kcd.dev)
		return -ENODEV;
	return kcd_userq_create(adev->kcd.dev, pasid, queue_id,
				queue_va, queue_size);
}

int loonggpu_lgkcd_userq_doorbell(struct loonggpu_device *adev, u32 pasid,
				  u32 queue_id)
{
	if (!adev->kcd.dev)
		return -ENODEV;
	return kcd_userq_doorbell(adev->kcd.dev, pasid, queue_id);
}

int loonggpu_lgkcd_userq_map_process(struct loonggpu_device *adev, u32 pasid,
				   u64 pgd_base)
{
	if (!adev->kcd.dev)
		return -ENODEV;
	return kcd_userq_map_process(adev->kcd.dev, pasid, pgd_base);
}

int loonggpu_lgkcd_userq_destroy(struct loonggpu_device *adev, u32 pasid)
{
	if (!adev->kcd.dev)
		return -ENODEV;
	return kcd_userq_destroy(adev->kcd.dev, pasid);
}
