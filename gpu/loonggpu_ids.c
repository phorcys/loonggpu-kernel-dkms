// SPDX-License-Identifier: MIT
#include <linux/bitops.h>
#include <linux/slab.h>

#include "loonggpu_ids.h"

void loonggpu_vmid_mgr_init(struct loonggpu_vmid_mgr *mgr, bool native_compute)
{
	mgr->host_limit = native_compute ? LOONGGPU_LG200_FIRST_COMPUTE_VMID : LOONGGPU_NUM_VMID;
	mutex_init(&mgr->lock);
	bitmap_zero(mgr->used, LOONGGPU_NUM_VMID);
	set_bit(LOONGGPU_KERNEL_VMID, mgr->used);	/* VMID 0 is the kernel GART */
}

void loonggpu_vmid_mgr_fini(struct loonggpu_vmid_mgr *mgr)
{
	mutex_destroy(&mgr->lock);
}

int loonggpu_vmid_alloc(struct loonggpu_vmid_mgr *mgr)
{
	int vmid = -ENOSPC;

	mutex_lock(&mgr->lock);
	if (mgr->rotate) {
		unsigned int start = mgr->cursor % mgr->host_limit;
		unsigned int i;

		for (i = 0; i < mgr->host_limit; i++) {
			unsigned int candidate = (start + i) % mgr->host_limit;

			if (!test_bit(candidate, mgr->used)) {
				vmid = candidate;
				break;
			}
		}
		if (vmid >= 0) {
			set_bit(vmid, mgr->used);
			mgr->cursor = vmid + 1;
		}
	} else {
		vmid = find_first_zero_bit(mgr->used, mgr->host_limit);
		if ((unsigned int)vmid < mgr->host_limit)
			set_bit(vmid, mgr->used);
		else
			vmid = -ENOSPC;
	}
	mutex_unlock(&mgr->lock);

	return vmid;
}

void loonggpu_vmid_free(struct loonggpu_vmid_mgr *mgr, int vmid)
{
	if (vmid <= LOONGGPU_KERNEL_VMID || (unsigned int)vmid >= mgr->host_limit)
		return;

	mutex_lock(&mgr->lock);
	clear_bit(vmid, mgr->used);
	mutex_unlock(&mgr->lock);
}
