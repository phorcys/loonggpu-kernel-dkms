/* SPDX-License-Identifier: MIT */
/*
 * LoongGPU VM object: one drm_gpuvm plus the id the UAPI refers to.
 *
 * The UAPI exposes create/destroy and one bind ioctl. drm_gpuvm provides
 * VA split/merge bookkeeping; the driver supplies its transaction lock.  Every mapping is a
 * driver-owned struct loonggpu_vm_gpuva inserted into the gpuvm tree by the
 * sm_step_* callbacks, so drm_gpuvm_sm_map()/drm_gpuvm_sm_unmap() see the real
 * VA space: an overlapping MAP is a split/merge, an UNMAP really removes the
 * range. Bind rollback retains the removed nodes and restores them directly.
 */
#ifndef _LOONGGPU_VM_H_
#define _LOONGGPU_VM_H_

#include <linux/rwsem.h>
#include <linux/spinlock.h>
#include <linux/wait.h>

#include <drm/drm_gpuvm.h>
#include <drm/loonggpu_drm.h>

#include <linux/workqueue.h>

#include "loonggpu_pte.h"
#include "loonggpu_ring.h"
#include "loonggpu_vm_wait.h"

struct loonggpu_device;
struct loonggpu_fpriv;
struct drm_file;
struct drm_gem_object;
struct dma_fence;
struct loonggpu_fence;
struct loonggpu_vm_bind_reserve;

/* A VM is dead only for a VM-local reason.  Device reset is deliberately not
 * represented here because it interrupts unrelated VMs as well. */
/* Lifecycle state of one address space.  It is the single source of truth for
 * admission (LIVE only) and for the diagnostic query; dead_reason, last_error
 * and banned are derived facts written by the same transition. */
enum loonggpu_vm_state {
	LOONGGPU_VM_STATE_LIVE = DRM_LOONGGPU_VM_STATE_LIVE,
	LOONGGPU_VM_STATE_DRAINING = DRM_LOONGGPU_VM_STATE_DRAINING,
	LOONGGPU_VM_STATE_DEAD = DRM_LOONGGPU_VM_STATE_DEAD,
	LOONGGPU_VM_STATE_RETIRED = DRM_LOONGGPU_VM_STATE_RETIRED,
};

enum loonggpu_vm_dead_reason {
	LOONGGPU_VM_DEAD_NONE = DRM_LOONGGPU_VM_DEAD_NONE,
	LOONGGPU_VM_DEAD_FAULT = DRM_LOONGGPU_VM_DEAD_FAULT,
	LOONGGPU_VM_DEAD_ROLLBACK = DRM_LOONGGPU_VM_DEAD_ROLLBACK,
	LOONGGPU_VM_DEAD_RETIREMENT = DRM_LOONGGPU_VM_DEAD_RETIREMENT,
	LOONGGPU_VM_DEAD_SHUTDOWN = DRM_LOONGGPU_VM_DEAD_SHUTDOWN,
	LOONGGPU_VM_DEAD_EXPLICIT = DRM_LOONGGPU_VM_DEAD_EXPLICIT,
};

struct loonggpu_vm_pt_bo {
	struct work_struct release_work;
	struct list_head list;
	struct loonggpu_bo *bo;
	unsigned int level;
	/* Stable parent link, retained after installation and staged reclaim. */
	struct loonggpu_bo *parent;
	unsigned int parent_index;
	u64 parent_entry;
	/* Plan references protect the complete path, including installed parents. */
	unsigned int plan_users;
	bool installed;
	/* Detached from hardware, owned until successful maintenance retires it. */
	bool retiring;
	bool reclaim_deferred;
	u64 reclaim_va;
};

struct loonggpu_vm_pt_ref {
	struct list_head list;
	struct loonggpu_vm_pt_bo *table;
};

/*
 * Per-transaction references to GPUVM's installed or reserved tables.
 * The owner retains its VM reference/bind_inflight until plan_fini completes.
 */
struct loonggpu_vm_pt_plan {
	struct list_head tables;
};

/* Job-owned expectation, not an engine's page-table installation state. */
#define LOONGGPU_VM_IB_MAX_DW (1u << 20)
#define LOONGGPU_VM_EXEC_MAX_RANGES DRM_LOONGGPU_EXEC_SCOPE_MAX_RANGES

struct loonggpu_vm_exec_state {
	u64 mapping_seq;
	struct dma_fence *update;
	/* The conservative whole-VM range reservation.  This is the PTE
	 * visibility fence, while @update is the canonical install+invalidate
	 * completion.  Keeping both lets CPU admission observe the range's PTE
	 * writer without treating a TLB invalidate as a PTE write. */
	struct dma_fence *range;
	/* One PTE-write dependency for each normalized scope interval.  The
	 * legacy @range pointer remains the conservative whole-VM fallback. */
	struct dma_fence *range_fences[LOONGGPU_VM_EXEC_MAX_RANGES];
	u32 range_fence_count;
	/* Immutable generation/owner view captured at EXEC admission. */
	u64 pte_gen;
	u64 invalidated_gen;
	u64 owner_epoch;
	u32 reset_epoch;
	/* Installation verified at capture or the last successful prepare. */
	u32 hardware_epoch;
#ifdef __KERNEL__
	unsigned int ring_type;
#endif
};

struct loonggpu_vm_exec_range {
	u64 addr;
	u64 range;
};

struct loonggpu_vm_range_fence {
	struct list_head node;
	u64 addr;
	u64 range;
	u64 seq;
	struct dma_fence *fence;
};

/* Normalized, immutable EXEC scope captured before any reservation lock is
 * taken. A NULL scope retains the legacy whole-VM admission contract. */
struct loonggpu_vm_exec_scope {
	struct loonggpu_vm_exec_range ranges[LOONGGPU_VM_EXEC_MAX_RANGES];
	u32 count;
};

/* Captured logical source with its own GEM reference. Physical backing may
 * later change under the residency contract; pte_at_capture is only a breadcrumb.
 */
struct loonggpu_vm_ib_page {
	struct loonggpu_bo *bo;
	u64 offset;
	u64 pte_flags;
	u64 pte_at_capture;
};

/* Immutable logical IB translation, owned by one EXEC (not an engine cache). */
struct loonggpu_vm_ib_snapshot {
	u64 addr;
	u32 size_dw;
	u32 page_count;
	struct loonggpu_vm_ib_page *pages;
	/* Most graphics and transfer IBs fit in one GPU page. */
	struct loonggpu_vm_ib_page first_page;
	/* Optional single-mapping source for the debug inline-IB path. */
	struct loonggpu_bo *inline_bo;
	u64 inline_offset;
};

/* One residency pin/reference per preparation or mapping (including aliases
 * and detached journal nodes). GPUVM owns the list; each owner holds its exact
 * record, never just a BO key. Pins still persist for the entire mapping life. */
struct loonggpu_vm_pin {
	struct list_head node;
	struct loonggpu_bo *bo;
	/* The pin must keep the object alive even if drm_gpuvm drops its own
	 * reference first. */
	struct drm_gem_object *obj;
};

/*
 * Bring-up GART windows: the VM's address space is mapped into the flat VMID0
 * GART, one fixed slice per VM.  A shared window would let two VMs map the same
 * VA and silently overwrite each other's entries, and mapping at VA 0 would
 * collide with the kernel buffers TTM hands out from 16 MiB upward (that is how
 * a client page once replaced the ring's own GART entry).
 *
 * The GART window is 256 MiB: 64 MiB are left to the kernel, the rest is split
 * into LOONGGPU_VM_GART_SLICES slices.  A VM can therefore map up to one slice
 * of client VA; real per-VMID page tables replace this later.
 */
#define LOONGGPU_VM_GART_BASE	(64ull * 1024 * 1024)
#define LOONGGPU_VM_GART_SLICE	(32ull * 1024 * 1024)
#define LOONGGPU_VM_GART_SLICES	6

/* Returns a referenced logical VM and advances the device registry cursor. */
struct loonggpu_vm *loonggpu_vm_next(struct loonggpu_device *adev, unsigned long *index);
u64 loonggpu_vm_va_size(const struct loonggpu_device *adev);
/* Configured software admission bound, not currently available slots. */
u32 loonggpu_vm_capacity(const struct loonggpu_device *adev);
u64 loonggpu_vm_gtt_end(void);

/*
 * A completed mutation. Removed VAs keep their BO association and pin until
 * commit. Reverse replay restores them directly and frees the new VAs, without
 * running split/merge again. Each VA embeds its removal record; a new MAP uses
 * a separate prepared record.
 */
struct loonggpu_vm_undo {
	struct list_head node;
	struct loonggpu_vm_gpuva *old_va;
	struct loonggpu_vm_gpuva *new_va[2];
	/* Forward PTE edit, retained independently of the current GPUVA tree. */
	u64 pte_addr;
	u64 pte_range;
	bool pte_touched;
};

/*
 * One GPU VA mapping.  drm_gpuvm owns the tree/list bookkeeping in @base; the
 * driver owns the memory and keeps the access intent and PTE attributes created
 * with.  A split (remap) piece inherits them from the mapping it came from, and
 * a failed bind restores them exactly, which is why they must be stored rather
 * than re-derived from the operation that happens to be running.
 */
struct loonggpu_vm_gpuva {
	struct drm_gpuva base;
	struct loonggpu_vm_pin *pin;
	/* BO placement captured by bind or the latest residency repair. */
	u64 bo_move_seq;
	u64 pte_flags;
	/* UAPI access intent; EXEC admission is independent of hardware PTE bits. */
	u32 access_flags;
	struct loonggpu_vm_undo unmap_undo;
};

struct loonggpu_vm {
	struct drm_gpuvm gpuvm;
	/*
	 * Whole mapping transactions: bind/rollback/teardown take write;
	 * EXEC admission and dispatch take read. Runtime hardware users first
	 * take reset access, then lock -> drm_exec/resv -> pt_lock -> GART
	 * update_lock -> ring emit_lock. Never wait for user-provided in fences
	 * while holding reset access or this lock.
	 * MMU fault retry uses lifecycle work draining instead of a reset reader,
	 * and only tries lock/pt_lock to avoid waiting on the faulting submission.
	 */
	struct rw_semaphore lock;
	struct loonggpu_device *adev;
	struct drm_file *file;
	u32 id;
	int vmid;		/* hardware VMID 1..7, 0 when unassigned */
	u64 owner_epoch;
	u32 registry_id;
	u64 residency_epoch;
	u32 handover_seq, handover_generation;
	bool handover_pending;
	atomic_t dispatch_preparing;
	/* The logical registry keeps the former IDR reference after failed close. */
	bool retained;
	/* Original close failure, immutable after retained publication.
	 * file_lock protects publication/diagnostics; stage is a static string. */
	const char *retained_stage;
	int retained_error;

	/*
	 * Bring-up mode: the VM is the flat VMID0 GART window.  VM_BIND writes
	 * GART entries and exec runs with VMID 0, which is the only translation
	 * path proven on this part (the vendor KGD never builds multi-level
	 * client page tables; that belongs to its KCD driver).
	 */
	bool gart_identity;
	u32 pasid;
	/* Coherent DMA allocation owned until final VM retirement. */
	void *mq_cpu;
	dma_addr_t mq_dma;
	bool mq_mapped;
	bool mq_parked;
	bool mq_claimed;
	u32 mq_users;		/* Scheduler entities sharing the VM's MQ storage. */
	u32 mq_epoch;
	u64 mq_tail;
	u32 mq_sequence;
	int gart_slice;
	u64 gart_base;

	/*
	 * Page-directory programming state.
	 *
	 * @pd_addr is the pinned root's GPU address (loonggpu_bo_gpu_offset of
	 * root_bo): the value the MMU needs in PGD[vmid], an MC-aperture
	 * address - not the VRAM-window form page-table *entries* carry.
	 * GPUVM installs this directory through a maintenance frame and records
	 * its completion. No consumer owns a separate page-table version.
	 */
	u64 pd_addr;
	int vmid_programmed;
	/* Ring first-install/recovery state, separate from legacy generations. */
	bool pgd_ready;
	/* A first-install frame has its own publication/credit ledger.  The
	 * generic update fields below also describe ordinary dirty-generation
	 * maintenance, so they cannot by themselves prove that this VMID has
	 * received its current owner's PGD. */
	bool first_install_pending;
	bool first_install_credit_reserved;
	u64 first_install_owner_epoch;
	u32 first_install_hardware_epoch;
	u32 programmed_gen;
	bool needs_flush;
	/* PTE edits and their submitted snapshot; protected by pt_lock. */
	u64 pt_gen, update_pt_gen;
	/* Highest PTE generation covered by a completed VMID invalidation.
	 * Runtime updates take pt_lock. The reset writer can clear it directly
	 * while it excludes runtime readers and writers. */
	u64 invalidated_gen;
	/* Highest adev->bo_move_seq whose moves this VM has rebound PTEs for. */
	u64 rebind_seq;
	u32 update_reset_gen;
	bool update_pending, update_program;
	/* Owned maintenance completion, protected by pt_lock. */
	struct dma_fence *update_fence;
	/* Logical publication and completed PTE generation; VM lock protects both. */
	u64 mapping_seq;
	u64 installed_seq;
	/* Latest installed UNMAP/REPLACE; older captured views are invalid. */
	u64 last_destructive_seq;
	/* Bind completion for EXEC capture, bind ordering and destroy admission.
	 * Separate from the private EXEC reservation and maintenance updates. */
	struct dma_fence *mapping_fence;
	/* Whole-VM range key used by the first range-ledger implementation.
	 * It advances only after a successful PTE install and remains the fallback
	 * when the bounded interval history cannot answer a scoped query. */
	struct dma_fence *range_fence;
	/* Bounded publication history keyed by affected VA interval. Entries are
	 * immutable and retained until VM teardown. On exhaustion the ledger is
	 * collapsed to the whole-VM fallback, preserving correctness. */
	struct list_head range_fences;
	u32 range_fence_count;

	/*
	 * Serialises page-table mutation, update completion and job emission.
	 * Order: pt_lock -> GART update_lock -> ring->emit_lock, never reversed.
	 */
	struct mutex pt_lock;
	/* Retry attempts in this VM lifetime, protected by pt_lock. */
	unsigned int fault_retries;

	/*
	 * Last submitted hardware fence on each engine, including maintenance.
	 * Protected by pt_lock; each slot owns a reference. A successful later
	 * fence on the same ordered ring covers earlier submissions, but one
	 * engine's completion cannot cover another's. An error is not DMA
	 * retirement and must prevent page-table mutation/reclamation.
	 */
	struct dma_fence *last_use[LOONGGPU_RING_COUNT];

	struct loonggpu_bo *root_bo;
	struct list_head pt_list;
	/* Shared uninstalled topology; VM writer + pt_lock protect all plans. */
	struct list_head pt_reserved;

	/*
	 * Leaf tables detached from the tree because the range they covered is no
	 * longer mapped.  They are freed only once an invalidate has been executed
	 * after the detach: until then the engine may still hold a translation that
	 * ends in this table.  The node's @list is reused for this queue.
	 */
	struct list_head pt_free_pending;
	/* Observability for the debugfs "pt" dump. */
	unsigned int pt_leaves_live;
	unsigned int pt_leaves_freed;

	/* Buffers this VM keeps pinned while they are mapped. */
	struct list_head pins;
	/* Protects @pins: the bind path mutates it while a submission walks it. */
	struct mutex pins_lock;

	/*
	 * VM_BIND calls in flight on this VM.  A bind that waits on an in-fence
	 * holds nothing the reservation object can see, so destroy has to count
	 * them itself: without this, destroy can hand the vmid back while a
	 * bind is still on its way to programming it.
	 */
	atomic_t bind_inflight;
	/* Ordered logical transactions, protected by lock; one worker per VM. */
	struct list_head bind_pending;
	struct delayed_work bind_work;
	struct completion bind_drained;
	u64 bind_context;
	u64 bind_fence_seq; /* Includes failed, BO-visible synchronous installs. */
	/* One preallocated capture slot for resource-pressure-safe UNMAP admission. */
	/* Serializes bind capacity through publication, EXEC capture/dispatch,
	 * and competing explicit destroys after ban. Dispatch uses trylock plus
	 * refusal checks so close/reset can drain it while holding admission.
	 * Async retirement does not take this mutex. */
	struct mutex bind_admission_lock;
	struct loonggpu_vm_bind_reserve *bind_reserve;
	spinlock_t bind_reserve_lock;
	wait_queue_head_t bind_reserve_wait;
	struct loonggpu_vm_wait_state *wait_state;

	/*
	 * Submissions this VM has handed to the ring and that have not retired
	 * yet, one ticket per submission, each a callback on that job's finished
	 * fence.
	 *
	 * Transitional lifetime bookkeeping. Replace it with submission-time
	 * drm_gpuvm/drm_exec reservation fences once that transaction is wired;
	 * installing them only in run_job previously introduced a dependency
	 * cycle. A private ticket is not a replacement for the resv contract.
	 */
	struct list_head tickets;
	spinlock_t tickets_lock; /* EXEC membership and lifecycle transitions (IRQ-safe). */
	atomic_t ticket_count;
	/* Monotonic admission sequence used to bound an update's quiescence snapshot. */
	atomic64_t ticket_seq;
	/* VM_BIND publication tickets, distinct from ring submission tickets. */
	struct list_head update_tickets;
	spinlock_t update_tickets_lock;
	atomic64_t update_ticket_seq;
	atomic_t update_ticket_count;
	wait_queue_head_t update_tickets_wait;
	/* Serializes B' command-port execute and settle per VM. */
	struct mutex update_mutex;
#ifdef __KERNEL__
	/* Command-port operations for one VM execute in admission order. */
	u64 update_context;
	struct workqueue_struct *update_wq;
	spinlock_t consumed_gen_lock;
	u64 consumed_gen[LOONGGPU_RING_COUNT];
#endif

	/*
	 * Set by the fault path when the VM cannot be recovered (a fault on a
	 * VA that was never mapped, or a bind rollback failure).  Every later
	 * bind/exec on this VM returns -ENOENT; the caller destroys and
	 * recreates it.
	 */
	/* A draining VM rejects new admissions. Existing dispatch can continue
	 * until teardown sets banned under pt_lock, or a permanent VM fault. */
	enum loonggpu_vm_state state;
	bool banned;
	/* Published before @banned and retained for diagnostics after retirement. */
	enum loonggpu_vm_dead_reason dead_reason;
	int last_error;
	u64 last_error_op;
	/* Failed reverse replay retains detached VAs until explicit recovery. */
	bool rollback_failed;
	struct list_head failed_bind;
};

/*
 * How long teardown waits for a VM's in-flight submissions.  Bounded on
 * purpose: an unbounded wait in a close path is how a task ends up unkillable
 * in D state, and the timeout is reported instead of freeing page tables the
 * engine may still walk.
 */
#define LOONGGPU_VM_TICKET_WAIT_MS	2000

/* Record a submission on this VM; the reference is dropped when it retires. */
struct loonggpu_vm_ticket {
	struct list_head node;
	struct loonggpu_vm *vm;
	struct dma_fence *fence;
	struct dma_fence_cb cb;
	u64 seq;
	bool issued;
};

int loonggpu_vm_ticket_admit(struct loonggpu_vm_ticket *t,
			     struct loonggpu_vm *vm, struct dma_fence *done);
void loonggpu_vm_ticket_fini(struct loonggpu_vm_ticket *ticket);
void loonggpu_vm_ticket_issue(struct loonggpu_vm_ticket *ticket);
/*
 * Wait (bounded) for every recorded submission to retire.  Returns the number
 * of submissions still in flight: a caller that sees a nonzero value must not
 * free the page tables or the VM, because those callbacks run in interrupt
 * context and would then touch freed memory.
 */
int loonggpu_vm_wait_tickets(struct loonggpu_vm *vm, unsigned long timeout);

void loonggpu_vm_stop_dispatch(struct loonggpu_vm *vm);
void loonggpu_vm_ban_reason(struct loonggpu_vm *vm,
			    enum loonggpu_vm_dead_reason reason, int error);
enum loonggpu_vm_dead_reason loonggpu_vm_dead_reason(const struct loonggpu_vm *vm);
enum loonggpu_vm_state loonggpu_vm_state(const struct loonggpu_vm *vm);
int loonggpu_vm_last_error(const struct loonggpu_vm *vm);

/* Capture under the VM reader; check under the reader and pt_lock. */
void loonggpu_vm_exec_capture(struct loonggpu_vm *vm,
			      struct loonggpu_vm_exec_state *state,
			      const struct loonggpu_vm_exec_scope *scope);
void loonggpu_vm_publish_range_fence(struct loonggpu_vm *vm,
				     struct dma_fence *fence,
				     const struct drm_loonggpu_vm_bind_op *ops,
				     u32 op_count);
int loonggpu_vm_sync_mappings(struct loonggpu_vm *vm,
			      const struct loonggpu_vm_exec_scope *scope);

int loonggpu_vm_exec_check(struct loonggpu_vm *vm,
			   const struct loonggpu_vm_exec_state *state);
#ifdef __KERNEL__
void loonggpu_vm_note_consumed_generation(struct loonggpu_vm *vm,
					  const struct loonggpu_vm_exec_state *state);
#endif

/* Capture under VM reader + BO reservations; check under reader + pt_lock. */
int loonggpu_vm_ib_capture(struct loonggpu_vm *vm, u64 addr, u32 size_dw,
			  struct loonggpu_vm_ib_snapshot *snapshot);
int loonggpu_vm_ib_check(struct loonggpu_vm *vm,
			const struct loonggpu_vm_ib_snapshot *snapshot);
void loonggpu_vm_ib_fini(struct loonggpu_vm_ib_snapshot *snapshot);

/* ---------------------------------------------------------------- */
/* VM_BIND bookkeeping                                               */
/* ---------------------------------------------------------------- */

/*
 * Per-user-op resources, prepared for the whole batch before its first edit.
 * Forward MAP consumes its prepared pin; VM_BO stays referenced until cleanup.
 * A MAP journal entry and both survivor pins are also prepared before edits.
 * Removed VAs supply their own embedded journal entries.
 */
struct loonggpu_vm_op;

struct loonggpu_vm_bind_ctx {
	struct loonggpu_vm_op *withdraw_op;
	/* Published journals detach retired pins for post-fence cleanup. */
	struct list_head *released_pins;
	struct loonggpu_vm *vm;
	struct loonggpu_vm_pt_plan *pt_plan;
	struct drm_gpuvm_bo *map_vm_bo;
	struct drm_gpuva_op_map prepared_map;
	struct loonggpu_vm_pin *map_pin;
	u64 pte_flags;
	/* UAPI access intent; EXEC admission is independent of hardware PTE bits. */
	u32 access_flags;
	struct loonggpu_vm_gpuva *new_va;
	struct loonggpu_vm_gpuva *prev_va;
	struct loonggpu_vm_gpuva *next_va;
	struct loonggpu_vm_undo *map_undo;
	struct loonggpu_vm_pin *prev_pin;
	struct loonggpu_vm_pin *next_pin;
	/* Context is VM-owned; only unconsumed independent raw objects return. */
	bool slots_reserved;
	/* Applied mutations, in application order; undone in reverse. */
	struct list_head undo;
	/* Logical callbacks do not write PTEs; set when hardware replay starts. */
	bool pte_started;
	/* Published withdrawal clears retained intervals once before maintenance. */
	bool withdrawal_cleared;
};

/* Called under the VM writer and the map BO's reservation. */
int loonggpu_vm_bind_prepare_map(struct loonggpu_vm_bind_ctx *ctx,
				 const struct drm_gpuva_op_map *map);
void loonggpu_vm_bind_map_fini(struct loonggpu_vm_bind_ctx *ctx);

void loonggpu_vm_pt_plan_fini(struct loonggpu_vm *vm,
			    struct loonggpu_vm_pt_plan *plan);

/* Replay the completed logical transaction with prepared, retained resources. */
int loonggpu_vm_bind_apply_ptes(struct loonggpu_vm_bind_ctx *ctx);
void loonggpu_vm_bind_commit(struct loonggpu_vm_bind_ctx *ctx);
int loonggpu_vm_bind_rollback_ready(struct loonggpu_vm_bind_ctx *ctx,
				    struct dma_fence *dependency,
				    struct dma_fence **pending);
void loonggpu_vm_bind_rollback(struct loonggpu_vm_bind_ctx *ctx);
/* Published failures cannot roll back a logical tree consumed by later requests. */
int loonggpu_vm_bind_discard(struct loonggpu_vm_bind_ctx *ctx,
			    struct loonggpu_fence **prepared, bool hardware_access,
			    struct dma_fence *dependency, struct dma_fence **out_fence);
int loonggpu_vm_bind_init(struct loonggpu_vm *vm);
int loonggpu_vm_bind_wq_init(struct loonggpu_device *adev);
void loonggpu_vm_bind_wq_fini(struct loonggpu_device *adev);
void loonggpu_vm_bind_fini(struct loonggpu_vm *vm);
int loonggpu_vm_bind_drain(struct loonggpu_vm *vm);
/* Required raw maintenance storage: reserve first, then blocking allocation
 * outside reset/VM/BO locks. Caller owns the VM and returns only
 * unarmed storage. Arming transfers ownership and must clear the raw pointer. */
struct loonggpu_fence *loonggpu_vm_bind_fence_take_required(struct loonggpu_vm *vm);
void loonggpu_vm_bind_fence_return(struct loonggpu_vm *vm,
				 struct loonggpu_fence **raw);
void loonggpu_vm_bind_stop_all(struct loonggpu_device *adev);

/*
 * Page-table clear. The caller holds the VM writer and the affected BO
 * reservations (drm_exec for bind, one BO at a time for retired teardown).
 * Existing tables stay CPU-mapped; clearing them needs no temporary mapping.
 * Taking pt_lock and waiting for prior users can sleep: process context only.
 */
int loonggpu_vm_pte_clear(struct loonggpu_vm *vm, u64 va, u64 range);

/* True when [va, va + range) would map over an existing mapping.  drm_gpuvm
 * does not reject that for the caller: a plain MAP over a live range has to be
 * refused so only an explicit REPLACE can move a translation. */
bool loonggpu_vm_range_conflict(struct loonggpu_vm *vm, u64 va, u64 range);

/* Debug: report the leaf PTE and the IB words behind @va (timeout path). */
void loonggpu_vm_dump_translation(struct loonggpu_vm *vm,
				  const struct loonggpu_vm_ib_snapshot *snapshot);
/* Debug: the PTE the bind path would write for @va right now (0 = unmapped). */
u64 loonggpu_vm_expected_pte(struct loonggpu_vm *vm, u64 va);
/* The leaf entry the engine will walk for @va (0 = no entry).  Process context. */
u64 loonggpu_vm_snapshot_pt(struct loonggpu_vm *vm, u64 va, u64 pde[2]);
u64 loonggpu_vm_read_pte(struct loonggpu_vm *vm, u64 va);
/* The buffer behind @va and the offset inside it, or NULL.  Debug paths only. */
struct loonggpu_bo *loonggpu_vm_va_bo(struct loonggpu_vm *vm, u64 va,
				      u64 *bo_offset);
/* Debug (debugfs "pt"): every live VM's ranges, expected and actual leaf PTEs. */
struct seq_file;
void loonggpu_vm_dump_retirement(struct loonggpu_device *adev, struct seq_file *m);
void loonggpu_vm_dump_page_tables(struct loonggpu_device *adev,
				  struct seq_file *m);

/*
 * Detach every leaf page table that @va..@va+@range has left without any mapped
 * page, and free the leaves whose detach an invalidate has already covered.
 * The first runs before the invalidate (it edits the parent entry), the second
 * after it (the engine can no longer reach the detached table).
 */
void loonggpu_vm_pt_free_pending_locked(struct loonggpu_vm *vm);
void loonggpu_vm_pt_reclaim(struct loonggpu_vm *vm, u64 va, u64 range);
void loonggpu_vm_pt_reclaim_deferred(struct loonggpu_vm *vm);

/*
 * How long a VM_BIND waits for the frame that executes its invalidation.  The
 * frame is one WREG group plus a fence packet on a quiescent ring, so this is a
 * "the engine is gone" bound, not a performance budget.
 */
#define LOONGGPU_VM_FLUSH_TIMEOUT_MS	200

/*
 * Execute this VM's pending invalidation now (a maintenance frame plus a kernel
 * fence) and wait for it.  VM_BIND uses it to make the out syncobj describe an
 * executed invalidate. EXEC uses the same preparation under pt_lock;
 * out_fence receives an owned reference on success and NULL on failure.
 */
/*
 * Caller holds reset access before taking the VM and page-table locks.
 * VM_BIND supplies raw fence storage prepared before edits. The pointer is
 * cleared only when armed; otherwise the caller frees it. NULL allows EXEC
 * to allocate lazily, only when a translation update is actually required.
 */
/*
 * Complete the shared VMID0 update for pinned kernel BO consumers, without a
 * synthetic client VM or per-engine installation cache. Caller holds reset
 * access across preparation and use, and owns/pins all referenced mappings.
 * Returns an owned update fence (also on an unfinished/error update); NULL
 * means none exists. Error signaling does not authorize DMA resource release.
 */
int loonggpu_vm_prepare_kernel(struct loonggpu_device *adev,
			       struct dma_fence **out_fence);
void loonggpu_vm_invalidate_hw(struct loonggpu_device *adev);
void loonggpu_vm_reset_completed(struct loonggpu_device *adev);
/* Positive async step outcomes are never hardware/fence errno values. */
enum loonggpu_vm_update_status {
	LOONGGPU_VM_UPDATE_WAIT = 1,
	LOONGGPU_VM_UPDATE_RETRY,
	LOONGGPU_VM_UPDATE_ALLOC,
	LOONGGPU_VM_UPDATE_NO_CMD_STORAGE,
	LOONGGPU_VM_WAIT_SLOT,
};
/* Dispatch step: caller keeps reset/VM/PT through successful IB publication.
 * On a positive step, release those locks before waiting or replenishing raw
 * storage; pass the exact owned dependency back on the next attempt. */
int loonggpu_vm_prepare_step_locked(struct loonggpu_vm *vm,
				    struct loonggpu_fence **prepared,
				    struct dma_fence *dependency,
				    struct dma_fence **out_fence);
bool loonggpu_vm_cmdport_enabled(struct loonggpu_vm *vm);
int loonggpu_vm_flush_async(struct loonggpu_vm *vm,
			    struct loonggpu_vm_op **cmd_op,
			   struct loonggpu_fence **prepared,
			   struct dma_fence *dependency,
			    struct dma_fence **out_fence,
			    bool retirement,
			    u64 ticket_limit);

int loonggpu_vm_prepare_mq(struct loonggpu_vm *vm);
int loonggpu_vm_create_ioctl(struct drm_device *dev, void *data,
			     struct drm_file *file);
int loonggpu_vm_query_ioctl(struct drm_device *dev, void *data,
			    struct drm_file *file);
int loonggpu_vm_destroy_ioctl(struct drm_device *dev, void *data,
			      struct drm_file *file);
bool loonggpu_vm_bind_async_enabled(void);
int loonggpu_vm_bind_ioctl(struct drm_device *dev, void *data,
			   struct drm_file *file);
void loonggpu_vm_close_all(struct loonggpu_fpriv *fpriv);

/* Look up a VM by UAPI id and take a reference; caller drops with
 * drm_gpuvm_put().  Returns NULL when the id is unknown. */
struct loonggpu_vm *loonggpu_vm_lookup(struct loonggpu_fpriv *fpriv, u32 id);
/* Lookup that also counts an in-flight bind, under the destroy-side lock. */
struct loonggpu_vm *loonggpu_vm_lookup_bind(struct loonggpu_fpriv *fpriv, u32 id);

/* Lock the unpublished bind boundary, then the logical-tree reader. */
int loonggpu_vm_lock_capture(struct loonggpu_vm *vm,
			     struct drm_gpuvm_exec *vm_exec,
			     const struct loonggpu_vm_exec_scope *scope);
void loonggpu_vm_unlock_capture(struct loonggpu_vm *vm);
/*
 * Emit the TLB invalidate for the VM's page-table changes.  A non-zero return
 * means the bind must not signal its out fence.
 */
int loonggpu_vm_tlb_flush(struct loonggpu_vm *vm);
/* Caller holds vm->lock (reader or writer). */
bool loonggpu_vm_range_has_access(struct loonggpu_vm *vm, u64 addr, u64 range, u32 access);
bool loonggpu_vm_range_mapped(struct loonggpu_vm *vm, u64 addr, u64 range);

/* These helpers require pt_lock; note_use takes its own fence reference. */
void loonggpu_vm_note_use(struct loonggpu_vm *vm, struct loonggpu_ring *ring,
			  struct dma_fence *fence);
int loonggpu_vm_check_last_use(struct loonggpu_vm *vm);
/* Snapshot an owned pending fence under pt_lock, checking all engine errors. */
int loonggpu_vm_pending_use(struct loonggpu_vm *vm, struct dma_fence **pending);

/*
 * Banned/drained VM teardown, not bind-time use. Clear all PTEs/GART entries
 * and wait for maintenance before dropping any GPUVA, association or pin.
 * On error all ownership remains, although PTEs may be partially cleared;
 * destroy keeps its IDR/VMID, close must retain the VM/device. No outer pt_lock.
 */
int loonggpu_vm_unmap_all(struct loonggpu_vm *vm);
void loonggpu_vm_release_pins(struct list_head *released);
/* Caller holds file_lock and a live unplug-guarded ioctl reference. */
void loonggpu_vm_reap_retained(struct loonggpu_device *adev);

/* Mark the VM unusable: every later bind/exec returns -ENOENT. */
void loonggpu_vm_ban(struct loonggpu_vm *vm);
/* Fault path: ban the VM that owns @vmid (interrupt context safe). */
/* Wait for both rings to drain this VM's work; 0 or -ETIMEDOUT. */
int loonggpu_vm_wait_idle(struct loonggpu_vm *vm);

/* UAPI flags -> PTE attribute bits (present is added by the encoder). */
u64 loonggpu_vm_bind_pte_flags(u32 flags);

#endif /* _LOONGGPU_VM_H_ */
