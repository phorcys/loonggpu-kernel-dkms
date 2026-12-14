/* SPDX-License-Identifier: MIT */
/*
 * Display-controller hardware layer.
 *
 * The DC is PCI function 1 of the same device (0014:7a46).  It has its own
 * BAR. A generation-specific backend supplies register offsets and hardware
 * operations; KMS objects use this interface instead of acquiring PCI resources.
 */
#ifndef _LOONGGPU_DC_HW_H_
#define _LOONGGPU_DC_HW_H_

#include <linux/backlight.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <drm/drm_modes.h>
#include <linux/pci.h>
#include <linux/types.h>

#include "loonggpu_dc_reg.h"
#include "loonggpu_dc_dp.h"

struct loonggpu_device;
struct loonggpu_dc_hw;
struct loonggpu_dc_i2c;

/*
 * Optional synchronous notification, immediately before a live bank request.
 * The backend does not retain this pointer; KMS owns event/IRQ lifetime.
 */
struct loonggpu_dc_flip_notify {
	void (*arm)(void *data, u32 bank);
	void *data;
};

extern const struct loonggpu_dc_backend_ops loonggpu_dc_lg200_ops;
int lg200_dc_link_supplier(struct pci_dev *gpu);
int lg200_dc_acquire(struct loonggpu_device *adev, struct loonggpu_dc_hw *hw);
void lg200_dc_release(struct loonggpu_dc_hw *hw);

/* Which display controller generation this kernel speaks to. */
enum loonggpu_dc_generation {
	LOONGGPU_DC_LG200 = 1,
	LOONGGPU_DC_LG210,
};

/*
 * The register layer is per generation (design decision D9): the KMS objects
 * call these operations, and the generation backend owns the offsets.  The
 * operations are the minimum a display pipe needs; a generation that has not
 * been decoded yet returns -EOPNOTSUPP instead of inventing writes.
 */
struct loonggpu_dc_backend_ops {
	const char *name;
	enum loonggpu_dc_generation generation;
	int (*link_supplier)(struct pci_dev *gpu);
	int (*acquire)(struct loonggpu_device *adev, struct loonggpu_dc_hw *hw);
	void (*release)(struct loonggpu_dc_hw *hw);
	u32 (*crtc_index)(struct loonggpu_dc_hw *hw, u32 link);
	void (*irq_sync)(struct loonggpu_dc_hw *hw);
	void (*irq_quiesce)(struct loonggpu_dc_hw *hw);
	int (*irq_install)(struct loonggpu_dc_hw *hw, irq_handler_t handler, void *data);
	void (*irq_remove)(struct loonggpu_dc_hw *hw, void *data);
	bool (*irq_ack)(struct loonggpu_dc_hw *hw, u32 *vblank_links, bool *hpd);
	bool (*hpd_supported)(struct loonggpu_dc_hw *hw, u32 link);
	void (*hpd_set)(struct loonggpu_dc_hw *hw, bool enable);
	void (*vblank_set)(struct loonggpu_dc_hw *hw, u32 link, bool enable, bool trace);
	bool (*scanout_position)(struct loonggpu_dc_hw *hw, u32 link,
				 int *vpos, int *hpos, ktime_t *stime, ktime_t *etime,
				 const struct drm_display_mode *mode);
	u32 (*vblank_counter)(struct loonggpu_dc_hw *hw, u32 link);
	u32 max_vblank_count;
	int (*init)(struct loonggpu_dc_hw *hw);
	void (*fini)(struct loonggpu_dc_hw *hw);
	/* Source capabilities only: no register access or sink transactions. */
	enum drm_mode_status (*mode_valid)(struct loonggpu_dc_hw *hw, u32 link,
					   const struct drm_display_mode *mode);
	/* Raster gate, separate from native output transport/startup checking. */
	int (*crtc_enable)(struct loonggpu_dc_hw *hw, u32 link, bool enable);
	int (*link_enable)(struct loonggpu_dc_hw *hw, u32 link, bool enable);
	int (*crtc_mode_set)(struct loonggpu_dc_hw *hw, u32 link,
			     const struct drm_display_mode *mode, u32 format);
	/* KMS supplies the validated physical scanout address and linear layout. */
	int (*plane_update)(struct loonggpu_dc_hw *hw, u32 link, u64 fb_addr,
			    u32 pitch, u32 format,
			    const struct loonggpu_dc_flip_notify *notify);
	/* IRQ-safe read of the active bank; no writes or waits. */
	bool (*plane_bank_active)(struct loonggpu_dc_hw *hw, u32 link, u32 bank);
	/* Clear a completed bank request after FB_NUMBER has latched. */
	void (*plane_bank_clear_switch)(struct loonggpu_dc_hw *hw, u32 link);
	/*
	 * Stop the pipe from scanning: clear the CRTC enable bit, blank the panel
	 * output and zero the framebuffer address/stride/origin registers.  A
	 * plane can be disabled while its CRTC keeps running (DRM allows it and
	 * unpins the old BO afterwards), so this is the hook that stops the DC
	 * fetching a buffer that is about to be freed.
	 */
	int (*plane_disable)(struct loonggpu_dc_hw *hw, u32 link);
	/* Restore DDC routing/controller before reopening EDID transfers. */
	int (*ddc_resume)(struct loonggpu_dc_hw *hw, u32 link);
	struct i2c_adapter *(*get_ddc)(struct loonggpu_dc_hw *hw, u32 link);
	void (*cursor_move)(struct loonggpu_dc_hw *hw, u32 link, int x, int y);
	int (*cursor_update)(struct loonggpu_dc_hw *hw, u32 link, u64 fb_addr,
			     int x, int y, bool enable);
};

enum loonggpu_dc_link_type {
	LOONGGPU_DC_LINK_NONE = 0,
	LOONGGPU_DC_LINK_HDMI,
	LOONGGPU_DC_LINK_DP,
	LOONGGPU_DC_LINK_EDP,
};

struct loonggpu_dc_hw {
	struct pci_dev *pdev;
	void __iomem *mmio;
	void __iomem *io_base;	/* PCH chip-config window (HDMI PHY CR access) */
	resource_size_t mmio_len;
	const struct loonggpu_dc_backend_ops *ops;
	const struct loonggpu_dc_regs *regs;
	u32 links;
	u32 active_link;
	u32 vbios_links;
	struct loonggpu_dc_aux aux[LOONGGPU_DC_MAX_LINKS];
	/* Firmware timing snapshot; reuse also requires a live, locked eDP link. */
	struct {
		bool valid;
		u32 hdisplay;
		u32 hsync;
		u32 vdisplay;
		u32 vsync;
		u32 paneltim;
		/*
		 * Also part of the firmware's timing: ditherConfig (0x40) and
		 * SyncDeviation (0x5c).  Clearing either on this panel blacks the
		 * picture (hardware, 2026-11-13), so they are recorded next to the
		 * rest of the boot timing and never re-written by a mode set.
		 */
		u32 ditcfg;
		u32 syncdev;
	} boot_timing[LOONGGPU_DC_MAX_LINKS];
	/* Source snapshot for firmware-link preference and conservative reuse. */
	struct {
		bool valid;
		u32 link_cfg0;
		u32 link_cfg1;
		u32 link_cfg4;
		u32 phy_cfg0;
		u32 phy_cfg12;
	} boot_link[LOONGGPU_DC_MAX_LINKS];

	/* The boot framebuffer was evicted, so its address must not be restored. */
	bool boot_fb_evicted;

	u8 link_type[LOONGGPU_DC_MAX_LINKS];
	/* Panel bus flags from the EDID path: they decide pixel-clock and DE
	 * polarity (DRM_BUS_FLAG_*), instead of a vendor default.
	 */
	u32 bus_flags[LOONGGPU_DC_MAX_LINKS];
	bool edid_valid[LOONGGPU_DC_MAX_LINKS];
	u8 edid[LOONGGPU_DC_MAX_LINKS][256];
	u64 vram_base;
	u64 vram_size;
	struct loonggpu_dc_i2c *ddc[LOONGGPU_DC_MAX_LINKS];
	int irq;
	bool irq_vectors;
	bool irq_installed;
	spinlock_t irq_lock; /* shared display register RMW, never across DRM calls */
	struct mutex aux_lock[LOONGGPU_DC_MAX_LINKS];
	/* Physical AUX block state, protected by the corresponding aux_lock. */
	bool aux_suspended[LOONGGPU_DC_MAX_LINKS];
	struct mutex pll_lock;	/* serialises the HDMI PHY CR sequence */
	struct backlight_device *backlight[LOONGGPU_DC_MAX_LINKS];
	bool dp_sink[LOONGGPU_DC_MAX_LINKS];
	u8 dpcd[LOONGGPU_DC_MAX_LINKS][16];
};

int loonggpu_dc_hw_init(struct loonggpu_device *adev);
void loonggpu_dc_hw_fini(struct loonggpu_device *adev);
void loonggpu_dc_ddc_suspend(struct loonggpu_dc_hw *hw);
int loonggpu_dc_ddc_resume(struct loonggpu_dc_hw *hw);

/*
 * Manual 27.3 fixes the two DP transports at their own blocks - EDP at 0x2000
 * (PHY0 at 0x4000) and DP at 0x2400 (PHY1 at 0x4400) - and the register table
 * pairs each with its PHY.  The VBIOS link number is not that index: a board can
 * enumerate the panel on any link, so every DP/PHY access goes through this
 * mapping instead of using the link number directly.  HDMI has no DP block and
 * never reaches these paths.
 */
static inline u32 loonggpu_dc_dp_index(const struct loonggpu_dc_hw *hw, u32 link)
{
	if (hw && link < LOONGGPU_DC_MAX_LINKS &&
	    hw->link_type[link] == LOONGGPU_DC_LINK_DP)
		return 1;
	return 0;
}

static inline u32 loonggpu_dc_read32(struct loonggpu_dc_hw *hw, u32 reg)
{
	return readl(hw->mmio + reg);
}

static inline void loonggpu_dc_write32(struct loonggpu_dc_hw *hw, u32 reg,
				       u32 val)
{
	writel(val, hw->mmio + reg);
}

void loonggpu_dc_irq_quiesce(struct loonggpu_dc_hw *hw);

/* Hardware programming entries; they dispatch to the generation backend. */
int loonggpu_dc_crtc_enable(struct loonggpu_dc_hw *hw, u32 link, bool enable);
int loonggpu_dc_crtc_mode_set(struct loonggpu_dc_hw *hw, u32 link,
			      const struct drm_display_mode *mode, u32 format);
int loonggpu_dc_plane_update(struct loonggpu_dc_hw *hw, u32 link, u64 fb_addr,
			     u32 pitch, u32 format);
int loonggpu_dc_cursor_update(struct loonggpu_dc_hw *hw, u32 link, u64 fb_addr, int x,
			      int y, bool enable);

/*
 * Claim the display PCI function so the core maps its interrupt line; without
 * this request_irq() on the DC IRQ fails with -EINVAL (kms-audit-2 P1-4).
 */
int loonggpu_dc_pci_driver_register(void);
void loonggpu_dc_pci_driver_unregister(void);

#endif /* _LOONGGPU_DC_HW_H_ */
