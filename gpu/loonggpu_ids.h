/* SPDX-License-Identifier: MIT */
/*
 * VMID ownership.
 *
 * The current v2 software pool has 8 slots. VMID 0 is the kernel's GART;
 * the native LG200 configuration reserves 4..7 for firmware-assigned
 * contexts. The consumer writeback was observed in VMID 4. The allocator
 * bound describes software ownership, not how many MQs are resident.
 * The host caches a VM's page directory in a slot until another VM needs it.
 */
#ifndef _LOONGGPU_IDS_H_
#define _LOONGGPU_IDS_H_

#include <linux/atomic.h>
#include <linux/bitmap.h>
#include <linux/mutex.h>
#include <linux/types.h>
#include <generated/loonggpu_spec.h>

#define LOONGGPU_NUM_VMID	8
#define LOONGGPU_KERNEL_VMID	0
#define LOONGGPU_LG200_FIRST_COMPUTE_VMID	4

_Static_assert(LOONGGPU_NUM_VMID == LOONGGPU_SPEC_VM_PROCESSES &&
	       LOONGGPU_NUM_VMID == LOONGGPU_SPEC_MMU_VMIDS,
	       "VMID capacity agreement");
_Static_assert(LOONGGPU_KERNEL_VMID == LOONGGPU_SPEC_MMU_KERNEL_VMID,
	       "kernel VMID agreement");

struct loonggpu_vmid_mgr {
	struct mutex lock;
	DECLARE_BITMAP(used, LOONGGPU_NUM_VMID);
	unsigned int host_limit;	/* exclusive, fixed at probe */
	/* Round-robin cursor: the first free VMID is reused forever otherwise, so
	 * every new VM lands on the same VMID and the engine keeps whatever it
	 * cached for it. */
	unsigned int cursor;
	unsigned int evict_cursor;
	bool rotate;
	/*
	 * VMIDs still held by VMs that a timed-out close left allocated: their
	 * ticket callbacks can still touch the VM, so freeing the VM (and with it
	 * the VMID) is a use-after-free in interrupt context.  Counted so the
	 * exhaustion of this small pool is explicable instead of mysterious.
	 */
	atomic_t leaked;
};

void loonggpu_vmid_mgr_init(struct loonggpu_vmid_mgr *mgr, bool native_compute);
void loonggpu_vmid_mgr_fini(struct loonggpu_vmid_mgr *mgr);

/* Returns a VMID in [1, host_limit), or -ENOSPC. */
int loonggpu_vmid_alloc(struct loonggpu_vmid_mgr *mgr);
void loonggpu_vmid_free(struct loonggpu_vmid_mgr *mgr, int vmid);

#endif /* _LOONGGPU_IDS_H_ */
