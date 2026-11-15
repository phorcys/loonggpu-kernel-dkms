/* SPDX-License-Identifier: MIT */
#ifndef _LOONGGPU_MMU_H_
#define _LOONGGPU_MMU_H_

#include <linux/types.h>
#include <linux/bits.h>
#include <generated/loonggpu_spec.h>

struct loonggpu_device;
struct loonggpu_ring;
enum loonggpu_cmd_timeout_phase;

/*
 * MMU register block, as the vendor driver names it
 * (loonggpu-dkms-vendor/include/loonggpu_mmu.h:10-25):
 *
 *   0x10018  FLUSH_CTRL  -- invalidation request, one per VMID
 *   0x10020  PGD[vmid]   -- 8-byte page-directory base, one per VMID
 *
 * The page directory a VMID walks is a register, not a command-stream
 * property: a job only runs with the tables the register pointed at when the
 * command processor fetched its IB.  That is why the register write and the
 * invalidation have to travel in the same ordered stream as the work they
 * apply to (see loonggpu_mmu_ring_program_vmid()).
 */
#define LOONGGPU_MMU_FLUSH_CTRL_OFFSET	0x10018
#define LOONGGPU_MMU_PGD_OFFSET(vmid)	(0x10020 + (vmid) * 8)
#define LOONGGPU_MMU_PGD_HI_OFFSET	4

/* FLUSH_CTRL: enable in bit 0, selector in bits 1..7, VMID in bits 8..15. */
#define LOONGGPU_MMU_FLUSH_EN		BIT(0)
#define LOONGGPU_MMU_FLUSH_ALL		BIT(1)
#define LOONGGPU_MMU_FLUSH_VMID		0
#define LOONGGPU_MMU_FLUSH_DOMAIN_SHIFT	8

static inline u32 loonggpu_mmu_flush_value(u32 vmid, u32 selector)
{
	return (vmid << LOONGGPU_MMU_FLUSH_DOMAIN_SHIFT) | selector |
	       LOONGGPU_MMU_FLUSH_EN;
}

/*
 * MMU resume after a reported fault.
 *
 * The command-port encoding is the reference's: ((mop & 0xff) | (sop & 0xff)
 * << 8) (loonggpu-dkms-refactor/include/loonggpu.h:621,675) with the retry
 * domain in the argument's bits 16.. and the vmid in bits 8...
 * (refactor loonggpu/loonggpu_mmu.c:278-292).
 */
#define LOONGGPU_ICMD32_MOP_MMU			0x06
#define LOONGGPU_ICMD32_SOP_MMU_RETRY		0x09
#define LOONGGPU_ICMD32_MMU_RETRY 	(LOONGGPU_ICMD32_MOP_MMU | (LOONGGPU_ICMD32_SOP_MMU_RETRY << 8))

_Static_assert(LOONGGPU_MMU_FLUSH_CTRL_OFFSET == LOONGGPU_SPEC_MMU_FLUSH_CTRL,
	       "MMU flush register agreement");
_Static_assert(LOONGGPU_MMU_PGD_OFFSET(0) == LOONGGPU_SPEC_MMU_PGD_LO,
	       "MMU directory register base agreement");
_Static_assert(LOONGGPU_MMU_PGD_OFFSET(0) + LOONGGPU_MMU_PGD_HI_OFFSET ==
	       LOONGGPU_SPEC_MMU_PGD_HI, "MMU directory high register agreement");
_Static_assert(LOONGGPU_MMU_PGD_OFFSET(1) - LOONGGPU_MMU_PGD_OFFSET(0) ==
	       LOONGGPU_SPEC_MMU_VMID_STRIDE, "MMU directory register stride agreement");
_Static_assert(LOONGGPU_ICMD32_MOP_MMU == LOONGGPU_SPEC_ICMD32_MOP_MMU &&
	       LOONGGPU_ICMD32_SOP_MMU_RETRY == LOONGGPU_SPEC_ICMD32_MMU_SOP_RETRY,
	       "MMU retry command agreement");

void loonggpu_mmu_fault_init(struct loonggpu_device *adev);
void loonggpu_mmu_fault_fini(struct loonggpu_device *adev);
/* Serialized lifecycle: close admission, drain work, discard old requests. */
void loonggpu_mmu_fault_quiesce(struct loonggpu_device *adev);
/* Reopen only after hardware is usable, before restarting submission. */
void loonggpu_mmu_fault_resume(struct loonggpu_device *adev);
/*
 * Ask the hardware to resume the engine that reported a fault.  Returns false
 * when the request cannot be queued (retry disabled, invalid VMID, full queue
 * or closed admission). Rejection is attributed to the current owner inside
 * the queue operation; callers must not look up and ban the VMID again.
 */
bool loonggpu_mmu_fault_retry(struct loonggpu_device *adev, u32 vmid,
			      u32 port, u64 addr);

/* Program the page-directory bases and enable the MMU (bring-up, VMID 0). */
int loonggpu_mmu_enable(struct loonggpu_device *adev);
int loonggpu_mmu_disable(struct loonggpu_device *adev);

/* Blocking invalidation through the command port (no ring needed). */
int loonggpu_mmu_flush_all(struct loonggpu_device *adev);
int loonggpu_mmu_flush_vmid(struct loonggpu_device *adev, u32 vmid);

/*
 * Page-directory program + invalidation of one VMID through the command port.
 * Synchronous and not ordered with any ring: only for paths that have no ring
 * to carry the frame (bring-up or quiescent teardown).
 */
int loonggpu_mmu_program_vmid(struct loonggpu_device *adev, u32 vmid,
			      u64 pd_addr);
int loonggpu_mmu_program_vmid_ex(struct loonggpu_device *adev, u32 vmid,
					 u64 pd_addr,
					 enum loonggpu_cmd_timeout_phase *phase);

/*
 * Ring-ordered page-directory program and invalidation.
 *
 * The packets go into the engine's ring, so the command processor executes
 * them in submission order with the work behind them.  This is the vendor's
 * mmu_emit_flush_gpu_tlb() sequence (loonggpu_mmu.c:140-152) and the frame the
 * sealed user-queue path binds a VMID with (loonggpu-drm_userq.c,
 * lg_vmid_bind_job): WREG PGD.lo, WREG PGD.hi, WREG FLUSH_CTRL.
 *
 * Without that ordering a VMID's directory can change while a job queued for
 * the previous owner of the VMID is still in the ring - the reason a shared
 * VMID cannot be programmed from another engine's command port.
 */
int loonggpu_mmu_ring_program_vmid(struct loonggpu_ring *ring, u32 vmid, u32 pasid,
				   u64 pd_addr);
/* Invalidation only (the directory register keeps its value). */
int loonggpu_mmu_ring_flush(struct loonggpu_ring *ring, u32 vmid);

#endif /* _LOONGGPU_MMU_H_ */
