// SPDX-License-Identifier: MIT
/* LG200 HIQ control and a firmware-managed MQ in the client's GPUVM. */
#include <linux/delay.h>
#include <linux/overflow.h>

#include "loonggpu_cpipe.h"
#include "loonggpu_drv.h"
#include "loonggpu_fwq.h"
#include "loonggpu_reset.h"
#include "loonggpu_ttm.h"
#include "loonggpu_vm.h"

/* The control reply lives in the kernel GART, separately from both the
 * ring fence at offset zero and the writable MQ in the process GPUVM. */
#define HIQ_REPLY_OFFSET 64

/* A successful control reply only describes HIQ packet consumption.
 * In particular UNMAP callers must already have retired all MQ jobs. */
static int loonggpu_cpipe_control_locked(struct loonggpu_vm *vm, u32 frame[32], u32 count,
					bool *published)
{
	struct loonggpu_ring *hiq = &vm->adev->cpipe;
	u64 *reply = (void *)hiq->wb + HIQ_REPLY_OFFSET;
	u64 seq;
	int ret;

	if (published)
		*published = false;
	loonggpu_reset_assert_held(vm->adev);
	lockdep_assert_held(&vm->adev->cpipe_control_lock);
	seq = ++vm->adev->cpipe_control_seq;
	ret = loonggpu_fwq_emit_wb64(frame + count, 32 - count,
				     hiq->wb_gpu_addr + HIQ_REPLY_OFFSET, seq);
	if (ret < 0)
		return ret;
	count += ret;
	mutex_lock(&hiq->emit_lock);
	ret = loonggpu_ring_check_space(hiq, count);
	if (!ret)
		ret = loonggpu_ring_emit(hiq, frame, count);
	if (!ret) {
		if (published)
			*published = true;
		if (!loonggpu_ring_kick_checked(hiq)) {
			dev_err(vm->adev->drm.dev, "VM %u HIQ control PUBLISH_UNCERTAIN\n", vm->id);
			ret = -EIO;
		}
	}
	mutex_unlock(&hiq->emit_lock);
	if (!ret) {
		unsigned long deadline = jiffies + msecs_to_jiffies(100);

		for (;;) {
			bool expired = time_after_eq(jiffies, deadline);

			loonggpu_bo_dma_sync(hiq->wb_bo, DMA_FROM_DEVICE);
			if (READ_ONCE(*reply) == seq)
				return 0;
			if (expired) {
				ret = -ETIMEDOUT;
				break;
			}
			usleep_range(50, 100);
		}
	}
	return ret;
}

static int loonggpu_cpipe_map(struct loonggpu_vm *vm)
{
	u64 base = vm->gpuvm.kernel_alloc_node.va.addr;
	struct loonggpu_mqd mqd;
	u32 frame[32];
	int n, ret;
	bool published;

	lockdep_assert_held(&vm->bind_admission_lock);
	lockdep_assert_held(&vm->lock);
	if (!vm->mq_cpu || !vm->pasid || !vm->pgd_ready)
		return -EINVAL;
	if (READ_ONCE(vm->adev->mq_faulted))
		return -EIO;
	if (vm->mq_mapped)
		return -EBUSY;
	/* The queue ID namespace belongs to the PASID. Its first MQ is ID 0. */
	loonggpu_mqd_init(&mqd, base, base + LOONGGPU_MQ_CONSUMER_OFFSET,
			  base + LOONGGPU_MQ_PRODUCER_OFFSET,
			  LOONGGPU_MQ_LENGTH_DW, vm->pasid, 0,
			  loonggpu_fwq_queue_type(LOONGGPU_FWQ_TYPE_COMPUTE, true),
			  0, 0, 0);
	if (!loonggpu_mqd_valid(&mqd))
		return -EINVAL;
	n = loonggpu_fwq_emit_map_process(frame, ARRAY_SIZE(frame), vm->pasid,
					  vm->pd_addr, 0, 0, 0);
	if (n < 0)
		return n;
	ret = loonggpu_fwq_emit_map_queue(frame + n, ARRAY_SIZE(frame) - n, &mqd);
	if (ret < 0)
		return ret;
	mutex_lock(&vm->adev->cpipe_control_lock);
	ret = loonggpu_cpipe_control_locked(vm, frame, n + ret, &published);
	mutex_unlock(&vm->adev->cpipe_control_lock);
	/* A lost reply can leave a live firmware reference. Keep its owner. */
	if (published) {
		vm->mq_mapped = true;
		vm->mq_parked = false;
		vm->mq_epoch = atomic_read(&vm->adev->vmid_gen);
	}
	return ret;
}

static int loonggpu_cpipe_unmap(struct loonggpu_vm *vm)
{
	u32 frame[32];
	bool published;
	int ret;

	lockdep_assert_held(&vm->lock);
	if (!vm->mq_mapped)
		return 0;
	if (READ_ONCE(vm->adev->mq_faulted))
		return -EIO;
	/* A firmware restart can discard its PASID registration. An UNMAP
	 * reply in the current generation can release the registration only
	 * after the previous submission actually completed. */
	if (vm->last_use[LOONGGPU_RING_CPIPE] &&
	    dma_fence_get_status(vm->last_use[LOONGGPU_RING_CPIPE]) <= 0)
		return -EIO;
	ret = loonggpu_fwq_emit_unmap_queue(frame, ARRAY_SIZE(frame),
					    LOONGGPU_UNMAP_FILTER_BY_PASID,
					    vm->pasid);
	if (ret < 0)
		return ret;
	mutex_lock(&vm->adev->cpipe_control_lock);
	ret = loonggpu_cpipe_control_locked(vm, frame, ret, &published);
	/* The checked kick published UNMAP before its missing writeback.
	 * A fresh writeback on the same HIQ confirms that prefix in order.
	 * Keep the control slot exclusive across both sequence numbers. */
	if (ret == -ETIMEDOUT && published)
		ret = loonggpu_cpipe_control_locked(vm, frame, 0, NULL);
	mutex_unlock(&vm->adev->cpipe_control_lock);
	if (!ret) {
		vm->mq_mapped = false;
	} else if (published) {
		/* Firmware may already have withdrawn this PASID. Block queue
		 * operations until IH and the firmware queues are rebuilt. */
		WRITE_ONCE(vm->adev->mq_faulted, true);
		loonggpu_vm_ban_reason(vm, LOONGGPU_VM_DEAD_RETIREMENT, ret);
		loonggpu_reset_request_mq_recovery(vm->adev);
	}
	return ret;
}

static void loonggpu_cpipe_clear(struct loonggpu_vm *vm)
{
	memset(vm->mq_cpu, 0, LOONGGPU_MQ_SIZE);
	dma_wmb();
	vm->mq_tail = 0;
}

/* The CPIPE scheduler has one execution credit across all entities. The
 * worker has withdrawn the preceding VM before taking this VM's locks. */
int loonggpu_cpipe_restore(struct loonggpu_vm *vm)
{
	int ret;

	lockdep_assert_held(&vm->bind_admission_lock);
	/* A withdrawal with a lost reply retains the owner and mq_mapped.
	 * Firmware may already have removed the queue in this generation. */
	if (vm->mq_mapped && vm->mq_epoch == atomic_read(&vm->adev->vmid_gen) &&
	    atomic_read(&vm->adev->mq_slot_state) == LOONGGPU_MQ_SLOT_LIVE)
		return 0;
	if (!vm->mq_claimed) {
		if (atomic_cmpxchg(&vm->adev->mq_slot_state, LOONGGPU_MQ_SLOT_FREE,
				   LOONGGPU_MQ_SLOT_CREATING) != LOONGGPU_MQ_SLOT_FREE)
			return -EBUSY;
		WRITE_ONCE(vm->mq_claimed, true);
	}

	if (vm->mq_mapped)
		atomic_set(&vm->adev->mq_slot_state, LOONGGPU_MQ_SLOT_RETIRING);
	ret = loonggpu_cpipe_unmap(vm);
	if (!ret) {
		atomic_set(&vm->adev->mq_slot_state, LOONGGPU_MQ_SLOT_CREATING);
		loonggpu_cpipe_clear(vm);
		ret = loonggpu_cpipe_map(vm);
	}
	if (!ret) {
		atomic_set(&vm->adev->mq_slot_state, LOONGGPU_MQ_SLOT_LIVE);
	} else if (vm->mq_mapped || vm->mq_parked) {
		atomic_set(&vm->adev->mq_slot_state, LOONGGPU_MQ_SLOT_RETAINED);
		if (ret != -EAGAIN)
			loonggpu_vm_ban_reason(vm, LOONGGPU_VM_DEAD_RETIREMENT, ret);
	} else {
		WRITE_ONCE(vm->mq_claimed, false);
		atomic_set(&vm->adev->mq_slot_state, LOONGGPU_MQ_SLOT_FREE);
	}
	return ret;
}

int loonggpu_cpipe_publish(struct loonggpu_vm *vm, const u32 *stream, u32 count,
			   void (*issue)(void *), void *data)
{
	struct loonggpu_ring *hiq = &vm->adev->cpipe;
	void *mq = vm->mq_cpu;
	struct dma_fence *previous = vm->last_use[LOONGGPU_RING_CPIPE];
	u64 next;
	u32 doorbell[3], bytes, pos, pad;
	int n, ret;

	lockdep_assert_held(&vm->pt_lock);
	loonggpu_reset_assert_held(vm->adev);
	if (READ_ONCE(vm->adev->mq_faulted) || !vm->mq_mapped ||
	    vm->mq_epoch != atomic_read(&vm->adev->vmid_gen))
		return -EIO;
	if (!count)
		return -EINVAL;
	/* Even at the last dword there must be room for both NOP padding
	 * and a contiguous stream, leaving the ring distinguishably nonfull. */
	if (count > LOONGGPU_MQ_LENGTH_DW / 2)
		return -E2BIG;
	bytes = count * sizeof(u32);
	pos = vm->mq_tail % LOONGGPU_PAGE_SIZE;
	pad = pos + bytes > LOONGGPU_PAGE_SIZE ? LOONGGPU_PAGE_SIZE - pos : 0;
	if (check_add_overflow(vm->mq_tail, (u64)pad + bytes, &next))
		return -EOVERFLOW;
	/* One credit serializes the entire MQ. Reuse its slots only after the
	 * kernel completion of the previous publication and check that the
	 * consumer still names that exact tail. A shared cursor alone cannot
	 * grant ownership of the next region.
	 */
	if (previous) {
		ret = dma_fence_get_status(previous);
		if (ret <= 0)
			return ret ?: -EBUSY;
	}
	if (READ_ONCE(*(u64 *)(mq + LOONGGPU_MQ_CONSUMER_OFFSET)) != vm->mq_tail)
		return -EIO;

	n = loonggpu_fwq_emit_doorbell(doorbell, ARRAY_SIZE(doorbell), vm->pasid, 0);
	if (n < 0)
		return n;
	mutex_lock(&hiq->emit_lock);
	ret = loonggpu_ring_check_space(hiq, n);
	if (!ret)
		ret = loonggpu_ring_emit(hiq, doorbell, n);
	if (!ret) {
		if (pad) {
			/* MCS NOP is one zero dword. Leave every packet contiguous. */
			memset(mq + pos, 0, pad);
			pos = 0;
		}
		memcpy(mq + pos, stream, bytes);
		issue(data);
		dma_wmb();
		WRITE_ONCE(*(u64 *)(mq + LOONGGPU_MQ_PRODUCER_OFFSET), next);
		dma_wmb();
		vm->mq_tail = next;
		if (!loonggpu_ring_kick_checked(hiq)) {
			/* Firmware could already have seen the producer. Leave
			 * its fence and ticket installed and forbid replay.
			 */
			dev_err(vm->adev->drm.dev,
				"VM %u MQ tail %llu PUBLISH_UNCERTAIN\n", vm->id, next);
			loonggpu_vm_ban_reason(vm, LOONGGPU_VM_DEAD_RETIREMENT, -EIO);
			loonggpu_reset_schedule(vm->adev);
			ret = -EIO;
		}
	}
	mutex_unlock(&hiq->emit_lock);
	return ret;
}

/* Prepare private MQ storage before accepting any jobs. Logical queues in
 * different VMs can coexist while only a scheduled VM occupies firmware. */
int loonggpu_cpipe_open(struct loonggpu_vm *vm)
{
	unsigned long deadline = jiffies + msecs_to_jiffies(2000);
	int ret;

	for (;;) {
		struct dma_fence *pending = NULL;

		mutex_lock(&vm->bind_admission_lock);
		ret = loonggpu_reset_admission_trylock(vm->adev);
		if (ret) {
			long remaining = (long)(deadline - jiffies);

			mutex_unlock(&vm->bind_admission_lock);
			if (ret != -EAGAIN)
				break;
			/* Reset may have claimed the device after queue selection.
			 * Keep the preparation dependency while admission waits. */
			if (remaining <= 0) {
				ret = -ETIMEDOUT;
				break;
			}
			ret = loonggpu_reset_wait_recovery(vm->adev, remaining);
			if (ret)
				break;
			usleep_range(50, 100);
			continue;
		}
		down_write(&vm->lock);
		if (loonggpu_vm_state(vm) != LOONGGPU_VM_STATE_LIVE)
			ret = -ENOENT;
		else if (vm->mq_users) {
			if (vm->mq_users >= vm->adev->max_queues)
				ret = -ENOSPC;
			else
				vm->mq_users++;
		} else {
			if (!vm->mq_cpu) {
				/* An earlier graphics submit can still be using this VM
				 * at the first compute dispatch. Wait outside the VM
				 * writer before installing the private PTEs. */
				mutex_lock(&vm->pt_lock);
				ret = loonggpu_vm_pending_use(vm, &pending);
				mutex_unlock(&vm->pt_lock);
				if (!ret)
					ret = loonggpu_vm_prepare_mq(vm);
			}
			if (!ret)
				vm->mq_users = 1;
		}
		up_write(&vm->lock);
		loonggpu_reset_read_unlock(vm->adev);
		mutex_unlock(&vm->bind_admission_lock);
		if (pending) {
			long remaining = (long)(deadline - jiffies);
			long done = remaining > 0 ?
				dma_fence_wait_timeout(pending, false, remaining) : 0;

			ret = done > 0 ? dma_fence_get_status(pending) : -ETIMEDOUT;
			dma_fence_put(pending);
			if (ret < 0)
				break;
			continue;
		}
		break;
	}
	return ret;
}

/* Admission serializes withdrawal with close and VM teardown. The scheduler
 * may also withdraw a VM with live entities between completed jobs. */
static int loonggpu_cpipe_withdraw_locked(struct loonggpu_vm *vm)
{
	int ret;

	lockdep_assert_held(&vm->bind_admission_lock);
	lockdep_assert_held(&vm->lock);
	if (!vm->mq_claimed)
		return 0;
	atomic_set(&vm->adev->mq_slot_state, LOONGGPU_MQ_SLOT_RETIRING);
	ret = loonggpu_cpipe_unmap(vm);
	if (!ret) {
		loonggpu_cpipe_clear(vm);
		vm->mq_parked = false;
		WRITE_ONCE(vm->mq_claimed, false);
		atomic_set(&vm->adev->mq_slot_state, LOONGGPU_MQ_SLOT_FREE);
	} else {
		atomic_set(&vm->adev->mq_slot_state, LOONGGPU_MQ_SLOT_RETAINED);
	}
	return ret;
}

int loonggpu_cpipe_retire(struct loonggpu_vm *vm)
{
	int ret;

	lockdep_assert_held(&vm->bind_admission_lock);
	if (vm->mq_users)
		return -EBUSY;
	if (!vm->mq_claimed)
		return 0;
	/* Bind admission is held. If reset owns the writer, keep the claim
	 * for another withdrawal after recovery. */
	ret = loonggpu_reset_read_trylock(vm->adev);
	if (ret) {
		atomic_set(&vm->adev->mq_slot_state, LOONGGPU_MQ_SLOT_RETAINED);
		return ret;
	}
	down_write(&vm->lock);
	ret = loonggpu_cpipe_withdraw_locked(vm);
	up_write(&vm->lock);
	loonggpu_reset_read_unlock(vm->adev);
	return ret;
}

/* The single scheduler credit is held until the tail, writeback and any
 * dispatch receipt complete. Transfer only that retired VM's registration,
 * without nesting the two VMs' admission or page-table locks. */
int loonggpu_cpipe_switch_vm(struct loonggpu_vm *target)
{
	struct loonggpu_device *adev = target->adev;
	struct loonggpu_vm *owner = NULL;
	unsigned long deadline = jiffies + msecs_to_jiffies(2000);
	unsigned long flags;
	unsigned int id;
	int ret;

	if (READ_ONCE(target->mq_claimed) ||
	    atomic_read(&adev->mq_slot_state) == LOONGGPU_MQ_SLOT_FREE)
		return 0;

	spin_lock_irqsave(&adev->vmid_lock, flags);
	for (id = 1; id < ARRAY_SIZE(adev->vmid_vm); id++) {
		struct loonggpu_vm *vm = adev->vmid_vm[id];

		if (vm && READ_ONCE(vm->mq_claimed)) {
			owner = vm;
			drm_gpuvm_get(&vm->gpuvm);
			break;
		}
	}
	spin_unlock_irqrestore(&adev->vmid_lock, flags);
	if (!owner)
		return 0; /* Last close already withdrew it. */
	/* A VM_BIND may allocate under admission. As in job_lock_vm, avoid
	 * waiting on reclaim while this worker owes the scheduler a fence. */
	for (;;) {
		ret = loonggpu_reset_read_trylock(adev);
		if (!ret) {
			ret = -EAGAIN;
			if (mutex_trylock(&owner->bind_admission_lock)) {
				if (down_write_trylock(&owner->lock)) {
					ret = loonggpu_cpipe_withdraw_locked(owner);
					up_write(&owner->lock);
				}
				mutex_unlock(&owner->bind_admission_lock);
			}
			loonggpu_reset_read_unlock(adev);
		}
		if (ret != -EAGAIN)
			break;
		if (time_after_eq(jiffies, deadline)) {
			ret = -ETIMEDOUT;
			break;
		}
		usleep_range(1000, 2000);
	}
	drm_gpuvm_put(&owner->gpuvm);
	return ret;
}

void loonggpu_cpipe_close(struct loonggpu_vm *vm)
{
	bool last;
	int ret;

	mutex_lock(&vm->bind_admission_lock);
	down_write(&vm->lock);
	last = !WARN_ON_ONCE(!vm->mq_users) && !--vm->mq_users;
	up_write(&vm->lock);
	if (last) {
		ret = loonggpu_cpipe_retire(vm);
		if (ret && ret != -EBUSY && ret != -EAGAIN)
			loonggpu_vm_ban_reason(vm, LOONGGPU_VM_DEAD_RETIREMENT, ret);
	}
	mutex_unlock(&vm->bind_admission_lock);
}

int loonggpu_cpipe_suspend(struct loonggpu_device *adev)
{
	unsigned int id;

	loonggpu_reset_assert_exclusive(adev);
	if (atomic_read(&adev->mq_slot_state) == LOONGGPU_MQ_SLOT_FREE)
		return 0;

	for (id = 1; id < ARRAY_SIZE(adev->vmid_vm); id++) {
		struct loonggpu_vm *vm;
		unsigned long flags;
		int ret = 0;

		spin_lock_irqsave(&adev->vmid_lock, flags);
		vm = adev->vmid_vm[id];
		if (vm)
			drm_gpuvm_get(&vm->gpuvm);
		spin_unlock_irqrestore(&adev->vmid_lock, flags);
		if (!vm)
			continue;
		down_write(&vm->lock);
		if (vm->mq_mapped) {
			ret = loonggpu_cpipe_unmap(vm);
			if (!ret)
				vm->mq_parked = true;
			else if (ret == -ETIMEDOUT)
				loonggpu_vm_ban_reason(vm, LOONGGPU_VM_DEAD_RETIREMENT, ret);
		}
		up_write(&vm->lock);
		drm_gpuvm_put(&vm->gpuvm);
		if (ret)
			return ret;
	}
	return 0;
}
