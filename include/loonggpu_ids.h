#ifndef __LOONGGPU_IDS_H__
#define __LOONGGPU_IDS_H__

#include <linux/types.h>
#include <linux/mutex.h>
#include <linux/list.h>
#include <linux/dma-fence.h>

#include "loonggpu_sync.h"

/* How long a returned vmid is held out of the pool before reuse. */
#define LOONGGPU_VMID_DRAIN_MS 20

/*
 * Size of the per-device VMID table.  The hardware provides
 * LOONGGPU_LG2XX_NUM_HW_VMIDS (8) contexts: 0 belongs to the kernel, 1..3 are
 * the DRM pool and 4..7 belong to the KCD pipe.  Only id_mgr->num_ids entries
 * are managed, so the table can hold every context the part has.
 */
#define LOONGGPU_NUM_VMID	8

struct loonggpu_device;
struct loonggpu_vm;
struct loonggpu_ring;
struct loonggpu_sync;
struct loonggpu_job;

struct loonggpu_vmid {
	struct list_head	list;
	struct loonggpu_sync	active;
	struct dma_fence	*last_flush;
	uint64_t		owner;

	uint64_t		pd_gpu_addr;
	/* last flushed PD/PT update */
	struct dma_fence	*flushed_updates;

	uint32_t                current_gpu_reset_count;

	unsigned		pasid;
	struct dma_fence	*pasid_mapping;
	/* When the vmid was returned to the pool.  Handing it out again too
	 * soon lets the engine finish the previous VM's page-table walk on a
	 * directory the new VM does not have. */
	unsigned long		free_jiffies;
	bool			needs_drain;
};

struct loonggpu_vmid_mgr {
	struct mutex		lock;
	unsigned		num_ids;
	struct list_head	ids_lru;
	struct loonggpu_vmid	ids[LOONGGPU_NUM_VMID];
	atomic_t		reserved_vmid_num;
};

int loonggpu_pasid_alloc(unsigned int bits);
void loonggpu_pasid_free(unsigned int pasid);
void loonggpu_pasid_free_delayed(lg_dma_resv_t *resv, unsigned int pasid);

bool loonggpu_vmid_had_gpu_reset(struct loonggpu_device *adev,
			       struct loonggpu_vmid *id);
/*
 * Record that @vmid changed owner and whether the handover waited for the
 * previous owner's work, so a later fault can be attributed.
 */
void loonggpu_vmid_note_handover(struct loonggpu_device *adev, unsigned vmid,
				 u64 prev_owner, u64 new_owner,
				 unsigned prev_pasid, unsigned new_pasid,
				 bool waited, bool all_rings);
int loonggpu_vmid_alloc_reserved(struct loonggpu_device *adev, struct loonggpu_vm *vm);
/*
 * The PASID last bound to @vmid, for interrupts that carry a VMID but no
 * PASID.  Lockless: it is read from the interrupt handler, where the id
 * manager's mutex cannot be taken, and it only names an owner in a log line,
 * so a concurrent update may at worst name the previous owner.
 */
unsigned loonggpu_vmid_to_pasid(struct loonggpu_device *adev, unsigned vmid);
void loonggpu_vmid_free_reserved(struct loonggpu_device *adev, struct loonggpu_vm *vm);
int loonggpu_vmid_grab(struct loonggpu_vm *vm, struct loonggpu_ring *ring,
		     struct loonggpu_sync *sync, struct dma_fence *fence,
		     struct loonggpu_job *job);
void loonggpu_vmid_reset(struct loonggpu_device *adev, unsigned vmid);
void loonggpu_vmid_reset_all(struct loonggpu_device *adev);

void loonggpu_vmid_mgr_init(struct loonggpu_device *adev);
void loonggpu_vmid_mgr_fini(struct loonggpu_device *adev);

#endif /* __LOONGGPU_IDS_H__ */
