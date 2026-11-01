#ifndef __LOONGGPU_CPIPE_H__
#define __LOONGGPU_CPIPE_H__

#include <linux/types.h>

struct loonggpu_device;
struct loonggpu_iv_entry;

enum loonggpu_cpipe_owner {
	LOONGGPU_CPIPE_OWNER_NONE = 0,
	LOONGGPU_CPIPE_OWNER_KCD,
	LOONGGPU_CPIPE_OWNER_DRM,
};

enum loonggpu_cpipe_state {
	LOONGGPU_CPIPE_DISABLED = 0,
	LOONGGPU_CPIPE_OWNERSHIP_READY,
	LOONGGPU_CPIPE_KCD_ONLY,
	/* KCD and DRM compute queues are both admitted on the CPIPE. */
	LOONGGPU_CPIPE_SHARED,
	LOONGGPU_CPIPE_QUIESCING,
	LOONGGPU_CPIPE_RESETTING,
	LOONGGPU_CPIPE_RECOVERING,
	LOONGGPU_CPIPE_FAILED,
};

enum loonggpu_cpipe_reset_domain {
	LOONGGPU_CPIPE_RESET_NONE = 0,
	LOONGGPU_CPIPE_RESET_GPIPE,
	LOONGGPU_CPIPE_RESET_CPIPE,
	LOONGGPU_CPIPE_RESET_FULL,
};

/* Why a resource could not be handed back during teardown. */
enum loonggpu_retire_reason {
	LOONGGPU_RETIRE_NONE = 0,
	LOONGGPU_RETIRE_USERQ_UNMAP_FAILED,
	LOONGGPU_RETIRE_VM_PT_UPDATE_TIMEOUT,
	LOONGGPU_RETIRE_USERQ_CREATE_UNCERTAIN,
};

int loonggpu_cpipe_init_topology(struct loonggpu_device *adev);
bool loonggpu_cpipe_topology_valid(struct loonggpu_device *adev);
bool loonggpu_cpipe_is_kcd_vmid(struct loonggpu_device *adev, u32 vmid);
bool loonggpu_cpipe_pasid_owned(struct loonggpu_device *adev, u32 pasid,
			       enum loonggpu_cpipe_owner owner);
enum loonggpu_cpipe_owner
loonggpu_cpipe_irq_owner(struct loonggpu_device *adev,
			 const struct loonggpu_iv_entry *entry);
int loonggpu_cpipe_set_state(struct loonggpu_device *adev,
			    enum loonggpu_cpipe_state expected,
			    enum loonggpu_cpipe_state next);
void loonggpu_cpipe_fail(struct loonggpu_device *adev);
void loonggpu_cpipe_quarantine_resources(struct loonggpu_device *adev);
bool loonggpu_cpipe_resources_quarantined(struct loonggpu_device *adev);

/*
 * Record a resource that teardown could not hand back and that the firmware may
 * still read.  Bounded and diagnostic only: without evidence that the hardware
 * is quiescent there is no safe reclaim path, so the ledger counts, names and
 * caps the leak rather than freeing it.
 */
void loonggpu_cpipe_retire_resource(struct loonggpu_device *adev, u32 pasid,
				    enum loonggpu_retire_reason reason);
bool loonggpu_cpipe_retired_full(struct loonggpu_device *adev);
unsigned int loonggpu_cpipe_retired_count(struct loonggpu_device *adev);

/*
 * Note a GPU fault that the retry path could not resolve.  Such a fault leaves
 * the pipe unable to consume any later queue, so one of them quarantines the
 * CPIPE instead of letting the damage spread.
 */
void loonggpu_cpipe_note_unresolved_fault(struct loonggpu_device *adev);
bool loonggpu_cpipe_schedule_recovery(struct loonggpu_device *adev);
/*
 * True while a recovery attempt is queued or running.  The submission gate
 * uses it to refuse graphics work for exactly that window: refusing on the
 * broader "the pipe is not DRM_READY" state would also refuse a session whose
 * recovery already failed for good, turning a dead device into a driver that
 * silently drops every submission instead of failing it where the client can
 * see it.
 */
bool loonggpu_cpipe_recovery_pending(struct loonggpu_device *adev);
int loonggpu_cpipe_recovery_init(struct loonggpu_device *adev);
void loonggpu_cpipe_recovery_fini(struct loonggpu_device *adev);
int loonggpu_cpipe_recovery_begin(struct loonggpu_device *adev,
				 enum loonggpu_cpipe_reset_domain domain);
int loonggpu_cpipe_recovery_mark_resetting(struct loonggpu_device *adev);
int loonggpu_cpipe_recovery_mark_recovering(struct loonggpu_device *adev);
int loonggpu_cpipe_recovery_finish(struct loonggpu_device *adev, int result);
int loonggpu_cpipe_kcd_reset_unsupported(struct loonggpu_device *adev);
int loonggpu_cpipe_control_lock(struct loonggpu_device *adev,
			       enum loonggpu_cpipe_owner owner);
int loonggpu_cpipe_submit_lock(struct loonggpu_device *adev,
			      enum loonggpu_cpipe_owner owner);
void loonggpu_cpipe_control_unlock(struct loonggpu_device *adev);

/*
 * DRM compute admission.
 *
 * VMIDs are partitioned once in loonggpu_cpipe_init_topology() and never
 * re-flowed: KCD keeps the high four, the DRM compute frontend gets 1..3.
 * Queue ids are not partitioned: they are namespaced by PASID, so both
 * frontends see the same slots and each DRM file tracks its own.
 */
bool loonggpu_cpipe_drm_ready(struct loonggpu_device *adev);
int loonggpu_cpipe_enter_shared(struct loonggpu_device *adev);
int loonggpu_cpipe_drm_alloc_vmid(struct loonggpu_device *adev);
void loonggpu_cpipe_drm_free_vmid(struct loonggpu_device *adev, int vmid);
unsigned int loonggpu_cpipe_queue_slots(struct loonggpu_device *adev);

#endif
