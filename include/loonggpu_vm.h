#ifndef __LOONGGPU_VM_H__
#define __LOONGGPU_VM_H__

#include <linux/idr.h>
#include <linux/kfifo.h>
#include <linux/rbtree.h>
#include <drm/gpu_scheduler.h>
#include <drm/drm_file.h>

#include "loonggpu_sync.h"
#include "loonggpu_cpipe.h"
#include "loonggpu_ring.h"
#include "loonggpu_ids.h"

struct loonggpu_bo_va;
struct loonggpu_job;
struct loonggpu_bo_list_entry;

#define LOONGGPU_VM_PDE_PTE_BYTES      8

/* Maximum number of PTEs can write with one job */
#define LOONGGPU_VM_MAX_UPDATE_SIZE	(1024ull)

/* The number of PTEs a block contains */
#define LOONGGPU_VM_PTE_COUNT(adev) (1 << (adev)->vm_manager.block_size)

/* PTBs (Page Table Blocks) need to be aligned to 32K */
#define LOONGGPU_VM_PTB_ALIGN_SIZE   32768

/* Reserve 8MB VRAM for page tables */
#define LOONGGPU_VM_RESERVED_VRAM		(8ULL << 20)

#define LOONGGPU_PTE_PRESENT	(1ULL << 0)
#define LOONGGPU_PTE_HUGEPAGE	(1ULL << 1)
#define LOONGGPU_PTE_EXCEPTION	(1ULL << 2)
#define LOONGGPU_PTE_WRITEABLE	(1ULL << 3)
/* comprssed pte flags use bit 4 to 6 */
#define LOONGGPU_PTE_COMPRESSED_SHIFT (5)

/* How to programm VM fault handling */
#define LOONGGPU_VM_FAULT_STOP_NEVER	0
#define LOONGGPU_VM_FAULT_STOP_FIRST	1
#define LOONGGPU_VM_FAULT_STOP_ALWAYS	2

/* hardcode that limit for now */
#define LOONGGPU_VA_RESERVED_SIZE			(1ULL << 20)

/* VA hole for 48bit addresses on Vega10 */
#define LOONGGPU_VA_HOLE_START			0x0000800000000000ULL
#define LOONGGPU_VA_HOLE_END			0xffff800000000000ULL

/*
 * Hardware is programmed as if the hole doesn't exists with start and end
 * address values.
 *
 * This mask is used to remove the upper 16bits of the VA and so come up with
 * the linear addr value.
 */
#define LOONGGPU_VA_HOLE_MASK			0x0000ffffffffffffULL

/*
 * Maximum number of process VMIDs that may be held reserved at once.
 *
 * A cap of one makes every VM but the first fall back to the least-recently-
 * used path in loonggpu_vmid_grab_idle() and take whichever gfx VMID is idle,
 * so a VMID changes owner continuously.  Every handover rewrites that VMID's
 * page-directory base in the ring while the previous owner's work can still be
 * draining in the pipeline; its deferred accesses then walk the new owner's
 * page directory, find no entry, and the MMU reports a protection fault at
 * address 0 against the VMID's current PASID.
 *
 * Sixteen VMIDs exist and the hardware partition for compute (4..7) is only
 * claimed when a compute queue is actually live (loonggpu_cpipe_drm_alloc_vmid
 * is asked first and answers only then).  A cap of 8 lets every VM on a normal
 * desktop keep its own VMID for its whole life, which removes the handover
 * instead of trying to make it safe: the pipeline has no idle primitive this
 * driver can observe.
 */
#define LOONGGPU_VM_MAX_RESERVED_VMID	8

#define LOONGGPU_VM_CONTEXT_GFX 0
#define LOONGGPU_VM_CONTEXT_COMPUTE 1

/**
 * struct loonggpu_pte_update_params - Local structure
 *
 * Encapsulate some VM table update parameters to reduce
 * the number of function parameters
 *
 */
struct loonggpu_pte_update_params {

	/**
	 * @ldev: loonggpu device this update is for
	 */
	struct loonggpu_device *ldev;

	/**
	 * @vm: optional loonggpu_vm this update is for
	 */
	struct loonggpu_vm *vm;

	/**
	 * @src: address where to copy page table entries from
	 */
	u64 src;

	/**
	 * @ib: indirect buffer to fill with commands
	 */
	struct loonggpu_ib *ib;

	/**
	 * @func: Function which actually does the update
	 */
	void (*func)(struct loonggpu_pte_update_params *params,
		     struct loonggpu_bo *bo, u64 pe,
		     u64 addr, unsigned count, u32 incr,
		     u64 flags);
	/**
	 * @pages_addr:
	 *
	 * DMA addresses to use for mapping, used during VM update by CPU
	 */
	dma_addr_t *pages_addr;

	/**
	 * @kptr:
	 *
	 * Kernel pointer of PD/PT BO that needs to be updated,
	 * used during VM update by CPU
	 */
	void *kptr;
};

/**
 * struct loonggpu_prt_cb - Helper to disable partial resident texture feature from a fence callback
 */
struct loonggpu_prt_cb {

	/**
	 * @ldev: loonggpu device
	 */
	struct loonggpu_device *ldev;

	/**
	 * @cb: callback
	 */
	struct dma_fence_cb cb;
};

/* VMPT level enumerate, and the hiberachy is:
 * DIR0->DIR1->DIR2
 */
enum loonggpu_vm_level {
	LOONGGPU_VM_DIR0,
	LOONGGPU_VM_DIR1,
	LOONGGPU_VM_DIR2
};

/* base structure for tracking BO usage in a VM */
struct loonggpu_vm_bo_base {
	/* constant after initialization */
	struct loonggpu_vm		*vm;
	struct loonggpu_bo		*bo;

	/* protected by bo being reserved */
	struct list_head		bo_list;

	/* protected by spinlock */
	struct list_head		vm_status;

	/* protected by the BO being reserved */
	bool				moved;
};

struct loonggpu_vm_pt {
	struct loonggpu_vm_bo_base	base;
	bool				huge;

	/* array of page tables, one for each directory entry */
	struct loonggpu_vm_pt		*entries;
};

#define LOONGGPU_VM_FAULT(pasid, addr) (((u64)(pasid) << 48) | (addr))
#define LOONGGPU_VM_FAULT_PASID(fault) ((u64)(fault) >> 48)
#define LOONGGPU_VM_FAULT_ADDR(fault)  ((u64)(fault) & 0xfffffffff000ULL)


struct loonggpu_task_info {
	char	process_name[TASK_COMM_LEN];
	char	task_name[TASK_COMM_LEN];
	pid_t	pid;
	pid_t	tgid;
};

/* A VM may report this many faults before the interrupt handler starts
 * throttling them, and the budget is restored periodically. */
#define LOONGGPU_VM_FAULT_CREDIT		16
#define LOONGGPU_VM_FAULT_CREDIT_INTERVAL	msecs_to_jiffies(1000)

/* Cleared VA ranges a VM remembers for the stale-fault window.  Enough for the
 * arena-at-a-time teardowns that produce them; older entries are dropped
 * rather than merged into a box that would excuse holes. */
#define LOONGGPU_VM_CLEAR_WIN_RANGES		8

/* Page-table change tickets.  Six operation kinds, one ticket each; the ring is
 * a window over the last N generations, which is all a consumer needs because
 * terminal_gen never moves backwards. */
#define LOONGGPU_VM_PT_TICKETS			16

enum loonggpu_pt_op {
	LOONGGPU_PT_OP_WRITE = 0,
	LOONGGPU_PT_OP_CLEAR,
	LOONGGPU_PT_OP_RELOCATE,
	LOONGGPU_PT_OP_CPU_UPDATE,
	LOONGGPU_PT_OP_MOVE,
	LOONGGPU_PT_OP_RESET,
	LOONGGPU_PT_OP_MAX,
};

enum loonggpu_pt_ticket_state {
	LOONGGPU_PT_TICKET_FREE = 0,
	/* The operation decided what it will change but the table bytes are not
	 * visible to the GPU yet. */
	LOONGGPU_PT_TICKET_PREPARED,
	/* The update was handed over and has a fence. */
	LOONGGPU_PT_TICKET_PUBLISHED,
	/* The TLB invalidation covering this generation has been performed. */
	LOONGGPU_PT_TICKET_COMPLETED,
	/* The operation failed: nothing may claim this generation as visible. */
	LOONGGPU_PT_TICKET_FAILED,
};

struct loonggpu_vm_pt_ticket {
	u64				gen;
	enum loonggpu_pt_op		op;
	enum loonggpu_pt_ticket_state	state;
};

const char *loonggpu_pt_op_name(enum loonggpu_pt_op op);
u64 loonggpu_vm_pt_publish(struct loonggpu_vm *vm, enum loonggpu_pt_op op);
void loonggpu_vm_pt_complete(struct loonggpu_vm *vm, u64 gen);
void loonggpu_vm_pt_fail(struct loonggpu_vm *vm, u64 gen);
/* Record what the invalidation covering everything up to @upto did. */
void loonggpu_vm_pt_finish(struct loonggpu_vm *vm, u64 upto, bool ok);
u64 loonggpu_vm_pt_terminal_gen(struct loonggpu_vm *vm);
enum loonggpu_pt_op loonggpu_vm_pt_pending_op(struct loonggpu_vm *vm, u64 *gen);

struct loonggpu_vm_flush_state {
	u64 submitted_gen;
	u64 completed_gen;
	u64 epoch;
	unsigned vmid;
	struct dma_fence *fence;
};

struct loonggpu_vm {
	/* DRM jobs retain the embedding file lifetime, never struct drm_file. */
	struct loonggpu_fpriv *fpriv;
	bool closing;
	bool pasid_published;
	/* tree of virtual addresses mapped */
	struct rb_root_cached	va;

	/* BOs who needs a validation */
	struct list_head	evicted;

	/* PT BOs which relocated and their parent need an update */
	struct list_head	relocated;

	/* BOs moved, but not yet updated in the PT */
	struct list_head	moved;
	spinlock_t		moved_lock;

	/* All BOs of this VM not currently in the state machine */
	struct list_head	idle;

	/* BO mappings freed, but not yet updated in the PT */
	struct list_head	freed;
	/*
	 * Error of the last freed-mapping clear that failed, 0 while every
	 * queued mapping has been published. A clear that fails keeps its
	 * mapping queued (see loonggpu_vm_clear_one_freed), so this field is
	 * the only way for a caller that did not make the call to see that the
	 * page tables still describe memory the client already gave back; the
	 * query for callers that must not publish work on top of a clear that
	 * did not land is loonggpu_vm_clear_freed_published(). */
	int			clear_error;

	/* contains the page directory */
	struct loonggpu_vm_pt     root;
	struct dma_fence	*last_update;
	/*
	 * @last_tlb_flush signals only after a synchronous host-side FLUSH_ALL
	 * has been executed, i.e. it is the "the translation is really gone"
	 * point (see DOC: vm_tlb_fence in loonggpu_vm.c); @tlb_lock protects
	 * the pointer, and loonggpu_vm_fini() waits for it before the page
	 * tables are freed. */
	struct dma_fence	*last_tlb_flush;
	spinlock_t		tlb_lock;
	/*
	 * The VA ranges this VM cleared within loonggpu_fault_stale_window_ms,
	 * plus the timestamp that starts the window.  The shared page-table
	 * log can be outrun by a burst of unrelated updates, but a client
	 * that drops a whole arena at once leaves its range here, valid for
	 * the whole window.
	 *
	 * These are exact ranges, not a bounding box: a union's [lo, hi]
	 * would also excuse a fault inside a hole between two clears, and
	 * could call a real fault harmless.  A range that does not overlap
	 * an existing one is appended; when the array is full the oldest is
	 * dropped and @clear_win_dropped counts it, so a hit always means
	 * "this VM really cleared this address", never "this address is
	 * somewhere between two clears". */
	u64			clear_win_lo[LOONGGPU_VM_CLEAR_WIN_RANGES];
	u64			clear_win_hi[LOONGGPU_VM_CLEAR_WIN_RANGES];
	unsigned int		clear_win_count;
	unsigned int		clear_win_dropped;
	u64			clear_win_ts;

	/*
	 * Page-table generation, and the generation whose TLB invalidation has
	 * been performed.  The generation is retained until the invalidation
	 * completes, which
	 * flushes only when the sequence has moved; without an invalidation a
	 * stale negative TLB entry keeps a freshly mapped VA faulting even
	 * though the mapping is present and its update fence has signalled. */
	u64			pt_gen;
	u64			flushed_gen;
	/*
	 * One ++ cannot say which operation is pending, whether the update was
	 * published or whether it failed.  Each page-table change gets a ticket
	 * that records the operation kind and its state; pt_gen stays the
	 * published prefix for the existing consumers, and terminal_gen is the
	 * typed answer a consumer may act on.
	 */
	struct loonggpu_vm_pt_ticket pt_tickets[LOONGGPU_VM_PT_TICKETS];
	u64			pt_ticket_gen;
	u64			pt_completed_gen;
	/* Published generations whose slot was reused before they completed: their
	 * evidence is gone, so the terminal generation can never pass them. */
	u64			pt_ticket_evicted;
	/* Per ordered executor/VMID/epoch. The scalar above is diagnostic;
	 * neither another engine nor a user queue may consume its prefix. */
	spinlock_t		flush_lock;
	struct loonggpu_vm_flush_state ring_flush[LOONGGPU_MAX_RINGS];
	u64			userq_flushed_gen;
	u64			userq_flushed_epoch;

	/* Scheduler entity for page table updates */
	struct drm_sched_entity	entity;

	unsigned int		pasid;
	/* dedicated to vm */
	struct loonggpu_vmid	*reserved_vmid;
	/* True when reserved_vmid came from the DRM side of the CPIPE VMID
	 * partition (1..3).  Those are handed back to
	 * loonggpu_cpipe_drm_free_vmid() on release, and they are the only ones
	 * a firmware-executed compute queue may run in. */
	bool			reserved_vmid_from_drm;

	/* Flag to indicate if VM tables are updated by CPU or GPU (XDMA) */
	bool                    use_cpu_for_update;

	/* Flag to indicate ATS support from PTE for GFX9 */
	bool			pte_support_ats;

	/* Up to 128 pending retry page faults */
	DECLARE_KFIFO(faults, u64, 128);

	/* Limit non-retry fault storms.  The budget is replenished by
	 * fault_credit_work; without that replenishment the first 16 faults of a
	 * VM would silence every later one, including the faults the graceful
	 * retry path needs to see, which turns a recoverable fault into a wedged
	 * engine and a lost device. */
	unsigned int		fault_credit;
	struct delayed_work	fault_credit_work;

	/* Points to the KCD process VM info */
	struct lgkcd_process_info *process_info;

	/* List node in lgkcd_process_info.vm_list_head */
	struct list_head	vm_list_node;

	/* Valid while the PD is reserved or fenced */
	uint64_t		pd_phys_addr;

	/* Some basic info about the task */
	struct loonggpu_task_info task_info;

	/* Flag to indicate if VM is used for compute */
	bool			is_compute_context;
	enum loonggpu_cpipe_owner compute_owner;
};

struct loonggpu_vm_manager {
	/* Handling of VMIDs */
	struct loonggpu_vmid_mgr			id_mgr;
	unsigned int				first_kcd_vmid;

	/* Handling of VM fences */
	u64					fence_context;
	unsigned				seqno[LOONGGPU_MAX_RINGS];

    uint32_t                pde_pte_bytes;

	uint64_t				max_pfn;
	uint32_t				num_level;
	uint32_t				block_size;
	uint32_t                fragment_size;
	enum loonggpu_vm_level		root_level;
	uint32_t dir0_shift, dir0_width;
	uint32_t dir1_shift, dir1_width;
	uint32_t dir2_shift, dir2_width;

	/* vram base address for page table entry  */
	u64					vram_base_offset;
	/* vm pte handling */
	const struct loonggpu_vm_pte_funcs        *vm_pte_funcs;
	struct loonggpu_ring                      *vm_pte_rings[LOONGGPU_MAX_RINGS];
	unsigned				vm_pte_num_rings;
	atomic_t				vm_pte_next_ring;

	/* partial resident texture handling */
	spinlock_t				prt_lock;
	atomic_t				num_prt_users;

	/* controls how VM page tables are updated for Graphics and Compute.
	 * BIT0[= 0] Graphics updated by XDMA [= 1] by CPU
	 * BIT1[= 0] Compute updated by XDMA [= 1] by CPU
	 */
	int					vm_update_mode;

	/* PASID to VM mapping, will be used in interrupt context to
	 * look up VM of a page fault
	 */
	struct idr				pasid_idr;
	spinlock_t				pasid_lock;
};

void loonggpu_vm_manager_init(struct loonggpu_device *adev);
void loonggpu_vm_manager_fini(struct loonggpu_device *adev);
int loonggpu_vm_set_pasid(struct loonggpu_device *adev, struct loonggpu_vm *vm,
			u32 pasid);
int loonggpu_vm_make_compute(struct loonggpu_device *adev, struct loonggpu_vm *vm);
void loonggpu_vm_quarantine_compute(struct loonggpu_device *adev,
				    struct loonggpu_vm *vm);
void loonggpu_vm_release_compute(struct loonggpu_device *adev, struct loonggpu_vm *vm);
int loonggpu_vm_init(struct loonggpu_device *adev, struct loonggpu_vm *vm,
		   int vm_context, unsigned int pasid);
void loonggpu_vm_fini(struct loonggpu_device *adev, struct loonggpu_vm *vm);
void loonggpu_vm_close(struct loonggpu_device *adev, struct loonggpu_vm *vm);
bool loonggpu_vm_flush_required(struct loonggpu_vm *vm, unsigned ring,
				unsigned vmid, u64 epoch, u64 required_gen);
int loonggpu_vm_bo_update_mapping(struct loonggpu_device *ldev,
				       struct dma_fence *exclusive,
				       struct dma_fence **gate,
				       unsigned int gate_count,
				       dma_addr_t *pages_addr,
				       struct loonggpu_vm *vm,
				       u64 start, u64 last,
				       u64 flags, u64 addr,
				       struct dma_fence **fence);
bool loonggpu_vm_pasid_fault_credit(struct loonggpu_device *adev,
				  unsigned int pasid);
void loonggpu_vm_get_pd_bo(struct loonggpu_vm *vm,
			 struct list_head *validated,
			 struct loonggpu_bo_list_entry *entry);
bool loonggpu_vm_ready(struct loonggpu_vm *vm);
int loonggpu_vm_validate_pt_bos(struct loonggpu_device *adev, struct loonggpu_vm *vm,
			      int (*callback)(void *p, struct loonggpu_bo *bo),
			      void *param);
int loonggpu_vm_alloc_pts(struct loonggpu_device *adev,
			struct loonggpu_vm *vm,
			uint64_t saddr, uint64_t size);
int loonggpu_vm_flush(struct loonggpu_ring *ring, struct loonggpu_job *job, bool need_pipe_sync);
void loonggpu_vm_flush_commit(struct loonggpu_job *job);
void loonggpu_vm_flush_abort(struct loonggpu_job *job);
int loonggpu_vm_update_directories(struct loonggpu_device *adev,
				 struct loonggpu_vm *vm);
int loonggpu_vm_clear_freed(struct loonggpu_device *adev,
			  struct loonggpu_vm *vm,
			  struct dma_fence **fence);
int loonggpu_vm_clear_freed_published(struct loonggpu_device *adev,
				      struct loonggpu_vm *vm,
				      struct dma_fence **fence);
int loonggpu_vm_handle_moved(struct loonggpu_device *adev,
			   struct loonggpu_vm *vm);
int loonggpu_vm_bo_update(struct loonggpu_device *adev,
			struct loonggpu_bo_va *bo_va,
			bool clear);
void loonggpu_vm_bo_invalidate(struct loonggpu_device *adev,
			     struct loonggpu_bo *bo, bool evicted);
struct loonggpu_bo_va *loonggpu_vm_bo_find(struct loonggpu_vm *vm,
				       struct loonggpu_bo *bo);
struct loonggpu_bo_va *loonggpu_vm_bo_add(struct loonggpu_device *adev,
				      struct loonggpu_vm *vm,
				      struct loonggpu_bo *bo);
int loonggpu_vm_bo_map(struct loonggpu_device *adev,
		     struct loonggpu_bo_va *bo_va,
		     uint64_t addr, uint64_t offset,
		     uint64_t size, uint64_t flags);
int loonggpu_vm_bo_replace_map(struct loonggpu_device *adev,
			     struct loonggpu_bo_va *bo_va,
			     uint64_t addr, uint64_t offset,
			     uint64_t size, uint64_t flags);
int loonggpu_vm_bo_unmap(struct loonggpu_device *adev,
		       struct loonggpu_bo_va *bo_va,
		       uint64_t addr);
int loonggpu_vm_bo_clear_mappings(struct loonggpu_device *adev,
				struct loonggpu_vm *vm,
				uint64_t saddr, uint64_t size);
struct loonggpu_bo_va_mapping *loonggpu_vm_bo_lookup_mapping(struct loonggpu_vm *vm,
							 uint64_t addr);
void loonggpu_vm_bo_trace_cs(struct loonggpu_vm *vm, struct ww_acquire_ctx *ticket);
void loonggpu_vm_bo_rmv(struct loonggpu_device *adev,
		      struct loonggpu_bo_va *bo_va);
void loonggpu_vm_adjust_size(struct loonggpu_device *adev, uint32_t min_vm_size,
			   unsigned max_level, unsigned max_bits);
int loonggpu_vm_ioctl(struct drm_device *dev, void *data, struct drm_file *filp);
bool loonggpu_vm_need_pipeline_sync(struct loonggpu_ring *ring,
				  struct loonggpu_job *job);

void loonggpu_vm_get_entry(struct loonggpu_pte_update_params *p, u64 addr,
			struct loonggpu_vm_pt **entry,
			struct loonggpu_vm_pt **parent);
void loonggpu_vm_get_task_info(struct loonggpu_device *adev, unsigned int pasid,
			 struct loonggpu_task_info *task_info);

void loonggpu_vm_set_task_info(struct loonggpu_vm *vm);

int loonggpu_vm_handle_fault(struct loonggpu_device *adev, u32 pasid,
			    u32 vmid, u32 node_id, uint64_t addr,
			    u32 fault_domain);

bool loonggpu_vm_fault_is_compute(struct loonggpu_device *adev, u32 pasid,
				  u32 vmid);

#endif /* __LOONGGPU_VM_H__ */
