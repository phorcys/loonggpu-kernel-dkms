#ifndef __LOONGGPU_H__
#define __LOONGGPU_H__

#include "conftest.h"
#include <linux/atomic.h>
#include <linux/wait.h>
#include <linux/rwsem.h>
#include <linux/list.h>
#include <linux/kref.h>
#include <linux/rbtree.h>
#include <linux/hashtable.h>
#include <linux/dma-fence.h>
#include <linux/pci.h>
#include <linux/aer.h>
#include <linux/hrtimer.h>
#if defined(LG_DRM_DRM_BUDDY_H_PRESENT)
#include <drm/drm_buddy.h>
#endif
#if defined (LG_DRM_TTM_TTM_BO_H_PRESENT)
#include <drm/ttm/ttm_bo.h>
#else
#include <drm/ttm/ttm_bo_api.h>
#include <drm/ttm/ttm_bo_driver.h>
#include <drm/ttm/ttm_module.h>
#endif
#include <drm/ttm/ttm_placement.h>
#include <drm/ttm/ttm_execbuf_util.h>

#if defined (LG_DRM_DRMP_H_PRESENT)
#include <drm/drmP.h>
#endif
#include <drm/drm_gem.h>
#include "loonggpu_drm.h"
#include <drm/drm_gem.h>
#include <drm/drm_ioctl.h>
#include <drm/gpu_scheduler.h>

#include "loonggpu_shared.h"
#include "loonggpu_mode.h"
#include "loonggpu_ih.h"
#include "loonggpu_irq.h"
#include "loonggpu_ttm.h"
#include "loonggpu_sync.h"
#include "loonggpu_ring.h"
#include "loonggpu_domain.h"
#include "loonggpu_cpipe.h"
#include "loonggpu_vm.h"
#include "loonggpu_mn.h"
#include "loonggpu_gmc.h"
#include "loonggpu_dc.h"
#include "loonggpu_gart.h"
#include "loonggpu_zip_meta.h"
#include "loonggpu_debugfs.h"
#include "loonggpu_job.h"
#include "loonggpu_bo_list.h"
#include "loonggpu_hw_sema.h"
#include "loonggpu_lgkcd.h"
#include "loonggpu_doorbell.h"

#if defined(LG_DRM_DRM_PROBE_HELPER_H_PRESENT)
#include <drm/drm_probe_helper.h>
#endif

/*
 * Modules parameters.
 */
extern int loonggpu_modeset;
extern int loonggpu_vram_limit;
extern int loonggpu_vis_vram_limit;
extern int loonggpu_gart_size;
extern int loonggpu_gtt_size;
extern int loonggpu_moverate;
extern int loonggpu_benchmarking;
extern int loonggpu_testing;
extern int loonggpu_disp_priority;
extern int loonggpu_msi;
extern int loonggpu_lockup_timeout;
extern int loonggpu_gfx_lockup_timeout;
extern int loonggpu_dpm;
extern int loonggpu_runtime_pm;
extern int loonggpu_vm_size;
extern int loonggpu_vm_block_size;
extern int loonggpu_vm_fragment_size;
extern int loonggpu_vm_fault_stop;
extern int loonggpu_vm_debug;
extern int loonggpu_vm_update_mode;
extern bool loonggpu_vmid_trace;
extern bool loonggpu_vm_trace_pte;
/* Out-of-band host-command TLB invalidate per submission; off by default
 * because it races in-flight work on a recycled VMID. */
extern int loonggpu_host_tlb_flush;
/* What recovery does with a ring whose domain the reset did not prove stopped:
 * 0 retires it, 1 escalates once to a full reset and then latches, 2 latches.
 * See include/loonggpu_domain.h. */
extern unsigned int loonggpu_domain_stop_policy;
extern int loonggpu_fault_class_legacy;
extern int loonggpu_fault_addr0_lenient;
extern int loonggpu_fault_flush_all;
extern int loonggpu_vm_skip_clear_freed;
/* Stale-fault policy: see DOC: fault_stale_lenient in loonggpu_drv.c. */
extern int loonggpu_fault_stale_lenient;
extern int loonggpu_fault_stale_window_ms;
extern int loonggpu_fault_stale_max;
extern int loonggpu_fault_stale_need_idle;
bool loonggpu_vm_fault_recently_cleared(struct loonggpu_device *adev, u64 addr,
					u32 pasid);
/*
 * The per-VM cleared window (vm->clear_win_*) is the second, log-independent
 * piece of evidence: one big clear (Mesa drops a whole arena at once) followed
 * by a burst of unrelated maps must not lose it.  O(1) and safe in IRQ.
 */
bool loonggpu_vm_clear_window_hit(struct loonggpu_device *adev, u32 pasid,
				  u64 addr);
/* The unmapped floor at the bottom of the GPU address space, in KiB.  1024 is
 * the client-VM floor; 0 lets a diagnostic map VA 0 (see loonggpu_drv.c). */
extern unsigned loonggpu_va_reserved_kb;

static inline u64 loonggpu_va_floor(void)
{
	return (u64)READ_ONCE(loonggpu_va_reserved_kb) << 10;
}
extern int loonggpu_sched_jobs;

extern int loonggpu_sched_hw_submission;
extern int loonggpu_vram_page_split;
extern int loonggpu_job_hang_limit;
extern int loonggpu_gpu_recovery;
extern int loonggpu_using_ram;
extern int loonggpu_noretry;
extern int loonggpu_virtual_apu;
extern int loonggpu_cwsr_enable;
extern int loonggpu_panel_cfg_clk_pol;
extern int loonggpu_panel_cfg_de_pol;
extern int loonggpu_gpu_uart;
extern int loonggpu_ls7a2000_mode_limit;
extern int loonggpu_ls7a2000_mode_limit_soft;

#ifdef CONFIG_VDD_LOONGSON
extern bool no_system_mem_limit;
#else
static const bool __maybe_unused no_system_mem_limit;
#endif

#define GFX_RING_BUF_DWS	256
#define XDMA_RING_BUF_DWS	256
#define LOONGGPU_BYTES_PER_DW           4
#define MAX_GPU_INSTANCE	     64

#define LOONGGPU_KB_SHIFT_BITS          10
#define LOONGGPU_MB_SHIFT_BITS          20
#define LOONGGPU_GB_SHIFT_BITS          30

#define LOONGGPU_SG_THRESHOLD			(256*1024*1024)
#define LOONGGPU_DEFAULT_GTT_SIZE_MB		3072ULL /* 3GB by default */
#define LOONGGPU_WAIT_IDLE_TIMEOUT_IN_MS	        3000
#define LOONGGPU_MAX_USEC_TIMEOUT			100000	/* 100 ms */
#define LOONGGPU_FENCE_JIFFIES_TIMEOUT		(HZ / 2)
/* LOONGGPU_IB_POOL_SIZE must be a power of 2 */
#define LOONGGPU_IB_POOL_SIZE			16
/*
 * The reset control test's own block.  Big enough for the largest IB any
 * per-ring test builds (the bpipe test's display capture plus its commands).
 */
#define LOONGGPU_IB_TEST_SIZE			(16 * 1024)
#define LOONGGPU_DEBUGFS_MAX_COMPONENTS		32
#define LOONGGPUFB_CONN_LIMIT			4
#define LOONGGPU_BIOS_NUM_SCRATCH			16
#define LOONGGPU_MAX_COMPUTE_RINGS			1

/* max number of IP instances */
#define LOONGGPU_MAX_XDMA_INSTANCES		2

/* hard reset data */
#define LOONGGPU_ASIC_RESET_DATA                  0x39d5e86b

/* GFX current status */
#define LOONGGPU_GFX_NORMAL_MODE			0x00000000L
#define LOONGGPU_GFX_SAFE_MODE			0x00000001L
#define LOONGGPU_GFX_PG_DISABLED_MODE		0x00000002L
#define LOONGGPU_GFX_CG_DISABLED_MODE		0x00000004L
#define LOONGGPU_GFX_LBPW_DISABLED_MODE		0x00000008L

struct loonggpu_device;
struct loonggpu_ib;
struct loonggpu_cs_parser;
struct loonggpu_job;
struct loonggpu_irq_src;
struct loonggpu_fpriv;
struct loonggpu_bo_va_mapping;

extern const char *loonggpu_family_name[];

enum loonggpu_chip {
	dev_7a2000,
	dev_2k2000,
	dev_2k3000,
	dev_7a1000,
	dev_9a1000
};

enum loonggpu_cp_irq {
	LOONGGPU_CP_IRQ_GFX_EOP = 0,
	LOONGGPU_CP_IRQ_BPIPE_EOP,
	LOONGGPU_CP_IRQ_DPIPE_EOP,
	LOONGGPU_CP_IRQ_EPIPE_EOP,
	LOONGGPU_CP_IRQ_LAST
};

enum loonggpu_xdma_irq {
	LOONGGPU_XDMA_IRQ_TRAP0 = 0,
	LOONGGPU_XDMA_IRQ_TRAP1,
	LOONGGPU_XDMA_IRQ_LAST
};

int loonggpu_device_ip_wait_for_idle(struct loonggpu_device *adev,
				   enum loonggpu_ip_block_type block_type);
bool loonggpu_device_ip_is_idle(struct loonggpu_device *adev,
			      enum loonggpu_ip_block_type block_type);

#define LOONGGPU_MAX_IP_NUM 16

struct loonggpu_ip_block_status {
	bool valid;
	bool sw;
	bool hw;
	bool late_initialized;
	bool hang;
};

struct loonggpu_ip_block_version {
	const enum loonggpu_ip_block_type type;
	const u32 major;
	const u32 minor;
	const u32 rev;
	const struct loonggpu_ip_funcs *funcs;
};

struct loonggpu_ip_block {
	struct loonggpu_ip_block_status status;
	const struct loonggpu_ip_block_version *version;
};

int loonggpu_device_ip_block_version_cmp(struct loonggpu_device *adev,
				       enum loonggpu_ip_block_type type,
				       u32 major, u32 minor);

struct loonggpu_ip_block *
loonggpu_device_ip_get_ip_block(struct loonggpu_device *adev,
			      enum loonggpu_ip_block_type type);

int loonggpu_device_ip_block_add(struct loonggpu_device *adev,
			       const struct loonggpu_ip_block_version *ip_block_version);

/* provided by hw blocks that can move/clear data.  e.g., gfx or xdma */
struct loonggpu_buffer_funcs {
	/* maximum bytes in a single operation */
	uint32_t	copy_max_bytes;

	/* number of dw to reserve per operation */
	unsigned	copy_num_dw;

	/* used for buffer migration */
	void (*emit_copy_buffer)(struct loonggpu_ib *ib,
				 /* src addr in bytes */
				 uint64_t src_offset,
				 /* dst addr in bytes */
				 uint64_t dst_offset,
				 /* number of byte to transfer */
				 uint32_t byte_count);

	/* maximum bytes in a single operation */
	uint32_t	fill_max_bytes;

	/* number of dw to reserve per operation */
	unsigned	fill_num_dw;

	/* used for buffer clearing */
	void (*emit_fill_buffer)(struct loonggpu_ib *ib,
				 /* value to write to memory */
				 uint32_t src_data,
				 /* dst addr in bytes */
				 uint64_t dst_offset,
				 /* number of byte to fill */
				 uint32_t byte_count);
};

/* provided by hw blocks that can write ptes, e.g., xdma */
struct loonggpu_vm_pte_funcs {
	/* number of dw to reserve per operation */
	unsigned	copy_pte_num_dw;

	/* number of dw to reserve per operation */
	unsigned	set_pte_pde_num_dw;

	/* copy pte entries from GART */
	void (*copy_pte)(struct loonggpu_ib *ib,
			 uint64_t pe, uint64_t src,
			 unsigned count);

	/* write pte one entry at a time with addr mapping */
	void (*write_pte)(struct loonggpu_ib *ib, uint64_t pe,
			  uint64_t value, unsigned count,
			  uint32_t incr);
	/* for linear pte/pde updates without addr mapping */
	void (*set_pte_pde)(struct loonggpu_ib *ib,
			    uint64_t pe,
			    uint64_t addr, unsigned count,
			    uint32_t incr, uint64_t flags);
};

/* provided by the ih block */
struct loonggpu_ih_funcs {
	/* ring read/write ptr handling, called from interrupt context */
	u32 (*get_wptr)(struct loonggpu_device *adev);
	bool (*prescreen_iv)(struct loonggpu_device *adev);
	void (*decode_iv)(struct loonggpu_device *adev,
			  struct loonggpu_iv_entry *entry);
	void (*set_rptr)(struct loonggpu_device *adev);
};

/*
 * BIOS.
 */
bool loonggpu_get_bios(struct loonggpu_device *adev);
bool loonggpu_read_bios(struct loonggpu_device *adev);

/*
 * Clocks
 */

#define LOONGGPU_MAX_PPLL 3

struct loonggpu_clock {
	/* 10 Khz units */
	uint32_t default_mclk;
	uint32_t default_sclk;
	uint32_t default_dispclk;
	uint32_t current_dispclk;
	uint32_t dp_extclk;
	uint32_t max_pixel_clock;
};

struct loonggpu_cs_post_dep {
	struct drm_syncobj *syncobj;
#ifdef LG_DRM_DRIVER_SYNCOBJ_TIMELINE_PRESENT
	struct dma_fence_chain *chain;
#else
	void *chain;
#endif
	u64 point;
};

/*
 * GEM.
 */

#define LOONGGPU_GEM_DOMAIN_MAX		0x3
#if defined(LG_TTM_BUFFER_OBJECT_HAS_BASE) || defined(LG_DRM_TTM_TTM_BO_H_PRESENT)
#define gem_to_loonggpu_bo(gobj) container_of((gobj), struct loonggpu_bo, tbo.base)
#else
#define gem_to_loonggpu_bo(gobj) container_of((gobj), struct loonggpu_bo, gem_base)
#endif

void loonggpu_gem_object_free(struct drm_gem_object *obj);
int loonggpu_gem_object_open(struct drm_gem_object *obj,
				struct drm_file *file_priv);
void loonggpu_gem_object_close(struct drm_gem_object *obj,
				struct drm_file *file_priv);
/* Explicit VM mapping references for asynchronous owners. These never need a
 * drm_file; the owner must separately retain its BO and VM/fpriv lifetime. */
int loonggpu_gem_vm_open(struct loonggpu_vm *vm, struct loonggpu_bo *bo);
void loonggpu_gem_vm_close(struct loonggpu_vm *vm, struct loonggpu_bo *bo);
unsigned long loonggpu_gem_timeout(uint64_t timeout_ns);
struct sg_table *loonggpu_gem_prime_get_sg_table(struct drm_gem_object *obj);
struct drm_gem_object *
loonggpu_gem_prime_import_sg_table(struct drm_device *dev,
				 struct dma_buf_attachment *attach,
				 struct sg_table *sg);
struct dma_buf *loonggpu_gem_prime_export(struct drm_gem_object *gobj, int flags);
struct drm_gem_object *loonggpu_gem_prime_import(struct drm_device *dev,
					    struct dma_buf *dma_buf);
#if defined(LG_DRM_DRIVER_HAS_GEM_PRIME_RES_OBJ)
lg_dma_resv_t *loonggpu_gem_prime_res_obj(struct drm_gem_object *);
#endif
void *loonggpu_gem_prime_vmap(struct drm_gem_object *obj);
void loonggpu_gem_prime_vunmap(struct drm_gem_object *obj, void *vaddr);
int loonggpu_gem_prime_mmap(struct drm_gem_object *obj, struct vm_area_struct *vma);

/* sub-allocation manager, it has to be protected by another lock.
 * This is a helper for other parts of the driver, like the indirect buffer
 * or semaphore, which bring their own locking.
 *
 * The manager keeps a list of sub allocations in offset order (the first
 * entry has offset == 0, the last entry has the highest offset).
 *
 * Allocating a new object first checks for room at the end:
 * total_size - (last_object_offset + last_object_size) >= alloc_size.  If
 * there is room, the new object goes there.
 *
 * When there is not enough room at the end, the manager waits for each sub
 * object until object_offset + object_size >= alloc_size; that object then
 * becomes the sub object returned.
 *
 * Alignment cannot be bigger than the page size.
 *
 * Holes are not considered for allocation, and are assumed not to exist
 * (all objects on the same alignment).
 */

#define LOONGGPU_SA_NUM_FENCE_LISTS	32

struct loonggpu_sa_manager {
	wait_queue_head_t	wq;
	struct loonggpu_bo	*bo;
	struct list_head	*hole;
	struct list_head	flist[LOONGGPU_SA_NUM_FENCE_LISTS];
	struct list_head	olist;
	unsigned		size;
	uint64_t		gpu_addr;
	void			*cpu_ptr;
	uint32_t		domain;
	uint32_t		align;
};

/* sub-allocation buffer */
struct loonggpu_sa_bo {
	struct list_head		olist;
	struct list_head		flist;
	struct loonggpu_sa_manager	*manager;
	unsigned			soffset;
	unsigned			eoffset;
	struct dma_fence	        *fence;
};

/*
 * GEM objects.
 */
void loonggpu_gem_force_release(struct loonggpu_device *adev);
int loonggpu_gem_object_create(struct loonggpu_device *adev, unsigned long size,
			     int alignment, u32 initial_domain,
			     u64 flags, enum ttm_bo_type type,
			     lg_dma_resv_t *resv,
			     struct drm_gem_object **obj);

int loonggpu_mode_dumb_create(struct drm_file *file_priv,
			    struct drm_device *dev,
			    struct drm_mode_create_dumb *args);
int loonggpu_mode_dumb_mmap(struct drm_file *filp,
			  struct drm_device *dev,
			  uint32_t handle, uint64_t *offset_p);
int loonggpu_fence_slab_init(void);
void loonggpu_fence_slab_fini(void);

/* GS Registers */
#define LOONGGPU_COMMAND				0x0
#define LOONGGPU_STATUS				0x4
#define LOONGGPU_ARGUMENT0				0x8
#define LOONGGPU_ARGUMENT1				0xc
#define LOONGGPU_RETURN0				0x10
#define LOONGGPU_RETURN1				0x14
#define LOONGGPU_GFX_CB_BASE_LO_OFFSET		0x18
#define LOONGGPU_GFX_CB_BASE_HI_OFFSET		0x1c
#define LOONGGPU_GFX_CB_SIZE_OFFSET		0x20
#define LOONGGPU_GFX_CB_WPTR_OFFSET		0x24
#define LOONGGPU_GFX_CB_RPTR_OFFSET		0x28
#define LOONGGPU_XDMA_CB_BASE_LO_OFFSET		0x2c
#define LOONGGPU_XDMA_CB_BASE_HI_OFFSET		0x30
#define LOONGGPU_XDMA_CB_SIZE_OFFSET		0x34
#define LOONGGPU_XDMA_CB_WPTR_OFFSET		0x38
#define LOONGGPU_XDMA_CB_RPTR_OFFSET		0x3c
#define LOONGGPU_INT_CB_BASE_LO_OFFSET		0x40
#define LOONGGPU_INT_CB_BASE_HI_OFFSET		0x44
#define LOONGGPU_INT_CB_SIZE_OFFSET		0x48
#define LOONGGPU_INT_CB_WPTR_OFFSET		0x4c
#define LOONGGPU_INT_CB_RPTR_OFFSET		0x50
/* reserved 0x54 ~ 0x74 */
#define LOONGGPU_RESERVE_START_OFFSET		0x54
#define LOONGGPU_RESERVE_END_OFFSET		0x74

#define LOONGGPU_FW_VERSION_OFFSET			0x78
#define LOONGGPU_HW_FEATURE_OFFSET			0x7c

#define LOONGGPU_EC_CTRL				0x80
#define LOONGGPU_EC_INT				0x84
#define LOONGGPU_HOST_INT				0x88
#define LOONGGPU_HWINF				0x8c
#define LOONGGPU_TIME_COUNT_LO			0x90
#define LOONGGPU_TIME_COUNT_HI			0x94
#define LOONGGPU_FREQ_SCALE			0x9c
#define LOONGGPU_POWER_LEVEL_RET		0xe8

#define LOONGGPU_FW_WPORT				0xf0
#define LOONGGPU_FW_WPTR				0xf4
#define LOONGGPU_FW_CKSUM				0xf8

/* GS Commands */
#define GSCMD(cmd, subcmd)	(((cmd) & 0xFF)  | ((subcmd) & 0xFF) << 8)
#define GSCMDi(cmd, subcmd, i)	(((cmd) & 0xFF)  | ((subcmd) & 0xFF) << 8 | ((i) & 0xF) << 16)

#define GSCMD_HALT		0x00000000 /* stop jobs in GPU, return */
#define GSCMD_PING_5A		0x00000001 /* return 5a5a5a5a in status */
#define GSCMD_PING_A5		0x00000002 /* return a5a5a5a5 in status */
#define GSCMD_LOOP_DRAM		0x00000003 /* loop through DRAM */
#define GSCMD_LOOP_SSRV		0x00000004 /* loop through SSRV */
#define GSCMD_START		0x00000005 /* start processing command buffer */
#define GSCMD_STOP		0x00000006 /*stop processing command buffer */
#define GSCMD_SYNC		0x00000007 /* wait pipeline empty */
#define GSCMD_MMU		0x00000008 /* mmu related op */
#define GSCMD_SETREG		0x00000009 /* internal reg op */
#define GSCMD_PIPE		0x0000000A /* op pipeline */
#define GSCMD_ZIP		0x0000000B /* op zip */
#define GSCMD_PIPE_FLUSH	1 /* op pipeline */
#define GSCMD_FREQ		0x0000000C

#define GSCMD_STS_NULL		0x00000000
#define GSCMD_STS_BOOT		0xB007B007 /* BOOT */
#define GSCMD_STS_DONE		0xD02ED02E /* DONE */
#define GSCMD_STS_RUN		0xFFFF0000 /* RUNING, lower 16bit can store total command count */

#define EC_CTRL_RUN		0x01
#define EC_CTRL_STOP		0x00

/* GS Packets */
#define GSPKT(op, n)	(((op) & 0xFF) | ((n) & 0xFFFF) << 16)

#define	GSPKT_NOP			0x80
#define	GSPKT_WRITE			0x81
#define GSPKT_INDIRECT			0x82
#define GSPKT_FENCE			0x83
#define GSPKT_TRAP			0x84
#define GSPKT_POLL			0x85
#define 	POLL_CONDITION(x)		((x) << 8)
		/* 0 - true
		 * 1 - <
		 * 2 - <=
		 * 3 - ==
		 * 4 - !=
		 * 5 - >=
		 * 6 - >
		 */
#define 	POLL_REG_MEM(x)			((x) << 12)
		/* 0 - reg
		 * 1 - mem
		 */
#define		POLL_TIMES_INTERVAL(t, i)	((t) << 16 | (i))
#define GSPKT_WPOLL			0x86
#define	GSPKT_READ			0x87

/* DRAW 0x89 */
#define GSPKT_VM_BIND			0x8A

#define GSPKT_XDMA_COPY			0xc0

/* 0 - register
 * 1 - memory
 */
#define	READ_SRC_SEL(x)			((x) << 9)
#define	WRITE_DST_SEL(x)		((x) << 8)
#define	WRITE_WAIT			(1 << 15)

/* lg2xx compatible firmware command definitions */
/* Immediate command mode */
#define LG2XX_ICMD32(mop, sop)				(((mop) & 0xFF)  | ((sop) & 0xFF) << 8)
#define LG2XX_ICMD32i(mop, sop, cfg)			(((mop) & 0xFF)  | ((sop) & 0xFF) << 8 | (cfg & 0xFFFF) << 16)

#define LOONGGPU_LG2XX_COMMAND				0x0
#define LOONGGPU_LG2XX_STATUS				0x4
#define LOONGGPU_LG2XX_ARGUMENT0				0x8
#define LOONGGPU_LG2XX_ARGUMENT1				0xc
#define LOONGGPU_LG2XX_RETURN0				0x10
#define LOONGGPU_LG2XX_RETURN1				0x14
#define LOONGGPU_LG2XX_GPIPE_CB_WPTR_OFFSET		0x18
#define LOONGGPU_LG2XX_GPIPE_CB_RPTR_OFFSET		0x1c
#define LOONGGPU_LG2XX_XDMA_CB_WPTR_OFFSET			0x20
#define LOONGGPU_LG2XX_XDMA_CB_RPTR_OFFSET			0x24
#define LOONGGPU_LG2XX_RESERVED_REG_0x28			0x28
#define LOONGGPU_LG2XX_RESERVED_REG_0x2C			0x2c
#define LOONGGPU_LG2XX_BPIPE_CB_WPTR_OFFSET		0x30
#define LOONGGPU_LG2XX_BPIPE_CB_RPTR_OFFSET		0x34
#define LOONGGPU_LG2XX_CPIPE_CB_WPTR_OFFSET		0x38
#define LOONGGPU_LG2XX_CPIPE_CB_RPTR_OFFSET		0x3c
#define LOONGGPU_LG2XX_FW_VERSION_OFFSET		0x40
#define LOONGGPU_LG2XX_IP_STATE				0x44
#define LOONGGPU_LG2XX_DPIPE_CB_WPTR_OFFSET         	0x48
#define LOONGGPU_LG2XX_DPIPE_CB_RPTR_OFFSET         	0x4c
#define LOONGGPU_LG2XX_EPIPE_CB_WPTR_OFFSET         	0x50
#define LOONGGPU_LG2XX_EPIPE_CB_RPTR_OFFSET         	0x54
#define LOONGGPU_LG2XX_DPM_STATE			0xe8

#define LOONGGPU_LG2XX_TIME_COUNT_LO			0x90
#define LOONGGPU_LG2XX_TIME_COUNT_HI			0x94

#define LG2XX_ICMD32_MOP_GPIPE		0x00000001
	#define LG2XX_ICMD32_SOP_GPIPE_BGQ	0x00000001
	#define LG2XX_ICMD32_SOP_GPIPE_GQSZ	0x00000002
	#define LG2XX_ICMD32_SOP_GPIPE_UBGQ	0x00000003
	#define LG2XX_ICMD32_SOP_GPIPE_RESET	0x00000004
#define LG2XX_ICMD32_MOP_BPIPE		0x00000002
	#define LG2XX_ICMD32_SOP_BPIPE_BBQ	0x00000001
	#define LG2XX_ICMD32_SOP_BPIPE_BQSZ	0x00000002
	#define LG2XX_ICMD32_SOP_BPIPE_UBBQ	0x00000003
#define LG2XX_ICMD32_MOP_CPIPE		0x00000003
	#define LG2XX_ICMD32_SOP_CPIPE_BCQ	0x00000001
	#define LG2XX_ICMD32_SOP_CPIPE_CQSZ	0x00000002
	#define LG2XX_ICMD32_SOP_CPIPE_UBCQ	0x00000003
	#define LG2XX_ICMD32_SOP_CPIPE_BCDB	0x00000004
	#define LG2XX_ICMD32_SOP_CPIPE_UBCDB	0x00000005
#define LG2XX_ICMD32_MOP_XDMA		0x00000004
	#define LG2XX_ICMD32_SOP_XDMA_BDQ	0x00000001
	#define LG2XX_ICMD32_SOP_XDMA_DQSZ	0x00000002
	#define LG2XX_ICMD32_SOP_XDMA_UBDQ	0x00000003
#define LG2XX_ICMD32_MOP_SYNC		0x00000005
	#define LG2XX_ICMD32_SOP_SYNC_GSYNC	0x00000001
	#define LG2XX_ICMD32_SOP_SYNC_BSYNC	0x00000002
	#define LG2XX_ICMD32_SOP_SYNC_CSYNC	0x00000003
#define LG2XX_ICMD32_MOP_MMU		0x00000006
	#define LG2XX_ICMD32_SOP_MMU_MMUEN	0x00000001
	#define LG2XX_ICMD32_SOP_MMU_UDIR	0x00000002
	#define LG2XX_ICMD32_SOP_MMU_USAFE	0x00000003
	#define LG2XX_ICMD32_SOP_MMU_UPG	0x00000004
	#define LG2XX_ICMD32_SOP_MMU_UEXP	0x00000005
	#define LG2XX_ICMD32_SOP_MMU_FTLB	0x00000006
	#define LG2XX_ICMD32_SOP_MMU_UVMADDR	0x00000007
	#define LG2XX_ICMD32_SOP_MMU_UVMSZ	0x00000008
	#define LG2XX_ICMD32_SOP_MMU_RETRY	0x00000009
#define LG2XX_ICMD32_MOP_ZIP		0x00000007
	#define LG2XX_ICMD32_SOP_ZIP_ZEN	0x00000001
	#define LG2XX_ICMD32_SOP_ZIP_ZDIS	0x00000002
	#define LG2XX_ICMD32_SOP_ZIP_UTAGADDR	0x00000003
	#define LG2XX_ICMD32_SOP_ZIP_UTAGMASK	0x00000004
	#define LG2XX_ICMD32_SOP_ZIP_CNT	0x00000006
	#define LG2XX_ICMD32_SOP_ZIP_CNTEN	0x00000007
	#define LG2XX_ICMD32_SOP_ZIP_CNTDIS	0x00000008
#define LG2XX_ICMD32_MOP_FREQ		0x00000008
	#define LG2XX_ICMD32_SOP_FREQ_UFRQ	0x00000000
	#define LG2XX_ICMD32_SOP_POWER_LEVEL_UFRQ	0x00000001
#define LG2XX_ICMD32_MOP_EXC		0x00000009
	#define LG2XX_ICMD32_SOP_EXC_BEQ	0x00000001
	#define LG2XX_ICMD32_SOP_EXC_EQSZ	0x00000002
	#define LG2XX_ICMD32_SOP_EXC_UBEQ	0x00000003
	#define LG2XX_ICMD32_SOP_EXC_HBEQ	0x00000004
#define LG2XX_ICMD32_MOP_DOORBELL	0x0000000a
	#define LG2XX_ICMD32_SOP_DB_ZEN		0x00000001
	#define LG2XX_ICMD32_SOP_DB_ZDIS	0x00000002
#define LG2XX_ICMD32_MOP_CWSR	0x0000000b
	#define LG2XX_ICMD32_SOP_CWSR_ZEN	0x00000001
	#define LG2XX_ICMD32_SOP_CWSR_ZDIS	0x00000002
#define LG2XX_ICMD32_MOP_DPIPE         0x0000000c
	#define LG2XX_ICMD32_SOP_DPIPE_BBQ      0x00000001
	#define LG2XX_ICMD32_SOP_DPIPE_BQSZ     0x00000002
	#define LG2XX_ICMD32_SOP_DPIPE_UBBQ     0x00000003
#define LG2XX_ICMD32_MOP_EPIPE         0x0000000d
	#define LG2XX_ICMD32_SOP_EPIPE_BBQ      0x00000001
	#define LG2XX_ICMD32_SOP_EPIPE_BQSZ     0x00000002
	#define LG2XX_ICMD32_SOP_EPIPE_UBBQ     0x00000003
#define LG2XX_ICMD32_MOP_VRAM         0x0000000e
	#define LG2XX_ICMD32_SOP_VRAM_BINDADDR  0x00000001
	#define LG2XX_ICMD32_SOP_VRAM_READ      0x00000002
	#define LG2XX_ICMD32_SOP_VRAM_WRITE     0x00000003

/* Stream command mode */
#define LG2XX_SCMD32(op, cfg)				(((op) & 0xFF)  | ((cfg) & 0xFFFFFF) << 8)

#define LG2XX_SCMD32_OP_NOP				0x00 /* no operation */
#define LG2XX_SCMD32_OP_STSCFG				0x01
#define LG2XX_SCMD32_OP_SBMT				0x03
#define LG2XX_SCMD32_OP_VMID				0x0F
#define LG2XX_SCMD32_OP_WB32				0x10
#define LG2XX_SCMD32_OP_WB64				0x11 /* writeback operation */
#define LG2XX_SCMD32_OP_ENVT				0x12
#define LG2XX_SCMD32_OP_INTR				0x14
#define LG2XX_SCMD32_OP_DBAR				0x16
#define LG2XX_SCMD32_OP_IB				0x80
#define LG2XX_SCMD32_OP_WREG				0x81
#define LG2XX_SCMD32_OP_POLL				0x83
#define LG2XX_SCMD32_OP_VM_BIND				0x84
#define LG2XX_SCMD32_OP_MAP_PROCESS			0xe0 /* map process */
#define LG2XX_SCMD32_OP_MAP_QUEUE			0xe2 /* map user queue, pass mqd (memory queue descriptor) to firmware */
#define LG2XX_SCMD32_OP_UNMAP_QUEUE			0xe3 /* unmap specified (by queue id) user queue */
#define LG2XX_SCMD32_OP_DOORBELL			0xe4 /* press doorbell for specified (by queue id) user queue */

/* INT CFG */
#define LG2XX_INT_CLEAR	0x80000000
#define LG2XX_INT_AFULL	0x20000000
#define LG2XX_INT_ACK1  0x40000000

#define LG2XX_INT_CFG0_SIZE_256		(0x8 << 4)
#define LG2XX_INT_CFG0_SIZE_1024	(0xa << 4)
#define LG2XX_INT_CFG0_SIZE_2048	(0xb << 4)
#define LG210_INT_CFG0_SIZE_1024	(0x9 << 4)
#define LG210_INT_CFG0_SIZE_2048	(0xa << 4)
#define LG2XX_INT_CFG0_ENABLE		(0x1 << 0)
#define LG2XX_INT_CFG0_DISABLE		(0x0 << 0)
#define LG2XX_INT_CFG0_UMAP		(0x1 << 8)
#define LG2XX_INT_CFG0_MAP		(0x0 << 8)
#define LG2XX_INT_CFG0_VMID		(0x0 << 9)

/* SC/EC/132_REG */
#define LG2XX_EC132_OFFSET		(0x100000)
#define LG2XX_SC132_DOORBELL_REG	(0x8)

#define LG2XX_DPM_STATE_READY		(0x80000000)
/*
 * IRQS.
 */

struct loonggpu_flip_work {
	struct delayed_work		flip_work;
	struct work_struct		unpin_work;
	struct loonggpu_device		*adev;
	int				crtc_id;
	u32				target_vblank;
	uint64_t			base;
	struct drm_pending_vblank_event *event;
	struct loonggpu_bo		*old_abo;
	struct dma_fence		*excl;
	unsigned			shared_count;
	struct dma_fence		**shared;
	struct dma_fence_cb		cb;
	bool				async;
};


/*
 * CP & rings.
 */

/* Bounded diagnostic carve-out of a client IB.  Sized so the capture is an
 * inline copy: no allocation, so a diagnostics failure can never fail a submit
 * that is otherwise legal. */
#define LOONGGPU_IB_SNAPSHOT_HEAD	32
#define LOONGGPU_IB_SNAPSHOT_TAIL	16

struct loonggpu_ib {
	struct loonggpu_sa_bo		*sa_bo;
	uint32_t			length_dw;
	uint64_t			gpu_addr;
	/* CPU address of a *kernel* IB (one the driver built in an SA buffer).
	 * Never a mapping of a userspace BO: that mapping can be moved or unmapped
	 * before the submit ledger runs, so the ledger reads the snapshot below. */
	uint32_t			*ptr;
	uint32_t			flags;
	/* True when gpu_addr is a client VA inside a userspace BO: the buffer still
	 * has to be admitted against the submission's residency set once that set
	 * exists - see loonggpu_ib_admit(). */
	bool				client_owned;

	/* Immutable snapshot of a client IB's first and last dwords, copied while
	 * the parser still held the BO reservations.  snapshot_valid == false means
	 * the capture was impossible (no mapping, no CPU access, or nothing to
	 * copy); consumers then report "unavailable" and dereference nothing. */
	bool				snapshot_valid;
	uint32_t			snapshot_head_len;
	uint32_t			snapshot_tail_len;
	uint32_t			snapshot_head[LOONGGPU_IB_SNAPSHOT_HEAD];
	uint32_t			snapshot_tail[LOONGGPU_IB_SNAPSHOT_TAIL];
};

extern const struct drm_sched_backend_ops loonggpu_sched_ops;

/*
 * Queue manager
 */
struct loonggpu_queue_mapper {
	int 		hw_ip;
	struct mutex	lock;
	/* protected by lock */
	struct loonggpu_ring *queue_map[LOONGGPU_MAX_RINGS];
};

struct loonggpu_queue_mgr {
	struct loonggpu_queue_mapper mapper[LOONGGPU_MAX_IP_NUM];
};

int loonggpu_queue_mgr_init(struct loonggpu_device *adev,
			  struct loonggpu_queue_mgr *mgr);
int loonggpu_queue_mgr_fini(struct loonggpu_device *adev,
			  struct loonggpu_queue_mgr *mgr);
int loonggpu_queue_mgr_map(struct loonggpu_device *adev,
			 struct loonggpu_queue_mgr *mgr,
			 u32 hw_ip, u32 instance, u32 ring,
			 struct loonggpu_ring **out_ring);

/*
 * context related structures
 */

/*
 * One entry of a context's completion history.
 *
 * Two fences, because there are two different questions:
 *
 *   result  did the submission succeed?  Signalled by both the clean and the
 *           forced completion path, and what LOONGGPU_WAIT_CS reports.  Its
 *           error is an execution result, not a memory-safety statement.
 *   access  may the memory this submission named be reassigned?  Signalled
 *           only by a clean hardware completion, so a timeout, a reset or an
 *           aborted submit leaves it unsignalled forever.  It is also what
 *           gates every BO of the submission through its reservation, so the
 *           kernel-side lifetime answer and the userspace answer are the same
 *           fact instead of two guesses.
 *
 * epoch is the reset epoch the submission was admitted in.  It does not gate
 * retirement - a clean completion is a fact about the engine, and a reset
 * cannot resurrect an access - but a caller that reads GPU output needs to
 * know the data belongs to an older device state.
 */
struct loonggpu_ctx_fence {
	struct dma_fence	*result;
	struct dma_fence	*access;
	u64			epoch;
};

struct loonggpu_ctx_ring {
	uint64_t		sequence;
	/* Conservative sticky boundary for failed results evicted from the
	 * bounded WAIT_CS history.  Never report an old post-failure seq as
	 * success merely because its fence pointer was recycled. */
	uint64_t		first_evicted_failure;
	int			evicted_error;
	/* Sticky watermarks for the retirement query, advanced when an entry
	 * leaves the bounded history: below retired_upto every evicted sequence
	 * completed cleanly, at or above first_evicted_unretired at least one
	 * did not drain.  The dirty watermark is checked first, so a later clean
	 * eviction cannot vouch for an earlier dirty one.
	 *
	 * first_evicted_unretired records entries whose drain was never proven
	 * *and* whose completion was not merely late: a 500 ms fallback-timer
	 * completion is not a drain proof either, but it stays eligible for the
	 * confirmation inference below, so it must not raise this watermark. */
	uint64_t		retired_upto;
	uint64_t		first_evicted_unretired;
	/* Confirmation watermark, in-window: the largest sequence at or below
	 * which a completion was *observed* in the current reset epoch.  A ring
	 * executes in order, so observing sequence M drain proves every earlier
	 * sequence drained, including the ones whose end-of-pipe interrupt was
	 * lost.  Monotone while the epoch holds; advanced only by the query. */
	uint64_t		clean_upto;
	struct loonggpu_ctx_fence *fences;
	struct drm_sched_entity	entity;
};

struct loonggpu_ctx {
	struct kref		refcount;
	struct loonggpu_device    *adev;
	struct loonggpu_queue_mgr queue_mgr;
	unsigned		reset_counter;
	u64			reset_epoch;
	unsigned        reset_counter_query;
	uint32_t		vram_lost_counter;
	spinlock_t		ring_lock;
	struct loonggpu_ctx_fence *fences;
	struct loonggpu_ctx_ring	rings[LOONGGPU_MAX_RINGS];
	bool			preamble_presented;
	enum drm_sched_priority init_priority;
	enum drm_sched_priority override_priority;
	struct mutex            lock;
	atomic_t	guilty;
};

struct loonggpu_ctx_mgr {
	struct loonggpu_device	*adev;
	struct mutex		lock;
	/* protected by lock */
	struct idr		ctx_handles;
};

struct loonggpu_ctx *loonggpu_ctx_get(struct loonggpu_fpriv *fpriv, uint32_t id);
int loonggpu_ctx_put(struct loonggpu_ctx *ctx);

/* Kernel-side form of struct drm_loonggpu_fence_status_out. */
struct loonggpu_fence_status {
	u32	flags;
	int	error;
	u64	seq_epoch;
	u64	current_epoch;
	u64	confirmed;
};

/*
 * Register one submission in the per-(context, ring) completion history.
 *
 * @access may be NULL for a producer that has no retirement fence; the entry
 * then never reports RETIRED, which is the safe direction.  Both fences are
 * referenced here, so the caller keeps its own references.
 */
int loonggpu_ctx_add_fence(struct loonggpu_ctx *ctx, struct loonggpu_ring *ring,
			   struct dma_fence *result, struct dma_fence *access,
			   uint64_t *seq);
struct dma_fence *loonggpu_ctx_get_fence(struct loonggpu_ctx *ctx,
				   struct loonggpu_ring *ring, uint64_t seq);
/* Retirement query.  Never blocks. */
int loonggpu_ctx_fence_status(struct loonggpu_ctx *ctx,
			      struct loonggpu_ring *ring, uint64_t seq,
			      struct loonggpu_fence_status *out);
int loonggpu_fence_status_ioctl(struct drm_device *dev, void *data,
				struct drm_file *filp);
void loonggpu_ctx_priority_override(struct loonggpu_ctx *ctx,
				  enum drm_sched_priority priority);

int loonggpu_ctx_ioctl(struct drm_device *dev, void *data,
			struct drm_file *filp);
int loonggpu_ctx_state3_ioctl(struct drm_device *dev, void *data,
			      struct drm_file *filp);
/* Mark every context of one PASID guilty so its later submissions are refused
 * instead of faulting again; returns how many were marked. */
unsigned int loonggpu_kill_pasid_contexts(struct loonggpu_device *adev,
					  u32 pasid);

int loonggpu_ctx_wait_prev_fence(struct loonggpu_ctx *ctx, unsigned ring_id);

void loonggpu_ctx_mgr_init(struct loonggpu_ctx_mgr *mgr);
void loonggpu_ctx_mgr_entity_fini(struct loonggpu_ctx_mgr *mgr);
void loonggpu_ctx_mgr_entity_flush(struct loonggpu_ctx_mgr *mgr);
void loonggpu_ctx_mgr_fini(struct loonggpu_ctx_mgr *mgr);


/*
 * file private structure
 */

struct loonggpu_fpriv {
	struct kref lifetime;
	struct work_struct release_work;
	struct loonggpu_device *adev;
	void *owner_cookie; /* immutable identity; never dereferenced */
	struct loonggpu_vm	vm;
	struct loonggpu_bo_va	*prt_va;
	struct loonggpu_bo_va	*csa_va;
	struct mutex		bo_list_lock;
	struct idr		bo_list_handles;
	struct loonggpu_ctx_mgr	ctx_mgr;

	/*
	 * CPIPE user-mode compute queues owned by this file.  Protected by
	 * userq_lock; torn down in loonggpu_drm_userq_fini().
	 */
	struct mutex		userq_lock;
	struct list_head	userq_queues;
	u32			userq_count;
	/* CREATE owns this slot while maintenance and firmware mapping are
	 * prepared; VMID release must not race that transaction. */
	bool			userq_creating;
	/* A maintenance timeout leaves firmware ownership unknown. The file is
	 * quarantined until VM teardown retires the retained fence. */
	bool			userq_retained;
	/*
	 * Per-client stall observation.  These queues have no completion IRQ, so
	 * the delayed work watches the queue's own index block.  The UAPI defines
	 * that layout: the write index sits at
	 * queue_va - LOONGGPU_USERQ_INDEX_SIZE, the read index 8 bytes after it -
	 * and the kernel can read it because lg_userq_pin_ring() pins the ring
	 * BO, whose offset 0 is that index block.  The observer only logs: a
	 * wrong reading must not be able to reset a healthy device.
	 */
	struct delayed_work	userq_stall_work;
	bool			userq_stall_armed;
	/* Set when the observer is armed (the DOORBELL path has adev in scope);
	 * the work itself runs without one. */
	struct loonggpu_device	*userq_stall_adev;
	/*
	 * Queue ids handed to this file.  Queue ids are namespaced by PASID,
	 * so this bitmap is per-file rather than per-device: two clients can
	 * each use slot 0 without colliding, exactly as the KCD per-process
	 * slot bitmap allows.  Sized by the KGD queue ceiling because
	 * LOONGGPU_MAX_COMPUTE_QUEUES (which aliases it) is declared later in
	 * this header.
	 */
	DECLARE_BITMAP(userq_slot_bitmap, KGD_MAX_QUEUES);
};

void loonggpu_fpriv_get(struct loonggpu_fpriv *fpriv);
void loonggpu_fpriv_put(struct loonggpu_fpriv *fpriv);

struct loonggpu_rlc_funcs {
	void (*enter_safe_mode)(struct loonggpu_device *adev);
	void (*exit_safe_mode)(struct loonggpu_device *adev);
};

struct loonggpu_rlc {
	/* for power gating */
	struct loonggpu_bo	*save_restore_obj;
	uint64_t		save_restore_gpu_addr;
	volatile uint32_t	*sr_ptr;
	const u32               *reg_list;
	u32                     reg_list_size;
	/* for clear state */
	struct loonggpu_bo	*clear_state_obj;
	uint64_t		clear_state_gpu_addr;
	volatile uint32_t	*cs_ptr;
	const struct cs_section_def   *cs_data;
	u32                     clear_state_size;
	/* for cp tables */
	struct loonggpu_bo	*cp_table_obj;
	uint64_t		cp_table_gpu_addr;
	volatile uint32_t	*cp_table_ptr;
	u32                     cp_table_size;

	/* safe mode for updating CG/PG state */
	bool in_safe_mode;
	const struct loonggpu_rlc_funcs *funcs;

	/* for firmware data */
	u32 save_and_restore_offset;
	u32 clear_state_descriptor_offset;
	u32 avail_scratch_ram_locations;
	u32 reg_restore_list_size;
	u32 reg_list_format_start;
	u32 reg_list_format_separate_start;
	u32 starting_offsets_start;
	u32 reg_list_format_size_bytes;
	u32 reg_list_size_bytes;
	u32 reg_list_format_direct_reg_list_length;
	u32 save_restore_list_cntl_size_bytes;
	u32 save_restore_list_gpm_size_bytes;
	u32 save_restore_list_srm_size_bytes;

	u32 *register_list_format;
	u32 *register_restore;
	u8 *save_restore_list_cntl;
	u8 *save_restore_list_gpm;
	u8 *save_restore_list_srm;

	bool is_rlc_v2_1;
};

#define LOONGGPU_MAX_COMPUTE_QUEUES KGD_MAX_QUEUES
#define LOONGGPU_LG2XX_NUM_HW_VMIDS 8

/*
 * One object retained because its teardown could not be shown to complete.
 * Such an object may not be freed while the firmware could still be reading
 * it, so it is counted, named and bounded instead of leaking silently.  The
 * bookkeeping is deliberately not a reclaim path: without hardware evidence
 * that the queue/VM is quiescent, keeping it is the only safe choice.
 */
struct loonggpu_retired_resource {
	u32		pasid;
	u32		reason;
	u64		recovery_gen;
	unsigned long	stamp;
};

#define LOONGGPU_MAX_RETIRED_RESOURCES 32

struct loonggpu_cpipe {
	/* Admission accounting; HWS does not yet consume bits as HQD selectors. */
	DECLARE_BITMAP(valid_queue_bitmap, LOONGGPU_MAX_COMPUTE_QUEUES);
	DECLARE_BITMAP(drm_queue_bitmap, LOONGGPU_MAX_COMPUTE_QUEUES);
	DECLARE_BITMAP(kcd_queue_bitmap, LOONGGPU_MAX_COMPUTE_QUEUES);
	u32 valid_vmid_bitmap;
	u32 drm_vmid_bitmap;
	u32 kcd_vmid_bitmap;
	enum loonggpu_cpipe_owner hiq_owner;
	enum loonggpu_cpipe_state state;
	enum loonggpu_cpipe_reset_domain reset_domain;
	struct mutex control_lock;
	spinlock_t state_lock;
	bool partition_initialized;
	bool resources_quarantined;
	/*
	 * Admission that was in force when the current recovery began, so a
	 * successful recovery restores what the machine actually had instead
	 * of granting DRM compute admission that was never requested.
	 */
	bool pre_reset_shared;

	/*
	 * VMIDs taken by the DRM compute frontend.  VMIDs are a genuinely
	 * global resource (a VMID names a page-table context), so unlike
	 * queue ids they really are partitioned and this map prevents double
	 * allocation.
	 */
	u32 drm_used_vmid_bitmap;
	/* Unresolvable-fault burst detection. */
	unsigned int unresolved_faults;
	unsigned long last_unresolved_fault;
	/* Quarantine recovery trigger. */
	struct delayed_work recovery_work;
	/* Atomic admission to the single recovery coordinator work item. */
	atomic_t recovery_work_armed;
	atomic_t recovery_work_running;
	atomic_t recovery_shutdown;

	/* Retired-on-timeout resources.  See loonggpu_retired_resource. */
	struct mutex retired_lock;
	unsigned int retired_count;
	u64 recovery_gen;
	struct loonggpu_retired_resource retired[LOONGGPU_MAX_RETIRED_RESOURCES];
};

struct loonggpu_mec {
	struct loonggpu_bo		*hpd_eop_obj;
	u64			hpd_eop_gpu_addr;
	struct loonggpu_bo		*mec_fw_obj;
	u64			mec_fw_gpu_addr;
	u32 			num_mec;
	u32 			num_pipe_per_mec;
	u32 			num_queue_per_pipe;
	void			*mqd_backup[LOONGGPU_MAX_COMPUTE_RINGS + 1];

	struct loonggpu_cpipe cpipe;
};

/*
 * GFX configurations
 */
#define LOONGGPU_GFX_MAX_SE 4
#define LOONGGPU_GFX_MAX_SH_PER_SE 2

struct loonggpu_rb_config {
	uint32_t rb_backend_disable;
	uint32_t user_rb_backend_disable;
	uint32_t raster_config;
	uint32_t raster_config_1;
};

struct gb_addr_config {
	uint16_t pipe_interleave_size;
	uint8_t num_pipes;
	uint8_t max_compress_frags;
	uint8_t num_banks;
	uint8_t num_se;
	uint8_t num_rb_per_se;
};

struct loonggpu_gfx_config {
	unsigned max_shader_engines;
	unsigned max_tile_pipes;
	unsigned max_cu_per_sh;
	unsigned max_sh_per_se;
	unsigned max_backends_per_se;
	unsigned max_texture_channel_caches;
	unsigned max_gprs;
	unsigned max_gs_threads;
	unsigned max_hw_contexts;
	unsigned sc_prim_fifo_size_frontend;
	unsigned sc_prim_fifo_size_backend;
	unsigned sc_hiz_tile_fifo_size;
	unsigned sc_earlyz_tile_fifo_size;

	unsigned num_tile_pipes;
	unsigned backend_enable_mask;
	unsigned mem_max_burst_length_bytes;
	unsigned mem_row_size_in_kb;
	unsigned shader_engine_tile_size;
	unsigned num_gpus;
	unsigned multi_gpu_tile_size;
	unsigned mc_arb_ramcfg;
	unsigned gb_addr_config;
	unsigned num_rbs;
	unsigned gs_vgt_table_depth;
	unsigned gs_prim_buffer_depth;

	uint32_t tile_mode_array[32];
	uint32_t macrotile_mode_array[16];

	struct gb_addr_config gb_addr_config_fields;
	struct loonggpu_rb_config rb_config[LOONGGPU_GFX_MAX_SE][LOONGGPU_GFX_MAX_SH_PER_SE];

	/* gfx configure feature */
	uint32_t double_offchip_lds_buf;
	/* cached value of DB_DEBUG2 */
	uint32_t db_debug2;
};

struct loonggpu_cu_info {
	uint32_t simd_per_cu;
	uint32_t max_waves_per_simd;
	uint32_t wave_front_size;
	uint32_t max_scratch_slots_per_cu;
	uint32_t lds_size;

	/* total active CU number */
	uint32_t number;
	uint32_t ao_cu_mask;
	uint32_t ao_cu_bitmap[4][4];
	uint32_t bitmap[4][4];
};

struct loonggpu_gfx_funcs {
	/* get the gpu clock counter */
	uint64_t (*get_gpu_clock_counter)(struct loonggpu_device *adev);
	void (*read_wave_data)(struct loonggpu_device *adev, uint32_t simd, uint32_t wave, uint32_t *dst, int *no_fields);
	void (*read_wave_vgprs)(struct loonggpu_device *adev, uint32_t simd, uint32_t wave, uint32_t thread, uint32_t start, uint32_t size, uint32_t *dst);
	void (*read_wave_sgprs)(struct loonggpu_device *adev, uint32_t simd, uint32_t wave, uint32_t start, uint32_t size, uint32_t *dst);
	void (*select_me_pipe_q)(struct loonggpu_device *adev, u32 me, u32 pipe, u32 queue);
};

struct sq_work {
	struct work_struct	work;
	unsigned ih_data;
};

struct loonggpu_bpipe {
	struct loonggpu_ring ring;
	struct loonggpu_irq_src eop_irq;
	struct drm_sched_entity entity;
};

struct loonggpu_dpipe {
	struct loonggpu_ring ring;
	struct loonggpu_irq_src eop_irq;
};

struct loonggpu_epipe {
	struct loonggpu_ring ring;
	struct loonggpu_irq_src eop_irq;
};

struct loonggpu_gfx {
	struct mutex			gpu_clock_mutex;
	struct loonggpu_gfx_config		config;
	struct loonggpu_rlc		rlc;
	struct loonggpu_mec		mec;
	const struct firmware		*cp_fw;	/* CP firmware */
	uint32_t			cp_fw_version;
	uint32_t			cp_feature_version;
	struct loonggpu_ring		gfx_ring[LOONGGPU_MAX_GFX_RINGS];
	/* Scheduler-owned path for VMID/PASID maintenance. */
	struct drm_sched_entity		maintenance_entity;
	bool				maintenance_entity_ready;
	unsigned			num_gfx_rings;
	struct loonggpu_irq_src		eop_irq;

	/* gfx status */
	uint32_t			gfx_current_status;
	/* ce ram size*/
	unsigned			ce_ram_size;
	struct loonggpu_cu_info		cu_info;
	const struct loonggpu_gfx_funcs	*funcs;

	/* s3/s4 mask */
	bool                            in_suspend;
};

int loonggpu_ib_admit(struct loonggpu_cs_parser *parser);
int loonggpu_ib_validate(struct loonggpu_vm *vm, struct loonggpu_cs_parser *parser,
			 const struct drm_loonggpu_cs_chunk_ib *chunk_ib);
int loonggpu_ib_get(struct loonggpu_device *adev, struct loonggpu_vm *vm,
		  unsigned size, struct loonggpu_ib *ib);
void loonggpu_ib_snapshot(struct loonggpu_vm *vm, struct loonggpu_ib *ib);
void loonggpu_ib_free(struct loonggpu_device *adev, struct loonggpu_ib *ib,
		    struct dma_fence *f);
int loonggpu_ib_schedule(struct loonggpu_ring *ring, unsigned num_ibs,
		       struct loonggpu_ib *ibs, struct loonggpu_job *job,
		       struct dma_fence **f);
void loonggpu_ib_map_user(struct loonggpu_vm *vm, struct loonggpu_ib *ib);
int loonggpu_ib_pool_init(struct loonggpu_device *adev);
void loonggpu_ib_pool_fini(struct loonggpu_device *adev);
int loonggpu_ib_ring_tests(struct loonggpu_device *adev);
unsigned loonggpu_ib_pool_retire_epoch(struct loonggpu_device *adev,
				       unsigned *unsignaled);
int loonggpu_ib_get_for_test(struct loonggpu_device *adev, unsigned size,
			     struct loonggpu_ib *ib);

/*
 * CS.
 */
struct loonggpu_cs_chunk {
	uint32_t		chunk_id;
	uint32_t		length_dw;
	void			*kdata;
};

struct loonggpu_cs_parser {
	struct loonggpu_device	*adev;
	struct drm_file		*filp;
	struct loonggpu_ctx	*ctx;

	/* chunks */
	unsigned		nchunks;
	struct loonggpu_cs_chunk	*chunks;

	/* scheduler job object */
	struct loonggpu_job	*job;
	struct loonggpu_ring	*ring;

	/* buffer objects */
	struct ww_acquire_ctx		ticket;
	struct loonggpu_bo_list		*bo_list;
	struct loonggpu_mn		*mn;
	struct loonggpu_bo_list_entry	vm_pd;
	struct list_head		validated;
	struct dma_fence		*fence;
	uint64_t			bytes_moved_threshold;
	uint64_t			bytes_moved_vis_threshold;
	uint64_t			bytes_moved;
	uint64_t			bytes_moved_vis;
	struct loonggpu_bo_list_entry	*evictable;

	/* user fence */
	struct loonggpu_bo_list_entry	uf_entry;

	unsigned			num_post_deps;
	struct loonggpu_cs_post_dep	*post_deps;
};

static inline u32 loonggpu_get_ib_value(struct loonggpu_cs_parser *p,
				      uint32_t ib_idx, int idx)
{
	return p->job->ibs[ib_idx].ptr[idx];
}

static inline void loonggpu_set_ib_value(struct loonggpu_cs_parser *p,
				       uint32_t ib_idx, int idx,
				       uint32_t value)
{
	p->job->ibs[ib_idx].ptr[idx] = value;
}

/*
 * Writeback
 */
#define LOONGGPU_MAX_WB 128	/* Reserve at most 128 WB slots for loonggpu-owned rings. */

struct loonggpu_wb {
	struct loonggpu_bo	*wb_obj;
	volatile uint32_t	*wb;
	uint64_t		gpu_addr;
	u32			num_wb;	/* Number of wb slots actually reserved for loonggpu. */
	unsigned long		used[DIV_ROUND_UP(LOONGGPU_MAX_WB, BITS_PER_LONG)];
};

int loonggpu_device_wb_get(struct loonggpu_device *adev, u32 *wb);
void loonggpu_device_wb_free(struct loonggpu_device *adev, u32 wb);

/*
 * XDMA
 */
struct loonggpu_xdma_instance {
	/* SDMA firmware */
	const struct firmware	*fw;
	uint32_t		fw_version;
	uint32_t		feature_version;

	struct loonggpu_ring	ring;
	bool			burst_nop;
};

struct loonggpu_xdma {
	struct loonggpu_xdma_instance instance[LOONGGPU_MAX_XDMA_INSTANCES];
	struct loonggpu_irq_src	trap_irq;
	struct loonggpu_irq_src	illegal_inst_irq;
	int			num_instances;
};

enum loong_dpm_sensors {
	LOONGGPU_DPM_SENSOR_GFX_SCLK = 0,
	LOONGGPU_DPM_SENSOR_GFX_COUNTER,
	LOONGGPU_DPM_SENSOR_GPU_LOAD,
	LOONGGPU_DPM_SENSOR_GFX_MCLK,
	LOONGGPU_DPM_SENSOR_GPU_TEMP,
	LOONGGPU_DPM_SENSOR_GFX_PCNT,
	LOONGGPU_DPM_SENSOR_GFX_EVNT,
	LOONGGPU_DPM_SENSOR_GPU_POWER_LEVEL,
};

enum loonggpu_dpm_clock_type {
	DPM_SCLK,
	DPM_MCLK,
};

struct loonggpu_dpm_funcs {
	int (*print_clock_levels)(void *handle, enum loonggpu_dpm_clock_type type, char *buf);
	int (*force_clock_level)(void *handle, enum loonggpu_dpm_clock_type type, uint32_t mask);
	int (*read_sensor)(void *handle, int idx, void *value, int *size);
	int (*update_state)(void *handle);
	int (*set_capture_flags)(void *handle, uint32_t value);
	int (*get_capture_flags)(void *handle, char *buf);
};

enum loonggpu_dpm_forced_level {
	LOONGGPU_DPM_FORCED_LEVEL_AUTO = 0x1,
	LOONGGPU_DPM_FORCED_LEVEL_MANUAL = 0x2,
	LOONGGPU_DPM_FORCED_LEVEL_LOW = 0x4,
	LOONGGPU_DPM_FORCED_LEVEL_HIGH = 0x8,
};

enum loonggpu_pm_state_type {
	POWER_STATE_TYPE_ONDEMAND = 0,
};

struct loonggpu_ps {

};

#define DVFS_MAX_REGULAR_DPM_NUMBER 0x8
#define DVFS_MAX_DPM_AVG_TIMES 2
#define DVFS_MAX_EVNT_REG_NUMS 17
#define DVFS_MAX_PCNT_REG_NUMS 32

#define LOONGGPU_DVFS_CAPTURE_EVNT (0x1ULL << 0)
#define LOONGGPU_DVFS_CAPTURE_PCNT (0x1ULL << 1)

struct loonggpu_dvfs_level {
	bool enabled;
	u32 value;
	u32 param1;
	u32 level;
};

struct loonggpu_dvfs_single_table {
	u32 count;
	struct loonggpu_dvfs_level dvfs_levels[DVFS_MAX_REGULAR_DPM_NUMBER];
};

struct loonggpu_dvfs {
	int num_ps;
	struct loonggpu_ps *current_ps;
	struct loonggpu_ps *requested_ps;
	struct loonggpu_ps *boot_ps;

	struct loonggpu_dvfs_single_table sclk_table;
	uint32_t			  max_sclk;
	struct loonggpu_dvfs_single_table mclk_table;
	uint32_t			  max_mclk;

	uint32_t 			capture_flags;
	struct hrtimer 			capture_htimer;
	bool 				capture_enable;

	uint32_t 			capture_period;
	uint32_t			*capture_data;
	uint32_t			capture_counter;
	spinlock_t			capture_lock;

	uint32_t			capture_gpu_load; // 0.01%
	uint32_t			capture_gpu_load_avg[DVFS_MAX_DPM_AVG_TIMES];

	uint32_t			cur_power_level;
	uint32_t			max_power_level;

	uint32_t			cur_mclk;

	struct loonggpu_bo		*evnt_bo; // evnt capture buffer
	uint64_t			evnt_gpu_addr;
	void *				evnt_ptr;
};

struct loonggpu_dpm {
	struct loonggpu_dvfs dvfs;
	bool bios_support;
	void *handle;
	enum loonggpu_pm_state_type state;
	enum loonggpu_dpm_forced_level forced_level;
};

struct loonggpu_pm {
	struct loonggpu_dpm dpm;

	const struct loonggpu_dpm_funcs *dpm_funcs;
	bool dpm_enabled;
	struct mutex		mutex;
};

/*
 * Firmware
 */
struct loonggpu_firmware {
	struct loonggpu_bo *fw_buf;
	unsigned int fw_size;
	unsigned int max_ucodes;
	struct loonggpu_bo *rbuf;
	struct mutex mutex;

	/* gpu info firmware data pointer */
	const struct firmware *gpu_info_fw;

	void *fw_buf_ptr;
	uint64_t fw_buf_mc;
};

/*
 * Benchmarking
 */
void loonggpu_benchmark(struct loonggpu_device *adev, int test_number);


/*
 * Testing
 */
void loonggpu_test_moves(struct loonggpu_device *adev);

/*
 * ASIC specific functions.
 */
struct loonggpu_asic_funcs {
	bool (*read_bios_from_rom)(struct loonggpu_device *adev,
				   u8 *bios, u32 length_bytes);
	int (*read_register)(struct loonggpu_device *adev, u32 se_num,
			     u32 sh_num, u32 reg_offset, u32 *value);
	void (*set_vga_state)(struct loonggpu_device *adev, bool state);
	int (*reset)(struct loonggpu_device *adev);
	/* get the reference clock */
	u32 (*get_clk)(struct loonggpu_device *adev);
	/* static power management */
	int (*get_pcie_lanes)(struct loonggpu_device *adev);
	void (*set_pcie_lanes)(struct loonggpu_device *adev, int lanes);
	/* check if the asic needs a full reset of if soft reset will work */
	bool (*need_full_reset)(struct loonggpu_device *adev);
	/* initialize doorbell layout for specific asic*/
	void (*init_doorbell_index)(struct loonggpu_device *adev);
};

/*
 * IOCTL.
 */
int loonggpu_gem_create_ioctl(struct drm_device *dev, void *data,
			    struct drm_file *filp);
int loonggpu_bo_list_ioctl(struct drm_device *dev, void *data,
				struct drm_file *filp);

int loonggpu_gem_info_ioctl(struct drm_device *dev, void *data,
			  struct drm_file *filp);
int loonggpu_gem_userptr_ioctl(struct drm_device *dev, void *data,
			struct drm_file *filp);
int loonggpu_gem_mmap_ioctl(struct drm_device *dev, void *data,
			  struct drm_file *filp);
int loonggpu_gem_wait_idle_ioctl(struct drm_device *dev, void *data,
			      struct drm_file *filp);
int loonggpu_gem_va_ioctl(struct drm_device *dev, void *data,
			  struct drm_file *filp);
int loonggpu_gem_op_ioctl(struct drm_device *dev, void *data,
			struct drm_file *filp);
int loonggpu_cs_ioctl(struct drm_device *dev, void *data, struct drm_file *filp);
int loonggpu_cs_fence_to_handle_ioctl(struct drm_device *dev, void *data,
				    struct drm_file *filp);
int loonggpu_cs_wait_ioctl(struct drm_device *dev, void *data, struct drm_file *filp);
int loonggpu_cs_wait_fences_ioctl(struct drm_device *dev, void *data,
				struct drm_file *filp);

int loonggpu_gem_metadata_ioctl(struct drm_device *dev, void *data,
				struct drm_file *filp);

int loonggpu_hw_sema_op_ioctl(struct drm_device *dev, void *data, struct drm_file *filp);

/* VRAM scratch page for HDP bug, default vram page */
struct loonggpu_vram_scratch {
	struct loonggpu_bo		*robj;
	volatile uint32_t		*ptr;
	u64				gpu_addr;
};

/*
 * Firmware VRAM reservation
 */
struct loonggpu_fw_vram_usage {
	u64 start_offset;
	u64 size;
	struct loonggpu_bo *reserved_bo;
	void *va;
};

/*
 * Core structure, functions and helpers.
 */
typedef uint32_t (*loonggpu_rreg_t)(struct loonggpu_device*, uint32_t);
typedef void (*loonggpu_wreg_t)(struct loonggpu_device*, uint32_t, uint32_t);

typedef uint32_t (*loonggpu_block_rreg_t)(struct loonggpu_device*, uint32_t, uint32_t);
typedef void (*loonggpu_block_wreg_t)(struct loonggpu_device*, uint32_t, uint32_t, uint32_t);

/* Define the HW IP blocks will be used in driver , add more if necessary */
enum loonggpu_hw_ip_block_type {
	GC_HWIP = 1,
	HDP_HWIP,
	SDMA0_HWIP,
	SDMA1_HWIP,
	MMHUB_HWIP,
	ATHUB_HWIP,
	NBIO_HWIP,
	MP0_HWIP,
	MP1_HWIP,
	UVD_HWIP,
	VCN_HWIP = UVD_HWIP,
	VCE_HWIP,
	DF_HWIP,
	DCE_HWIP,
	OSSSYS_HWIP,
	SMUIO_HWIP,
	PWR_HWIP,
	NBIF_HWIP,
	THM_HWIP,
	CLK_HWIP,
	MAX_HWIP
};

#define HWIP_MAX_INSTANCE	6

#define LOONGGPU_RESET_MAGIC_NUM 64
/* The three separate facts one recovery attempt produces. */
struct loonggpu_reset_proof {
	/* The admission epoch sampled before anything was changed; only work
	 * admitted at or before it belongs to this attempt. */
	u64			epoch;
	/* Which reset path actually ran (include/loonggpu_domain.h). */
	enum loonggpu_reset_path path;
	/* What the reset call itself acknowledged, and what that path is defined to
	 * have stopped.  Equal only because a successful call is the whole of the
	 * evidence this driver has; a soft reset acks and still stops nothing
	 * provable, which is why they are two fields. */
	unsigned		acked_mask;
	unsigned		stopped_mask;
	/* The known-good control test the gate runs afterwards. */
	bool			control_ok;
	/* Set when a domain a ring needed was not covered by the path that ran. */
	unsigned		unproven_mask;
};

struct loonggpu_device {
	struct device			*dev;
	struct drm_device		*ddev;
	struct pci_dev			*pdev;
	struct pci_dev			*loongson_dc;
	u8				dc_revision;
	u8				chip;

	/* ASIC */
	enum loonggpu_family_type		family_type;
	uint32_t			family;
	unsigned long			flags;
	int				usec_timeout;
	atomic_t			cmd_port_busy;
	wait_queue_head_t		cmd_port_wait;
	const struct loonggpu_asic_funcs	*asic_funcs;
	bool				shutdown;
	bool				need_dma32;
	bool				need_swiotlb;
	bool				accel_working;
	struct work_struct		reset_work;
	struct notifier_block		acpi_nb;
	struct loonggpu_debugfs		debugfs[LOONGGPU_DEBUGFS_MAX_COMPONENTS];
	unsigned			debugfs_count;
#if defined(CONFIG_DEBUG_FS)
	struct dentry			*debugfs_regs[LOONGGPU_DEBUGFS_MAX_COMPONENTS];
	/* The manual recovery trigger: a write here asks for one reset and says
	 * which path it should take. */
	struct dentry			*debugfs_gpu_reset;
#endif
	struct mutex			srbm_mutex;
	/* GRBM index mutex. Protects concurrent access to GRBM index */
	struct mutex                    grbm_idx_mutex;
	struct dev_pm_domain		vga_pm_domain;
	bool				have_disp_power_ref;

	/* BIOS */
	bool				is_atom_fw;
	uint8_t				*bios;
	uint32_t			bios_size;
	struct loonggpu_bo		*stolen_vga_memory;
	uint32_t			bios_scratch_reg_offset;
	uint32_t			bios_scratch[LOONGGPU_BIOS_NUM_SCRATCH];

	/* Register mmio */
	resource_size_t			rmmio_base;
	resource_size_t			rmmio_size;
	void __iomem			*rmmio;
	void __iomem			*rmmio_sc;

	/* loongson dc mmio */
	resource_size_t			loongson_dc_rmmio_base;
	resource_size_t			loongson_dc_rmmio_size;
	void __iomem			*loongson_dc_rmmio;
	void __iomem			*io_base;

	/* loongson hdmi hda mmio */
	void __iomem			*loongson_hdmi_hda_rmmio;
	/* protects concurrent MM_INDEX/DATA based register access */
	spinlock_t mmio_idx_lock;
	spinlock_t dc_mmio_lock;
	/* protects concurrent PCIE register access */
	spinlock_t pcie_idx_lock;

	/* protects concurrent se_cac register access */
	spinlock_t se_cac_idx_lock;
	loonggpu_rreg_t			se_cac_rreg;
	loonggpu_wreg_t			se_cac_wreg;

	/* clock/pll info */
	struct loonggpu_clock            clock;
	unsigned int 			dp_status[2];

	/* MC */
	struct loonggpu_gmc		gmc;
	struct loonggpu_gart		gart;
	struct loonggpu_zip_meta	zip_meta;
	dma_addr_t			dummy_page_addr;
	/*
	 * Diagnostic: the last page-table update job handed to the hardware, so an
	 * MMU fault can be tied to the VA range being changed (map or unmap) and
	 * to who asked for it.
	 */
	struct {
		u64	start_va;
		u64	end_va;
		u64	ts_ns;
		u32	vmid;
		u32	pasid;
		int	pid;
		char	comm[16];
		bool	is_map;
		/*
		 * The call site that asked for this update, printed with %pS.
		 * The VA range alone cannot say why a range was taken away, and
		 * the difference decides which layer to fix: a clear from
		 * loonggpu_vm_clear_freed() runs when the last reference to a BO
		 * goes away, loonggpu_vm_handle_moved() clears a BO that moved
		 * under a client, and loonggpu_gem_va_ioctl() clears exactly what
		 * the client asked to unmap.
		 */
		void	*caller;
		/*
		 * The acknowledged-flush generation this job's PTE write was
		 * handed to (see loonggpu_vm_tlb_flush()).  With the flush fence
		 * on, the fence this job returns is not the job's own fence but
		 * one that only signals after a synchronous host-side FLUSH_ALL
		 * has run, so comparing this value with adev->tlb_flushed_seq at
		 * fault time answers "was the translation torn down under a
		 * walk".
		 */
		u64	tlb_seq;
	} last_pte_job;
	/*
	 * The last few page-table updates with their VA ranges, so a fault can
	 * be placed in the history of that address instead of only after the
	 * fact: which updates covered the faulting VA, in which direction, and
	 * from which call site.
	 *
	 * Slots are claimed with an atomic increment and written afterwards, so
	 * two clients updating at the same time can at worst lose one entry of a
	 * diagnostic - a better trade than a spinlock on the page-table submit
	 * path, where the clearing latency matters.
	 *
	 * The log is the evidence for dropping a stale fault (DOC:
	 * fault_stale_lenient), so it has to cover more than a few milliseconds
	 * of a busy test: at roughly 2300 updates per second, 2048 entries are
	 * about 0.9 s of history.
	 */
	struct {
		u64	start_va;
		u64	end_va;
		u64	ts_ns;
		u32	vmid;
		u32	pasid;
		int	pid;
		bool	is_map;
		void	*caller;
		char	comm[16];
		u64	tlb_seq;	/* see last_pte_job.tlb_seq */
		/*
		 * Whether *this* entry's own invalidation has been
		 * acknowledged.  adev->tlb_flushed_seq is a maximum over
		 * generations, not a completion prefix: the flush work runs on the
		 * shared workqueue, so a later generation can complete first and
		 * lift the maximum above an entry whose own FLUSH_ALL has not run
		 * yet.  Comparing the maximum with tlb_seq therefore answers "some
		 * flush at or after this generation completed", which is a weaker
		 * question than the one the fault dump asks.  This flag is the
		 * exact answer: set by the very fence that covered this update, on
		 * the worker that ran its FLUSH_ALL.
		 */
		bool	flush_acked;
		/*
		 * The VM whose tables this update belongs to.  The job's own
		 * pasid is 0 (page-table jobs run under the kernel's vmid), so
		 * without this a fault could "match" a clear that another
		 * client's VM issued in the same VA band - every client maps its
		 * arena at 0x100000000 - and a stale-fault drop would then be
		 * based on the wrong VM's evidence.
		 */
		u32	vm_pasid;
	} pte_op_log[2048];
	atomic_t		pte_op_next;
	/*
	 * Every page-table update claims a generation, and the generation is
	 * published in adev->tlb_flushed_seq only after a *synchronous* host
	 * FLUSH_ALL commands the MMU and returns.  Monotonic, wraps once every
	 * 2^64 updates.
	 */
	atomic64_t		tlb_flush_seq;
	u64			tlb_flushed_seq;
	u64			tlb_fence_context;
	/*
	 * Stale faults counted and dropped this boot (DOC: fault_stale_lenient
	 * in loonggpu_drv.c).  Bounded: past fault_stale_max the fatal handling
	 * returns, so a genuine fault storm still isolates the pipe.
	 */
	atomic_t		stale_fault_drops;
	/*
	 * Snapshots taken at the *entry* of the fault handler, before any
	 * printing: the interrupt's own timestamp and the acknowledged-flush
	 * generation published by then.  The dump is printed milliseconds later
	 * (16 page-table lines), so entry-versus-print tells whether the fault
	 * was handled promptly or sat in a backlog - the difference between "the
	 * access arrived after an acknowledged invalidation" (no ordering in
	 * this driver can help) and "this report is stale, so its in-flight
	 * reading is meaningless".
	 */
	u64			fault_ih_ts;
	u64			fault_ih_flushed;
	/*
	 * Diagnostic: the page-directory base the driver last programmed into the
	 * MMU for each vmid, and when.  An MMU fault on a VA
	 * the VM has mapped has two readings - the walker used a stale PGD base,
	 * or the tables are right and the entry is missing/invisible - and this
	 * is what separates them: compare it with the root PD offset the VM has
	 * *now* at fault time.
	 */
	struct {
		u64	pgd;
		u64	ts_ns;
		int	pid;
		/*
		 * The GPU reset counter this value was recorded under.  A reset
		 * clears every MMU register, so an entry from before the reset
		 * says nothing about what the register holds now; comparing the
		 * counter is what makes "the base is unchanged" a statement
		 * about the hardware and not about the driver's memory.
		 */
		u32	reset_count;
		/*
		 * How many times this vmid's page-directory base has been
		 * programmed, and whose VM the last program named.
		 *
		 * A vmid that two processes alternate on is rewritten on every
		 * submission, and each rewrite is a window in which a walk that is
		 * already in flight - on this ring's pipeline or on another ring
		 * still holding work for that vmid - can sample the base between
		 * the two 32-bit writes.  "addr 0x0, high address bits zero" is
		 * what such a walk reports.  A fault whose vmid shows a large
		 * change count with a vm_pasid that differs from the faulting
		 * pasid is the fingerprint of that alternation; a fault whose vmid
		 * was programmed once, for the faulting pasid, is not.
		 */
		u32	changes;
		/* Writes whose value differed from the previous one: the only ones
		 * that can tear a walk (a write of the value already in the
		 * register cannot produce a different mixed pair). */
		u32	real_changes;
		u32	vm_pasid;
		/*
		 * The handover, not just the current owner.
		 *
		 * "vm_pasid == fault_pasid" answers "does the register name the
		 * faulting process now" but not "did it name somebody else a
		 * moment ago" - and a vmid that has just changed hands is exactly
		 * when a walk that is still in flight (from the previous owner's
		 * work, or sampled between the two 32-bit writes of the base) lands
		 * in the wrong page directory.  prev_vm_pasid is the owner the vmid
		 * had before this one, prev_ts_ns is when that owner programmed it,
		 * and handovers counts the changes, so a fault can say "this vmid
		 * was handed over N times, the last time T ms ago, from pasid X".
		 */
		u32	prev_vm_pasid;
		u64	prev_ts_ns;
		u32	handovers;
		char	comm[16];
	} vmid_pgd[16];
	/*
	 * Did the handover wait?
	 *
	 * vmid_pgd above says "this vmid changed owner"; it cannot say whether the
	 * driver made the previous owner's work finish first.  That is the
	 * difference between "the window was closed and something else faulted" and
	 * "the window was open", so a fault dump has to be able to answer it.
	 * Bounded ring, newest last.
	 */
	struct {
		u64	ts_ns;
		u32	vmid;
		u32	prev_owner;
		u32	new_owner;
		u32	prev_pasid;
		u32	new_pasid;
		/* The peek found unfinished work, so this handover waited. */
		bool	waited;
		/* The wait covered every ring, not just the submitting one. */
		bool	all_rings;
	} vmid_handover[8];
	unsigned int vmid_handover_pos;
	/*
	 * The last few VA ranges this device unmapped, newest last.
	 *
	 * One explanation for a protection fault at an address nothing maps is
	 * that the access outlived its submission: the fence signalled, the
	 * driver freed the buffer and unmapped its range, and a write that was
	 * still in the memory system arrived afterwards.  The fault report has
	 * no way to see that, so record the unmaps with a timestamp and print
	 * them next to the fault: a free within the last few milliseconds, in
	 * the faulting VM, is the fingerprint.
	 */
	/*
	 * When the last recovery attempt finished.  A page-table walk that was in
	 * flight when the device was reset is aborted and leaves a protection
	 * fault behind - with no address recorded, which is why this class always
	 * reads 0 - and that interrupt is delivered after the reset, attributed to
	 * whoever owns the vmid by then.  Escalating those makes the cascade
	 * self-sustaining: one fault, one reset, another fault, another reset.
	 */
	atomic64_t			recovery_done_ns;
	atomic_t			reset_artifacts;
	/*
	 * The last few page-table updates this device issued, one entry per
	 * submission that actually needed one.  A protection fault can be a walk
	 * that started before the update and finished after it - that walk
	 * belongs to no live submission, which is the shape the reports show
	 * ("0 in-flight submissions" for the faulting vmid).
	 */
	struct {
		u32	vmid;
		u32	pasid;
		u64	ts_ns;
		int	pid;
		char	comm[16];
	} pt_flush_log[16];
	u32 pt_flush_next;
	struct {
		u64	start;
		u64	last;
		u64	ts_ns;
		u32	pasid;
		int	pid;
		char	comm[16];
	} va_free_log[32];
	u32 va_free_next;
	/* The PASID of the last unresolvable graphics fault: recorded in the
	 * interrupt handler, acted on by the recovery work in process context,
	 * which then marks that client's contexts guilty (see
	 * loonggpu_kill_pasid_contexts). */
	atomic_t			offender_pasid;
	/* The vmid the offender faulted on, so the isolation step can check that
	 * the pasid still belongs to the VM that vmid was programmed for: pasid
	 * numbers are recycled, and marking the wrong process guilty shuts a
	 * healthy client out of the GPU for good (-ECANCELED on every submit). */
	atomic_t			offender_vmid;
	/*
	 * Bounded fault storm: after this many unresolvable faults the driver
	 * stops accepting new graphics submissions for a while (-EAGAIN) instead
	 * of resetting again.  A new client's first submission can hang instead
	 * of failing after a storm, and a refusal is recoverable where a hang is
	 * not.
	 */
	atomic_t			storm_count;
	atomic_long_t			storm_until;
	atomic_t			storm_pasid;
	struct loonggpu_vm_manager	vm_manager;

	/* memory management */
	struct loonggpu_mman		mman;
	struct loonggpu_vram_scratch	vram_scratch;
	struct loonggpu_wb		wb;
	atomic64_t			num_bytes_moved;
	atomic64_t			num_evictions;
	atomic64_t			num_vram_cpu_page_faults;
	atomic_t			gpu_reset_counter;
	atomic_t			vram_lost_counter;

	struct loonggpu_hw_sema_mgr hw_sema_mgr;

	/* data for buffer migration throttling */
	struct {
		spinlock_t		lock;
		s64			last_update_us;
		s64			accum_us; /* accumulated microseconds */
		s64			accum_us_vis; /* for visible VRAM */
		u32			log2_max_MBps;
	} mm_stats;

	struct loonggpu_dc			*dc;
	struct loonggpu_mode_info		mode_info;
	struct loonggpu_dc_i2c		*i2c[2];
	struct work_struct		hotplug_work;
	struct loonggpu_irq_src		vsync_irq;
	struct loonggpu_irq_src		i2c_irq;
	struct loonggpu_irq_src		hpd_irq;
	struct loonggpu_irq_src		dc_irq_msg;

	/* rings */
	u64				fence_context;
	unsigned			num_rings;
	struct loonggpu_ring		*rings[LOONGGPU_MAX_RINGS];
	bool				ib_pool_ready;
	struct loonggpu_sa_manager	ring_tmp_bo;
	/*
	 * The block the post-reset control test builds its IB in.  It is
	 * deliberately not part of ring_tmp_bo: that pool can be pinned by the
	 * IB storage of the epoch being reset away, and a control test that
	 * cannot allocate cannot test the hardware.  See
	 * loonggpu_ib_get_for_test().
	 */
	struct loonggpu_bo		*ib_test_bo;
	u64				ib_test_gpu_addr;
	u32				*ib_test_ptr;

	/* interrupts */
	struct loonggpu_irq		irq;

	/* HPD */
	int				vga_hpd_status;

	u32				cg_flags;
	u32				pg_flags;

	/* gfx */
	struct loonggpu_gfx		gfx;

	/* bpipe */
	struct loonggpu_bpipe 		bpipe;

	/* dpipe */
	struct loonggpu_dpipe 		dpipe;

	/* epipe */
	struct loonggpu_epipe 		epipe;

	/* xdma */
	struct loonggpu_xdma		xdma;

	/* pm */
	struct loonggpu_pm		pm;

	/* KCD */
	struct loonggpu_kcd_dev		kcd;

	/* firmwares */
	struct loonggpu_firmware		firmware;

	struct loonggpu_ip_block          ip_blocks[LOONGGPU_MAX_IP_NUM];
	int				num_ip_blocks;
	struct mutex	mn_lock;
	DECLARE_HASHTABLE(mn_hash, 7);

	/* tracking pinned memory */
	atomic64_t vram_pin_size;
	atomic64_t visible_pin_size;
	atomic64_t gart_pin_size;

	/* delayed work_func for deferring clockgating during resume */
	struct delayed_work     late_init_work;

	/* zl prior virt */
	uint32_t			reg_val_offs;
	/* firmware VRAM reservation */
	struct loonggpu_fw_vram_usage fw_vram_usage;

	/* link all shadow bo */
	struct list_head                shadow_list;
	struct mutex                    shadow_list_lock;
	/* keep an lru list of rings by HW IP */
	struct list_head		ring_lru_list;
	spinlock_t			ring_lru_list_lock;

	/* record hw reset is performed */
	bool has_hw_reset;
	/* The path the next manual recovery is asked to take
	 * (LOONGGPU_RESET_PATH_*).  One-shot: the selection in
	 * loonggpu_device_reset() consumes and clears it, and it can only pick
	 * between paths the reset code already has - the soft attempt still falls
	 * through to a full reset, and says so. */
	int				reset_force_path;
	u8				reset_magic[LOONGGPU_RESET_MAGIC_NUM];

	/* record last mm index being written through WREG32*/
	unsigned long last_mm_index;
	bool                            in_gpu_reset;
	/* A failed post-reset gate asks the next recovery to use the full device
	 * reset instead of the per-engine one.  One-shot: the reset selection
	 * consumes and clears it. */
	bool force_full_reset;
	/*
	 * Set when the reset chain gives up ("leaving the device failed"): the
	 * CP latch needs platform power, so nothing can be submitted again.
	 * Teardown paths check it so that closing a client does not queue a
	 * page-table clear that can only time out, each one waiting out its
	 * fence in loonggpu_soft_pipeline_sync() because the CP never advances
	 * far enough to write the fence word.
	 */
	bool device_failed;
	struct mutex  lock_reset;
	/* Final publish gate. Recovery closes it and advances the epoch before
	 * touching scheduler or VM state. */
	struct rw_semaphore admission_lock;
	atomic64_t admission_epoch;
	atomic64_t reset_epoch;
	atomic_t admission_state;
	/*
	 * The last recovery's typed answer.  "The reset returned 0" is an
	 * acknowledgement; stopped_mask says which domains the path that ran is
	 * defined to have stopped, and control_ok says whether the known-good
	 * test afterwards passed.  Consumers may only act on the third, and the
	 * reason a device became terminal is recorded here instead of being
	 * inferred from a message.
	 */
	struct loonggpu_reset_proof reset_proof;
	enum loonggpu_offline_reason offline_reason;

	struct loongson_vbios *vbios;
	bool cursor_showed;
	bool clone_mode;
	int cursor_crtc_id;
	bool inited;

	uint64_t	unique_id;
	struct loonggpu_doorbell		doorbell;
	struct loonggpu_doorbell_index doorbell_index;
};

enum loonggpu_admission_state {
	LOONGGPU_ADMISSION_OPEN = 0,
	LOONGGPU_ADMISSION_CLOSED,
	LOONGGPU_ADMISSION_RESTORING,
	LOONGGPU_ADMISSION_OFFLINE,
};


/*
 * One description of what this device can do, computed once.
 *
 * Every caller - the admission gate, the teardown paths and both query ioctls
 * - asks this instead of testing a combination of its own, so a quarantined
 * device cannot accept nothing while a teardown path still believes it can
 * submit, and a device the reset chain has given up on is reported as lost
 * rather than "recovery pending".
 */
struct loonggpu_admission_facts {
	enum loonggpu_admission_state state;
	bool quarantined;
	bool recovery_pending;
	bool device_failed;
	/* New GPU work may be admitted right now. */
	bool can_submit;
	/* The state can be read: this stays true in every state, because telling
	 * "recovering" from "dead" is the client's only exit. */
	bool can_query;
	/* Nothing will run again until the module is reloaded. */
	bool terminal;
	/* The LOONGGPU_CTX_QUERY2_FLAGS_* word, computed once so both query
	 * ioctls cannot disagree.  The per-context flags (RESET/VRAMLOST/GUILTY)
	 * are ORed in by the ioctls. */
	u32 ctx_flags;
};

struct loonggpu_admission_facts loonggpu_admission_facts(struct loonggpu_device *adev);
int loonggpu_admission_read_lock(struct loonggpu_device *adev, u64 *epoch);
void loonggpu_admission_read_unlock(struct loonggpu_device *adev);
void loonggpu_admission_close(struct loonggpu_device *adev,
			      enum loonggpu_admission_state state);
void loonggpu_admission_open(struct loonggpu_device *adev);
bool loonggpu_device_cannot_submit(struct loonggpu_device *adev);

static inline struct loonggpu_device *drm_to_adev(struct drm_device *ddev)
{
	return ddev->dev_private;
}

static inline struct drm_device *adev_to_drm(struct loonggpu_device *adev)
{
	return adev->ddev;
}

static inline struct loonggpu_device *loonggpu_ttm_adev(
		#if defined(LG_DRM_TTM_TTM_DEVICE_H_PRESENT)
			struct ttm_device *bdev
		#else
			struct ttm_bo_device *bdev
		#endif
			)
{
	return container_of(bdev, struct loonggpu_device, mman.bdev);
}

int loonggpu_device_init(struct loonggpu_device *adev,
		       struct drm_device *ddev,
		       struct pci_dev *pdev,
		       uint32_t flags);
void loonggpu_device_fini(struct loonggpu_device *adev);
int loonggpu_gpu_wait_for_idle(struct loonggpu_device *adev);

uint64_t loonggpu_cmd_exec(struct loonggpu_device *adev, uint32_t cmd,
			uint32_t arg0, uint32_t arg1);
int loonggpu_cmd_port_lock(struct loonggpu_device *adev);
void loonggpu_cmd_port_unlock(struct loonggpu_device *adev);
uint64_t loonggpu_cmd_exec_locked(struct loonggpu_device *adev, uint32_t cmd,
				 uint32_t arg0, uint32_t arg1);

uint32_t loonggpu_mm_rreg(struct loonggpu_device *adev, uint32_t reg,
			uint32_t acc_flags);
void loonggpu_mm_wreg(struct loonggpu_device *adev, uint32_t reg, uint32_t v);
void loonggpu_mm_wreg8(struct loonggpu_device *adev, uint32_t offset, uint8_t value);
uint8_t loonggpu_mm_rreg8(struct loonggpu_device *adev, uint32_t offset);

/*
 * Registers read & write functions.
 */

#define LOONGGPU_REGS_IDX       (1<<0)
#define LOONGGPU_REGS_NO_KIQ    (1<<1)

#define RREG32_NO_KIQ(reg) loonggpu_mm_rreg(adev, (reg), LOONGGPU_REGS_NO_KIQ)
#define WREG32_NO_KIQ(reg, v) loonggpu_mm_wreg(adev, (reg), (v))

#define RREG8(reg) loonggpu_mm_rreg8(adev, (reg))
#define WREG8(reg, v) loonggpu_mm_wreg8(adev, (reg), (v))

#define RREG32(reg) loonggpu_mm_rreg(adev, (reg), 0)
#define RREG32_IDX(reg) loonggpu_mm_rreg(adev, (reg), LOONGGPU_REGS_IDX)
#define DREG32(reg) printk(KERN_INFO "REGISTER: " #reg " : 0x%08X\n", loonggpu_mm_rreg(adev, (reg), 0))
#define WREG32(reg, v) loonggpu_mm_wreg(adev, (reg), (v))
#define WREG32_IDX(reg, v) loonggpu_mm_wreg(adev, (reg), (v))
#define REG_SET(FIELD, v) (((v) << FIELD##_SHIFT) & FIELD##_MASK)
#define REG_GET(FIELD, v) (((v) << FIELD##_SHIFT) & FIELD##_MASK)
#define RREG32_SE_CAC(reg) adev->se_cac_rreg(adev, (reg))
#define WREG32_SE_CAC(reg, v) adev->se_cac_wreg(adev, (reg), (v))
#define WREG32_P(reg, val, mask)				\
	do {							\
		uint32_t tmp_ = RREG32(reg);			\
		tmp_ &= (mask);					\
		tmp_ |= ((val) & ~(mask));			\
		WREG32(reg, tmp_);				\
	} while (0)
#define WREG32_AND(reg, and) WREG32_P(reg, 0, and)
#define WREG32_OR(reg, or) WREG32_P(reg, or, ~(or))
#define WREG32_PLL_P(reg, val, mask)				\
	do {							\
		uint32_t tmp_ = RREG32_PLL(reg);		\
		tmp_ &= (mask);					\
		tmp_ |= ((val) & ~(mask));			\
		WREG32_PLL(reg, tmp_);				\
	} while (0)
#define DREG32_SYS(sqf, adev, reg) seq_printf((sqf), #reg " : 0x%08X\n", loonggpu_mm_rreg((adev), (reg), false))

#define REG_FIELD_SHIFT(reg, field) reg##__##field##__SHIFT
#define REG_FIELD_MASK(reg, field) reg##__##field##_MASK

#define REG_SET_FIELD(orig_val, reg, field, field_val)			\
	(((orig_val) & ~REG_FIELD_MASK(reg, field)) |			\
	 (REG_FIELD_MASK(reg, field) & ((field_val) << REG_FIELD_SHIFT(reg, field))))

#define REG_GET_FIELD(value, reg, field)				\
	(((value) & REG_FIELD_MASK(reg, field)) >> REG_FIELD_SHIFT(reg, field))

#define WREG32_FIELD(reg, field, val)	\
	WREG32(mm##reg, (RREG32(mm##reg) & ~REG_FIELD_MASK(reg, field)) | (val) << REG_FIELD_SHIFT(reg, field))

#define WREG32_FIELD_OFFSET(reg, offset, field, val)	\
	WREG32(mm##reg + offset, (RREG32(mm##reg + offset) & ~REG_FIELD_MASK(reg, field)) | (val) << REG_FIELD_SHIFT(reg, field))

/*
 * BIOS helpers.
 */
#define RBIOS8(i) (adev->bios[i])
#define RBIOS16(i) (RBIOS8(i) | (RBIOS8((i)+1) << 8))
#define RBIOS32(i) ((RBIOS16(i)) | (RBIOS16((i)+2) << 16))

static inline struct loonggpu_xdma_instance *
loonggpu_get_xdma_instance(struct loonggpu_ring *ring)
{
	struct loonggpu_device *adev = ring->adev;
	int i;

	for (i = 0; i < adev->xdma.num_instances; i++)
		if (&adev->xdma.instance[i].ring == ring)
			break;

	if (i < LOONGGPU_MAX_XDMA_INSTANCES)
		return &adev->xdma.instance[i];
	else
		return NULL;
}

/*
 * ASICs macro.
 */
#define loonggpu_asic_set_vga_state(adev, state) ((adev)->asic_funcs->set_vga_state((adev), (state)))
#define loonggpu_asic_reset(adev) ((adev)->asic_funcs->reset((adev)))
#define loonggpu_asic_get_clk(adev) ((adev)->asic_funcs->get_clk((adev)))
#define loonggpu_get_pcie_lanes(adev) ((adev)->asic_funcs->get_pcie_lanes((adev)))
#define loonggpu_set_pcie_lanes(adev, l) ((adev)->asic_funcs->set_pcie_lanes((adev), (l)))
#define loonggpu_asic_read_bios_from_rom(adev, b, l) ((adev)->asic_funcs->read_bios_from_rom((adev), (b), (l)))
#define loonggpu_asic_read_register(adev, se, sh, offset, v) ((adev)->asic_funcs->read_register((adev), (se), (sh), (offset), (v)))
#define loonggpu_asic_need_full_reset(adev) ((adev)->asic_funcs->need_full_reset((adev)))
#define loonggpu_asic_init_doorbell_index(adev) (adev)->asic_funcs->init_doorbell_index((adev))
#define loonggpu_gmc_flush_gpu_tlb(adev, vmid) ((adev)->gmc.gmc_funcs->flush_gpu_tlb((adev), (vmid)))
/* Host-command TLB invalidate of every vmid (loonggpu_mmu.c). */
int loonggpu_mmu_flush_all_tlb(struct loonggpu_device *adev);
#define loonggpu_gmc_flush_gpu_retry(adev, vmid, port) ((adev)->gmc.gmc_funcs->flush_gpu_retry((adev), (vmid), (port)))
#define loonggpu_gmc_emit_flush_gpu_tlb(r, vmid, addr) ((r)->adev->gmc.gmc_funcs->emit_flush_gpu_tlb((r), (vmid), (addr)))
#define loonggpu_gmc_emit_pasid_mapping(r, vmid, pasid) ((r)->adev->gmc.gmc_funcs->emit_pasid_mapping((r), (vmid), (pasid)))
#define loonggpu_gmc_set_pte_pde(adev, pt, idx, addr, flags) ((adev)->gmc.gmc_funcs->set_pte_pde((adev), (pt), (idx), (addr), (flags)))
#define loonggpu_gmc_get_vm_pde(adev, level, dst, flags) ((adev)->gmc.gmc_funcs->get_vm_pde((adev), (level), (dst), (flags)))
#define loonggpu_gmc_get_pte_flags(adev, flags) ((adev)->gmc.gmc_funcs->get_vm_pte_flags((adev), (flags)))
#define loonggpu_vm_copy_pte(adev, ib, pe, src, count) ((adev)->vm_manager.vm_pte_funcs->copy_pte((ib), (pe), (src), (count)))
#define loonggpu_vm_write_pte(adev, ib, pe, value, count, incr) ((adev)->vm_manager.vm_pte_funcs->write_pte((ib), (pe), (value), (count), (incr)))
#define loonggpu_vm_set_pte_pde(adev, ib, pe, addr, count, incr, flags) ((adev)->vm_manager.vm_pte_funcs->set_pte_pde((ib), (pe), (addr), (count), (incr), (flags)))
#define loonggpu_ring_parse_cs(r, p, ib) ((r)->funcs->parse_cs((p), (ib)))
#define loonggpu_ring_patch_cs_in_place(r, p, ib) ((r)->funcs->patch_cs_in_place((p), (ib)))
#define loonggpu_ring_get_rptr(r) ((r)->funcs->get_rptr((r)))
#define loonggpu_ring_get_wptr(r) ((r)->funcs->get_wptr((r)))
#define loonggpu_ring_set_wptr(r) ((r)->funcs->set_wptr((r)))
#define loonggpu_ring_emit_ib(r, ib, vmid, c) ((r)->funcs->emit_ib((r), (ib), (vmid), (c)))
#define loonggpu_ring_emit_vm_flush(r, vmid, addr) ((r)->funcs->emit_vm_flush((r), (vmid), (addr)))
#define loonggpu_ring_emit_fence(r, addr, seq, flags) ((r)->funcs->emit_fence((r), (addr), (seq), (flags)))
#define loonggpu_ring_emit_cntxcntl(r, d) ((r)->funcs->emit_cntxcntl((r), (d)))
#define loonggpu_ring_emit_rreg(r, d) ((r)->funcs->emit_rreg((r), (d)))
#define loonggpu_ring_emit_wreg(r, d, v) ((r)->funcs->emit_wreg((r), (d), (v)))
#define loonggpu_ring_emit_reg_wait(r, d, v, m) ((r)->funcs->emit_reg_wait((r), (d), (v), (m)))
#define loonggpu_ring_emit_reg_write_reg_wait(r, d0, d1, v, m) ((r)->funcs->emit_reg_write_reg_wait((r), (d0), (d1), (v), (m)))
#define loonggpu_ring_emit_tmz(r, b) ((r)->funcs->emit_tmz((r), (b)))
#define loonggpu_ring_pad_ib(r, ib) ((r)->funcs->pad_ib((r), (ib)))
#define loonggpu_ring_init_cond_exec(r) ((r)->funcs->init_cond_exec((r)))
#define loonggpu_ring_patch_cond_exec(r, o) ((r)->funcs->patch_cond_exec((r), (o)))
#define loonggpu_ih_get_wptr(adev) ((adev)->irq.ih_funcs->get_wptr((adev)))
#define loonggpu_ih_prescreen_iv(adev) ((adev)->irq.ih_funcs->prescreen_iv((adev)))
#define loonggpu_ih_decode_iv(adev, iv) ((adev)->irq.ih_funcs->decode_iv((adev), (iv)))
#define loonggpu_ih_set_rptr(adev) ((adev)->irq.ih_funcs->set_rptr((adev)))
#define loonggpu_display_vblank_get_counter(adev, crtc) ((adev)->mode_info.funcs->vblank_get_counter((adev), (crtc)))
#define loonggpu_display_backlight_set_level(adev, e, l) ((adev)->mode_info.funcs->backlight_set_level((e), (l)))
#define loonggpu_display_backlight_get_level(adev, e) ((adev)->mode_info.funcs->backlight_get_level((e)))
#define loonggpu_display_hpd_sense(adev, h) ((adev)->mode_info.funcs->hpd_sense((adev), (h)))
#define loonggpu_display_hpd_set_polarity(adev, h) ((adev)->mode_info.funcs->hpd_set_polarity((adev), (h)))
#define loonggpu_display_page_flip(adev, crtc, base, async) ((adev)->mode_info.funcs->page_flip((adev), (crtc), (base), (async)))
#define loonggpu_display_page_flip_get_scanoutpos(adev, crtc, vbl, pos) ((adev)->mode_info.funcs->page_flip_get_scanoutpos((adev), (crtc), (vbl), (pos)))
#define loonggpu_emit_copy_buffer(adev, ib, s, d, b) ((adev)->mman.buffer_funcs->emit_copy_buffer((ib),  (s), (d), (b)))
#define loonggpu_emit_fill_buffer(adev, ib, s, d, b) ((adev)->mman.buffer_funcs->emit_fill_buffer((ib), (s), (d), (b)))
#define loonggpu_gfx_get_gpu_clock_counter(adev) ((adev)->gfx.funcs->get_gpu_clock_counter((adev)))
#define loonggpu_psp_check_fw_loading_status(adev, i) ((adev)->firmware.funcs->check_fw_loading_status((adev), (i)))
#define loonggpu_gfx_select_me_pipe_q(adev, me, pipe, q) ((adev)->gfx.funcs->select_me_pipe_q((adev), (me), (pipe), (q)))

/* Common functions */
int loonggpu_device_gpu_recover(struct loonggpu_device *adev,
			      struct loonggpu_job *job, bool force);
void loonggpu_device_pci_config_reset(struct loonggpu_device *adev);
bool loonggpu_device_need_post(struct loonggpu_device *adev);
void loonggpu_display_update_priority(struct loonggpu_device *adev);

void loonggpu_cs_report_moved_bytes(struct loonggpu_device *adev, u64 num_bytes,
				  u64 num_vis_bytes);
void loonggpu_device_vram_location(struct loonggpu_device *adev,
				 struct loonggpu_gmc *mc, u64 base);
void loonggpu_device_gart_location(struct loonggpu_device *adev,
				 struct loonggpu_gmc *mc);
int loonggpu_device_resize_fb_bar(struct loonggpu_device *adev);
void loonggpu_device_program_register_sequence(struct loonggpu_device *adev,
					     const u32 *registers,
					     const u32 array_size);
bool loonggpu_device_skip_hw_access(struct loonggpu_device *adev);
void *loonggpu_get_vram_info(struct device *dev, unsigned long *size);

/*
 * KMS
 */
extern const struct drm_ioctl_desc loonggpu_ioctls_kms[];

/* DRM-side CPIPE user-mode compute queues (loonggpu/loonggpu_drm_userq.c). */
struct loonggpu_fpriv;
int loonggpu_drm_userq_ioctl(struct drm_device *dev, void *data,
			     struct drm_file *filp);
int loonggpu_drm_userq_fini(struct loonggpu_device *adev,
			    struct drm_file *filp,
			    struct loonggpu_fpriv *fpriv);
void loonggpu_drm_userq_early_init(struct loonggpu_fpriv *fpriv);
extern const int loonggpu_max_kms_ioctl;

int loonggpu_driver_load_kms(struct drm_device *dev, unsigned long flags);
void loonggpu_driver_unload_kms(struct drm_device *dev);
void loonggpu_driver_lastclose_kms(struct drm_device *dev);
int loonggpu_driver_open_kms(struct drm_device *dev, struct drm_file *file_priv);
void loonggpu_driver_postclose_kms(struct drm_device *dev,
				 struct drm_file *file_priv);
int loonggpu_device_ip_suspend(struct loonggpu_device *adev);
int loonggpu_device_suspend(struct drm_device *dev, bool suspend, bool notify_clients);
int loonggpu_device_resume(struct drm_device *dev, bool resume, bool notify_clients);
u32 loonggpu_get_vblank_counter_kms(struct drm_device *dev, unsigned int pipe);
long loonggpu_kms_compat_ioctl(struct file *filp, unsigned int cmd,
			     unsigned long arg);

/*
 * functions used by loonggpu_encoder.c
 */
struct loonggpu_afmt_acr {
	u32 clock;

	int n_32khz;
	int cts_32khz;

	int n_44_1khz;
	int cts_44_1khz;

	int n_48khz;
	int cts_48khz;

};

struct loonggpu_afmt_acr loonggpu_afmt_acr(uint32_t clock);

/* loonggpu_acpi.c */
#if defined(CONFIG_ACPI)
int loonggpu_acpi_init(struct loonggpu_device *adev);
void loonggpu_acpi_fini(struct loonggpu_device *adev);
bool loonggpu_acpi_is_pcie_performance_request_supported(struct loonggpu_device *adev);
int loonggpu_acpi_pcie_performance_request(struct loonggpu_device *adev,
						u8 perf_req, bool advertise);
int loonggpu_acpi_pcie_notify_device_ready(struct loonggpu_device *adev);
#else
static inline int loonggpu_acpi_init(struct loonggpu_device *adev) { return 0; }
static inline void loonggpu_acpi_fini(struct loonggpu_device *adev) { }
#endif

int loonggpu_cs_find_mapping(struct loonggpu_cs_parser *parser,
			   uint64_t addr, struct loonggpu_bo **bo,
			   struct loonggpu_bo_va_mapping **mapping);

enum loonggpu_ib_pool_type {
	/* Normal submissions to the top of the pipeline. */
	LOONGGPU_IB_POOL_DELAYED,
	/* Immediate submissions to the bottom of the pipeline. */
	LOONGGPU_IB_POOL_IMMEDIATE,
	/* Direct submission to the ring buffer during init and reset. */
	LOONGGPU_IB_POOL_DIRECT,
	LOONGGPU_IB_POOL_MAX
};

#include "loonggpu_object.h"

int loonggpu_soft_pipeline_sync(struct loonggpu_ring *ring);
signed long loonggpu_fence_wait_empty_timeout(struct loonggpu_ring *ring,
					      unsigned long timeout_ms);

/*
 * Which fact the submit-time pipe sync waits on (see loonggpu_vm.c):
 * 0 = nothing (default), 1 = the last submission's dma_fence, which signals
 * when the pipe has finished the work, 2 and above = the ring writeback word,
 * which the command processor writes before the pipe is done.
 */
extern int loonggpu_pipe_sync_fence;
extern int loonggpu_vmid_handover_idle;
extern int loonggpu_vmid_handover_idle_us;
bool loonggpu_cp_wait_idle_us(struct loonggpu_device *adev, unsigned int usec);
bool loonggpu_wait_cp_idle_at_boundary(struct loonggpu_device *adev,
				       const char *why);
#endif
