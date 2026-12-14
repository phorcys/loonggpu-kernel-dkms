/* SPDX-License-Identifier: MIT */
/*
 * LoongGPU (new implementation) internal definitions.
 *
 * This tree is the 2026-shaped rewrite described in
 * analysis/lg200-joint-refactor/PLAN-OUTLINE.md.  It is built as a separate
 * module (loonggpu) while the prototype remains the working driver, so the
 * new code can be reviewed and compiled without touching a running machine.
 */
#ifndef _LOONGGPU_DRV_H_
#define _LOONGGPU_DRV_H_

#include <linux/idr.h>
#include <linux/io.h>
#include <linux/kref.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/pci.h>
#include <linux/types.h>

#include <drm/drm_device.h>
#include <drm/drm_drv.h>

#include "loonggpu_gart.h"
#include "loonggpu_ids.h"
#include "loonggpu_ring.h"
#include <drm/gpu_scheduler.h>

#include "loonggpu_ttm.h"

/* Family identifiers reported by DEVICE_QUERY. */
#define LOONGGPU_FAMILY_LG200	1
#define LOONGGPU_FAMILY_LG210	2

struct loonggpu_device;
struct loonggpu_vm;
struct loonggpu_display;
struct loonggpu_dc_hw;
struct loonggpu_reset;

struct loonggpu_ih {
	struct loonggpu_bo *ring_bo;
	void *ring;
	dma_addr_t dma_addr;
	u32 size;
	u32 rptr;
	bool enabled;
	/* Serialises the cursor between the hardirq and process-context drains. */
	spinlock_t lock;
	/*
	 * Controller state the walk has to report: AFULL is asserted when the
	 * controller cannot take more vectors, and the overrun branch is where
	 * vectors are actually dropped.  Neither was counted, so "the fence
	 * interrupt never came" had no counter to point at.
	 */
	u32 afull_seen;
	u32 overruns;
	u32 lost_ivs;
};

#define LOONGGPU_FAULT_HISTORY 32

/* No borrowed VM or BO pointers survive the worker. */
struct loonggpu_fault_fence {
	u64 context, seqno;
	int status;
	u32 completed;
	bool ring_timeline;
};

struct loonggpu_fault_record {
	u64 seq, irq_ns, snapshot_ns, addr;
	u64 owner_epoch, residency_epoch;
	u64 pgd, pde[2], pte, pt_gen, invalidated_gen;
	u64 va_start, va_size;
	u64 consumed[LOONGGPU_RING_COUNT];
	struct loonggpu_fault_fence last_use[LOONGGPU_RING_COUNT];
	u32 dw[4], reset_gen, vm_id, owner_pasid, access;
	const char *result; /* static string */
	int error;
};

/* One reported MMU fault waiting for its resume. */
struct loonggpu_mmu_fault_req {
	u64 seq;
	/* Owned reference captured when the fault is admitted. */
	struct loonggpu_vm *vm;
	u32 vmid;
	u32 pasid;
	u32 src_id;
	u32 dw3;
	u64 residency_epoch;
	u32 port;
	u64 addr;
	/* Bounded re-queue count while the VM locks are busy. */
	u8 attempts;
};

/* Faults a single drain may resume; also the size of that queue. */
#define LOONGGPU_MMU_FAULT_QUEUE	8u

/* Immutable PCI platform profile, confirmed by HWINF before firmware load. */
struct loonggpu_chip_info {
	u32 family, chip_id, core_gen;
	u32 command_abi, shader_abi;
	u32 num_cu, va_bits, dma_bits;
	u32 ih_size_field;
	const char *firmware;
	const struct loonggpu_dc_backend_ops *dc;
	const struct loonggpu_ring_desc *rings;
	int (*soft_reset)(struct loonggpu_device *adev);
	bool mq_software_doorbell;
};

struct loonggpu_device {
	struct drm_device drm;
	struct pci_dev *pdev;

	/* File collection ownership is drained before explicit hardware teardown. */
	struct mutex file_lock;
	struct list_head files;
	/* Failed VM retirement retains ownership until normal retirement succeeds. */
	struct list_head retained_link;
	bool dma_retained;
	struct delayed_work retained_work;
	struct workqueue_struct *retained_wq;
	int retained_domain;
	unsigned int retained_bus, retained_devfn;

	void __iomem *mmio;

	/* Discovered capabilities; the only place code may branch on them. */
	const struct loonggpu_chip_info *chip;
	u32 family;
	u32 hwinf;
	u32 num_cu;
	u32 va_bits;
	u64 gpu_page_size;
	u64 vram_base;
	u64 vram_size;
	/*
	 * Bytes at the start of VRAM that belong to the firmware's framebuffer and
	 * must never be handed to a client.  The allocator keeps its base (moving it
	 * broke every 3D draw on hardware) and a guard allocation pins this range
	 * instead.
	 */
	u64 boot_fb_reserve;
	struct loonggpu_bo *boot_fb_guard;
	/* Domain bases added to a resource offset before it reaches the GPU.
	 * UNRESOLVED: the MC registers these should come from are not decoded
	 * yet, so they are zero until that lands. */
	u64 vram_start;
	u64 gart_start;
	u64 gart_bo_end;
	u64 gtt_size;

	/* VMID 0's page table: the kernel's own address space. */
	struct loonggpu_gart gart;
	/* One bit per GART window slice handed to a VM (see loonggpu_vm.h). */
	unsigned long vm_gart_used;
	u32 max_queues;
	u64 features;

	struct loonggpu_ttm ttm;

	struct drm_gpu_scheduler sched[LOONGGPU_RING_COUNT];
	/* Initialized prefix, also used for partial-probe unwind. */
	unsigned int sched_count;
	/* Entity lifetime is shorter than a queue retained by dependency jobs. */
	struct mutex entity_lock;
	struct list_head entities;
	/* Completion must make CPU data visible before scheduler finished. */
	struct workqueue_struct *cpu_sync_wq;
	struct workqueue_struct *exec_prepare_wq;
	/* Bind retirement needs its own reclaim execution context. */
	struct workqueue_struct *vm_bind_wq;
	struct workqueue_struct *vm_bind_release_wq;
	struct drm_gpu_scheduler *sched_list[LOONGGPU_RING_COUNT];

	/* Serialises the synchronous command port. */
	struct mutex cmd_lock;

	struct loonggpu_ring gpipe;
	struct loonggpu_ring cpipe;
	struct loonggpu_ring bpipe;
	struct loonggpu_ring xdma;
	struct loonggpu_display *display;
	struct loonggpu_dc_hw *dc_hw;
	struct loonggpu_reset *reset;
	struct loonggpu_ih ih;
	struct loonggpu_vmid_mgr vmid_mgr;
	struct ida compute_pasids;
	atomic_t mq_slot_state;
	/* Admitted native EXECs whose scheduler finished fence is pending. */
	atomic_t mq_unfinished_jobs;
	/* One scheduler credit and one hardware MQ on LG200. */
	bool mq_faulted;	/* Firmware VMID fault or uncertain MQ control since IH initialization. */
	u32 mq_event_id;
	atomic64_t mq_dispatch_event;
	struct mutex cpipe_control_lock;
	u64 cpipe_control_seq;
	/*
	 * Bumped whenever an installed page directory may no longer be the one a
	 * VMID walks: hardware stop/rebuild/reset (only VMID 0 gets reprogrammed).
	 * A VM records the value it installed and re-installs when it differs.
	 * VMID release leaves unrelated installations valid; each new owner starts
	 * with no installed directory, independently of this hardware epoch.
	 */
	atomic_t vmid_gen;
	/* A device reset also invalidates accepted, unpublished EXECs. */
	atomic_t exec_reset_gen;
	/* Monotonic owner identity for VMID reuse, independent of reset epoch. */
	atomic64_t vmid_owner_epoch;
	/* vmid -> VM, for fault attribution from interrupt context. */
	struct loonggpu_vm *vmid_vm[LOONGGPU_NUM_VMID];
	spinlock_t vmid_lock;
	struct xarray logical_vms;
	/*
	 * A reported MMU fault leaves the faulting engine waiting for a resume,
	 * and the resume is a command-port transaction that sleeps.  The fault
	 * therefore queues an owned VM reference and its retry domain. Rejected
	 * requests are attributed while the VMID owner is locked; only process
	 * context drops accepted references, including cancelled requests.
	 */
	struct delayed_work mmu_retry_work;
	spinlock_t mmu_fault_lock;
	struct loonggpu_mmu_fault_req mmu_fault_q[LOONGGPU_MMU_FAULT_QUEUE];
	u64 fault_seq;
	struct loonggpu_fault_record faults[LOONGGPU_FAULT_HISTORY];
	u32 mmu_fault_head;
	u32 mmu_fault_tail;
	/* Queue admission, protected by mmu_fault_lock. */
	bool mmu_retry_quiescing;
	atomic64_t mmu_fault_count;
	atomic64_t mmu_retry_count;
	/* Bumped on every successful TTM move; VM mappings compare it to know
	 * that leaf PTEs may name a stale address. */
	atomic64_t bo_move_seq;
	atomic64_t mmu_retry_failed;
	int irq;
	bool irq_installed;
	bool hw_up;
	/* First failed stop; serialized by the hardware lifecycle owner. */
	int hw_stop_error;
};

struct loonggpu_fpriv;

void loonggpu_device_retain_dma(struct loonggpu_device *adev);
/* Guarded live ioctl or bound-device worker; never force recovery. */
void loonggpu_device_reap_retained(struct loonggpu_device *adev);
void loonggpu_device_stop_reaper(struct loonggpu_device *adev);
int loonggpu_device_check_reprobe(struct pci_dev *pdev);

/* Bring-up diagnostics: per-job/per-bind VM and IB address breadcrumbs. */
extern bool loonggpu_bringup_debug;

int loonggpu_sched_init(struct loonggpu_device *adev);
int loonggpu_exec_module_init(void);
void loonggpu_exec_module_fini(void);
u64 loonggpu_exec_features(struct loonggpu_device *adev);
void loonggpu_sched_fini(struct loonggpu_device *adev);
void loonggpu_sched_drain_cpu_sync(struct loonggpu_device *adev);
void loonggpu_sched_stop_all(struct loonggpu_device *adev, struct drm_sched_job *bad);
void loonggpu_sched_quiesce_all(struct loonggpu_device *adev, struct drm_sched_job *bad);
void loonggpu_sched_start_all(struct loonggpu_device *adev, int error);
void loonggpu_sched_park_all(struct loonggpu_device *adev);
bool loonggpu_native_jobs_queued(struct loonggpu_device *adev);
void loonggpu_sched_unpark_all(struct loonggpu_device *adev);
int loonggpu_queue_create_ioctl(struct drm_device *dev, void *data,
				struct drm_file *file);
int loonggpu_queue_destroy_ioctl(struct drm_device *dev, void *data,
				 struct drm_file *file);
int loonggpu_exec_ioctl(struct drm_device *dev, void *data,
			struct drm_file *file);
int loonggpu_vm_bind_cancel_ioctl(struct drm_device *dev, void *data,
				  struct drm_file *file);
int loonggpu_vm_bind2_ioctl(struct drm_device *dev, void *data,
				    struct drm_file *file);
void loonggpu_queue_close_all(struct loonggpu_fpriv *fpriv);

int loonggpu_file_init(struct loonggpu_device *adev);
void loonggpu_file_close_all(struct loonggpu_device *adev);

struct loonggpu_fpriv {
	/* File owns one ref; unplug takes a temporary ref under file_lock. */
	struct kref refcount;
	struct mutex cleanup_lock;
	struct list_head link;
	struct loonggpu_device *adev;
	struct idr vm_ids;
	struct mutex vm_lock;
	struct idr queue_ids;
	struct mutex queue_lock;
};

static inline struct loonggpu_device *to_loonggpu(struct drm_device *drm)
{
	return container_of(drm, struct loonggpu_device, drm);
}

extern const struct drm_driver loonggpu_drm_driver;

#endif /* _LOONGGPU_DRV_H_ */
