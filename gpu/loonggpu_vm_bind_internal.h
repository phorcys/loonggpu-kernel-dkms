/* SPDX-License-Identifier: MIT */
/*
 * Internal surface shared by the VM_BIND implementation files.
 *
 * The request/transaction/async types live here rather than in loonggpu_vm.h:
 * they describe how one ioctl is prepared, published and installed, and no
 * other part of the driver may touch them.  The prototypes below only exist so
 * the ioctl front end (loonggpu_vm_bind.c) and the installation engine
 * (loonggpu_vm_bind_async.c) can live in separate translation units.
 */
#ifndef __LOONGGPU_VM_BIND_INTERNAL_H__
#define __LOONGGPU_VM_BIND_INTERNAL_H__

#include <linux/dma-fence.h>
#include <linux/workqueue.h>

#include <drm/drm_exec.h>
#include <drm/drm_gpuvm.h>
#include <drm/drm_syncobj.h>

#include "loonggpu_fence.h"
#include "loonggpu_sync.h"
#include "loonggpu_sync_native.h"
#include "loonggpu_vm.h"

#define LOONGGPU_VM_BIND_FENCE_RESERVE	2
#define LOONGGPU_VM_BIND_MAX_OPS	1024
#define LOONGGPU_VM_BIND_MAX_SYNCS	LOONGGPU_SYNC_MAX_INPUTS
#define LOONGGPU_VM_BIND_INITIAL_RESV	(LOONGGPU_VM_BIND_MAX_OPS * 4 + 1)
#define LOONGGPU_VM_BIND_MAX_DEPS		LOONGGPU_VM_BIND_INITIAL_RESV
/* Private positive result, distinct from every terminal input-fence errno. */
#define LOONGGPU_VM_BIND_ASYNC_FALLBACK	1

#define LOONGGPU_VM_BIND_FLAG_KNOWN \
	(DRM_LOONGGPU_VM_BIND_READ | DRM_LOONGGPU_VM_BIND_WRITE | \
	 DRM_LOONGGPU_VM_BIND_EXEC)

struct loonggpu_vm_bind_request;
struct loonggpu_vm_bind_async;
struct loonggpu_vm_bind_fence;


struct loonggpu_vm_bind_owners {
	refcount_t refs;
	unsigned int capacity;
	struct drm_gem_object **retained;
	struct drm_gem_object **admission_objects;
};

struct loonggpu_vm_bind_reserve {
	struct drm_loonggpu_vm_bind_op ops[LOONGGPU_VM_BIND_MAX_OPS];
	struct loonggpu_vm_bind_request *request;
	struct loonggpu_vm_bind_async *async;
	struct loonggpu_vm_bind_ctx *batch;
	struct drm_gem_object **objs;
	/* Each pointer owns a separate allocation until borrowed by a batch. */
	struct loonggpu_vm_bind_ctx *raw_slots;
	struct loonggpu_vm_bind_owners *owners;
	struct dma_fence **users;
	struct loonggpu_sync_wait_cb *user_waits;
	struct loonggpu_fence *fences[LOONGGPU_VM_BIND_FENCE_RESERVE];
	struct loonggpu_vm_bind_fence *completion;
	struct dma_fence_chain *chains[LOONGGPU_VM_BIND_MAX_SYNCS];
	bool busy;
};

struct loonggpu_vm_bind_transaction {
	struct loonggpu_vm_op *install_op;
	struct loonggpu_vm_pt_plan pt_plan;
	struct loonggpu_vm_bind_ctx ctx;
	struct loonggpu_vm_bind_ctx *batch;
	struct loonggpu_fence *prepared_fence;
	unsigned int rollback_pin_count;
	bool exec_reserved;
	bool logical_started, logical_ready, pt_applied;
	/* Ticket admission boundary captured when an async mapping is published. */
	u64 ticket_limit;
	/* PTEs crossed the install boundary but classified maintenance failed.
	 * The logical transaction is committed and the caller returns the
	 * operation error without replaying visible PTEs. */
	bool post_install_preserved;
};

struct loonggpu_vm_bind_request {
	struct loonggpu_vm_bind_transaction txn;
	struct dma_fence *completion;
	struct dma_fence *pte_write;
	struct loonggpu_vm_bind_async *async;
	struct loonggpu_sync_native *native;
	struct loonggpu_sync_native sync_storage;
	struct loonggpu_vm *vm;
	struct drm_loonggpu_vm_bind_op *ops;
	struct loonggpu_vm_bind_reserve *reserve;
	struct loonggpu_vm_bind_owners *owners;
	bool admission_locked;
	bool inflight_retired; /* Journal and ticket retired before final reference drops. */
	bool retained; /* Failed synchronous reentry: FIFO owns the whole request. */
	/* A zero-op barrier owns only the VM root reservation. Inline tracking
	 * includes DRM's one-slot ww retry spare and survives worker handoff. */
	struct drm_gem_object *barrier_admission[2];
	struct drm_gem_object *barrier_retained[1];
	struct drm_gem_object **objs;
	struct drm_syncobj **outputs;
	struct loonggpu_sync_inputs inputs;
	u32 op_count;
	u32 output_count;
	u64 op_id;
};

struct loonggpu_vm_bind_fence {
	struct dma_fence base;
	spinlock_t lock;
	struct loonggpu_vm_wait_state *wait_state;
};

struct loonggpu_vm_bind_async {
	struct list_head released_pins;
	struct work_struct release_work;
	struct list_head node;
	struct loonggpu_vm_bind_request *req;
	struct dma_fence *done;
	struct dma_fence *previous;
	struct dma_fence *hardware;
	struct loonggpu_sync_wait_cb hardware_wait;
	unsigned long hardware_deadline;
	bool hardware_started;
	unsigned long install_deadline;
	bool install_cmdport;
	u32 install_wait_epoch; /* Watchdog only; installation state lives in GPUVM. */
	bool install_started, needs_fence;
	int resume_error;
	/* Preserve the original failure while withdrawal has its own steps. */
	int retire_error;
	bool retiring;
	/* Cancelled requests may wait for temporary PM access, but not forever. */
	unsigned long access_deadline;
	bool access_started;
	/* Set by the explicit cancel ioctl under vm->lock. The worker performs
	 * rollback and owns the single completion signal. */
	bool cancel_requested;
	struct loonggpu_fence *abort_fence;
	struct dma_fence **users;
	unsigned int user_count, user_capacity;
	bool users_reserved;
	/* Inline inputs and previous mapping need no admission allocation.
	 * Overflow input callbacks live with the captured snapshot. Old EXEC
	 * callbacks use private storage or the request's reserved users slot. */
	struct loonggpu_sync_wait_cb input_waits[2 * LOONGGPU_SYNC_MAX_INPUTS];
	struct loonggpu_sync_wait_cb previous_wait;
	struct loonggpu_sync_wait_cb *user_waits;
	bool user_waits_reserved;
	bool dependencies_armed;
	u64 sequence;
	u64 op_id;
};

extern const struct dma_fence_ops loonggpu_vm_bind_fence_ops;

void loonggpu_vm_bind_admission_end(struct loonggpu_vm_bind_request *req);

int loonggpu_vm_bind_admission_prepare(struct loonggpu_vm_bind_request *req);

int loonggpu_vm_bind_capture_unmap_check( const struct drm_loonggpu_vm_bind *args);

void loonggpu_vm_bind_done_signal(struct dma_fence *fence, int error);

int loonggpu_vm_bind_drain(struct loonggpu_vm *vm);

void loonggpu_vm_bind_exec_fini(struct drm_exec *exec, bool reserved);

void loonggpu_vm_bind_exec_fini_reserved(struct drm_exec *exec);

int loonggpu_vm_bind_exec_init_reserved( struct drm_exec *exec, u32 flags, struct drm_gem_object **objects, unsigned int capacity);

void loonggpu_vm_bind_fence_return(struct loonggpu_vm *vm, struct loonggpu_fence **raw);

struct loonggpu_fence *loonggpu_vm_bind_fence_take(struct loonggpu_vm *vm, bool unmap_only,
						 gfp_t gfp);
struct loonggpu_fence *loonggpu_vm_bind_fence_take_required(struct loonggpu_vm *vm);

void loonggpu_vm_bind_fini(struct loonggpu_vm *vm);

int loonggpu_vm_bind_init(struct loonggpu_vm *vm);

int loonggpu_vm_bind_ioctl(struct drm_device *dev, void *data, struct drm_file *file);
int loonggpu_vm_bind_cancel_ioctl(struct drm_device *dev, void *data,
				  struct drm_file *file);

bool loonggpu_vm_bind_ops_additive( const struct drm_loonggpu_vm_bind_op *ops, u32 count);

bool loonggpu_vm_bind_ops_unmap_only( const struct drm_loonggpu_vm_bind_op *ops, u32 count);

int loonggpu_vm_bind_pending_hw(struct loonggpu_vm *vm, struct dma_fence **pending);

void loonggpu_vm_bind_request_free(struct loonggpu_vm_bind_request *req);

int loonggpu_vm_bind_reserve_claim(struct loonggpu_vm *vm, struct loonggpu_vm_bind_reserve **out);

void loonggpu_vm_bind_stop_all(struct loonggpu_device *adev);

int loonggpu_vm_bind_transaction_apply(struct loonggpu_vm_bind_request *req, struct dma_fence **update_fence, struct dma_fence *dependency);

void loonggpu_vm_bind_transaction_retire(struct loonggpu_vm_bind_request *req, int error);

bool loonggpu_vm_bind_unmap_only(const struct loonggpu_vm_bind_request *req);

void loonggpu_vm_bind_wq_fini(struct loonggpu_device *adev);

int loonggpu_vm_bind_wq_init(struct loonggpu_device *adev);

void loonggpu_vm_bind_async_free(struct loonggpu_vm_bind_request *req);

int loonggpu_vm_bind_async_users_capture( struct loonggpu_vm_bind_async *async, struct dma_resv *resv, bool capture_users, bool *dependency_error, unsigned int *needed);

int loonggpu_vm_bind_async_users_grow(struct loonggpu_vm_bind_async *async, unsigned int needed);

struct loonggpu_vm_bind_fence * loonggpu_vm_bind_completion_take(struct loonggpu_vm *vm, bool unmap_only);

void loonggpu_vm_bind_finish_sync(struct loonggpu_vm_bind_request *req,
				 struct drm_exec *exec, int error, bool *access,
				 struct dma_fence *update);

int loonggpu_vm_bind_install_sync(struct loonggpu_vm_bind_request *req, struct drm_exec *exec, struct dma_fence **out, bool *access);

void loonggpu_vm_bind_ready(struct dma_fence *fence, struct dma_fence_cb *cb);


int loonggpu_vm_bind_sync_storage(struct loonggpu_vm_bind_request *req);

void loonggpu_vm_bind_wake(struct loonggpu_vm *vm);

void loonggpu_vm_bind_work(struct work_struct *work);

#endif /* __LOONGGPU_VM_BIND_INTERNAL_H__ */
