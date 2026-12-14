// SPDX-License-Identifier: MIT

#include <generated/loonggpu_spec.h>

#include <linux/io.h>

#include "loonggpu_cmd.h"
#include "loonggpu_drv.h"
#include "loonggpu_ih.h"
#include "loonggpu_mmu.h"
#include "loonggpu_ring.h"
#include "loonggpu_vm.h"

static int loonggpu_mmu_exec_phase(struct loonggpu_device *adev, u32 sop,
				   u32 cfg, u32 arg0, u32 arg1,
				   enum loonggpu_cmd_timeout_phase *phase);

static int loonggpu_mmu_exec(struct loonggpu_device *adev, u32 sop, u32 cfg,
			     u32 arg0, u32 arg1)
{
	return loonggpu_mmu_exec_phase(adev, sop, cfg, arg0, arg1, NULL);
}

#define LOONGGPU_ICMD32(mop, sop)	(((mop) & 0xFFu) | (((sop) & 0xFFu) << 8))

#define LOONGGPU_MOP_MMU		6
#define LOONGGPU_SOP_MMU_FTLB		6

#define LOONGGPU_MMU_FLUSH_EN		BIT(0)
#define LOONGGPU_MMU_FLUSH_ALL		BIT(1)
/* Selector: the domain field names one VMID, value 0 means "that VMID". */
#define LOONGGPU_MMU_FLUSH_VMID		0
#define LOONGGPU_MMU_FLUSH_DOMAIN_SHIFT	8

static u32 loonggpu_mmu_flush_pkt(u32 vmid, u32 selector)
{
	return (vmid << LOONGGPU_MMU_FLUSH_DOMAIN_SHIFT) | selector |
	       LOONGGPU_MMU_FLUSH_EN;
}

static int loonggpu_mmu_flush_phase(struct loonggpu_device *adev, u32 pkt,
				    enum loonggpu_cmd_timeout_phase *phase)
{
	u64 ret;

	ret = loonggpu_cmd_exec_cfg_phase(adev,
					  LOONGGPU_ICMD32(LOONGGPU_MOP_MMU,
							  LOONGGPU_SOP_MMU_FTLB),
					  0, pkt, 0, phase);

	return ret == ~0ULL ? -ETIMEDOUT : 0;
}

static int loonggpu_mmu_flush(struct loonggpu_device *adev, u32 pkt)
{
	return loonggpu_mmu_flush_phase(adev, pkt, NULL);
}

int loonggpu_mmu_flush_all(struct loonggpu_device *adev)
{
	return loonggpu_mmu_flush(adev, loonggpu_mmu_flush_pkt(0,
					LOONGGPU_MMU_FLUSH_ALL));
}

int loonggpu_mmu_flush_vmid(struct loonggpu_device *adev, u32 vmid)
{
	return loonggpu_mmu_flush(adev, loonggpu_mmu_flush_pkt(vmid, 0));
}



/* Single-level 512 MiB geometry for the kernel context (spec/hardware/lg200-mmu.yaml). */
#define LOONGGPU_MMU_DIR_CTRL_512M_1LVL                                      \
	((14 << 26 | 0 << 20) | (14 << 16 | 0 << 10) | (LOONGGPU_GART_INDEX_BITS << 6 | 14 << 0))
/* Three-level 1 TiB geometry every client VMID uses. */
#define LOONGGPU_MMU_DIR_CTRL_1T_3LVL                                        \
	((4 << 26 | 36 << 20) | (11 << 16 | 25 << 10) | (11 << 6 | 14 << 0))
/* Fault reporting bits; their exact semantics are UNRESOLVED. */
#define LOONGGPU_MMU_EN_FAULT		0x7fff0000

#define LOONGGPU_SOP_MMU_UEXP		5
#define LOONGGPU_SOP_MMU_UDIR		2
#define LOONGGPU_SOP_MMU_USAFE		3
#define LOONGGPU_SOP_MMU_UPG		4
#define LOONGGPU_SOP_MMU_MMUEN		1

/*
 * MMU fault handling, the same knob the vendor and the refactor expose.
 *
 * The reference default is retry enabled: MMUEN is programmed with MMU_ENABLE
 * alone, the MMU retries a failing access itself and the engine keeps running.
 * The other mode ORs LOONGGPU_MMU_EN_FAULT (0x7fff0000) in, which reports the
 * fault to the host and leaves the faulting engine waiting for a resume this
 * driver does not implement - the wait only ends in a timeout.  This driver
 * used to hardcode the second mode, i.e. the one shape the reference's comment
 * warns about, so every client fault became a silent engine stall instead of a
 * report.  Default to the reference's mode and keep the reporting mode as an
 * explicit bring-up parameter.
 *
 *   -1  auto (resolved to 0: retry enabled, no reports)
 *    0  retry enabled, no reports  (vendor default)
 *    1  retry disabled, faults reported to the host
 */
int loonggpu_noretry = -1;
module_param_named(noretry, loonggpu_noretry, int, 0644);
MODULE_PARM_DESC(noretry,
		 "MMU fault handling: -1 auto = 0, 0 = retry in hardware (default), 1 = report and wait for a resume this driver has not implemented");

/*
 * Invalidate one VMID from the ring.  FLUSH_CTRL takes the VMID in its domain
 * field, the selector (VMID vs all) in bits 1..7 and the enable bit in 0 -
 * the same packet the vendor writes (loonggpu_mmu.c:140-152).
 */
int loonggpu_mmu_ring_flush(struct loonggpu_ring *ring, u32 vmid)
{
	if (!ring || !ring->ready)
		return -ENODEV;
	/* VMID 0 translates this ring's own fetch and writeback addresses.  A
	 * VMID-0 FTLB packet in the ring can invalidate the frame while the pipe
	 * is executing it and leave the pipe unable to retire its fence.  Kernel
	 * window invalidation is therefore command-port-only. */
	if (!vmid)
		return -EOPNOTSUPP;

	return loonggpu_ring_emit_wreg(ring, LOONGGPU_MMU_FLUSH_CTRL_OFFSET,
				       loonggpu_mmu_flush_pkt(vmid,
					LOONGGPU_MMU_FLUSH_VMID));
}

/*
 * Install @pd_addr as the page directory of @vmid and invalidate, as three
 * WREG packets in the ring.  The directory base is an MC-aperture address
 * (loonggpu_bo_gpu_offset() of the root page directory), not a VRAM-window
 * address: hardware walked a different address and faulted when the window
 * bit was set here (HW-BRINGUP-LOG, "UDIR must carry the MC-aperture
 * address").
 */
int loonggpu_mmu_ring_program_vmid(struct loonggpu_ring *ring, u32 vmid, u32 pasid,
				   u64 pd_addr)
{
	u32 reg = LOONGGPU_MMU_PGD_OFFSET(vmid);
	int ret;

	if (!ring || !ring->ready)
		return -ENODEV;
	if (!vmid || vmid >= LOONGGPU_NUM_VMID)
		return -EINVAL;

	/*
	 * VM_BIND first: the command processor will not fetch through a VMID
	 * whose PASID association it has not been told, and the vendor emits
	 * this packet whenever that association is not known to be current
	 * (mmu_emit_pasid_mapping).  Graphics-only VMs use PASID 0.
	 */
	ret = loonggpu_ring_emit_vm_bind(ring, vmid, pasid);
	if (ret)
		return ret;

	ret = loonggpu_ring_emit_wreg(ring, reg, lower_32_bits(pd_addr));
	if (ret)
		return ret;
	ret = loonggpu_ring_emit_wreg(ring, reg + LOONGGPU_MMU_PGD_HI_OFFSET,
				       upper_32_bits(pd_addr));
	if (ret)
		return ret;

	return loonggpu_mmu_ring_flush(ring, vmid);
}

/*
 * The same program+invalidate through the command port (UDIR then FTLB).  It
 * is synchronous and ordered with nothing, so it is only correct where no ring
 * work can be in flight for the VMID.
 */
int loonggpu_mmu_program_vmid_ex(struct loonggpu_device *adev, u32 vmid,
					 u64 pd_addr,
					 enum loonggpu_cmd_timeout_phase *phase)
{
	int ret;

	if (phase)
		*phase = LOONGGPU_CMD_TIMEOUT_NONE;

	if (vmid >= LOONGGPU_NUM_VMID)
		return -EINVAL;

	ret = loonggpu_mmu_exec_phase(adev, LOONGGPU_SOP_MMU_UDIR, vmid,
				      lower_32_bits(pd_addr),
				      upper_32_bits(pd_addr), phase);
	if (ret)
		return ret;

	if (loonggpu_bringup_debug && adev->mmio) {
		u32 reg = LOONGGPU_MMU_PGD_OFFSET(vmid);
		u64 rb = readl(adev->mmio + reg) |
			 ((u64)readl(adev->mmio + reg +
				     LOONGGPU_MMU_PGD_HI_OFFSET) << 32);

		dev_info(adev->drm.dev,
			 "mmu: UDIR vmid %u pd 0x%llx, PGD[%u] reads 0x%llx, flush_ctrl 0x%x\n",
			 vmid, (unsigned long long)pd_addr, vmid,
			 (unsigned long long)rb,
			 readl(adev->mmio + LOONGGPU_MMU_FLUSH_CTRL_OFFSET));
	}

	return loonggpu_mmu_flush_phase(adev, loonggpu_mmu_flush_pkt(vmid, 0),
					phase);
}

int loonggpu_mmu_program_vmid(struct loonggpu_device *adev, u32 vmid,
				      u64 pd_addr)
{
	return loonggpu_mmu_program_vmid_ex(adev, vmid, pd_addr, NULL);
}

#define LOONGGPU_MMU_ENABLE		BIT(0)

static int loonggpu_mmu_exec_phase(struct loonggpu_device *adev, u32 sop,
				   u32 cfg, u32 arg0, u32 arg1,
				   enum loonggpu_cmd_timeout_phase *phase)
{
	u64 ret = loonggpu_cmd_exec_cfg_phase(adev,
					      LOONGGPU_ICMD32(LOONGGPU_MOP_MMU, sop),
					      cfg, arg0, arg1, phase);

	return ret == ~0ULL ? -ETIMEDOUT : 0;
}


int loonggpu_mmu_enable(struct loonggpu_device *adev)
{
	struct loonggpu_gart *gart = &adev->gart;
	int ret, i;

	if (!gart->bo)
		return -EINVAL;

	/* Exception handling, then the kernel page directory (one command: the
	 * two arguments are the low and high halves of its address). */
	ret = loonggpu_mmu_exec(adev, LOONGGPU_SOP_MMU_UEXP, 0, 3, 0);
	if (ret)
		return ret;

	ret = loonggpu_mmu_exec(adev, LOONGGPU_SOP_MMU_UDIR, 0,
				lower_32_bits(gart->table_addr),
				upper_32_bits(gart->table_addr));
	if (ret)
		return ret;

	/* USAFE carries the safe address itself, not an address to translate. */
	ret = loonggpu_mmu_exec(adev, LOONGGPU_SOP_MMU_USAFE, 0,
				lower_32_bits(gart->dummy_addr),
				upper_32_bits(gart->dummy_addr));
	if (ret)
		return ret;

	/*
	 * UPG names the VMID in the command's config field; the arguments are
	 * the geometry word and a reserved zero.  VMID 0 is the kernel's
	 * single-level 512 MiB window, every client VMID is the 1 TiB
	 * three-level geometry.
	 */
	ret = loonggpu_mmu_exec(adev, LOONGGPU_SOP_MMU_UPG, 0,
				LOONGGPU_MMU_DIR_CTRL_512M_1LVL, 0);
	if (ret)
		return ret;

	for (i = 1; i < LOONGGPU_NUM_VMID; i++) {
		ret = loonggpu_mmu_exec(adev, LOONGGPU_SOP_MMU_UPG, i,
					LOONGGPU_MMU_DIR_CTRL_1T_3LVL, 0);
		if (ret)
			return ret;
	}

	/*
	 * Retry on fault, report nothing: the prototype's default on this part
	 * is "retry enabled, fault reporting off", because a driver without a
	 * resume path loses the whole device once a fault vector arrives.  The
	 * tri-state parameter is resolved here, once, the way the refactor does
	 * it; the fault-report bits are the diagnostic mode only.
	 */
	if (loonggpu_noretry < 0)
		loonggpu_noretry = 0;

	{
		u32 mmuen = LOONGGPU_MMU_ENABLE |
			    (loonggpu_noretry ? LOONGGPU_MMU_EN_FAULT : 0);

		dev_info(adev->drm.dev,
			 "mmu: MMUEN 0x%08x (noretry %d, %s)\n", mmuen,
			 loonggpu_noretry,
			 loonggpu_noretry ? "faults reported, engine waits for a resume" :
					    "hardware retries, no reports");

		ret = loonggpu_mmu_exec(adev, LOONGGPU_SOP_MMU_MMUEN, 0,
					mmuen, ~1);
		if (ret)
			return ret;
	}

	return loonggpu_mmu_flush_all(adev);
}

int loonggpu_mmu_disable(struct loonggpu_device *adev)
{
	/*
	 * There is no flush here on purpose: once the MMU is off there is
	 * nothing walking translations, and a flush command through a stopped
	 * MMU can only time out.  "MMUEN with a zero argument disables it" is
	 * the prototype's shape; its exact semantics are UNRESOLVED.
	 */
	return loonggpu_mmu_exec(adev, LOONGGPU_SOP_MMU_MMUEN, 0, 0, ~1);
}


/*
 * Fault resume.
 *
 * With fault reporting enabled (noretry=1) the hardware leaves the faulting
 * engine waiting for the host to decide: SOP_MMU_RETRY, carrying the retry
 * domain and the vmid, resumes it and the access is retried against the page
 * table as it stands now.  The reference implements exactly this
 * (loonggpu-dkms-refactor/loonggpu/loonggpu_mmu.c:278-292) and only calls a
 * fault unresolvable after the retry has been given its chance.  Without it a
 * single client fault costs the VMID its address space and, for VMID 0, the
 * whole device.
 *
 * Four constraints shape the implementation, all of them from the reference
 * (review analysis/lg200-joint-refactor/reviews/v2-mmu-retry-review.md):
 *
 *  - the command port sleeps, so the resume cannot run in the interrupt;
 *  - the VMID must be invalidated before the resume, or the retry walks the
 *    same stale translation and faults again (refactor lgkcd_gpuvm.c:3183-3208);
 *  - an unmapped address can never be retried into success, so it is a ban,
 *    not a retry (refactor :3170-3176); the retries a VM gets are bounded;
 *  - several faults can arrive while one resume is in flight, so the requests
 *    queue instead of overwriting each other.
 */
/* Per VM lifetime: a command ACK alone is not evidence to replenish this. */
#define LOONGGPU_MMU_RETRY_BUDGET	8
/* Lock contention is not a hardware fault: re-queue a bounded number of times. */
#define LOONGGPU_MMU_LOCK_RETRY_MAX	16u
#define LOONGGPU_MMU_LOCK_RETRY_MS	5u

static bool loonggpu_mmu_fault_retry_enable = true;
module_param_named(mmu_fault_retry, loonggpu_mmu_fault_retry_enable, bool, 0644);
MODULE_PARM_DESC(mmu_fault_retry,
		 "resume a reported MMU fault with SOP_MMU_RETRY before banning the VM");

/*
 * A busy VM lock is not an unrecoverable fault.  Put the request back at the
 * tail of the queue (the reference moves with it) so a later worker run can try
 * again; return false when the attempt budget is exhausted or the queue is
 * shutting down, in which case the caller drops the request without banning the
 * VM.  The faulting job then waits for the normal timeout/reset path, which is
 * strictly safer than banning a healthy VM under a transient bind.
 */
static bool loonggpu_mmu_retry_requeue(struct loonggpu_device *adev,
				       struct loonggpu_mmu_fault_req *req)
{
	unsigned long flags;
	u32 next;

	if (++req->attempts >= LOONGGPU_MMU_LOCK_RETRY_MAX)
		return false;

	spin_lock_irqsave(&adev->mmu_fault_lock, flags);
	next = (adev->mmu_fault_tail + 1) % LOONGGPU_MMU_FAULT_QUEUE;
	if (READ_ONCE(adev->mmu_retry_quiescing) || next == adev->mmu_fault_head) {
		spin_unlock_irqrestore(&adev->mmu_fault_lock, flags);
		return false;
	}
	adev->mmu_fault_q[adev->mmu_fault_tail] = *req;
	adev->mmu_fault_tail = next;
	spin_unlock_irqrestore(&adev->mmu_fault_lock, flags);

	return true;
}

static void loonggpu_mmu_retry_work(struct work_struct *work)
{
	struct loonggpu_device *adev =
		container_of(to_delayed_work(work), struct loonggpu_device,
			     mmu_retry_work);
	unsigned long flags;
	u32 drained, count;
	bool retry_later = false;

	/* A request requeued on lock contention must not spend its next
	 * attempt in the same worker invocation. Only this worker dequeues.
	 */
	spin_lock_irqsave(&adev->mmu_fault_lock, flags);
	count = (adev->mmu_fault_tail + LOONGGPU_MMU_FAULT_QUEUE -
		 adev->mmu_fault_head) % LOONGGPU_MMU_FAULT_QUEUE;
	spin_unlock_irqrestore(&adev->mmu_fault_lock, flags);

	for (drained = 0; drained < count; drained++) {
		struct loonggpu_mmu_fault_req req;
		struct loonggpu_vm *vm;
		bool have = false, owner;
		u64 page, addr;
#ifdef __KERNEL__
		u64 covered_gen = 0;
#endif
		int ret;

		spin_lock_irqsave(&adev->mmu_fault_lock, flags);
		if (!adev->mmu_retry_quiescing &&
		    adev->mmu_fault_head != adev->mmu_fault_tail) {
			req = adev->mmu_fault_q[adev->mmu_fault_head];
			adev->mmu_fault_q[adev->mmu_fault_head].vm = NULL;
			adev->mmu_fault_head =
				(adev->mmu_fault_head + 1) % LOONGGPU_MMU_FAULT_QUEUE;
			have = true;
		}
		spin_unlock_irqrestore(&adev->mmu_fault_lock, flags);

		if (!have)
			break;
		vm = req.vm;
		ret = -ENODEV;
		/* Lifecycle teardown drains us before changing hardware state. */
		if (!READ_ONCE(adev->hw_up))
			goto out_put;

		/* A bind may wait for this faulting job; never wait for its locks. */
		if (!down_read_trylock(&vm->lock)) {
			if (loonggpu_mmu_retry_requeue(adev, &req)) {
				/* The queue copy owns the reference now. */
				retry_later = true;
				continue;
			}
			dev_warn_ratelimited(adev->drm.dev,
					     "MMU fault: vmid %u retry dropped, vm lock busy\n",
					     req.vmid);
			goto out_put;
		}
		if (!mutex_trylock(&vm->pt_lock)) {
			up_read(&vm->lock);
			if (loonggpu_mmu_retry_requeue(adev, &req)) {
				/* The queue copy owns the reference now. */
				retry_later = true;
				continue;
			}
			dev_warn_ratelimited(adev->drm.dev,
					     "MMU fault: vmid %u retry dropped, pt lock busy\n",
					     req.vmid);
			goto out_put;
		}
		/*
		 * The reference pins the object, not its hardware ID. Teardown bans
		 * under the VM writer before unmapping/releasing the VMID. Keep the
		 * VM read lock through the command, but release pt_lock before taking
		 * cmd_lock. cmd_lock is a leaf lock and cannot be acquired under the
		 * page-table mutex.
		 */
		spin_lock_irqsave(&adev->vmid_lock, flags);
		owner = adev->vmid_vm[req.vmid] == vm &&
			vm->residency_epoch == req.residency_epoch &&
			(!req.pasid || req.pasid == READ_ONCE(vm->pasid));
		spin_unlock_irqrestore(&adev->vmid_lock, flags);
		if (!owner || READ_ONCE(vm->banned))
			goto out_pt;

		page = adev->gpu_page_size ? adev->gpu_page_size : PAGE_SIZE;
		addr = req.addr & ~(page - 1);
		if (!loonggpu_vm_range_mapped(vm, addr, page) ||
		    vm->fault_retries >= LOONGGPU_MMU_RETRY_BUDGET) {
#ifdef __KERNEL__
			loonggpu_vm_ban_reason(vm, LOONGGPU_VM_DEAD_FAULT, -EFAULT);
#else
			loonggpu_vm_ban(vm);
#endif
			goto out_pt;
		}
		vm->fault_retries++;
#ifdef __KERNEL__
		covered_gen = vm->pt_gen;
#endif
#ifdef __KERNEL__
		mutex_unlock(&vm->pt_lock);
#endif

		/* Failed invalidation cannot make a retry against stale tables safe. */
		ret = loonggpu_mmu_flush_vmid(adev, req.vmid);
		if (!ret)
			ret = loonggpu_mmu_exec(adev, LOONGGPU_ICMD32_SOP_MMU_RETRY, 0,
						(req.port << 16) | (req.vmid << 8), 0);
		if (ret) {
#ifdef __KERNEL__
			loonggpu_vm_ban_reason(vm, LOONGGPU_VM_DEAD_FAULT, ret);
#else
			loonggpu_vm_ban(vm);
#endif
			dev_warn_ratelimited(adev->drm.dev,
					     "MMU fault: vmid %u domain %u retry failed (%d)\n",
					     req.vmid, req.port, ret);
		} else {
			/* Command acceptance is not proof of forward execution progress. */
			atomic64_inc(&adev->mmu_retry_count);
#ifdef __KERNEL__
			mutex_lock(&vm->pt_lock);
			if (vm->invalidated_gen < covered_gen)
				vm->invalidated_gen = covered_gen;
			mutex_unlock(&vm->pt_lock);
#endif
		}
#ifdef __KERNEL__
		goto out_vm;
#else
		goto out_pt;
#endif
#ifdef __KERNEL__
	out_pt:
		mutex_unlock(&vm->pt_lock);
	out_vm:
#else
	out_pt:
		mutex_unlock(&vm->pt_lock);
#endif
		up_read(&vm->lock);
out_put:
		if (ret)
			atomic64_inc(&adev->mmu_retry_failed);
		drm_gpuvm_put(&vm->gpuvm);
	}

	if (retry_later)
		schedule_delayed_work(&adev->mmu_retry_work,
				      msecs_to_jiffies(LOONGGPU_MMU_LOCK_RETRY_MS));
}

void loonggpu_mmu_fault_init(struct loonggpu_device *adev)
{
	spin_lock_init(&adev->mmu_fault_lock);
	adev->mmu_fault_head = 0;
	adev->mmu_fault_tail = 0;
	memset(adev->mmu_fault_q, 0, sizeof(adev->mmu_fault_q));
	atomic64_set(&adev->mmu_fault_count, 0);
	atomic64_set(&adev->mmu_retry_count, 0);
	atomic64_set(&adev->mmu_retry_failed, 0);
	adev->mmu_retry_quiescing = true;
	INIT_DELAYED_WORK(&adev->mmu_retry_work, loonggpu_mmu_retry_work);
}

void loonggpu_mmu_fault_fini(struct loonggpu_device *adev)
{
	loonggpu_mmu_fault_quiesce(adev);
}

/*
 * Lifecycle callers serialize quiesce/resume. Close admission and scheduling
 * under the queue lock, then drain outside it. The worker never waits for the
 * reset access rwsem: reset/PM can cancel it while holding that writer.
 */
void loonggpu_mmu_fault_quiesce(struct loonggpu_device *adev)
{
	struct loonggpu_vm *pending[LOONGGPU_MMU_FAULT_QUEUE];
	unsigned long flags;
	u32 count = 0, i;

	spin_lock_irqsave(&adev->mmu_fault_lock, flags);
	adev->mmu_retry_quiescing = true;
	spin_unlock_irqrestore(&adev->mmu_fault_lock, flags);
	/* Even a repeated quiesce must wait for the current worker. */
	cancel_delayed_work_sync(&adev->mmu_retry_work);

	spin_lock_irqsave(&adev->mmu_fault_lock, flags);
	while (adev->mmu_fault_head != adev->mmu_fault_tail) {
		struct loonggpu_mmu_fault_req *req =
			&adev->mmu_fault_q[adev->mmu_fault_head];

		pending[count++] = req->vm;
		req->vm = NULL;
		adev->mmu_fault_head =
			(adev->mmu_fault_head + 1) % LOONGGPU_MMU_FAULT_QUEUE;
	}
	adev->mmu_fault_head = 0;
	adev->mmu_fault_tail = 0;
	spin_unlock_irqrestore(&adev->mmu_fault_lock, flags);
	/* Requests belong to the old hardware lifetime; never replay them. */
	atomic64_add(count, &adev->mmu_retry_failed);
	/* A final VM put may sleep; never drop it in IRQ or under the queue lock. */
	for (i = 0; i < count; i++)
		drm_gpuvm_put(&pending[i]->gpuvm);
}

void loonggpu_mmu_fault_resume(struct loonggpu_device *adev)
{
	unsigned long flags;

	spin_lock_irqsave(&adev->mmu_fault_lock, flags);
	if (READ_ONCE(adev->hw_up))
		adev->mmu_retry_quiescing = false;
	spin_unlock_irqrestore(&adev->mmu_fault_lock, flags);
}

bool loonggpu_mmu_fault_retry(struct loonggpu_device *adev,
			      const struct loonggpu_iv *iv, u64 addr)
{
	u32 vmid = iv->vmid;
	struct loonggpu_mmu_fault_req *req;
	struct loonggpu_vm *vm;
	unsigned long flags;
	bool queued = false;

	atomic64_inc(&adev->mmu_fault_count);

	if (!vmid || vmid >= LOONGGPU_NUM_VMID)
		return false;
	/* No other path nests these locks in the reverse order. */
	spin_lock_irqsave(&adev->mmu_fault_lock, flags);
	spin_lock(&adev->vmid_lock);
	vm = adev->vmid_vm[vmid];
	if (!vm || READ_ONCE(vm->banned))
		goto out_owner;
	/* A delayed IV may have arrived after the slot changed hands.
	 * Graphics-only contexts can report PASID zero. A nonzero tag
	 * must agree before we can attribute even a policy rejection.
	 */
	if (iv->pasid && iv->pasid != READ_ONCE(vm->pasid))
		goto out_owner;
	if (adev->mmu_retry_quiescing || !READ_ONCE(adev->hw_up))
		goto out_owner;
	if (!READ_ONCE(loonggpu_mmu_fault_retry_enable)) {
#ifdef __KERNEL__
		loonggpu_vm_ban_reason(vm, LOONGGPU_VM_DEAD_FAULT, -EFAULT);
#else
		loonggpu_vm_ban(vm);
#endif
		goto out_owner;
	}
	/* Backpressure alone cannot establish that this VM is faulty. */
	if ((adev->mmu_fault_tail + 1) % LOONGGPU_MMU_FAULT_QUEUE ==
	    adev->mmu_fault_head)
		goto out_owner;
	/* Only an accepted request takes a reference; release in process context. */
	drm_gpuvm_get(&vm->gpuvm);
	req = &adev->mmu_fault_q[adev->mmu_fault_tail];
	req->vm = vm;
	req->vmid = vmid;
	req->residency_epoch = vm->residency_epoch;
	req->pasid = iv->pasid;
	req->src_id = iv->src_id;
	req->dw3 = iv->src_data[1];
	req->port = req->dw3 >> 28;
	req->addr = addr;
	req->attempts = 0;
	adev->mmu_fault_tail = (adev->mmu_fault_tail + 1) % LOONGGPU_MMU_FAULT_QUEUE;
	queued = true;
out_owner:
	if (!queued)
		atomic64_inc(&adev->mmu_retry_failed);
	spin_unlock(&adev->vmid_lock);
	/* Pair with quiesce: no producer can schedule after its cancel. */
	if (queued)
		schedule_delayed_work(&adev->mmu_retry_work, 0);
	spin_unlock_irqrestore(&adev->mmu_fault_lock, flags);
	return queued;
}

/* Shared host facts: disagreement is a build failure, not a new encoding. */
_Static_assert(LOONGGPU_MOP_MMU == LOONGGPU_SPEC_ICMD32_MOP_MMU,
	       "ICMD32_MOP_MMU source agreement");
_Static_assert(LOONGGPU_SOP_MMU_FTLB == LOONGGPU_SPEC_ICMD32_MMU_SOP_FTLB,
	       "ICMD32_MMU_SOP_FTLB source agreement");
_Static_assert(LOONGGPU_SOP_MMU_MMUEN == LOONGGPU_SPEC_ICMD32_MMU_SOP_MMUEN,
	       "ICMD32_MMU_SOP_MMUEN source agreement");
_Static_assert(LOONGGPU_SOP_MMU_UDIR == LOONGGPU_SPEC_ICMD32_MMU_SOP_UDIR,
	       "ICMD32_MMU_SOP_UDIR source agreement");
_Static_assert(LOONGGPU_SOP_MMU_USAFE == LOONGGPU_SPEC_ICMD32_MMU_SOP_USAFE,
	       "ICMD32_MMU_SOP_USAFE source agreement");
_Static_assert(LOONGGPU_SOP_MMU_UPG == LOONGGPU_SPEC_ICMD32_MMU_SOP_UPG,
	       "ICMD32_MMU_SOP_UPG source agreement");
_Static_assert(LOONGGPU_SOP_MMU_UEXP == LOONGGPU_SPEC_ICMD32_MMU_SOP_UEXP,
	       "ICMD32_MMU_SOP_UEXP source agreement");
