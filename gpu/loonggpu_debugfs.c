// SPDX-License-Identifier: MIT
/*
 * Diagnostic state and administrator-controlled recovery.
 *
 * The first hardware test has no working display or userspace yet, so the only
 * evidence channel is the kernel: this dumps the pieces that decide whether a
 * submission can work (firmware version, ring pointers and writeback, IH
 * cursor, VRAM/GART geometry, DC presence) in one place, without touching any
 * register that could change state.
 */
#include <generated/loonggpu_spec.h>

#include <linux/debugfs.h>
#include <linux/capability.h>
#include <linux/delay.h>
#include <linux/fs.h>
#include <linux/io.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>

#include <drm/drm_debugfs.h>
#include <drm/drm_drv.h>
#include <drm/drm_managed.h>

#include "loonggpu_cmd.h"
#include "loonggpu_cpipe.h"
#include "loonggpu_dc_hw.h"
#include "loonggpu_dc_vbios.h"
#include "loonggpu_display.h"
#include "loonggpu_drv.h"
#include "loonggpu_debugfs.h"
#include "loonggpu_fw.h"
#include "loonggpu_hw.h"
#include "loonggpu_ih.h"
#include "loonggpu_mmu.h"
#include "loonggpu_ring.h"
#include "loonggpu_reset.h"
#include "loonggpu_scmd.h"
#include "loonggpu_ttm.h"
#include "loonggpu_gart.h"
#include "loonggpu_pte.h"
#include "loonggpu_vm.h"

#define LOONGGPU_GPIPE_CB_WPTR	0x18
#define LOONGGPU_GPIPE_CB_RPTR	0x1c
#define LOONGGPU_CPIPE_CB_WPTR	0x38
#define LOONGGPU_CPIPE_CB_RPTR	0x3c

/*
 * debugfs removal drains file operations, but reset and system sleep leave
 * these files in place. Join submission's reset/PM reader domain before
 * taking any VM or display locks, inside the standard DRM unplug guard.
 * No lock is held across file operations: scanout reads use a host snapshot.
 */
static int loonggpu_debugfs_enter(struct loonggpu_device *adev, int *cookie)
{
	int ret;

	if (!drm_dev_enter(&adev->drm, cookie))
		return -ENODEV;
	ret = loonggpu_reset_read_lock(adev);
	if (ret)
		drm_dev_exit(*cookie);
	return ret;
}

static void loonggpu_debugfs_exit(struct loonggpu_device *adev, int cookie)
{
	loonggpu_reset_read_unlock(adev);
	drm_dev_exit(cookie);
}

/* A later writeback is an observation about the ring only. Its other
 * users and maintenance commands can advance it after a retry or ban.
 */
static const char *loonggpu_fault_progress(const struct loonggpu_fault_fence *slot,
					  u32 epoch, u32 observed_epoch, u32 completed)
{
	if (epoch != observed_epoch)
		return "reset";
	if (!slot->ring_timeline)
		return "untracked";
	if (slot->status)
		return slot->status < 0 ? "failed-at-snapshot" : "done-at-snapshot";
	if ((s32)(completed - slot->completed) <= 0)
		return "no-advance";
	return (s32)(completed - (u32)slot->seqno) >= 0 ? "wb-reached" : "wb-advanced";
}

/* Readers copy one slot under the producer lock. A concurrent wrap can
 * skip a record but must never mix data from two fault lifetimes.
 */
static int loonggpu_faults_show(struct seq_file *m, void *unused)
{
	struct loonggpu_device *adev = m->private;
	unsigned long flags;
	u64 end, seq;
	int cookie;

	if (!drm_dev_enter(&adev->drm, &cookie))
		return -ENODEV;
	spin_lock_irqsave(&adev->mmu_fault_lock, flags);
	end = adev->fault_seq;
	spin_unlock_irqrestore(&adev->mmu_fault_lock, flags);
	seq_puts(m, "per-ring fields: consumed context seqno status snapshot_wb current_wb progress\n");
	for (seq = end - min_t(u64, end, LOONGGPU_FAULT_HISTORY) + 1; seq <= end; seq++) {
		struct loonggpu_fault_record rec;
		unsigned int i;

		spin_lock_irqsave(&adev->mmu_fault_lock, flags);
		rec = adev->faults[seq % LOONGGPU_FAULT_HISTORY];
		spin_unlock_irqrestore(&adev->mmu_fault_lock, flags);
		if (rec.seq != seq)
			continue;

		seq_printf(m, "seq=%llu irq_ns=%llu iv=%08x,%08x,%08x,%08x "
			   "src=%#x vmid=%u pasid=%u addr=%#llx high16=%#x status=%#x domain=%u "
			   "reset=%u vm=%u owner_pasid=%u owner=%llu residency=%llu result=%s err=%d",
			   rec.seq, rec.irq_ns, rec.dw[0], rec.dw[1], rec.dw[2], rec.dw[3],
			   rec.dw[0] & 0xff, rec.dw[0] >> 28, (rec.dw[0] >> 8) & 0xffff,
			   rec.addr, rec.dw[3] >> 16, (rec.dw[3] >> 16) & 0xfff,
			   rec.dw[3] >> 28, rec.reset_gen, rec.vm_id, rec.owner_pasid,
			   rec.owner_epoch, rec.residency_epoch, rec.result, rec.error);
		if (rec.snapshot_ns) {
			seq_printf(m, " snapshot_ns=%llu va=%#llx+%#llx access=%#x "
				   "pgd=%#llx pde=%#llx,%#llx pte=%#llx pt_gen=%llu invalidated=%llu",
				   rec.snapshot_ns, rec.va_start, rec.va_size, rec.access,
				   rec.pgd, rec.pde[0], rec.pde[1], rec.pte,
				   rec.pt_gen, rec.invalidated_gen);
			const struct loonggpu_ring *rings[LOONGGPU_RING_COUNT] = {
				[LOONGGPU_RING_GPIPE] = &adev->gpipe,
				[LOONGGPU_RING_CPIPE] = &adev->cpipe,
				[LOONGGPU_RING_BPIPE] = &adev->bpipe,
				[LOONGGPU_RING_XDMA] = &adev->xdma,
			};

			for (i = 0; i < LOONGGPU_RING_COUNT; i++) {
				const struct loonggpu_fault_fence *slot = &rec.last_use[i];
				u32 wb = atomic_read(&rings[i]->fence_drv.last_seq);
				u32 epoch = atomic_read(&adev->vmid_gen);

				seq_printf(m, " %s=%llu/%llu/%llu/%d/%u/%u/%s",
					   loonggpu_ring_name(rings[i]), rec.consumed[i],
					   slot->context, slot->seqno, slot->status,
					   slot->completed, wb,
					   loonggpu_fault_progress(slot, rec.reset_gen, epoch, wb));
			}
		}
		seq_putc(m, '\n');
	}
	drm_dev_exit(cookie);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(loonggpu_faults);

static int loonggpu_state_show_access(struct seq_file *m, void *unused)
{
	struct loonggpu_device *adev = m->private;
	struct loonggpu_ih *ih = &adev->ih;

	seq_printf(m, "family: %u\n", adev->family);
	seq_printf(m, "vram: base 0x%llx size 0x%llx\n",
		   adev->vram_base, adev->vram_size);
	seq_printf(m, "gart: start 0x%llx size 0x%llx\n",
		   (u64)adev->gart_start, (u64)LOONGGPU_GART_WINDOW);
	seq_printf(m, "gart_bo: start 0x%llx size 0x%llx\n",
		   adev->gart_start + LOONGGPU_GTT_START,
		   adev->gart_bo_end - LOONGGPU_GTT_START);
	seq_printf(m, "gtt: size 0x%llx\n", adev->gtt_size);
	seq_printf(m, "va_bits: %u page_size: %u\n", adev->va_bits,
		   (u32)adev->gpu_page_size);

	seq_printf(m, "fw_version: 0x%08x\n", loonggpu_fw_version(adev));

	seq_printf(m, "ih: enabled %d size %u rptr %u afull %u overruns %u lost %u\n",
		   ih->enabled, (u32)ih->size, ih->rptr, ih->afull_seen,
		   ih->overruns, ih->lost_ivs);

	seq_printf(m, "mmu_fault: total %lld accepted %lld failed %lld pending %u\n",
		   atomic64_read(&adev->mmu_fault_count),
		   atomic64_read(&adev->mmu_retry_count),
		   atomic64_read(&adev->mmu_retry_failed),
		   (READ_ONCE(adev->mmu_fault_tail) - READ_ONCE(adev->mmu_fault_head)) %
			LOONGGPU_MMU_FAULT_QUEUE);
	seq_printf(m, "vmid: host_limit %u reset_gen %d hwinf %#x gart_storage %llu usable_ptes %llu\n",
		   adev->vmid_mgr.host_limit, atomic_read(&adev->vmid_gen), adev->hwinf,
		   adev->gart.storage_bytes, adev->gart.usable_ptes);

	seq_printf(m, "gpipe hw: wptr %u rptr %u\n",
		   readl(adev->mmio + LOONGGPU_GPIPE_CB_WPTR),
		   readl(adev->mmio + LOONGGPU_GPIPE_CB_RPTR));
	{
		struct loonggpu_bo *root = adev->gpipe.adev ? NULL : NULL;
		u64 *tab = adev->gart.table;

		seq_printf(m, "gartbo: res %px start %llu mtype %d kptr %px\n",
			   adev->gart.bo ? adev->gart.bo->tbo.resource : NULL,
			   adev->gart.bo && adev->gart.bo->tbo.resource ?
				(unsigned long long)adev->gart.bo->tbo.resource->start : 0,
			   adev->gart.bo && adev->gart.bo->tbo.resource ?
				adev->gart.bo->tbo.resource->mem_type : -1,
			   adev->gart.bo ? adev->gart.bo->kptr : NULL);
		seq_printf(m, "ih: host_int 0x%08x rptr %u wptr %u enabled %d\n",
			   readl(adev->mmio + 0x88), adev->ih.rptr,
			   ((readl(adev->mmio + 0x88) >> 16) & 0xfff) * 4,
			   adev->ih.enabled);
		seq_printf(m, "fence: gpipe wb 0x%08x sync_seq %u last_seq %d\n",
			   adev->gpipe.wb ?
				le32_to_cpu(READ_ONCE(*adev->gpipe.wb)) : 0,
			   adev->gpipe.fence_drv.sync_seq,
			   atomic_read(&adev->gpipe.fence_drv.last_seq));
		seq_printf(m, "gart: table %px addr 0x%llx ready %d ring0 %016llx ring1 %016llx wb0 %016llx wb1 %016llx\n",
			   adev->gart.table,
			   (unsigned long long)adev->gart.table_addr,
			   adev->gart.ready,
			   tab ? tab[0] : 0,
			   tab ? tab[(0x10000 >> LOONGGPU_PAGE_SHIFT)] : 0,
			   tab ? tab[(0xfffc000 >> LOONGGPU_PAGE_SHIFT)] : 0,
			   tab ? tab[(0xfff8000 >> LOONGGPU_PAGE_SHIFT)] : 0);
		(void)root;
	}
	/*
	 * The VM_CREATE VA contract, as the clients see it: a client VA v <
	 * va_size is the GPU address va_gpu_base + v.  One line per allocated
	 * GART slice shows the window each live VM got.
	 */
	seq_printf(m, "vm_va: gpu_base 0x%llx size 0x%llx slices %u used 0x%lx\n",
		   (unsigned long long)LOONGGPU_VM_GART_BASE,
		   (unsigned long long)LOONGGPU_VM_GART_SLICE,
		   LOONGGPU_VM_GART_SLICES, adev->vm_gart_used);
	{
		unsigned int slice;

		for (slice = 0; slice < LOONGGPU_VM_GART_SLICES; slice++)
			if (test_bit(slice, &adev->vm_gart_used))
				seq_printf(m,
					   "vm[%u]: va_gpu_base 0x%llx va_size 0x%llx\n",
					   slice,
					   (unsigned long long)
					   (LOONGGPU_VM_GART_BASE +
					    (u64)slice * LOONGGPU_VM_GART_SLICE),
					   (unsigned long long)
					   LOONGGPU_VM_GART_SLICE);
	}
	seq_printf(m, "cpipe hw: wptr %u rptr %u\n",
		   readl(adev->mmio + LOONGGPU_CPIPE_CB_WPTR),
		   readl(adev->mmio + LOONGGPU_CPIPE_CB_RPTR));
	seq_printf(m, "gpipe: ready %d addr 0x%llx wptr %u rptr %u wb 0x%x\n",
		   adev->gpipe.ready, adev->gpipe.gpu_addr, adev->gpipe.wptr,
		   adev->gpipe.rptr, adev->gpipe.wb ? *adev->gpipe.wb : 0);
	seq_printf(m, "cpipe: ready %d addr 0x%llx wptr %u rptr %u wb 0x%x\n",
		   adev->cpipe.ready, adev->cpipe.gpu_addr, adev->cpipe.wptr,
		   adev->cpipe.rptr, adev->cpipe.wb ? *adev->cpipe.wb : 0);
	seq_printf(m, "bpipe: ready %d addr 0x%llx wptr %u rptr %u wb 0x%x\n",
		   adev->bpipe.ready, adev->bpipe.gpu_addr, adev->bpipe.wptr,
		   loonggpu_ring_get_rptr(&adev->bpipe),
		   adev->bpipe.wb ? *adev->bpipe.wb : 0);
	seq_printf(m, "xdma: ready %d addr 0x%llx wptr %u rptr %u wb 0x%x\n",
		   adev->xdma.ready, adev->xdma.gpu_addr, adev->xdma.wptr,
		   loonggpu_ring_get_rptr(&adev->xdma),
		   adev->xdma.wb ? *adev->xdma.wb : 0);
	seq_printf(m, "fence_fallback: gpipe %d cpipe %d\n",
		   atomic_read(&adev->gpipe.fence_fallback_count),
		   atomic_read(&adev->cpipe.fence_fallback_count));

	if (adev->dc_hw) {
		struct loonggpu_dc_hw *hw = adev->dc_hw;
		u32 link = hw->active_link < LOONGGPU_DC_MAX_LINKS ?
			   hw->active_link : 0;

		seq_printf(m, "dc_link: active %u type %u edid %s vbios_links %u\n",
			   link, hw->link_type[link],
			   hw->edid_valid[link] ? "yes" : "no",
			   hw->vbios_links);
		seq_printf(m, "dp: link0 %s dpcd %*ph\n",
			   hw->dp_sink[0] ? "sink" : "none",
			   16, hw->dpcd[0]);

		/*
		 * Per-link CRTC state: the registers a modeset programs, read
		 * back live.  This is the userspace proof that the pipe changed
		 * state, without a camera: ENABLE must be 1 after a modeset,
		 * overflow must be 0, and panelcfg carries the ClockPol bit in
		 * bit 9.  The DC index is mapped by connector type (manual 27.3:
		 * DC0 = eDP, DC1 = HDMI/DP), exactly like the backend.
		 */
		if (hw->regs && hw->mmio) {
			u32 pclk = loonggpu_dc_read32(hw,
					hw->regs->global.pixelclk_sel);
			u32 i;

			for (i = 0; i < hw->links && i < LOONGGPU_DC_MAX_LINKS;
			     i++) {
				const struct loonggpu_dc_crtc_regs *crtc;
				u32 dc = loonggpu_dc_crtc_index(hw->link_type,
								i);
				u32 cfg, panel;

				crtc = &hw->regs->crtc[dc];
				cfg = loonggpu_dc_read32(hw, crtc->cfg);
				panel = loonggpu_dc_read32(hw, crtc->panelcfg);

				seq_printf(m,
					   "dc_crtc: link %u dc%u type %u cfg 0x%08x enable %u overflow %u panelcfg 0x%08x clockpol %u pclk_sel 0x%08x pos 0x%08x vsync %u\n",
					   i, dc, hw->link_type[i], cfg,
					   !!(cfg & LOONGGPU_CRTC_CFG_ENABLE),
					   !!(cfg & LOONGGPU_CRTC_CFG_OVERFLOW),
					   panel,
					   !!(panel &
					      LOONGGPU_CRTC_PANCFG_CLKPOL),
					   pclk,
					   /*
					    * The live scan position and the frame
					    * counter are the only objective
					    * evidence that the timing generator
					    * is producing a raster: a pipe that is
					    * "enabled" but frozen shows a constant
					    * position and a frozen counter.
					    */
					   loonggpu_dc_read32(hw, crtc->display_pos),
					   loonggpu_dc_read32(hw, crtc->vsync_counter));
			}

			/*
			 * intr0 (0x7C) is status[15:0] + enable[31:16].  Logging it raw is what
			 * separates "the vsync source never raised" (status bit stays 0)
			 * from "raised but masked/not delivered" (status bit set while the
			 * handler count does not move), and it shows whether the enable bit
			 * we armed is still there.
			 */
			seq_printf(m,
				   "dc_global: general_ctrl 0x90 0x%08x pixelclk_sel 0xE4 0x%08x (dc0 %s, dc1 %s) intr0 0x7C 0x%08x intr1 0xDC 0x%08x intr_en0 0xE0 0x%08x\n",
				   loonggpu_dc_read32(hw,
						hw->regs->global.general_ctrl),
				   pclk,
				   (pclk & BIT(0)) ? "HDMI_phy" : "edp_phy",
				   (pclk & BIT(1)) ? "HDMI_phy" : "dp_phy1",
				   loonggpu_dc_read32(hw, hw->regs->global.intr),
				   loonggpu_dc_read32(hw, hw->regs->global.intr_1),
				   loonggpu_dc_read32(hw, hw->regs->global.intr_en));

			/*
			 * Per-DC Vsync counter (0xD8, DC1 copy at 0x4D8): a free
			 * running counter clocked by the pixel clock.  Read it
			 * twice after a modeset - if it advances, the pipe is
			 * actually scanning, which is the objective proof that
			 * the PHY pixel clock is running (no camera needed).
			 * Read-only, no writes.
			 */
			seq_printf(m,
				   "dc_vsync: dc0 counter 0x%08x dc1 counter 0x%08x\n",
				   loonggpu_dc_read32(hw,
					hw->regs->crtc[0].vsync_counter),
				   loonggpu_dc_read32(hw,
					hw->regs->crtc[1].vsync_counter));

			/*
			 * Plane/cursor read-back and the interrupt/vblank counters
			 * live in the KMS layer (the objects are private to
			 * loonggpu_display.c), so it adds its own read-only lines:
			 * dc_irq, one dc_plane and one dc_vblank line per link.
			 */
			loonggpu_display_debugfs_state(adev, m);
		}
	} else {
		seq_puts(m, "dp: no display controller\n");
	}

	seq_printf(m, "dc: %s links %u ddc %s\n",
		   adev->dc_hw && adev->dc_hw->ops ?
			adev->dc_hw->ops->name : "none",
		   adev->dc_hw ? adev->dc_hw->links : 0,
		   adev->dc_hw &&
		   (adev->dc_hw->ddc[0] || adev->dc_hw->ddc[1]) ? "yes" :
								 "no");

	return 0;
}

static int loonggpu_state_show(struct seq_file *m, void *unused)
{
	struct loonggpu_device *adev = m->private;
	int cookie;
	int ret;

	ret = loonggpu_debugfs_enter(adev, &cookie);
	if (ret)
		return ret;
	ret = loonggpu_state_show_access(m, unused);
	loonggpu_debugfs_exit(adev, cookie);
	return ret;
}

static int loonggpu_state_open(struct inode *inode, struct file *file)
{
	return single_open(file, loonggpu_state_show, inode->i_private);
}

static const struct file_operations loonggpu_state_fops = {
	.owner = THIS_MODULE,
	.open = loonggpu_state_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
};

/*
 * Raw VBIOS image: the only way to get the firmware blob off this machine, as
 * userspace cannot reach the BAR (no /dev/mem window, resource2 mmap refused)
 * while the driver already ioremaps vram_base + vram_size - 0x100000.
 *
 * Each protected read maps only the window it copies and unmaps it before
 * leaving the device access section.
 */
static ssize_t loonggpu_vbios_read_access(struct file *file, char __user *buf,
				   size_t len, loff_t *ppos)
{
	struct loonggpu_device *adev = file->private_data;
	struct loonggpu_dc_hw *hw;
	size_t copied = 0, chunk;
	void *tmp;
	int ret;

	if (!adev || !adev->dc_hw)
		return -ENODEV;
	hw = adev->dc_hw;

	if (*ppos < 0 || *ppos >= LOONGGPU_VBIOS_SIZE)
		return 0;	/* end of the image */
	if (len > LOONGGPU_VBIOS_SIZE - *ppos)
		len = LOONGGPU_VBIOS_SIZE - *ppos;
	chunk = min_t(size_t, len, 64 * 1024);

	tmp = kmalloc(chunk, GFP_KERNEL);
	if (!tmp)
		return -ENOMEM;

	ret = loonggpu_dc_vbios_read_image(hw, *ppos, tmp, chunk, &copied);
	if (ret) {
		kfree(tmp);
		return ret;
	}

	if (!copied) {
		kfree(tmp);
		return 0;
	}
	if (copy_to_user(buf, tmp, copied)) {
		ret = -EFAULT;
	} else {
		*ppos += copied;
		ret = copied;
	}

	kfree(tmp);
	return ret;
}

static ssize_t loonggpu_vbios_read(struct file *file, char __user *buf,
				   size_t len, loff_t *ppos)
{
	struct loonggpu_device *adev = file->private_data;
	int cookie;
	ssize_t ret;

	ret = loonggpu_debugfs_enter(adev, &cookie);
	if (ret)
		return ret;
	ret = loonggpu_vbios_read_access(file, buf, len, ppos);
	loonggpu_debugfs_exit(adev, cookie);
	return ret;
}

/*
 * bo_dump: read one client VA's memory from the kernel.
 *
 * The two sides of a silent draw can disagree: userspace reads its mapping and
 * reports nothing while the engine wrote the page all along.  Resolving the VA
 * through the same page tables the engine uses and reading the buffer here
 * separates "the engine did not write" from "the client cannot see what it
 * wrote", which no userspace-only measurement can do.
 *
 * Write "<va>" or "<va> <dwords>" (decimal or 0x-prefixed).
 */
static ssize_t loonggpu_bo_dump_write_access(struct file *file,
				      const char __user *ubuf, size_t len,
				      loff_t *ppos)
{
	struct loonggpu_device *adev = file->f_inode->i_private;
	struct loonggpu_vm *vm = NULL;
	unsigned long flags;
	char buf[64];
	u64 va = 0, dwords = 16;
	int ret = 0, i;

	if (len == 0 || len >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, len))
		return -EFAULT;
	buf[len] = '\0';

	{
		/*
		 * kstrtoull takes the 0x prefix but wants the whole string to be the
		 * number, so the line is split into tokens here: "<va> [dwords]".
		 */
		char *p = buf;
		u64 parsed = 0;
		char *tok = p;

		while (*p && *p != ' ' && *p != '\t' && *p != '\n')
			p++;
		if (*p)
			*p++ = '\0';
		if (kstrtoull(tok, 0, &parsed))
			return -EINVAL;
		va = parsed;

		while (*p == ' ' || *p == '\t')
			p++;
		if (*p && *p != '\n') {
			tok = p;
			while (*p && *p != ' ' && *p != '\t' && *p != '\n')
				p++;
			*p = '\0';
			if (kstrtoull(tok, 0, &parsed) == 0)
				dwords = parsed;
		}
	}
	if (dwords == 0 || dwords > 64)
		dwords = 16;

	spin_lock_irqsave(&adev->vmid_lock, flags);
	for (i = 1; i < LOONGGPU_NUM_VMID; i++) {
		struct loonggpu_vm *v = adev->vmid_vm[i];

		if (v && !v->gart_identity && !v->banned) {
			vm = v;
			drm_gpuvm_get(&vm->gpuvm);
			break;
		}
	}
	spin_unlock_irqrestore(&adev->vmid_lock, flags);

	if (!vm) {
		dev_info(adev->drm.dev, "bo_dump: no client VM is open\n");
		return -ENODEV;
	}

	down_read(&vm->lock);
	{
		u64 bo_offset = 0;
		struct loonggpu_bo *bo = loonggpu_vm_va_bo(vm, va, &bo_offset);
		struct iosys_map map;
		u32 words[64];
		u32 nonzero = 0;

		if (!bo) {
			dev_info(adev->drm.dev,
				 "bo_dump: va 0x%llx has no buffer\n",
				 (unsigned long long)va);
			ret = -ENOENT;
			goto out_vm;
		}

		if (bo_offset > bo->size || sizeof(u32) > bo->size - bo_offset) {
			ret = -EINVAL;
			goto out_vm;
		}
		dwords = min_t(u64, dwords, (bo->size - bo_offset) / sizeof(u32));
		if (!dma_resv_trylock(bo->tbo.base.resv)) {
			ret = -EBUSY;
			goto out_vm;
		}
		ret = loonggpu_gem_vmap(&bo->tbo.base, &map);
		if (ret) {
			dev_info(adev->drm.dev,
				 "bo_dump: va 0x%llx buffer cannot be mapped (%d)\n",
				 (unsigned long long)va, ret);
			dma_resv_unlock(bo->tbo.base.resv);
			goto out_vm;
		}
		loonggpu_bo_dma_sync(bo, DMA_FROM_DEVICE);

		iosys_map_memcpy_from(words, &map, bo_offset, dwords * sizeof(*words));
		for (i = 0; i < dwords; i++)
			nonzero += words[i] != 0;
		dev_info(adev->drm.dev,
			 "bo_dump: va 0x%llx off 0x%llx phys 0x%llx dwords %llu nonzero %u\n",
			 (unsigned long long)va,
			 (unsigned long long)bo_offset,
			 (unsigned long long)(bo->tbo.resource ?
				bo->tbo.resource->start << PAGE_SHIFT : 0),
			 (unsigned long long)dwords, nonzero);
		for (i = 0; i < dwords; i++)
			dev_info(adev->drm.dev, "bo_dump: %04x: %08x\n", i, words[i]);
		loonggpu_gem_vunmap(&bo->tbo.base, &map);
		dma_resv_unlock(bo->tbo.base.resv);
	}

out_vm:
	up_read(&vm->lock);
	drm_gpuvm_put(&vm->gpuvm);

	return ret ? ret : len;
}

static ssize_t loonggpu_bo_dump_write(struct file *file,
				      const char __user *ubuf, size_t len,
				      loff_t *ppos)
{
	struct loonggpu_device *adev = file->f_inode->i_private;
	int cookie;
	ssize_t ret;

	ret = loonggpu_debugfs_enter(adev, &cookie);
	if (ret)
		return ret;
	ret = loonggpu_bo_dump_write_access(file, ubuf, len, ppos);
	loonggpu_debugfs_exit(adev, cookie);
	return ret;
}

static const struct file_operations loonggpu_bo_dump_fops = {
	.owner = THIS_MODULE,
	.write = loonggpu_bo_dump_write,
	.llseek = noop_llseek,
};

/* Host-only exception to the reset/PM gate, usable while wedged. */
static int loonggpu_retirement_show(struct seq_file *m, void *unused)
{
	struct loonggpu_device *adev = m->private;
	int cookie;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (!drm_dev_enter(&adev->drm, &cookie))
		return -ENODEV;
	seq_printf(m, "device_health %u\n", loonggpu_reset_health(adev));
	if (loonggpu_native_compute_configured(adev)) {
		int state = atomic_read(&adev->mq_slot_state);

		seq_printf(m, "mq_creating %u mq_live %u mq_retiring %u mq_retained %u mq_faulted %u\n",
			   state == LOONGGPU_MQ_SLOT_CREATING, state == LOONGGPU_MQ_SLOT_LIVE,
			   state == LOONGGPU_MQ_SLOT_RETIRING, state == LOONGGPU_MQ_SLOT_RETAINED,
			   READ_ONCE(adev->mq_faulted));
		seq_printf(m, "mq_unfinished_jobs %d\n", atomic_read(&adev->mq_unfinished_jobs));
		seq_printf(m, "mq_queued_jobs_present %u\n", loonggpu_native_jobs_queued(adev));
	}
	loonggpu_vm_dump_retirement(adev, m);
	drm_dev_exit(cookie);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(loonggpu_retirement);

static int loonggpu_pt_show_access(struct seq_file *m, void *unused)
{
	struct loonggpu_device *adev = m->private;

	seq_printf(m, "page_size: %u levels: %u vmid_count: %u\n",
		   (u32)adev->gpu_page_size, (u32)LOONGGPU_LEVELS,
		   (u32)LOONGGPU_NUM_VMID);
	loonggpu_vm_dump_page_tables(adev, m);

	return 0;
}

static int loonggpu_pt_show(struct seq_file *m, void *unused)
{
	struct loonggpu_device *adev = m->private;
	int cookie;
	int ret;

	ret = loonggpu_debugfs_enter(adev, &cookie);
	if (ret)
		return ret;
	ret = loonggpu_pt_show_access(m, unused);
	loonggpu_debugfs_exit(adev, cookie);
	return ret;
}

static int loonggpu_pt_open(struct inode *inode, struct file *file)
{
	return single_open(file, loonggpu_pt_show, inode->i_private);
}

static const struct file_operations loonggpu_pt_fops = {
	.owner = THIS_MODULE,
	.open = loonggpu_pt_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
};

static int loonggpu_vbios_open(struct inode *inode, struct file *file)
{
	file->private_data = inode->i_private;
	return 0;
}

static const struct file_operations loonggpu_vbios_fops = {
	.owner = THIS_MODULE,
	.open = loonggpu_vbios_open,
	.read = loonggpu_vbios_read,
	.llseek = default_llseek,
};


/*
 * A copy of a primary plane's source window, plus its geometry. "scanout" is
 * the raw window with the framebuffer pitch; "scanout_info" describes it.
 * These software snapshots do not prove what the panel displays. Read them
 * with modesetting idle; separate opens can observe different KMS states.
 */
static int loonggpu_scanout_info_show_access(struct seq_file *m, void *unused)
{
	struct loonggpu_device *adev = m->private;
	u32 width = 0, height = 0, pitch = 0, format = 0;
	u64 addr = 0;
	int ret;

	ret = loonggpu_display_scanout_geometry(adev, &width, &height, &pitch,
						&addr, &format);
	if (ret)
		return ret;

	seq_printf(m, "width %u\nheight %u\npitch %u\nformat 0x%08x\naddr 0x%llx\n",
		   width, height, pitch, format, (unsigned long long)addr);
	return 0;
}

static int loonggpu_scanout_info_show(struct seq_file *m, void *unused)
{
	struct loonggpu_device *adev = m->private;
	int cookie;
	int ret;

	ret = loonggpu_debugfs_enter(adev, &cookie);
	if (ret)
		return ret;
	ret = loonggpu_scanout_info_show_access(m, unused);
	loonggpu_debugfs_exit(adev, cookie);
	return ret;
}
DEFINE_SHOW_ATTRIBUTE(loonggpu_scanout_info);

struct loonggpu_scanout_dump {
	void *pixels;
	size_t size;
};

static int loonggpu_scanout_open_access(struct inode *inode, struct file *file)
{
	struct loonggpu_device *adev = inode->i_private;
	struct loonggpu_scanout_dump *dump;
	u32 width = 0, height = 0, pitch = 0, format = 0;
	u64 addr = 0;
	int ret;

	ret = loonggpu_display_scanout_geometry(adev, &width, &height, &pitch,
						&addr, &format);
	if (ret)
		return ret;

	dump = kzalloc(sizeof(*dump), GFP_KERNEL);
	if (!dump)
		return -ENOMEM;

	dump->size = (size_t)pitch * height;
	dump->pixels = vmalloc(dump->size);
	if (!dump->pixels) {
		kfree(dump);
		return -ENOMEM;
	}

	ret = loonggpu_display_scanout_copy(adev, dump->pixels, dump->size,
					    &dump->size);
	if (ret) {
		vfree(dump->pixels);
		kfree(dump);
		return ret;
	}

	file->private_data = dump;
	return 0;
}

static int loonggpu_scanout_open(struct inode *inode, struct file *file)
{
	struct loonggpu_device *adev = inode->i_private;
	int cookie;
	int ret;

	ret = loonggpu_debugfs_enter(adev, &cookie);
	if (ret)
		return ret;
	ret = loonggpu_scanout_open_access(inode, file);
	loonggpu_debugfs_exit(adev, cookie);
	return ret;
}

static ssize_t loonggpu_scanout_read(struct file *file, char __user *buf,
				     size_t count, loff_t *ppos)
{
	struct loonggpu_scanout_dump *dump = file->private_data;

	return simple_read_from_buffer(buf, count, ppos, dump->pixels,
				       dump->size);
}

static int loonggpu_scanout_release(struct inode *inode, struct file *file)
{
	struct loonggpu_scanout_dump *dump = file->private_data;

	if (dump) {
		vfree(dump->pixels);
		kfree(dump);
	}
	return 0;
}

static const struct file_operations loonggpu_scanout_fops = {
	.owner = THIS_MODULE,
	.open = loonggpu_scanout_open,
	.read = loonggpu_scanout_read,
	.llseek = default_llseek,
	.release = loonggpu_scanout_release,
};


/*
 * Raw VRAM, at a window chosen by module parameters.
 *
 * The display controller fetches from a physical address the firmware
 * programmed, and the only way to tell "the pipe is not scanning" from "the
 * pipe scans memory that CPU writes never reached" is to read that memory back
 * from the device side.  vram_dump_kb picks the start (relative to the VRAM
 * base the driver decoded) and vram_dump_len_kb the window, so
 * "cat vram > file" captures exactly the bytes a comparison needs.
 */
static u32 loonggpu_vram_dump_kb;
module_param_named(vram_dump_kb, loonggpu_vram_dump_kb, uint, 0644);
MODULE_PARM_DESC(vram_dump_kb,
		 "debugfs vram: start offset in KiB from the VRAM base");

static u32 loonggpu_vram_dump_len_kb = 1024;
module_param_named(vram_dump_len_kb, loonggpu_vram_dump_len_kb, uint, 0644);
MODULE_PARM_DESC(vram_dump_len_kb, "debugfs vram: window size in KiB");

static int loonggpu_vram_dump_open(struct inode *inode, struct file *file)
{
	file->private_data = inode->i_private;
	return 0;
}

static ssize_t loonggpu_vram_dump_read_access(struct file *file, char __user *buf,
				       size_t count, loff_t *ppos)
{
	struct loonggpu_device *adev = file->private_data;
	size_t window = (size_t)loonggpu_vram_dump_len_kb << 10;
	size_t len;
	void __iomem *map;
	char *tmp;
	int ret;

	if (!adev || !adev->vram_base || !window)
		return -ENODEV;
	if (*ppos >= window)
		return 0;

	len = min_t(size_t, count, window - (size_t)*ppos);
	map = memremap(adev->vram_base + ((u64)loonggpu_vram_dump_kb << 10),
		       window, MEMREMAP_WC);
	if (!map)
		return -ENOMEM;

	tmp = vmalloc(len);
	if (!tmp) {
		memunmap(map);
		return -ENOMEM;
	}
	memcpy_fromio(tmp, (u8 __iomem *)map + *ppos, len);
	memunmap(map);

	ret = copy_to_user(buf, tmp, len);
	vfree(tmp);
	if (ret)
		return -EFAULT;

	*ppos += len;
	return len;
}

static ssize_t loonggpu_vram_dump_read(struct file *file, char __user *buf,
				       size_t count, loff_t *ppos)
{
	struct loonggpu_device *adev = file->private_data;
	int cookie;
	ssize_t ret;

	ret = loonggpu_debugfs_enter(adev, &cookie);
	if (ret)
		return ret;
	ret = loonggpu_vram_dump_read_access(file, buf, count, ppos);
	loonggpu_debugfs_exit(adev, cookie);
	return ret;
}


static ssize_t loonggpu_vram_dump_write_access(struct file *file,
					const char __user *buf,
					size_t count, loff_t *ppos)
{
	struct loonggpu_device *adev = file->private_data;
	size_t window = (size_t)loonggpu_vram_dump_len_kb << 10;
	size_t len;
	void __iomem *map;
	char *tmp;

	if (!adev || !adev->vram_base || !window)
		return -ENODEV;
	if (*ppos >= window)
		return -ENOSPC;
	if (!count)
		return 0;

	len = min_t(size_t, count, window - (size_t)*ppos);
	map = memremap(adev->vram_base + ((u64)loonggpu_vram_dump_kb << 10),
		       window, MEMREMAP_WC);
	if (!map)
		return -ENOMEM;

	tmp = memdup_user(buf, len);
	if (IS_ERR(tmp)) {
		memunmap(map);
		return PTR_ERR(tmp);
	}
	memcpy_toio((u8 __iomem *)map + *ppos, tmp, len);
	memunmap(map);
	kfree(tmp);

	*ppos += len;
	return len;
}

static ssize_t loonggpu_vram_dump_write(struct file *file,
					const char __user *buf,
					size_t count, loff_t *ppos)
{
	struct loonggpu_device *adev = file->private_data;
	int cookie;
	ssize_t ret;

	ret = loonggpu_debugfs_enter(adev, &cookie);
	if (ret)
		return ret;
	ret = loonggpu_vram_dump_write_access(file, buf, count, ppos);
	loonggpu_debugfs_exit(adev, cookie);
	return ret;
}

static const struct file_operations loonggpu_vram_dump_fops = {
	.owner = THIS_MODULE,
	.open = loonggpu_vram_dump_open,
	.read = loonggpu_vram_dump_read,
	.write = loonggpu_vram_dump_write,
	.llseek = default_llseek,
};

/* Use the same sole-owner recovery as TDR, without manufacturing a bad IB.
 * Do not take debugfs_enter's reset reader: recover acquires the writer after
 * stopping dispatch. The DRM guard instead keeps removal out until it returns.
 */
static ssize_t loonggpu_recover_write(struct file *file,
				     const char __user *buf,
				     size_t count, loff_t *ppos)
{
	struct loonggpu_device *adev = file->private_data;
	bool recover;
	int cookie, ret;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (!count)
		return 0;
	ret = kstrtobool_from_user(buf, count, &recover);
	if (ret)
		return ret;
	if (!recover)
		return -EINVAL;
	if (!drm_dev_enter(&adev->drm, &cookie))
		return -ENODEV;
	if (!loonggpu_reset_begin(adev))
		ret = -EBUSY;
	else
		ret = loonggpu_reset_recover(adev, NULL, -ECANCELED);
	drm_dev_exit(cookie);
	if (ret)
		return ret;
	return count;
}

static const struct file_operations loonggpu_recover_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.write = loonggpu_recover_write,
};

int loonggpu_debugfs_init(struct loonggpu_device *adev)
{
	struct dentry *dir;

	dir = debugfs_create_dir("loonggpu", adev->drm.debugfs_root);
	if (IS_ERR_OR_NULL(dir))
		return 0;	/* debugfs is optional; not a probe failure */

	debugfs_create_file("faults", 0400, dir, adev, &loonggpu_faults_fops);
	debugfs_create_file("state", 0444, dir, adev, &loonggpu_state_fops);
	debugfs_create_file("recover", 0200, dir, adev, &loonggpu_recover_fops);
	debugfs_create_file("retirement", 0400, dir, adev, &loonggpu_retirement_fops);
	/*
	 * The page tables each live VM has installed: the ranges the bind ledger
	 * records, the PTE the bind path says should be there and the PTE the leaf
	 * table actually holds.  A disagreement here is invisible from userspace
	 * and is the first thing to rule out when the engine stops fetching.
	 */
	debugfs_create_file("pt", 0444, dir, adev, &loonggpu_pt_fops);
	/*
	 * Read a client VA the way the engine sees it: separates a silent engine from
	 * a client that cannot see what the engine wrote.
	 */
	debugfs_create_file("bo_dump", 0200, dir, adev, &loonggpu_bo_dump_fops);
	/*
	 * 256 KiB of firmware image; read-only and only when opened, so it costs
	 * nothing until someone dumps it with
	 * "cat /sys/kernel/debug/dri/<minor>/loonggpu/vbios > vbios.bin".
	 */
	debugfs_create_file("vbios", 0444, dir, adev, &loonggpu_vbios_fops);
	/*
	 * What the display is being fed: the raw surface the primary plane points
	 * at, and the geometry needed to interpret it.  This is how a screenshot of
	 * the console is taken without a capture device.
	 */
	debugfs_create_file("scanout", 0444, dir, adev, &loonggpu_scanout_fops);
	debugfs_create_file("scanout_info", 0444, dir, adev,
			    &loonggpu_scanout_info_fops);
	/*
	 * The bytes the display controller fetches, read back from the device
	 * side: what the DC sees at a physical address versus what the CPU wrote
	 * there is exactly the question a dark panel with a running raster leaves
	 * open.
	 */
	debugfs_create_file("vram", 0644, dir, adev,
			    &loonggpu_vram_dump_fops);

	/*
	 * The directory lives under the DRM debugfs root, which the DRM core
	 * removes recursively when the device is torn down.  Removing it again
	 * from a drmm action raced that teardown and crashed in debugfs (the
	 * parent dentry was already gone), so the core's removal is the only
	 * removal.
	 */
	return 0;
}

/* Shared host facts: disagreement is a build failure, not a new encoding. */
_Static_assert(LOONGGPU_GPIPE_CB_WPTR == LOONGGPU_SPEC_RING_GPIPE_CB_WPTR,
	       "RING_GPIPE_CB_WPTR source agreement");
_Static_assert(LOONGGPU_GPIPE_CB_RPTR == LOONGGPU_SPEC_RING_GPIPE_CB_RPTR,
	       "RING_GPIPE_CB_RPTR source agreement");
_Static_assert(LOONGGPU_CPIPE_CB_WPTR == LOONGGPU_SPEC_RING_CPIPE_CB_WPTR,
	       "RING_CPIPE_CB_WPTR source agreement");
_Static_assert(LOONGGPU_CPIPE_CB_RPTR == LOONGGPU_SPEC_RING_CPIPE_CB_RPTR,
	       "RING_CPIPE_CB_RPTR source agreement");
