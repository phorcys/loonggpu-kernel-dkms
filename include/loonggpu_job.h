#ifndef __LOONGGPU_JOB_H__
#define __LOONGGPU_JOB_H__

/* bit set means command submit involves a preamble IB */
#define LOONGGPU_PREAMBLE_IB_PRESENT          (1 << 0)
/* bit set means preamble IB is first presented in belonging context */
#define LOONGGPU_PREAMBLE_IB_PRESENT_FIRST    (1 << 1)
/* bit set means a context switch occurred */
#define LOONGGPU_HAVE_CTX_SWITCH              (1 << 2)

#define to_loonggpu_job(sched_job)		\
		container_of((sched_job), struct loonggpu_job, base)

struct loonggpu_fence;
struct loonggpu_vm;
struct loonggpu_bo;

struct loonggpu_job_resources {
	struct kref ref;
	struct work_struct release_work;
	struct dma_fence_cb access_cb;
	struct list_head access_link;
	struct loonggpu_ring *access_ring;
	struct dma_fence *hw_fence;
	struct loonggpu_vm *vm_identity;
	struct loonggpu_fpriv *fpriv;
	struct loonggpu_bo *vm_root;
	struct loonggpu_bo **bos;
	unsigned num_bos;
	unsigned bos_capacity;
	struct dma_fence *access_fence;
	u64 admission_epoch;
	bool ever_published;
	bool access_pending; /* access_ring->access_lock */
	bool gates_installed;
	/* The caller may already hold vm_root while submitting a maintenance
	 * job.  This avoids probing lockdep-only reservation state from a module. */
	bool vm_root_reserved;
};

struct loonggpu_job {
	struct drm_sched_job    base;
	struct loonggpu_vm	*vm;
	struct loonggpu_sync	sync;
	struct loonggpu_sync	sched_sync;
	struct loonggpu_ib	*ibs;
	struct dma_fence	*fence; /* the hw fence */
	struct dma_fence	*last_dependency;
	struct loonggpu_job_resources *resources;
	uint32_t		preamble_status;
	uint32_t		num_ibs;
	void			*owner;
	bool                    vm_needs_flush;
	uint64_t		vm_pd_addr;
	u64			vm_required_gen; /* captured under root reservation */
	u64			vm_flush_gen;
	u64			vm_flush_epoch;
	struct dma_fence	*vm_flush_fence;
	bool			vm_flush_pending;
	bool			pasid_mapping_pending;
	unsigned		vmid;
	unsigned		pasid;
	uint32_t		vram_lost_counter;
	/* Admission generation captured at the final arm/push boundary. */
	u64			admission_epoch;
	/* Submission caller explicitly owns the admission read side. An epoch
	 * value alone is not proof of a live lock after an error/retry. */
	bool			admission_locked;

	/* Who *submitted* this job: loonggpu_ib_schedule() runs on the
	 * scheduler thread, so its current-> is the wrong answer. */
	int			submitter_pid;
	char			submitter_comm[16];

	/*
	 * Captured in loonggpu_job_alloc() while the VM pointer is still
	 * guaranteed valid.  The fault and timeout paths must not dereference
	 * job->vm, which can already be gone, yet they have to tell a graphics
	 * submission from a compute one to decide whether an unresolvable fault
	 * is fatal for the whole device or only for this ring.  Kernel jobs
	 * (vm == NULL) are deliberately not graphics submissions: they keep the
	 * CPIPE-wide handling.
	 */
	bool			graphics_submission;

	/*
	 * The ring this job's storage belongs to, captured at allocation and
	 * refreshed at every submit.  The free path must not derive it from
	 * base.sched: that is scheduler state, and an aborted submit (admission
	 * closed during recovery, init failure) can leave it cleared.
	 */
	struct loonggpu_ring	*ring;

	/* user fence handling */
	uint64_t		uf_addr;
	uint64_t		uf_sequence;
};

int loonggpu_job_alloc(struct loonggpu_device *adev, unsigned num_ibs,
		     struct loonggpu_job **job, struct loonggpu_vm *vm);
int loonggpu_job_alloc_with_ib(struct loonggpu_device *adev, unsigned size,
			     struct loonggpu_job **job);
int loonggpu_job_alloc_with_ib_vm(struct loonggpu_device *adev, unsigned size,
				  struct loonggpu_job **job,
				  struct loonggpu_vm *vm);
int loonggpu_job_alloc_no_ib(struct loonggpu_device *adev,
			    struct loonggpu_job **job, struct loonggpu_vm *vm);
int loonggpu_job_resources_arm(struct loonggpu_job *job);
int loonggpu_job_resources_init(struct loonggpu_job *job,
				struct loonggpu_vm *vm);
void loonggpu_job_resources_put(struct loonggpu_job_resources *res);
void loonggpu_job_resources_set_vm(struct loonggpu_job *job,
				  struct loonggpu_vm *vm);
void loonggpu_job_resources_publish(struct loonggpu_job *job,
				    struct loonggpu_ring *ring,
				    struct dma_fence *hw_fence);
void loonggpu_job_resources_abort(struct loonggpu_job *job, int error);
void loonggpu_job_resources_cancel(struct loonggpu_job *job, int error);
void loonggpu_job_resources_quiesce(struct loonggpu_ring *ring, u64 epoch);
bool loonggpu_job_resources_pending(struct loonggpu_ring *ring);
bool loonggpu_is_access_fence(struct dma_fence *fence);
void *loonggpu_access_fence_owner(struct dma_fence *fence);
bool loonggpu_access_fence_same_dev(struct dma_fence *fence,
				  struct loonggpu_device *adev);
void loonggpu_job_resources_install(struct loonggpu_job *job);
int loonggpu_job_resources_reserve(struct loonggpu_job *job, unsigned count);
int loonggpu_job_resources_add_bo(struct loonggpu_job *job,
				  struct loonggpu_bo *bo);
int loonggpu_job_resources_add_reserved_bo(struct loonggpu_job *job,
					 struct loonggpu_bo *bo);

void loonggpu_job_free_resources(struct loonggpu_job *job);
void loonggpu_job_free(struct loonggpu_job *job);
int loonggpu_job_submit(struct loonggpu_job *job, struct drm_sched_entity *entity,
		      void *owner, struct dma_fence **f);
int loonggpu_job_submit_direct(struct loonggpu_job *job, struct loonggpu_ring *ring,
			     struct dma_fence **fence);

#endif /* __LOONGGPU_JOB_H__ */
