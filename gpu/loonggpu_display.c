// SPDX-License-Identifier: MIT
/*
 * Atomic KMS for LG200. Each firmware link owns a connector, encoder, CRTC,
 * primary plane and cursor. HDMI and DP share DC1 and cannot run concurrently.
 * Primary scanout is fullscreen, unscaled, linear RGB565/XRGB8888/ARGB8888;
 * the cursor is a fixed 64x64 ARGB8888 image (vendor register convention).
 *
 * Hardware vblank is enabled independently of HDMI HPD. Without
 * hardware vblank, DRM timers pace events; they do not prove that a new address
 * has latched at a hardware frame boundary. Primary flips wait for the bank
 * switch separately; cursor DMA drain still needs a hardware completion rule.
 */
#include <drm/drm_atomic.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_atomic_state_helper.h>
#include <drm/drm_bridge.h>
#include <drm/drm_client_event.h>
#include <drm/drm_connector.h>
#include <drm/drm_crtc.h>
#include <drm/drm_crtc_helper.h>
#include <drm/drm_edid.h>
#include <drm/drm_encoder.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem.h>
#include <drm/drm_gem_atomic_helper.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_gem_ttm_helper.h>
#include <drm/drm_managed.h>
#include <drm/drm_vblank_helper.h>
#include <drm/drm_modeset_helper.h>
#include <drm/drm_modeset_helper_vtables.h>
#include <drm/drm_plane.h>
#include <drm/drm_plane_helper.h>
#include <drm/drm_print.h>
#include <drm/drm_probe_helper.h>
#include <drm/drm_sysfs.h>
#include <drm/drm_vblank.h>

#include <drm/ttm/ttm_bo.h>
#include <drm/ttm/ttm_placement.h>

#include <linux/atomic.h>
#include <linux/interrupt.h>
#include <linux/iosys-map.h>
#include <linux/seq_file.h>
#include <linux/workqueue.h>

#include "loonggpu_diag.h"
#include "loonggpu_dc_dp.h"
#include "loonggpu_dc_hw.h"
#include "loonggpu_dc_shadow.h"
#include "loonggpu_display.h"
#include "loonggpu_drv.h"
#include "loonggpu_drm_compat.h"
#include "loonggpu_ttm.h"

#define LOONGGPU_DC_MAX_WIDTH	4096
#define LOONGGPU_DC_MAX_HEIGHT	2160
/* Two physical DCs may scan separate windows of one desktop framebuffer. */
#define LOONGGPU_DC_MAX_FB_WIDTH	(2 * LOONGGPU_DC_MAX_WIDTH)
#define LOONGGPU_DC_MAX_FB_HEIGHT	(2 * LOONGGPU_DC_MAX_HEIGHT)

struct loonggpu_plane_state {
	struct drm_plane_state base;
	/* One reference and pin, owned directly or through the shadow below. */
	struct loonggpu_bo *scanout_bo;
	struct loonggpu_dc_shadow *shadow;
};

static struct loonggpu_plane_state *
to_loonggpu_plane_state(struct drm_plane_state *state)
{
	return container_of(state, struct loonggpu_plane_state, base);
}

struct loonggpu_display_link {
	struct drm_crtc crtc;
	struct drm_plane primary;
	struct drm_plane cursor;
	struct drm_encoder encoder;
	struct drm_bridge *bridge;
	/* Commit-tail progress, serialized by this CRTC's modeset dependencies. */
	bool output_prepared;
	bool raster_enabled;
	struct drm_connector connector;
	struct work_struct modeset_retry_work;
	u32 link;
	/*
	 * Whether this driver has ever programmed this link's plane.  The display
	 * is already scanning the boot framebuffer when the module loads, and that
	 * pipe belongs to the firmware until this driver sets a mode on it: turning
	 * it off on the way out blanks the console (observed as a black panel with
	 * the backlight on after rmmod).
	 */
	bool armed;
	/* Vsync interrupts handled for this link (debugfs diagnostics only). */
	u64 vblank_irqs;
	/* Serializes bank sampling/IRQ completion against arm and fallback. */
	spinlock_t flip_lock;
	struct drm_pending_vblank_event *flip_event;
	bool flip_pending;
	u32 flip_bank;
	u64 flip_sequence;
	struct loonggpu_bo *flip_release_bo;
	struct work_struct flip_release_work;
};

/* Firmware snapshot for diagnostics and the explicit DP clone experiment. */
struct loonggpu_boot_pipe {
	bool valid;
	u32 cfg;
	u32 panelcfg;
	u32 fbaddr0_lo;
	u32 fbaddr0_hi;
	u32 fbaddr1_lo;
	u32 fbaddr1_hi;
	u32 stride;
	u32 fborigin;
	/*
	 * The panel's pixel clock comes from the DP/eDP PHY, so a mode change that
	 * re-programs the PHY (any mode other than the boot one) has to be undone
	 * here as well: restoring the CRTC registers alone leaves the panel with no
	 * clock, which is a black screen that only a reboot clears.
	 */
	u32 phy_cfg0;
	u32 phy_cfg2;
	u32 phy_cfg7;
	u32 phy_cfg12;
	u32 phy_cfg11;	/* phy_cfg0 + 0x2c: per-lane vswing enable */
	u32 link_cfg0;
	u32 link_cfg1;
	u32 link_cfg4;
	/*
	 * The main-stream attributes describe the mode to the sink.  Restoring the
	 * CRTC timing registers alone leaves the stream carrying the attributes of
	 * the mode the driver last programmed, which is a stream that disagrees
	 * with the raster being scanned - the sink then shows nothing even though
	 * every DC register reads back exactly as the firmware left it.
	 */
	u32 sdp_cfg0;
	u32 sdp_cfg5;
	u32 sdp_cfg7;
	u32 sdp_cfg61;
	u32 sdp_cfg62;
	u32 sdp_cfg63;
	u32 sdp_cfg64;
	u32 sdp_cfg65;
	bool phy_valid;
};

struct loonggpu_display {
	struct loonggpu_display_link link[LOONGGPU_DC_MAX_LINKS];
	struct loonggpu_boot_pipe boot[LOONGGPU_DC_MAX_LINKS];
	struct drm_device *drm;
	struct work_struct hpd_work;
	/* Result of the exact blocking PM restore commit, not later retries. */
	spinlock_t restore_lock;
	loonggpu_atomic_commit *restore_state;
	int restore_error;
	u32 hpd_enable;
	u32 count;
	bool ready;
	/* DRM vblank state exists for either hardware IRQs or software timers. */
	bool vblank_initialized;
	bool hardware_vblank;
	/* Display interrupts handled since request_irq(), read by debugfs. */
	atomic64_t irq_count;
	atomic64_t hpd_irq_count;
};

/* Hardware vblank and HDMI hotplug can be disabled independently. */
static bool loonggpu_dc_irq = true;
loonggpu_diag_param(dc_irq, loonggpu_dc_irq, bool,
		 "Enable the display controller interrupt (default: on)");

/*
 * Enabling the combined HPD sources blanked an earlier bring-up image. Keep
 * them separate from the verified vsync path. Only HDMI has a complete
 * detect path; DP short-pulse handling requires link-status recovery, not
 * merely a connector notification.
 */
static bool loonggpu_dc_hpd_irq = true;
loonggpu_diag_param(dc_hpd_irq, loonggpu_dc_hpd_irq, bool,
		 "Enable HDMI hotplug interrupts (default: on)");

/* Select hardware vsync when dc_irq is enabled; otherwise use DRM timers. */
static bool loonggpu_dc_vblank = true;
loonggpu_diag_param(dc_vblank, loonggpu_dc_vblank, bool,
		 "Use hardware vblank with dc_irq (default: on; otherwise DRM timers)");

/* Observe vsync IRQ delivery while DRM continues using its timer backend. */
static uint loonggpu_dc_vsync_arm;
loonggpu_diag_param(dc_vsync_arm, loonggpu_dc_vsync_arm, uint,
		 "diagnostic: bitmask of DC indexes whose vsync to arm for diagnostics (default: 0 = off)");

/*
 * Interrupt register 0 (0x7C) status bits this driver acts on (manual 27.4.25,
 * manual:854-920): bit 2 = Display0 vsync, i.e. the DC0 block (eDP), bit 0 =
 * Display1 vsync, i.e. DC1 (HDMI/DP).  The enable for status bit n is bit n+16
 * of the same register, so DC0 uses BIT(18) and DC1 uses BIT(16).  Which pair a
 * link needs is decided by the DC block it scans through (manual 27.3), not by
 * the VBIOS link number: a board that enumerates HDMI on link 0 still drives
 * DC1.
 */
#define LOONGGPU_DC_IRQ_VSYNC0		BIT(2)
#define LOONGGPU_DC_IRQ_VSYNC1		BIT(0)
#define LOONGGPU_DC_IRQ_VSYNC0_EN	BIT(18)
#define LOONGGPU_DC_IRQ_VSYNC1_EN	BIT(16)
/* Bits 0-15 of 0x7C are write-1-to-clear status, bits 16-31 are enables. */
#define LOONGGPU_DC_IRQ_ENABLE_MASK	0xffff0000
/*
 * Interrupt register 0 (0x7C) is status bits 0-15 (write 1 to clear) plus the
 * enable bits 16-31 for status n-16 (manual 27.4.25, manual:845-955).  Bits 13
 * and 14 are the HDMI0/HDMI1 hotplug *status* bits; BIT(16)/BIT(17) are the
 * enables for status bits 0/1, not events, so they must not be in this mask:
 * with them, enabling link-1 vblank turned every vsync into a hotplug re-probe.
 */
#define LOONGGPU_DC_IRQ_HPD_MASK	(BIT(13) | BIT(14))

/*
 * HDMI hotplug enable: intr0 enable bit 29 drives status bit 13 (HDMI0), per
 * manual 27.4.25 (status bits 0-15, enable = status + 16).  The driver used to
 * write only 0xE0 - the register-1 eDP/DP enable - so HDMI HPD was never
 * unmasked (kms-audit-2 P1-3).  HDMI interface 1 (enable bit 30) is not wired
 * on this part.
 */
#define LOONGGPU_DC_IRQ_HDMI0_HPD_EN	BIT(29)

static void loonggpu_dc_hpd_work(struct work_struct *work)
{
	struct loonggpu_display *disp =
		container_of(work, struct loonggpu_display, hpd_work);

	drm_helper_hpd_irq_event(disp->drm);
}

static void loonggpu_modeset_retry_work(struct work_struct *work)
{
	struct loonggpu_display_link *dl =
		container_of(work, struct loonggpu_display_link, modeset_retry_work);
	struct drm_connector *connector = &dl->connector;

	/* Atomic callbacks cannot return errors or take the modeset locks again. */
	drm_connector_set_link_status_property(connector, DRM_MODE_LINK_STATUS_BAD);
	/*
	 * Notify userspace without invoking the kernel clients' modeset paths.
	 * The failed commit can belong to PM restore; a client reprobe here
	 * would race that transaction. This work only changes software state.
	 */
	drm_sysfs_connector_hotplug_event(connector);
	drm_connector_put(connector);
}

static void loonggpu_queue_modeset_retry(struct loonggpu_display_link *dl)
{
	drm_connector_get(&dl->connector);
	if (!schedule_work(&dl->modeset_retry_work))
		drm_connector_put(&dl->connector);
}

static void loonggpu_cancel_modeset_retry(struct loonggpu_display_link *dl)
{
	/* Unregister is terminal here; reject late commit-tail notifications. */
	if (disable_work_sync(&dl->modeset_retry_work))
		drm_connector_put(&dl->connector);
}

static void loonggpu_record_restore_error(struct loonggpu_display *disp,
					  loonggpu_atomic_commit *state, int error)
{
	unsigned long flags;

	spin_lock_irqsave(&disp->restore_lock, flags);
	if (disp->restore_state == state && !disp->restore_error)
		disp->restore_error = error;
	spin_unlock_irqrestore(&disp->restore_lock, flags);
}

/* The vsync status bit of the DC block a link scans through (manual 27.3). */
static u32 loonggpu_link_vsync_status(struct loonggpu_dc_hw *hw, u32 link)
{
	if (loonggpu_dc_crtc_index(hw->link_type, link))
		return LOONGGPU_DC_IRQ_VSYNC1;

	return LOONGGPU_DC_IRQ_VSYNC0;
}

/* The matching enable bit: status n is enabled by bit n+16 (manual:912-920). */
static u32 loonggpu_link_vsync_enable(struct loonggpu_dc_hw *hw, u32 link)
{
	if (loonggpu_dc_crtc_index(hw->link_type, link))
		return LOONGGPU_DC_IRQ_VSYNC1_EN;

	return LOONGGPU_DC_IRQ_VSYNC0_EN;
}

/*
 * Arm or disarm one link's vsync interrupt.  Only the enable half of 0x7C is
 * written: the low half is the write-1-to-clear status, so a read-modify-write
 * of the whole register would acknowledge whatever was latched (and racing a
 * vblank acknowledge can lose an interrupt).
 */
static void loonggpu_link_set_vsync_irq(struct loonggpu_dc_hw *hw, u32 link,
					bool enable)
{
	u32 bits = loonggpu_link_vsync_enable(hw, link);
	u32 value;
	unsigned long flags;

	spin_lock_irqsave(&hw->irq_lock, flags);
	value = loonggpu_dc_read32(hw, hw->regs->global.intr) &
		LOONGGPU_DC_IRQ_ENABLE_MASK;
	if (enable)
		value |= bits;
	else
		value &= ~bits;

	loonggpu_dc_write32(hw, hw->regs->global.intr, value);
	spin_unlock_irqrestore(&hw->irq_lock, flags);

	/*
	 * The vsync source is a bring-up unknown: log what the register answers so a
	 * "the source never latches" report can be told apart from "the enable write
	 * was lost" (0x7C is status[15:0] + enable[31:16], manual 27.4.25).
	 */
	if (loonggpu_dc_vsync_arm) {
		dev_info(hw->pdev ? &hw->pdev->dev : NULL,
			 "DC vsync arm link %u %s: 0x7C value=0x%08x readback=0x%08x\n",
			 link, enable ? "on" : "off", value,
			 loonggpu_dc_read32(hw, hw->regs->global.intr));
	}
}

static struct loonggpu_display_link *
loonggpu_crtc_to_link(struct drm_crtc *crtc)
{
	return container_of(crtc, struct loonggpu_display_link, crtc);
}

static struct loonggpu_display_link *
loonggpu_connector_to_link(struct drm_connector *connector)
{
	return container_of(connector, struct loonggpu_display_link, connector);
}

static const u32 loonggpu_primary_formats[] = {
	DRM_FORMAT_XRGB8888,
	DRM_FORMAT_ARGB8888,
	DRM_FORMAT_RGB565,
};

/*
 * Only linear framebuffers are representable: the DC scans the buffer's
 * physical address with a stride, and there is no tiling/compression
 * metadata in the framebuffer registers.  Advertising the modifier makes the
 * contract explicit instead of leaving clients to guess from modifier 0, and
 * it is what a Vulkan swapchain image exports as a dma-buf for scanout.
 */
static const u64 loonggpu_primary_modifiers[] = {
	DRM_FORMAT_MOD_LINEAR,
	DRM_FORMAT_MOD_INVALID,
};

static const u32 loonggpu_cursor_formats[] = {
	DRM_FORMAT_ARGB8888,
};

#define LOONGGPU_CURSOR_SIZE 64

/* ---------------------------------------------------------------- */
/* Plane                                                            */
/* ---------------------------------------------------------------- */

static int loonggpu_plane_atomic_check(struct drm_plane *plane,
				       loonggpu_atomic_commit *state)
{
	struct drm_plane_state *new_state =
		drm_atomic_get_new_plane_state(state, plane);
	struct drm_crtc_state *crtc_state;
	int ret;

	if (!new_state->crtc)
		return 0;

	crtc_state = drm_atomic_get_new_crtc_state(state, new_state->crtc);
	if (!crtc_state)
		return -EINVAL;

	ret = drm_atomic_helper_check_plane_state(new_state, crtc_state,
						  DRM_PLANE_NO_SCALING,
						  DRM_PLANE_NO_SCALING,
						  false, true);
	if (ret)
		return ret;

	if (new_state->src_w >> 16 > LOONGGPU_DC_MAX_WIDTH ||
	    new_state->src_h >> 16 > LOONGGPU_DC_MAX_HEIGHT)
		return -EINVAL;

	/*
	 * The primary plane covers the whole CRTC at 1:1. An integer source
	 * window is represented by its first pixel's address and the FB pitch;
	 * there is no destination-position or fractional sampling stage here.
	 * DRM validates that the source rectangle fits within the framebuffer.
	 */
	if (new_state->crtc_x || new_state->crtc_y ||
	    ((new_state->src_x | new_state->src_y) & 0xffff) ||
	    !crtc_state->mode.hdisplay ||
	    new_state->crtc_w != crtc_state->mode.hdisplay ||
	    new_state->crtc_h != crtc_state->mode.vdisplay ||
	    new_state->src_w != (new_state->crtc_w << 16) ||
	    new_state->src_h != (new_state->crtc_h << 16))
		return -EINVAL;

	if (new_state->fb) {
		struct drm_framebuffer *fb = new_state->fb;
		u32 pitch = fb->pitches[0];

		/*
		 * The core accepts an explicit non-linear modifier for this format, but
		 * the DC programs a plain linear address and stride, so a tiled or
		 * compressed buffer would be scanned as garbage.  The fb carries one
		 * modifier (0 = none/LINEAR); anything else is refused (kms-audit-2 P2).
		 */
		if (fb->modifier != DRM_FORMAT_MOD_LINEAR) {
			drm_dbg_kms(plane->dev,
				    "plane %u: modifier 0x%llx is not linear\n",
				    plane->base.id,
				    (unsigned long long)fb->modifier);
			return -EINVAL;
		}

		/*
		 * Manual 27.4.10: the stride register holds the row size rounded up
		 * to 256 bytes and the DC scans exactly that value - there is no
		 * rounding stage behind it, so an unaligned pitch is refused here
		 * instead of being programmed into the stride register.
		 */
		if (!pitch || pitch % LOONGGPU_CRTC_STRIDE_ALIGN ||
		    pitch < (u32)fb->width * fb->format->cpp[0]) {
			drm_dbg_kms(plane->dev,
				    "plane %u: pitch %u is not a %u-byte multiple for %ux%u\n",
				    plane->base.id, pitch,
				    LOONGGPU_CRTC_STRIDE_ALIGN, fb->width,
				    fb->height);
			return -EINVAL;
		}

		return fb->obj[0] ? 0 : -EINVAL;
	}

	return 0;
}

static void loonggpu_plane_release_scanout(struct drm_plane_state *state)
{
	struct loonggpu_plane_state *lg_state = to_loonggpu_plane_state(state);
	struct loonggpu_bo *bo = lg_state->scanout_bo;

	if (lg_state->shadow) {
		loonggpu_dc_shadow_destroy(lg_state->shadow);
		lg_state->shadow = NULL;
		lg_state->scanout_bo = NULL;
		return;
	}
	if (!bo)
		return;

	/* A single, uninterruptible reservation has no wound/wait failure. */
	dma_resv_lock(bo->tbo.base.resv, NULL);
	ttm_bo_unpin(&bo->tbo);
	dma_resv_unlock(bo->tbo.base.resv);
	lg_state->scanout_bo = NULL;
	drm_gem_object_put(&bo->tbo.base);
}

static void loonggpu_plane_destroy_state(struct drm_plane *plane,
					 struct drm_plane_state *state)
{
	/* Normal commits already cleaned up; final teardown has stopped scanout. */
	loonggpu_plane_release_scanout(state);
	__drm_atomic_helper_plane_destroy_state(state);
	kfree(to_loonggpu_plane_state(state));
}

static void loonggpu_plane_reset(struct drm_plane *plane)
{
	struct loonggpu_plane_state *state;

	if (plane->state)
		loonggpu_plane_destroy_state(plane, plane->state);

	state = kzalloc_obj(*state);
	__drm_atomic_helper_plane_reset(plane, state ? &state->base : NULL);
}

static struct drm_plane_state *
loonggpu_plane_duplicate_state(struct drm_plane *plane)
{
	struct loonggpu_plane_state *state;

	if (WARN_ON(!plane->state))
		return NULL;

	state = kzalloc_obj(*state);
	if (!state)
		return NULL;

	/* Copy the DRM state only. Each commit prepares its own scanout pin. */
	__drm_atomic_helper_plane_duplicate_state(plane, &state->base);
	return &state->base;
}

static int loonggpu_plane_prepare_fb(struct drm_plane *plane,
				      struct drm_plane_state *new_state)
{
	struct loonggpu_plane_state *lg_state = to_loonggpu_plane_state(new_state);
	struct loonggpu_bo *bo;
	int ret;

	/* Async moves keep the live scanout pin and shadow. */
	if (new_state->state && new_state->state->async_update)
		return 0;
	if (WARN_ON(lg_state->scanout_bo))
		return -EINVAL;
	if (!new_state->fb)
		return 0;

	bo = loonggpu_bo_from_obj(new_state->fb->obj[0]);

	ret = ttm_bo_reserve(&bo->tbo, false, false, NULL);
	if (ret)
		return ret;

	if (bo->tbo.type == ttm_bo_type_sg ||
	    (bo->tbo.resource && bo->tbo.resource->mem_type != TTM_PL_VRAM)) {
		struct loonggpu_dc_shadow *shadow;

		ret = drm_gem_plane_helper_prepare_fb(plane, new_state);
		ttm_bo_unreserve(&bo->tbo);
		if (ret)
			return ret;
		shadow = loonggpu_dc_shadow_create(to_loonggpu(plane->dev), new_state->fb);
		if (IS_ERR(shadow))
			return PTR_ERR(shadow);
		lg_state->shadow = shadow;
		lg_state->scanout_bo = loonggpu_dc_shadow_bo(shadow);
		return 0;
	}

	/* Direct scanout is restricted to physically addressable VRAM. */
	ret = loonggpu_bo_validate_vram(bo);
	if (ret) {
		ttm_bo_unreserve(&bo->tbo);
		return ret;
	}

	ret = drm_gem_plane_helper_prepare_fb(plane, new_state);
	if (ret) {
		ttm_bo_unreserve(&bo->tbo);
		return ret;
	}

	/*
	 * ttm_bo_pin() cannot fail (it only increments pin_count; unlike
	 * ttm_bo_validate() it does not migrate), so there is no error path to
	 * report here - cleanup_fb() drops exactly this pin again.
	 */
	ttm_bo_pin(&bo->tbo);
	drm_gem_object_get(&bo->tbo.base);
	lg_state->scanout_bo = bo;
	ttm_bo_unreserve(&bo->tbo);

	return 0;
}

static void loonggpu_plane_cleanup_fb(struct drm_plane *plane,
				      struct drm_plane_state *old_state)
{
	loonggpu_plane_release_scanout(old_state);
}

static void loonggpu_plane_copy_shadow(struct drm_plane *plane,
				       loonggpu_atomic_commit *state,
				       struct drm_plane_state *new_state)
{
	struct loonggpu_device *adev = to_loonggpu(plane->dev);
	struct loonggpu_display_link *dl = loonggpu_crtc_to_link(new_state->crtc);
	int ret;

	ret = loonggpu_dc_shadow_copy(to_loonggpu_plane_state(new_state)->shadow);
	if (ret) {
		drm_err_ratelimited(plane->dev, "link %u: shadow copy failed: %d\n",
				    dl->link, ret);
		loonggpu_record_restore_error(adev->display, state, ret);
		loonggpu_queue_modeset_retry(dl);
	}
}

static u64 loonggpu_plane_fb_offset(const struct drm_plane_state *state)
{
	const struct drm_framebuffer *fb = state->fb;

	/* Manual 27.4.2-5/10: physical first-pixel address, byte stride per row. */
	return fb->offsets[0] + (u64)(state->src_y >> 16) * fb->pitches[0] +
		(u64)(state->src_x >> 16) * fb->format->cpp[0];
}

struct loonggpu_flip_context {
	struct loonggpu_display_link *dl;
	struct drm_crtc_state *state;
};

static void loonggpu_flip_release_work(struct work_struct *work)
{
	struct loonggpu_display_link *dl =
		container_of(work, struct loonggpu_display_link, flip_release_work);
	struct loonggpu_bo *bo;
	unsigned long flags;

	spin_lock_irqsave(&dl->flip_lock, flags);
	bo = dl->flip_release_bo;
	dl->flip_release_bo = NULL;
	spin_unlock_irqrestore(&dl->flip_lock, flags);
	if (!bo)
		return;
	if (loonggpu_bo_unpin(bo))
		DRM_ERROR("link %u: failed to release latched scanout BO\n", dl->link);
	drm_gem_object_put(&bo->tbo.base);
}

static int loonggpu_flip_hold_old(struct loonggpu_display_link *dl,
				  struct loonggpu_bo *bo)
{
	unsigned long flags;
	int ret;

	if (!bo)
		return 0;
	flush_work(&dl->flip_release_work);
	spin_lock_irqsave(&dl->flip_lock, flags);
	if (dl->flip_release_bo || dl->flip_pending) {
		spin_unlock_irqrestore(&dl->flip_lock, flags);
		return -EBUSY;
	}
	spin_unlock_irqrestore(&dl->flip_lock, flags);
	ret = loonggpu_bo_pin(bo);
	if (ret)
		return ret;
	drm_gem_object_get(&bo->tbo.base);
	spin_lock_irqsave(&dl->flip_lock, flags);
	if (dl->flip_release_bo) {
		spin_unlock_irqrestore(&dl->flip_lock, flags);
		loonggpu_bo_unpin(bo);
		drm_gem_object_put(&bo->tbo.base);
		return -EBUSY;
	}
	dl->flip_release_bo = bo;
	spin_unlock_irqrestore(&dl->flip_lock, flags);
	return 0;
}

static void loonggpu_flip_arm(void *data, u32 bank)
{
	struct loonggpu_flip_context *ctx = data;
	struct loonggpu_display_link *dl = ctx->dl;
	struct drm_crtc *crtc = &dl->crtc;
	unsigned long flags;
	bool armed = false;
	bool vblank_ref = false;

	if (ctx->state->event) {
		if (drm_crtc_vblank_get(crtc))
			return;
		vblank_ref = true;
	}

	spin_lock_irqsave(&dl->flip_lock, flags);
	spin_lock(&crtc->dev->event_lock);
	if (!WARN_ON(dl->flip_pending)) {
		dl->flip_bank = bank;
		dl->flip_sequence = drm_crtc_vblank_count(crtc);
		dl->flip_pending = true;
		if (ctx->state->event) {
			dl->flip_event = ctx->state->event;
			ctx->state->event = NULL;
		}
		armed = true;
	}
	spin_unlock(&crtc->dev->event_lock);
	spin_unlock_irqrestore(&dl->flip_lock, flags);
	if (!armed && vblank_ref)
		drm_crtc_vblank_put(crtc);
}

/* Return an event only when the backend reports that it could not arm a flip. */
static void loonggpu_flip_disarm(struct loonggpu_flip_context *ctx)
{
	struct loonggpu_display_link *dl = ctx->dl;
	struct drm_crtc *crtc = &dl->crtc;
	unsigned long flags;
	bool pending, flip_pending;
	struct loonggpu_bo *release_bo = NULL;

	spin_lock_irqsave(&dl->flip_lock, flags);
	spin_lock(&crtc->dev->event_lock);
	pending = !!dl->flip_event;
	flip_pending = dl->flip_pending;
	if (pending) {
		ctx->state->event = dl->flip_event;
		dl->flip_event = NULL;
	}
	dl->flip_pending = false;
	if (flip_pending || dl->flip_release_bo)
		release_bo = dl->flip_release_bo;
	spin_unlock(&crtc->dev->event_lock);
	spin_unlock_irqrestore(&dl->flip_lock, flags);
	if (pending)
		drm_crtc_vblank_put(crtc);
	if (release_bo)
		schedule_work(&dl->flip_release_work);
}

/* flip_lock -> DRM vblank/event locks; the MMIO irq_lock is not held here. */
static void loonggpu_flip_vblank(struct loonggpu_display_link *dl)
{
	struct drm_crtc *crtc = &dl->crtc;
	struct loonggpu_dc_hw *hw = to_loonggpu(crtc->dev)->dc_hw;
	unsigned long flags;
	ktime_t timestamp;
	u64 sequence;
	bool latched, sent = false, release = false;
	bool has_event;

	spin_lock_irqsave(&dl->flip_lock, flags);
	/*
	 * Sample BEFORE handling vblank: never associate a later latch with an
	 * earlier IRQ timestamp. A missed boundary uses the conservative fallback.
	 */
	latched = dl->flip_pending &&
		hw->ops->plane_bank_active(hw, dl->link, dl->flip_bank);
	if (drm_crtc_handle_vblank(crtc) && latched) {
		spin_lock(&crtc->dev->event_lock);
		has_event = !!dl->flip_event;
		sequence = drm_crtc_vblank_count_and_time(crtc, &timestamp);
		/* An event needs a fresh timestamp. An eventless flip can retire as
		 * soon as the bank latch is observed. */
		if (!has_event || (sequence > dl->flip_sequence &&
				   ktime_to_ns(timestamp))) {
			dl->flip_pending = false;
			release = true;
			if (hw->ops->plane_bank_clear_switch)
				hw->ops->plane_bank_clear_switch(hw, dl->link);
			if (has_event) {
				drm_crtc_send_vblank_event(crtc, dl->flip_event);
				dl->flip_event = NULL;
				sent = true;
			}
		}
		spin_unlock(&crtc->dev->event_lock);
	}
	spin_unlock_irqrestore(&dl->flip_lock, flags);
	if (sent)
		drm_crtc_vblank_put(crtc);
	if (release)
		schedule_work(&dl->flip_release_work);
}

static void loonggpu_plane_atomic_update(struct drm_plane *plane,
					 loonggpu_atomic_commit *state)
{
	struct drm_plane_state *new_state =
		drm_atomic_get_new_plane_state(state, plane);
	struct loonggpu_device *adev = to_loonggpu(plane->dev);
	struct loonggpu_dc_hw *hw = adev->dc_hw;
	struct loonggpu_display_link *dl;
	struct loonggpu_bo *bo;
	struct loonggpu_bo *old_bo = NULL;
	struct drm_plane_state *old_state;
	struct loonggpu_flip_context ctx;
	struct loonggpu_dc_flip_notify notify = {
		.arm = loonggpu_flip_arm, .data = &ctx,
	};
	bool track_flip;
	u64 address;
	int ret;

	if (!new_state->fb || !new_state->crtc || !hw || !hw->ops ||
	    !hw->ops->plane_update)
		return;

	dl = loonggpu_crtc_to_link(new_state->crtc);
	bo = to_loonggpu_plane_state(new_state)->scanout_bo;
	old_state = drm_atomic_get_old_plane_state(state, plane);

	/*
	 * Last line of defence against programming a non-physical address: the
	 * prepare_fb validated the buffer's placement under reservation and
	 * pinned it. Non-VRAM sources use a private VRAM shadow because the DC
	 * consumes a physical linear address and has no GART translation.
	 */
	if (!bo || !bo->tbo.resource ||
	    bo->tbo.resource->mem_type != TTM_PL_VRAM) {
		DRM_ERROR("plane %u: scanout buffer has no physical VRAM address\n",
			  plane->base.id);
		return;
	}

	loonggpu_plane_copy_shadow(plane, state, new_state);
	address = loonggpu_bo_gpu_offset(bo) + loonggpu_plane_fb_offset(new_state);

	drm_dbg_kms(plane->dev,
		    "plane_update: crtc %u link %u dc %u fb %ux%u pitch %u addr 0x%llx\n",
		    new_state->crtc->base.id, dl->link,
		    loonggpu_dc_crtc_index(hw->link_type, dl->link),
		    new_state->fb->width, new_state->fb->height,
		    new_state->fb->pitches[0], (unsigned long long)address);

	ctx.dl = dl;
	ctx.state = drm_atomic_get_new_crtc_state(state, new_state->crtc);
	/* A primary latch does not complete a cursor write later in this commit. */
	track_flip = adev->display->hardware_vblank &&
		hw->ops->plane_bank_active && ctx.state->active &&
		!drm_atomic_crtc_needs_modeset(ctx.state) &&
		!drm_atomic_get_new_plane_state(state, &dl->cursor);
	if (track_flip && old_state && old_state->fb)
		old_bo = to_loonggpu_plane_state(old_state)->scanout_bo;
	if (track_flip && old_bo && old_bo != bo) {
		ret = loonggpu_flip_hold_old(dl, old_bo);
		if (ret) {
			DRM_ERROR("link %u: cannot retain old scanout BO: %d\n",
				  dl->link, ret);
			loonggpu_record_restore_error(adev->display, state, ret);
			loonggpu_queue_modeset_retry(dl);
			return;
		}
	}

	/* Even a failed update may change registers; teardown must stop this pipe. */
	dl->armed = true;
	ret = hw->ops->plane_update(hw, dl->link, address,
				    new_state->fb->pitches[0],
				    new_state->fb->format->format,
				    track_flip ? &notify : NULL);
	if (ret) {
		/* A backend error means no latch can complete the armed event. */
		if (track_flip)
			loonggpu_flip_disarm(&ctx);
		DRM_ERROR("link %u: scanout update failed: %d\n", dl->link, ret);
		/*
		 * The backend stops scanout on a failed bank switch. Do not arm
		 * the commit event or wait for vblank on that stopped pipe. A
		 * subsequent successful modeset turns vblank back on.
		 */
		if (hw->irq_installed)
			loonggpu_link_set_vsync_irq(hw, dl->link, false);
		if (adev->display->vblank_initialized)
			drm_crtc_vblank_off(new_state->crtc);
		loonggpu_record_restore_error(adev->display, state, ret);
		loonggpu_queue_modeset_retry(dl);
	}
}

/*
 * Snapshot the state present at module load. After a reload this can be the
 * previous driver's state, so the snapshot alone does not prove a working mode.
 */
static void loonggpu_boot_pipe_save(struct loonggpu_dc_hw *hw,
				    struct loonggpu_display *disp)
{
	u32 i;

	if (!hw || !hw->regs || !disp)
		return;

	for (i = 0; i < LOONGGPU_DC_MAX_LINKS; i++) {
		const struct loonggpu_dc_crtc_regs *regs;
		struct loonggpu_boot_pipe *b = &disp->boot[i];

		if (hw->link_type[i] == LOONGGPU_DC_LINK_NONE)
			continue;
		regs = &hw->regs->crtc[loonggpu_dc_crtc_index(hw->link_type, i)];
		b->cfg = loonggpu_dc_read32(hw, regs->cfg);
		b->panelcfg = loonggpu_dc_read32(hw, regs->panelcfg);
		b->fbaddr0_lo = loonggpu_dc_read32(hw, regs->fbaddr0_lo);
		b->fbaddr0_hi = loonggpu_dc_read32(hw, regs->fbaddr0_hi);
		b->fbaddr1_lo = loonggpu_dc_read32(hw, regs->fbaddr1_lo);
		b->fbaddr1_hi = loonggpu_dc_read32(hw, regs->fbaddr1_hi);
		b->stride = loonggpu_dc_read32(hw, regs->stride);
		b->fborigin = loonggpu_dc_read32(hw, regs->fborigin);
		b->valid = true;

		/* Keep the pre-existing timing for handover and diagnostics. */
		hw->boot_timing[i].hdisplay =
			loonggpu_dc_read32(hw, regs->hdisplay);
		hw->boot_timing[i].hsync = loonggpu_dc_read32(hw, regs->hsync);
		hw->boot_timing[i].vdisplay =
			loonggpu_dc_read32(hw, regs->vdisplay);
		hw->boot_timing[i].vsync = loonggpu_dc_read32(hw, regs->vsync);
		hw->boot_timing[i].paneltim =
			loonggpu_dc_read32(hw, regs->paneltim);
		hw->boot_timing[i].ditcfg =
			loonggpu_dc_read32(hw, regs->ditcfg);
		hw->boot_timing[i].syncdev =
			loonggpu_dc_read32(hw, regs->syncdev);
		hw->boot_timing[i].valid = true;

		if (hw->link_type[i] == LOONGGPU_DC_LINK_EDP ||
		    hw->link_type[i] == LOONGGPU_DC_LINK_DP) {
			const struct loonggpu_dc_dp_regs *dp =
				&hw->regs->dp[loonggpu_dc_dp_index(hw, i)];

			b->phy_cfg0 = loonggpu_dc_read32(hw, dp->phy_cfg0);
			b->phy_cfg2 = loonggpu_dc_read32(hw, dp->phy_cfg2);
			b->phy_cfg7 = loonggpu_dc_read32(hw, dp->phy_cfg7);
			b->phy_cfg12 = loonggpu_dc_read32(hw, dp->phy_cfg12);
			b->link_cfg0 = loonggpu_dc_read32(hw, dp->link_cfg0);
			b->link_cfg1 = loonggpu_dc_read32(hw, dp->link_cfg1);
			b->link_cfg4 = loonggpu_dc_read32(hw, dp->link_cfg4);
			b->phy_cfg11 = loonggpu_dc_read32(hw,
							 dp->phy_cfg0 + 0x2c);
			b->sdp_cfg0 = loonggpu_dc_read32(hw, dp->sdp_cfg0);
			b->sdp_cfg5 = loonggpu_dc_read32(hw, dp->sdp_cfg5);
			b->sdp_cfg7 = loonggpu_dc_read32(hw, dp->sdp_cfg7);
			b->sdp_cfg61 = loonggpu_dc_read32(hw, dp->sdp_cfg61);
			b->sdp_cfg62 = loonggpu_dc_read32(hw, dp->sdp_cfg62);
			b->sdp_cfg63 = loonggpu_dc_read32(hw, dp->sdp_cfg63);
			b->sdp_cfg64 = loonggpu_dc_read32(hw, dp->sdp_cfg64);
			b->sdp_cfg65 = loonggpu_dc_read32(hw, dp->sdp_cfg65);
			b->phy_valid = true;
		}

		dev_info(hw->pdev ? &hw->pdev->dev : NULL,
			 "LG200 DC: link %u boot state saved: cfg=0x%08x fbaddr=0x%08x%08x stride=%u\n",
			 i, b->cfg, b->fbaddr0_hi, b->fbaddr0_lo, b->stride);

		/*
		 * The timing the firmware runs is the only mode known to display on
		 * this panel, and hsync/vsync are the two registers a re-timed pipe
		 * changes without leaving any other trace (manual 27.4.x: hdisplay
		 * carries HTotal in 28:16, vsync start/end are two 12-bit fields).
		 * Log it decoded, so the working pulse can be compared with the one
		 * this driver programs later.
		 */
		dev_info(hw->pdev ? &hw->pdev->dev : NULL,
			 "LG200 DC: link %u boot timing: %ux%u htotal %u hsync %u..%u vtotal %u vsync %u..%u paneltim 0x%08x fborigin %u\n",
			 i,
			 hw->boot_timing[i].hdisplay & 0xffff,
			 hw->boot_timing[i].vdisplay & 0xffff,
			 (hw->boot_timing[i].hdisplay >> 16) & 0x1fff,
			 hw->boot_timing[i].hsync & 0xffff,
			 (hw->boot_timing[i].hsync >> 16) & 0x1fff,
			 (hw->boot_timing[i].vdisplay >> 16) & 0xfff,
			 hw->boot_timing[i].vsync & 0xffff,
			 (hw->boot_timing[i].vsync >> 16) & 0xfff,
			 hw->boot_timing[i].paneltim, b->fborigin);
	}
}

/*
 * The firmware's own DP/PHY configuration, logged once at load.
 *
 * It is the only record of a configuration that is known to display on this
 * panel: the CRTC registers are snapshotted too, but the link and PHY registers
 * are what a mode change rewrites, and without their boot values there is
 * nothing to compare a rewritten pipe against.
 */
/*
 * Dump one link's DP register block.
 *
 * The firmware's values are the only configuration known to display on this
 * panel, so the register block has to be comparable across the two states: this
 * prints link_cfg0-6, phy_cfg0-8 (+12), the SDP attributes and the PHY monitors
 * with one tag ("boot" / "post-mode-set"), so the two dumps diff line by line.
 */
static void loonggpu_dp_regs_dump(struct loonggpu_dc_hw *hw, u32 link,
				  const char *tag)
{
	const struct loonggpu_dc_dp_regs *dp;
	char link_buf[160], phy_buf[200], sdp_buf[200];
	int i, pos;

	if (!hw || !hw->regs || link >= LOONGGPU_DC_MAX_LINKS)
		return;
	dp = &hw->regs->dp[loonggpu_dc_dp_index(hw, link)];

	pos = 0;
	for (i = 0; i < 7; i++)
		pos += scnprintf(link_buf + pos, sizeof(link_buf) - pos,
				 " 0x%08x",
				 loonggpu_dc_read32(hw, dp->link_cfg0 + 4 * i));

	pos = 0;
	for (i = 0; i < 9; i++)
		pos += scnprintf(phy_buf + pos, sizeof(phy_buf) - pos,
				 " 0x%08x",
				 loonggpu_dc_read32(hw, dp->phy_cfg0 + 4 * i));
	scnprintf(phy_buf + pos, sizeof(phy_buf) - pos, " | cfg12 0x%08x",
		  loonggpu_dc_read32(hw, dp->phy_cfg12));

	scnprintf(sdp_buf, sizeof(sdp_buf),
		  " 0x%08x 0x%08x 0x%08x 0x%08x 0x%08x 0x%08x 0x%08x 0x%08x",
		  loonggpu_dc_read32(hw, dp->sdp_cfg0),
		  loonggpu_dc_read32(hw, dp->sdp_cfg5),
		  loonggpu_dc_read32(hw, dp->sdp_cfg7),
		  loonggpu_dc_read32(hw, dp->sdp_cfg61),
		  loonggpu_dc_read32(hw, dp->sdp_cfg62),
		  loonggpu_dc_read32(hw, dp->sdp_cfg63),
		  loonggpu_dc_read32(hw, dp->sdp_cfg64),
		  loonggpu_dc_read32(hw, dp->sdp_cfg65));

	dev_info(hw->pdev ? &hw->pdev->dev : NULL,
		 "LG200 DC: link %u %s DP link_cfg0-6:%s\n",
		 link, tag, link_buf);
	dev_info(hw->pdev ? &hw->pdev->dev : NULL,
		 "LG200 DC: link %u %s DP phy_cfg0-8:%s\n",
		 link, tag, phy_buf);
	dev_info(hw->pdev ? &hw->pdev->dev : NULL,
		 "LG200 DC: link %u %s DP sdp_cfg 0,5,7,61,62,63,64,65:%s\n",
		 link, tag, sdp_buf);
	dev_info(hw->pdev ? &hw->pdev->dev : NULL,
		 "LG200 DC: link %u %s DP phy_monitor 0x%08x 0x%08x 0x%08x\n",
		 link, tag,
		 loonggpu_dc_read32(hw, dp->phy_monitor0),
		 loonggpu_dc_read32(hw, dp->phy_monitor1),
		 loonggpu_dc_read32(hw, dp->phy_monitor2));
}

static void loonggpu_boot_dp_dump(struct loonggpu_dc_hw *hw)
{
	u32 i;

	if (!hw || !hw->regs)
		return;

	for (i = 0; i < LOONGGPU_DC_MAX_LINKS; i++) {
		const struct loonggpu_dc_dp_regs *dp = &hw->regs->dp[loonggpu_dc_dp_index(hw, i)];

		if (hw->link_type[i] != LOONGGPU_DC_LINK_EDP &&
		    hw->link_type[i] != LOONGGPU_DC_LINK_DP)
			continue;
		dev_info(hw->pdev ? &hw->pdev->dev : NULL,
			 "LG200 DC: link %u boot DP state: link_cfg0 0x%08x link_cfg1 0x%08x phy_cfg0 0x%08x phy_cfg2 0x%08x phy_cfg7 0x%08x phy_cfg12 0x%08x\n",
			 i,
			 loonggpu_dc_read32(hw, dp->link_cfg0),
			 loonggpu_dc_read32(hw, dp->link_cfg1),
			 loonggpu_dc_read32(hw, dp->phy_cfg0),
			 loonggpu_dc_read32(hw, dp->phy_cfg2),
			 loonggpu_dc_read32(hw, dp->phy_cfg7),
			 loonggpu_dc_read32(hw, dp->phy_cfg12));

		loonggpu_dp_regs_dump(hw, i, "boot");
	}
}

/*
 * What the link/PHY/SDP registers hold after a mode set, next to the boot
 * snapshot.
 *
 * The firmware's values are the only configuration known to display on this
 * panel.  When a re-timed pipe scans (position and vsync counter advance) and
 * the panel still shows nothing, the first question is which of these registers
 * now differ from that working configuration; printing both turns the answer
 * into one line of dmesg instead of a register hunt across two register dumps.
 */
static void loonggpu_boot_dp_diff(struct loonggpu_dc_hw *hw,
				  struct loonggpu_display *disp, u32 link)
{
	const struct loonggpu_dc_dp_regs *dp;
	struct loonggpu_boot_pipe *b;

	if (!hw || !hw->regs || !disp ||
	    link >= LOONGGPU_DC_MAX_LINKS)
		return;
	b = &disp->boot[link];
	if (!b->phy_valid)
		return;
	dp = &hw->regs->dp[loonggpu_dc_dp_index(hw, link)];

	dev_info(hw->pdev ? &hw->pdev->dev : NULL,
		 "LG200 DC: link %u post-mode-set DP: link_cfg0 0x%08x (boot 0x%08x) link_cfg1 0x%08x (boot 0x%08x) link_cfg4 0x%08x phy_cfg0 0x%08x (boot 0x%08x) phy_cfg2 0x%08x (boot 0x%08x) phy_cfg7 0x%08x (boot 0x%08x) phy_cfg12 0x%08x (boot 0x%08x)\n",
		 link,
		 loonggpu_dc_read32(hw, dp->link_cfg0), b->link_cfg0,
		 loonggpu_dc_read32(hw, dp->link_cfg1), b->link_cfg1,
		 loonggpu_dc_read32(hw, dp->link_cfg4),
		 loonggpu_dc_read32(hw, dp->phy_cfg0), b->phy_cfg0,
		 loonggpu_dc_read32(hw, dp->phy_cfg2), b->phy_cfg2,
		 loonggpu_dc_read32(hw, dp->phy_cfg7), b->phy_cfg7,
		 loonggpu_dc_read32(hw, dp->phy_cfg12), b->phy_cfg12);

	dev_info(hw->pdev ? &hw->pdev->dev : NULL,
		 "LG200 DC: link %u post-mode-set SDP: cfg0 0x%08x cfg5 0x%08x cfg7 0x%08x cfg61 0x%08x cfg62 0x%08x cfg63 0x%08x cfg64 0x%08x cfg65 0x%08x\n",
		 link,
		 loonggpu_dc_read32(hw, dp->sdp_cfg0),
		 loonggpu_dc_read32(hw, dp->sdp_cfg5),
		 loonggpu_dc_read32(hw, dp->sdp_cfg7),
		 loonggpu_dc_read32(hw, dp->sdp_cfg61),
		 loonggpu_dc_read32(hw, dp->sdp_cfg62),
		 loonggpu_dc_read32(hw, dp->sdp_cfg63),
		 loonggpu_dc_read32(hw, dp->sdp_cfg64),
		 loonggpu_dc_read32(hw, dp->sdp_cfg65));

	loonggpu_dp_regs_dump(hw, link, "post-mode-set");
}

/*
 * Put the firmware's DP/PHY configuration back after a mode set.
 *
 * Experimental: the firmware's own values are the only configuration known to
 * display on this panel, so writing them back after our programming isolates
 * "our link/PHY programming is wrong" from "the panel does not accept this
 * timing".
 */
static bool loonggpu_dp_boot_clone;
loonggpu_diag_param(dp_boot_clone, loonggpu_dp_boot_clone, bool,
		 "Experimental: after a mode set, restore the firmware's DP/PHY registers");

static void loonggpu_boot_dp_clone(struct loonggpu_dc_hw *hw,
				   struct loonggpu_display *disp, u32 link)
{
	const struct loonggpu_dc_dp_regs *dp;
	struct loonggpu_boot_pipe *b;

	if (!disp || link >= LOONGGPU_DC_MAX_LINKS)
		return;
	b = &disp->boot[link];
	if (!b->phy_valid)
		return;

	dp = &hw->regs->dp[loonggpu_dc_dp_index(hw, link)];
	loonggpu_dc_write32(hw, dp->phy_cfg0, b->phy_cfg0);
	loonggpu_dc_write32(hw, dp->phy_cfg2, b->phy_cfg2);
	loonggpu_dc_write32(hw, dp->phy_cfg7, b->phy_cfg7);
	loonggpu_dc_write32(hw, dp->phy_cfg12, b->phy_cfg12);
	loonggpu_dc_write32(hw, dp->link_cfg1, b->link_cfg1);
	loonggpu_dc_write32(hw, dp->link_cfg0, b->link_cfg0);

	dev_info(hw->pdev ? &hw->pdev->dev : NULL,
		 "LG200 DC: link %u DP state cloned from boot (link_cfg0 0x%08x phy_cfg0 0x%08x phy_cfg12 0x%08x)\n",
		 link, b->link_cfg0, b->phy_cfg0, b->phy_cfg12);
}

static void loonggpu_plane_atomic_disable(struct drm_plane *plane,
					  loonggpu_atomic_commit *state)
{
	struct drm_plane_state *old_state =
		drm_atomic_get_old_plane_state(state, plane);
	struct loonggpu_device *adev = to_loonggpu(plane->dev);
	struct loonggpu_dc_hw *hw = adev->dc_hw;
	struct loonggpu_display_link *dl;

	if (!old_state || !old_state->crtc || !hw || !hw->ops ||
	    !hw->ops->plane_disable)
		return;

	dl = loonggpu_crtc_to_link(old_state->crtc);

	drm_dbg_kms(plane->dev, "plane_disable: plane %u link %u dc %u armed %d\n",
		    plane->base.id, dl->link,
		    loonggpu_dc_crtc_index(hw->link_type, dl->link), dl->armed);

	/*
	 * Only stop a pipe this driver started.  The boot panel is scanning the
	 * firmware's framebuffer before the driver loads (simpledrm displays it),
	 * and a disable on the way out would leave the screen black with the
	 * backlight still on - the panel then has no source until the next boot.
	 */
	if (!dl->armed) {
		drm_dbg_kms(plane->dev,
			    "plane %u: link %u was never programmed by this driver, leaving its pipe alone\n",
			    plane->base.id, dl->link);
		return;
	}

	if (hw->ops->plane_disable(hw, dl->link)) {
		DRM_ERROR("DC link %u plane disable failed\n", dl->link);
		return;
	}
	dl->armed = false;

}

static const struct drm_plane_helper_funcs loonggpu_plane_helper_funcs = {
	.atomic_check = loonggpu_plane_atomic_check,
	.atomic_update = loonggpu_plane_atomic_update,
	.atomic_disable = loonggpu_plane_atomic_disable,
	.prepare_fb = loonggpu_plane_prepare_fb,
	.cleanup_fb = loonggpu_plane_cleanup_fb,
};

static const struct drm_plane_funcs loonggpu_plane_funcs = {
	.update_plane = drm_atomic_helper_update_plane,
	.disable_plane = drm_atomic_helper_disable_plane,
	.destroy = drm_plane_cleanup,
	.reset = loonggpu_plane_reset,
	.atomic_duplicate_state = loonggpu_plane_duplicate_state,
	.atomic_destroy_state = loonggpu_plane_destroy_state,
};

/* ---------------------------------------------------------------- */
/* Cursor                                                           */
/* ---------------------------------------------------------------- */

static int loonggpu_cursor_atomic_check(struct drm_plane *plane,
					loonggpu_atomic_commit *state)
{
	struct drm_plane_state *new_state =
		drm_atomic_get_new_plane_state(state, plane);
	struct drm_crtc_state *crtc_state;
	struct drm_framebuffer *fb;
	u32 src_w, src_h, dst_w, dst_h;
	int x, y, ret;

	if (!new_state->crtc)
		return 0;

	crtc_state = drm_atomic_get_new_crtc_state(state, new_state->crtc);
	if (!crtc_state)
		return -EINVAL;

	/* Validate the requested image; the helper clips the derived src/dst. */
	x = new_state->crtc_x;
	y = new_state->crtc_y;
	src_w = new_state->src_w >> 16;
	src_h = new_state->src_h >> 16;
	dst_w = new_state->crtc_w;
	dst_h = new_state->crtc_h;

	ret = drm_atomic_helper_check_plane_state(new_state, crtc_state,
						  DRM_PLANE_NO_SCALING,
						  DRM_PLANE_NO_SCALING,
						  true, true);
	if (ret)
		return ret;

	fb = new_state->fb;
	if (!fb)
		return 0;

	if (new_state->src_x || new_state->src_y ||
	    new_state->src_w != (LOONGGPU_CURSOR_SIZE << 16) ||
	    new_state->src_h != (LOONGGPU_CURSOR_SIZE << 16) ||
	    fb->modifier != DRM_FORMAT_MOD_LINEAR)
		return -EINVAL;

	/* Invisible cursors are disabled without programming their position. */
	if (new_state->visible &&
	    (x <= -LOONGGPU_CURSOR_SIZE || y <= -LOONGGPU_CURSOR_SIZE ||
	     x > LOONGGPU_CURSOR_POS_MASK || y > LOONGGPU_CURSOR_POS_MASK)) {
		drm_dbg_kms(plane->dev,
			    "cursor at %d,%d is outside the 12-bit position field\n",
			    x, y);
		return -EINVAL;
	}

	/*
	 * Vendor/prototype behaviour (chapter 27 does not describe the cursor): the
	 * cursor is one fixed 64x64 ARGB8888 image, so a smaller framebuffer would be
	 * read past its end and a larger one sampled with a fixed 64-pixel row.
	 */
	if (src_w != LOONGGPU_CURSOR_SIZE || src_h != LOONGGPU_CURSOR_SIZE ||
	    dst_w != LOONGGPU_CURSOR_SIZE || dst_h != LOONGGPU_CURSOR_SIZE ||
	    fb->width != LOONGGPU_CURSOR_SIZE ||
	    fb->height != LOONGGPU_CURSOR_SIZE)
		return -EINVAL;

	/*
	 * The cursor scan assumes rows of 64 pixels * 4 bytes starting at the
	 * programmed address; a wider pitch would make the hardware sample the
	 * wrong rows, so only the exact pitch is accepted.
	 */
	if (fb->pitches[0] != LOONGGPU_CURSOR_STRIDE) {
		drm_dbg_kms(plane->dev,
			    "cursor pitch %u is not the fixed %u-byte row\n",
			    fb->pitches[0], LOONGGPU_CURSOR_STRIDE);
		return -EINVAL;
	}

	return fb->obj[0] ? 0 : -EINVAL;
}

static void loonggpu_cursor_atomic_update(struct drm_plane *plane,
					  loonggpu_atomic_commit *state)
{
	struct drm_plane_state *new_state =
		drm_atomic_get_new_plane_state(state, plane);
	struct drm_plane_state *old_state =
		drm_atomic_get_old_plane_state(state, plane);
	struct drm_crtc_state *crtc_state;
	struct loonggpu_device *adev = to_loonggpu(plane->dev);
	struct loonggpu_dc_hw *hw = adev->dc_hw;
	struct loonggpu_display_link *dl;
	struct loonggpu_bo *bo;

	if (!hw || !hw->ops || !hw->ops->cursor_update || !new_state->crtc)
		return;

	dl = loonggpu_crtc_to_link(new_state->crtc);

	/*
	 * Defensive: a disabling plane is handled in atomic_disable().  A plane
	 * that is enabled but completely outside the CRTC (the core clipped it
	 * away, new_state->visible == false) must leave the hardware cursor off,
	 * otherwise it would keep drawing the previous image.
	 */
	if (!new_state->fb || !new_state->visible) {
		hw->ops->cursor_update(hw, dl->link, 0, 0, 0, false);
		return;
	}

	bo = to_loonggpu_plane_state(new_state)->scanout_bo;
	if (!bo || !bo->tbo.resource || bo->tbo.resource->mem_type != TTM_PL_VRAM) {
		DRM_ERROR("cursor on link %u: buffer is not in VRAM, not programming the cursor\n",
			  dl->link);
		return;
	}

	loonggpu_plane_copy_shadow(plane, state, new_state);
	/*
	 * Native atomic cursor moves also reach this callback. Reprogramming
	 * the address briefly blanks the LG200 cursor. Check the pinned BO
	 * too, since the same FB can acquire a new scanout shadow.
	 */
	crtc_state = drm_atomic_get_new_crtc_state(state, new_state->crtc);
	if (hw->ops->cursor_move && old_state && old_state->visible &&
	    old_state->crtc == new_state->crtc && old_state->fb == new_state->fb &&
	    to_loonggpu_plane_state(old_state)->scanout_bo == bo &&
	    crtc_state->active && !drm_atomic_crtc_needs_modeset(crtc_state)) {
		hw->ops->cursor_move(hw, dl->link, new_state->crtc_x, new_state->crtc_y);
		return;
	}

	hw->ops->cursor_update(hw, dl->link,
			       loonggpu_bo_gpu_offset(bo) + new_state->fb->offsets[0],
			       new_state->crtc_x, new_state->crtc_y, true);
}

/*
 * Disable the cursor through format 0, as in the reference driver. The link
 * comes from the old state because a disabled plane has no new CRTC. The
 * cursor's hardware latch/drain contract still needs separate validation.
 */
static void loonggpu_cursor_atomic_disable(struct drm_plane *plane,
					   loonggpu_atomic_commit *state)
{
	struct drm_plane_state *old_state =
		drm_atomic_get_old_plane_state(state, plane);
	struct loonggpu_device *adev = to_loonggpu(plane->dev);
	struct loonggpu_dc_hw *hw = adev->dc_hw;
	struct loonggpu_display_link *dl;

	if (!old_state || !old_state->crtc || !hw || !hw->ops ||
	    !hw->ops->cursor_update)
		return;

	dl = loonggpu_crtc_to_link(old_state->crtc);

	if (hw->ops->cursor_update(hw, dl->link, 0, 0, 0, false))
		DRM_ERROR("DC link %u cursor disable failed\n", dl->link);
}

static int loonggpu_cursor_async_check(struct drm_plane *plane,
				       loonggpu_atomic_commit *state, bool flip)
{
	struct loonggpu_dc_hw *hw = to_loonggpu(plane->dev)->dc_hw;
	struct drm_plane_state *old = plane->state;
	struct drm_plane_state *next = drm_atomic_get_new_plane_state(state, plane);

	if (flip || !state->legacy_cursor_update || !hw || !hw->ops ||
	    !hw->ops->cursor_move || !old->visible || !next->visible ||
	    !old->fb || next->fb != old->fb || next->crtc != old->crtc ||
	    !to_loonggpu_plane_state(old)->scanout_bo)
		return -EINVAL;
	return 0;
}

static void loonggpu_cursor_async_update(struct drm_plane *plane,
					 loonggpu_atomic_commit *state)
{
	struct loonggpu_dc_hw *hw = to_loonggpu(plane->dev)->dc_hw;
	struct drm_plane_state *next = drm_atomic_get_new_plane_state(state, plane);
	struct drm_plane_state *live = plane->state;
	struct loonggpu_display_link *dl = loonggpu_crtc_to_link(live->crtc);

	live->crtc_x = next->crtc_x;
	live->crtc_y = next->crtc_y;
	live->src = next->src;
	live->dst = next->dst;
	hw->ops->cursor_move(hw, dl->link, live->crtc_x, live->crtc_y);
}

static const struct drm_plane_helper_funcs loonggpu_cursor_helper_funcs = {
	.atomic_async_check = loonggpu_cursor_async_check,
	.atomic_async_update = loonggpu_cursor_async_update,
	.atomic_check = loonggpu_cursor_atomic_check,
	.atomic_update = loonggpu_cursor_atomic_update,
	.atomic_disable = loonggpu_cursor_atomic_disable,
	.prepare_fb = loonggpu_plane_prepare_fb,
	.cleanup_fb = loonggpu_plane_cleanup_fb,
};

static const struct drm_plane_funcs loonggpu_cursor_plane_funcs = {
	.update_plane = drm_atomic_helper_update_plane,
	.disable_plane = drm_atomic_helper_disable_plane,
	.destroy = drm_plane_cleanup,
	.reset = loonggpu_plane_reset,
	.atomic_duplicate_state = loonggpu_plane_duplicate_state,
	.atomic_destroy_state = loonggpu_plane_destroy_state,
};

/* ---------------------------------------------------------------- */
/* CRTC                                                             */
/* ---------------------------------------------------------------- */

static enum drm_mode_status
loonggpu_crtc_mode_valid(struct drm_crtc *crtc,
			const struct drm_display_mode *mode)
{
	struct loonggpu_device *adev = to_loonggpu(crtc->dev);
	struct loonggpu_dc_hw *hw = adev->dc_hw;
	struct loonggpu_display_link *dl = loonggpu_crtc_to_link(crtc);

	if (mode->flags & DRM_MODE_FLAG_INTERLACE)
		return MODE_NO_INTERLACE;
	if (mode->flags & DRM_MODE_FLAG_DBLSCAN)
		return MODE_NO_DBLESCAN;
	/*
	 * The backend programs one progressive raster with separate H/V sync.
	 * It does not program composite sync, horizontal skew or stereo timing
	 * and transport metadata. The core accepts these flags, so reject them
	 * here instead of silently programming a different mode.
	 */
	if (mode->flags & (DRM_MODE_FLAG_DBLCLK | DRM_MODE_FLAG_CLKDIV2 |
			   DRM_MODE_FLAG_CSYNC | DRM_MODE_FLAG_PCSYNC |
			   DRM_MODE_FLAG_NCSYNC | DRM_MODE_FLAG_HSKEW |
			   DRM_MODE_FLAG_3D_MASK) || mode->vscan > 1)
		return MODE_BAD;
	if (mode->clock <= 0)
		return MODE_CLOCK_LOW;
	/* The desktop framebuffer limits are independent of one pipe's raster. */
	if (mode->hdisplay > LOONGGPU_DC_MAX_WIDTH)
		return MODE_BAD_HVALUE;
	if (mode->vdisplay > LOONGGPU_DC_MAX_HEIGHT)
		return MODE_BAD_VVALUE;
	if (mode->htotal > LOONGGPU_CRTC_HTOTAL_MASK ||
	    mode->hsync_end > LOONGGPU_CRTC_HSYNC_END_MASK)
		return MODE_BAD_HVALUE;
	if (mode->vtotal > LOONGGPU_CRTC_VTOTAL_MASK ||
	    mode->vsync_end > LOONGGPU_CRTC_VSYNC_END_MASK)
		return MODE_BAD_VVALUE;
	if (hw && hw->ops && hw->ops->mode_valid)
		return hw->ops->mode_valid(hw, dl->link, mode);
	return MODE_OK;
}

static int loonggpu_crtc_atomic_check(struct drm_crtc *crtc,
				      loonggpu_atomic_commit *state)
{
	struct drm_crtc_state *crtc_state;
	const struct drm_display_mode *mode;

	crtc_state = drm_atomic_get_new_crtc_state(state, crtc);
	if (!crtc_state || !crtc_state->enable)
		return 0;

	mode = &crtc_state->mode;
	if (!mode->hdisplay && !mode->vdisplay)
		return 0;

	/*
	 * Manual 27.4.17-27.4.20: HDisplay and Hsync carry 13-bit fields
	 * (Display[12:0], Total[12:0], Start[12:0], End[12:0]) and VDisplay/VSync
	 * 12-bit ones.  The register write masks the value, so an oversized mode
	 * would commit successfully and then scan a different timing than the one
	 * userspace asked for; reject it instead of truncating silently.
	 */
	if (mode->hdisplay > LOONGGPU_CRTC_HPIXEL_MASK ||
	    mode->htotal > LOONGGPU_CRTC_HTOTAL_MASK ||
	    mode->hsync_start > LOONGGPU_CRTC_HSYNC_START_MASK ||
	    mode->hsync_end > LOONGGPU_CRTC_HSYNC_END_MASK ||
	    mode->vdisplay > LOONGGPU_CRTC_VPIXEL_MASK ||
	    mode->vtotal > LOONGGPU_CRTC_VTOTAL_MASK ||
	    mode->vsync_start > LOONGGPU_CRTC_VSYNC_START_MASK ||
	    mode->vsync_end > LOONGGPU_CRTC_VSYNC_END_MASK) {
		drm_dbg_kms(crtc->dev,
			    "mode %ux%u (%u,%u..%u / %u,%u..%u) exceeds the DC's 13/12-bit timing fields, refusing\n",
			    mode->hdisplay, mode->vdisplay, mode->htotal,
			    mode->hsync_start, mode->hsync_end, mode->vtotal,
			    mode->vsync_start, mode->vsync_end);
		return -EINVAL;
	}

	if (crtc_state->active)
		return drm_atomic_helper_check_crtc_primary_plane(crtc_state);

	return 0;
}

/* Native integrated output; no external bridge chip is implied. */
struct loonggpu_native_bridge {
	struct drm_bridge base;
	struct loonggpu_display_link *dl;
};

static struct loonggpu_display_link *
loonggpu_bridge_to_link(struct drm_bridge *bridge)
{
	return container_of(bridge, struct loonggpu_native_bridge, base)->dl;
}

static void loonggpu_bridge_pre_enable(struct drm_bridge *bridge,
				      loonggpu_atomic_commit *state)
{
	struct loonggpu_display_link *dl = loonggpu_bridge_to_link(bridge);
	struct drm_crtc *crtc = &dl->crtc;
	struct loonggpu_device *adev = to_loonggpu(crtc->dev);
	struct loonggpu_dc_hw *hw = adev->dc_hw;
	struct drm_crtc_state *new_state =
		drm_atomic_get_new_crtc_state(state, crtc);
	struct drm_plane_state *primary =
		drm_atomic_get_new_plane_state(state, crtc->primary);
	int ret;

	dl->output_prepared = false;
	dl->raster_enabled = false;
	if (!hw || !hw->ops || !primary || !primary->fb)
		return;

	/*
	 * Timing, pixel-clock selection, soft reset and PHY preparation are one
	 * ordered transaction on this integrated DC. Keep them together before
	 * raster enable; moving training alone ahead of the reset breaks it.
	 */
	if (hw->ops->crtc_mode_set) {
		ret = hw->ops->crtc_mode_set(hw, dl->link,
					     &new_state->adjusted_mode,
					     primary->fb->format->format);
		if (ret) {
			DRM_ERROR("DC link %u preparation failed: %d, pipe stays off\n",
				  dl->link, ret);
			loonggpu_record_restore_error(adev->display, state, ret);
			loonggpu_queue_modeset_retry(dl);
			return;
		}
		loonggpu_boot_dp_diff(hw, adev->display, dl->link);
	}
	dl->output_prepared = true;
}

static void loonggpu_crtc_atomic_enable(struct drm_crtc *crtc,
					loonggpu_atomic_commit *state)
{
	struct loonggpu_device *adev = to_loonggpu(crtc->dev);
	struct loonggpu_dc_hw *hw = adev->dc_hw;
	struct loonggpu_display_link *dl = loonggpu_crtc_to_link(crtc);
	int ret;

	if (!dl->output_prepared)
		return;
	if (hw->ops->crtc_enable) {
		ret = hw->ops->crtc_enable(hw, dl->link, true);
		if (ret) {
			DRM_ERROR("DC link %u raster enable failed: %d\n", dl->link, ret);
			loonggpu_record_restore_error(adev->display, state, ret);
			loonggpu_queue_modeset_retry(dl);
			return;
		}
	}
	dl->raster_enabled = true;
}

static void loonggpu_bridge_enable(struct drm_bridge *bridge,
				  loonggpu_atomic_commit *state)
{
	struct loonggpu_display_link *dl = loonggpu_bridge_to_link(bridge);
	struct drm_crtc *crtc = &dl->crtc;
	struct loonggpu_device *adev = to_loonggpu(crtc->dev);
	struct loonggpu_dc_hw *hw = adev->dc_hw;
	int ret;

	if (!dl->raster_enabled)
		goto out_event;
	if (hw->ops->link_enable) {
		ret = hw->ops->link_enable(hw, dl->link, true);
		if (ret) {
			/* Backend stops both fetch and transport on startup failure. */
			dl->raster_enabled = false;
			DRM_ERROR("DC link %u output enable failed: %d\n", dl->link, ret);
			loonggpu_record_restore_error(adev->display, state, ret);
			loonggpu_queue_modeset_retry(dl);
			goto out_event;
		}
	}
	if (loonggpu_dp_boot_clone)
		loonggpu_boot_dp_clone(hw, adev->display, dl->link);
	if (adev->display->vblank_initialized)
		drm_crtc_vblank_on(crtc);
	if (hw->irq_installed &&
	    (adev->display->hardware_vblank ||
	     (loonggpu_dc_vsync_arm &
	      BIT(loonggpu_dc_crtc_index(hw->link_type, dl->link)))))
		loonggpu_link_set_vsync_irq(hw, dl->link, true);

out_event:
	/*
	 * Publish only after the output's startup check. On failure vblank stays
	 * off and the helper sends the event directly to unblock dependencies;
	 * link-status and the restore error carry failure, not the flip event.
	 */
	drm_crtc_vblank_atomic_flush(crtc, state);
}

static void loonggpu_bridge_post_disable(struct drm_bridge *bridge,
					loonggpu_atomic_commit *state)
{
	struct loonggpu_display_link *dl = loonggpu_bridge_to_link(bridge);
	struct loonggpu_device *adev = to_loonggpu(dl->crtc.dev);
	struct loonggpu_dc_hw *hw = adev->dc_hw;

	/* Preserve the established order: stop raster before TX / backlight. */
	if (hw && hw->ops && hw->ops->link_enable &&
	    hw->ops->link_enable(hw, dl->link, false))
		DRM_ERROR("DC link %u output disable failed\n", dl->link);
	dl->output_prepared = false;
	dl->raster_enabled = false;
}

static const struct drm_bridge_funcs loonggpu_bridge_funcs = {
	.atomic_pre_enable = loonggpu_bridge_pre_enable,
	.atomic_enable = loonggpu_bridge_enable,
	.atomic_post_disable = loonggpu_bridge_post_disable,
	.atomic_reset = drm_atomic_helper_bridge_reset,
	.atomic_duplicate_state = drm_atomic_helper_bridge_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_bridge_destroy_state,
};

static void loonggpu_crtc_atomic_disable(struct drm_crtc *crtc,
					 loonggpu_atomic_commit *state)
{
	struct loonggpu_device *adev = to_loonggpu(crtc->dev);
	struct loonggpu_dc_hw *hw = adev->dc_hw;
	struct loonggpu_display_link *dl = loonggpu_crtc_to_link(crtc);

	(void)state;

	drm_dbg_kms(crtc->dev, "crtc_disable: crtc %u link %u dc %u\n",
		    crtc->base.id, dl->link,
		    hw ? loonggpu_dc_crtc_index(hw->link_type, dl->link) : 0);

	if (hw && hw->irq_installed)
		loonggpu_link_set_vsync_irq(hw, dl->link, false);
	if (adev->display && adev->display->vblank_initialized)
		drm_crtc_vblank_off(crtc);

	if (hw && hw->ops && hw->ops->crtc_enable &&
	    hw->ops->crtc_enable(hw, dl->link, false))
		DRM_ERROR("DC link %u disable failed\n", dl->link);
}

static void loonggpu_crtc_atomic_flush(struct drm_crtc *crtc,
				       loonggpu_atomic_commit *state)
{
	struct drm_crtc_state *new_state =
		drm_atomic_get_new_crtc_state(state, crtc);

	/*
	 * The default commit tail flushes planes before modeset enables. With
	 * vblank still off the helper would send a modeset event immediately,
	 * before programming the new timing or enabling its output. Defer it to
	 * bridge enable; flips and disabling commits complete here as usual.
	 */
	if (new_state->active && drm_atomic_crtc_needs_modeset(new_state))
		return;

	drm_crtc_vblank_atomic_flush(crtc, state);
}

/*
 * LOONGGPU_DELTA: LG200 scan position has Y in [31:16] and X in [15:0],
 * opposite to the labels in manual 27.4.22. Both eDP and HDMI IRQ samples
 * match this layout, also used by the vendor's dc_crtc_get_scanoutpos().
 * X counts pixel pairs: its observed wrap is htotal / 2 on eDP 1920x1200
 * and HDMI 1920x1080 and 1024x768. DRM expects pixel units.
 * These observations do not establish the active scan origin or align the
 * vsync counter with vblank start. Keep precise timestamps disabled for now.
 */
static bool loonggpu_crtc_get_scanout_position(struct drm_crtc *crtc,
					       bool in_vblank_irq,
					       int *vpos, int *hpos,
					       ktime_t *stime, ktime_t *etime,
					       const struct drm_display_mode *mode)
{
	struct loonggpu_device *adev = to_loonggpu(crtc->dev);
	struct loonggpu_display_link *dl = loonggpu_crtc_to_link(crtc);
	struct loonggpu_dc_hw *hw = adev->dc_hw;
	const struct loonggpu_dc_crtc_regs *regs;
	u32 pos;

	(void)in_vblank_irq;
	if (!hw || !hw->regs)
		return false;

	if (stime)
		*stime = ktime_get();
	regs = &hw->regs->crtc[loonggpu_dc_crtc_index(hw->link_type, dl->link)];
	pos = loonggpu_dc_read32(hw, regs->display_pos);
	if (etime)
		*etime = ktime_get();

	*hpos = (int)(pos & 0xffff) * 2;
	*vpos = (int)(pos >> 16);
	if (*hpos >= mode->crtc_htotal || *vpos >= mode->crtc_vtotal)
		return false;
	if (*vpos >= mode->crtc_vdisplay)
		*vpos -= mode->crtc_vtotal;
	return true;
}

static const struct drm_crtc_helper_funcs loonggpu_crtc_helper_funcs = {
	.mode_valid = loonggpu_crtc_mode_valid,
	.atomic_check = loonggpu_crtc_atomic_check,
	.atomic_enable = loonggpu_crtc_atomic_enable,
	.atomic_disable = loonggpu_crtc_atomic_disable,
	.atomic_flush = loonggpu_crtc_atomic_flush,
	.get_scanout_position = loonggpu_crtc_get_scanout_position,
};

static u32 loonggpu_crtc_get_vblank_counter(struct drm_crtc *crtc);
static int loonggpu_crtc_enable_vblank(struct drm_crtc *crtc);
static void loonggpu_crtc_disable_vblank(struct drm_crtc *crtc);

static bool loonggpu_crtc_get_vblank_timestamp(struct drm_crtc *crtc,
					     int *max_error, ktime_t *vblank_time,
					     bool in_vblank_irq)
{
	if (!to_loonggpu(crtc->dev)->display->hardware_vblank)
		return drm_crtc_vblank_helper_get_vblank_timestamp_from_timer(
			crtc, max_error, vblank_time, in_vblank_irq);

	/* The raw scan-position counter's origin still needs HW validation. */
	return false;
}

static const struct drm_crtc_funcs loonggpu_crtc_funcs = {
	.get_vblank_counter = loonggpu_crtc_get_vblank_counter,
	.get_vblank_timestamp = loonggpu_crtc_get_vblank_timestamp,
	.enable_vblank = loonggpu_crtc_enable_vblank,
	.disable_vblank = loonggpu_crtc_disable_vblank,
	.destroy = drm_crtc_cleanup,
	.set_config = drm_atomic_helper_set_config,
	.page_flip = drm_atomic_helper_page_flip,
	.reset = drm_atomic_helper_crtc_reset,
	.atomic_duplicate_state = drm_atomic_helper_crtc_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_crtc_destroy_state,
};

/* ---------------------------------------------------------------- */
/* Connector and encoder                                            */
/* ---------------------------------------------------------------- */

static enum drm_connector_status
loonggpu_connector_detect(struct drm_connector *connector, bool force)
{
	struct loonggpu_device *adev = to_loonggpu(connector->dev);
	struct loonggpu_dc_hw *hw = adev->dc_hw;
	struct loonggpu_display_link *dl = loonggpu_connector_to_link(connector);
	u32 link = dl->link;

	(void)force;

	if (!hw)
		return connector_status_disconnected;

	/*
	 * Manual 27.4.31: the DC reports HDMI hotplug in its own status register,
	 * bit 0 for HDMI0.  That is the authoritative answer for an HDMI link - a
	 * DDC probe only says whether the sink answers, not whether the cable is
	 * plugged in.
	 */
	if (hw->link_type[link] == LOONGGPU_DC_LINK_HDMI && hw->regs) {
		/*
		 * HPSR is a DC-global register at 0xD0 (manual 27.4.31) with one bit
		 * per HDMI interface.  Which interface a link maps to is vendor
		 * topology (UNRESOLVED in chapter 27): this board wires HDMI to
		 * interface 0, and only that bit exists in the table.
		 */
		u32 hp = loonggpu_dc_read32(hw,
					    hw->regs->global.hdmi_hp_stat);

		return (hp & BIT(0)) ? connector_status_connected :
				       connector_status_disconnected;
	}

	/*
	 * A panel whose EDID the VBIOS ships inside the connector record has no
	 * DDC to probe: a valid record is the presence evidence (the vendor
	 * driver reports that link as hotplug "connected", edid_method
	 * "vbios").
	 */
	if (hw->edid_valid[link])
		return connector_status_connected;

	/* A fixed panel can answer DPCD even if its VBIOS EDID is absent. */
	if (hw->link_type[link] == LOONGGPU_DC_LINK_EDP && hw->dp_sink[link])
		return connector_status_connected;

	/* A DP/eDP link carries EDID over AUX, never over the DDC adapter. */
	if (hw->link_type[link] == LOONGGPU_DC_LINK_EDP ||
	    hw->link_type[link] == LOONGGPU_DC_LINK_DP)
		return connector_status_disconnected;

	if (!connector->ddc)
		return connector_status_disconnected;

	return drm_probe_ddc(connector->ddc) ?
		connector_status_connected : connector_status_disconnected;
}

/*
 * Describe the saved firmware timing as a DRM mode.
 *
 * The registers hold what the firmware programmed: HDisplay carries the visible
 * width in bits 12:0 and the total in 28:16, Hsync the start in 12:0 and the end
 * in 28:16 (same for the vertical registers, manual 27.4.17-27.4.20).  The pixel
 * clock is the PHY's 2700 MHz reference divided by the saved N/F pair in
 * phy_cfg12. A live divider may belong to a later modeset, so it must not be
 * combined with the boot raster when the connector is probed again.
 */
static bool loonggpu_internal_panel_mode(struct loonggpu_dc_hw *hw, u32 link,
					 struct drm_connector *connector)
{
	struct drm_display_mode *mode;
	u32 hd, hs, vd, vs, n, f;
	u64 clock;

	if (!hw->boot_timing[link].valid || !hw->boot_link[link].valid)
		return false;

	hd = hw->boot_timing[link].hdisplay;
	hs = hw->boot_timing[link].hsync;
	vd = hw->boot_timing[link].vdisplay;
	vs = hw->boot_timing[link].vsync;

	/* Manual 27.4.17/27.4.19: Display is 13 bits wide horizontally, 12 vertically. */
	if (!(hd & LOONGGPU_CRTC_HPIXEL_MASK) || !(vd & LOONGGPU_CRTC_VPIXEL_MASK))
		return false;

	/* phy_cfg12 = BIT(31) | F << 8 | N, N in bits 0:7. */
	n = hw->boot_link[link].phy_cfg12 & 0xff;
	f = (hw->boot_link[link].phy_cfg12 >> 8) & 0xffff;
	if (!n)
		return false;
	clock = 2700000ull * 65536 / ((u64)n * 65536 + f);

	mode = drm_mode_create(connector->dev);
	if (!mode)
		return false;

	mode->hdisplay = hd & LOONGGPU_CRTC_HPIXEL_MASK;
	mode->htotal = (hd >> LOONGGPU_CRTC_HTOTAL_SHIFT) &
		       LOONGGPU_CRTC_HTOTAL_MASK;
	mode->hsync_start = hs & LOONGGPU_CRTC_HSYNC_START_MASK;
	mode->hsync_end = (hs >> LOONGGPU_CRTC_HSYNC_END_SHIFT) &
			  LOONGGPU_CRTC_HSYNC_END_MASK;
	mode->vdisplay = vd & LOONGGPU_CRTC_VPIXEL_MASK;
	mode->vtotal = (vd >> LOONGGPU_CRTC_VTOTAL_SHIFT) &
		       LOONGGPU_CRTC_VTOTAL_MASK;
	mode->vsync_start = vs & LOONGGPU_CRTC_VSYNC_START_MASK;
	mode->vsync_end = (vs >> LOONGGPU_CRTC_VSYNC_END_SHIFT) &
			  LOONGGPU_CRTC_VSYNC_END_MASK;

	mode->clock = (int)clock;
	mode->type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED;
	if (hs & BIT(31))
		mode->flags |= DRM_MODE_FLAG_NHSYNC;
	else
		mode->flags |= DRM_MODE_FLAG_PHSYNC;
	if (vs & BIT(31))
		mode->flags |= DRM_MODE_FLAG_NVSYNC;
	else
		mode->flags |= DRM_MODE_FLAG_PVSYNC;

	drm_mode_set_name(mode);
	drm_mode_probed_add(connector, mode);

	DRM_INFO("LG200 DC: link %u uses firmware mode fallback: %s (%d kHz)\n",
		 link, mode->name, mode->clock);

	return true;
}

static int loonggpu_vbios_edid_read_block(void *context, u8 *buf,
					  unsigned int block, size_t len)
{
	struct drm_connector *connector = context;
	struct loonggpu_dc_hw *hw = to_loonggpu(connector->dev)->dc_hw;
	u32 link = loonggpu_connector_to_link(connector)->link;

	if (!hw || !hw->edid_valid[link])
		return -ENODEV;
	if (block >= sizeof(hw->edid[link]) / EDID_LENGTH ||
	    block > hw->edid[link][126] || len > EDID_LENGTH)
		return -EINVAL;

	memcpy(buf, hw->edid[link] + block * EDID_LENGTH, len);
	return 0;
}

static int loonggpu_connector_get_modes(struct drm_connector *connector)
{
	struct loonggpu_device *adev = to_loonggpu(connector->dev);
	struct loonggpu_dc_hw *hw = adev->dc_hw;
	struct loonggpu_display_link *dl = loonggpu_connector_to_link(connector);
	const struct drm_edid *edid = NULL;
	u32 link = dl->link;
	int count, ret;

	if (hw && (hw->edid_valid[link] ||
		   hw->link_type[link] == LOONGGPU_DC_LINK_EDP))
		/* Retain the standard debugfs/firmware EDID override priority. */
		edid = drm_edid_read_custom(connector, loonggpu_vbios_edid_read_block,
					    connector);
	else if (connector->ddc)
		edid = drm_edid_read_ddc(connector, connector->ddc);

	ret = drm_edid_connector_update(connector, edid);
	count = ret ? 0 : drm_edid_connector_add_modes(connector);
	drm_edid_free(edid);
	if (hw)
		hw->bus_flags[link] = connector->display_info.bus_flags;
	if (ret)
		return 0;

	/* Firmware timing is a fallback, not evidence that AUX is absent. */
	if (!count && hw && hw->link_type[link] == LOONGGPU_DC_LINK_EDP &&
	    loonggpu_internal_panel_mode(hw, link, connector))
		return 1;

	return count;
}

static enum drm_mode_status
loonggpu_connector_mode_valid(struct drm_connector *connector,
			      const struct drm_display_mode *mode)
{
	const struct drm_display_info *info = &connector->display_info;
	struct loonggpu_dc_hw *hw = to_loonggpu(connector->dev)->dc_hw;
	u32 link = loonggpu_connector_to_link(connector)->link;

	/* RGB 8bpc transport: TMDS and pixel clocks have the same rate. */
	if (connector->connector_type == DRM_MODE_CONNECTOR_HDMIA &&
	    info->max_tmds_clock > 0 && mode->clock > info->max_tmds_clock)
		return MODE_CLOCK_HIGH;

	/*
	 * DPCD is read before KMS registration and remains immutable here. Do not
	 * perform AUX I/O from validation. Training rechecks the live receiver;
	 * an external-DP hotplug implementation must refresh this cache before
	 * publishing a new sink. Keep firmware-only panel fallback if unknown.
	 */
	if (hw && hw->dp_sink[link] &&
	    (hw->link_type[link] == LOONGGPU_DC_LINK_EDP ||
	     hw->link_type[link] == LOONGGPU_DC_LINK_DP))
		return loonggpu_dc_dp_sink_mode_valid(mode, hw->dpcd[link]);

	return MODE_OK;
}

static int loonggpu_connector_late_register(struct drm_connector *connector)
{
	struct loonggpu_dc_hw *hw = to_loonggpu(connector->dev)->dc_hw;
	u32 link = loonggpu_connector_to_link(connector)->link;
	struct loonggpu_dc_aux *aux;
	int ret;

	if (!hw || (hw->link_type[link] != LOONGGPU_DC_LINK_EDP &&
		    hw->link_type[link] != LOONGGPU_DC_LINK_DP))
		return 0;
	aux = &hw->aux[link];
	aux->base.dev = connector->kdev;
	aux->base.drm_dev = connector->dev;
	ret = drm_dp_aux_register(&aux->base);
	if (!ret)
		aux->registered = true;
	return ret;
}

static void loonggpu_connector_early_unregister(struct drm_connector *connector)
{
	struct loonggpu_dc_hw *hw = to_loonggpu(connector->dev)->dc_hw;
	struct loonggpu_display_link *dl = loonggpu_connector_to_link(connector);
	u32 link = dl->link;
	struct loonggpu_dc_aux *aux;

	loonggpu_cancel_modeset_retry(dl);
	if (!hw)
		return;
	aux = &hw->aux[link];
	if (aux->registered) {
		drm_dp_aux_unregister(&aux->base);
		aux->registered = false;
	}
	aux->base.dev = &hw->pdev->dev;
}

static const struct drm_connector_funcs loonggpu_connector_funcs = {
	.detect = loonggpu_connector_detect,
	.fill_modes = drm_helper_probe_single_connector_modes,
	.destroy = drm_connector_cleanup,
	.late_register = loonggpu_connector_late_register,
	.early_unregister = loonggpu_connector_early_unregister,
	.reset = drm_atomic_helper_connector_reset,
	.atomic_duplicate_state = drm_atomic_helper_connector_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_connector_destroy_state,
};

static const struct drm_connector_helper_funcs loonggpu_connector_helper_funcs = {
	.get_modes = loonggpu_connector_get_modes,
	.mode_valid = loonggpu_connector_mode_valid,
};

static void loonggpu_encoder_destroy(struct drm_encoder *encoder)
{
	struct loonggpu_display_link *dl =
		container_of(encoder, struct loonggpu_display_link, encoder);

	/* Core cleanup detaches the bridge and destroys its atomic state. */
	drm_encoder_cleanup(encoder);
	if (dl->bridge) {
		drm_bridge_remove(dl->bridge);
		dl->bridge = NULL;
	}
}

static const struct drm_encoder_funcs loonggpu_encoder_funcs = {
	.destroy = loonggpu_encoder_destroy,
};

/* ---------------------------------------------------------------- */
/* Display interrupt                                                */
/* ---------------------------------------------------------------- */

static irqreturn_t loonggpu_dc_irq_handler(int irq, void *arg)
{
	struct loonggpu_display *disp = arg;
	struct loonggpu_dc_hw *hw = to_loonggpu(disp->drm)->dc_hw;
	u32 status, status1, intr;
	unsigned long flags;
	bool hpd = false;

	if (!hw)
		return IRQ_NONE;

	spin_lock_irqsave(&hw->irq_lock, flags);
	intr = loonggpu_dc_read32(hw, hw->regs->global.intr);
	status = (intr & LOONGGPU_DC_IRQ_STATUS_MASK) & (intr >> 16);
	status1 = loonggpu_dc_read32(hw, hw->regs->global.intr_1) &
		  loonggpu_dc_read32(hw, hw->regs->global.intr_en) &
		  LOONGGPU_DC_IRQ1_MASK;
	if (status)
		loonggpu_dc_write32(hw, hw->regs->global.intr,
				    (intr & LOONGGPU_DC_IRQ_ENABLE_MASK) | status);
	if (status1)
		loonggpu_dc_write32(hw, hw->regs->global.intr_1, status1);
	spin_unlock_irqrestore(&hw->irq_lock, flags);

	if (!status && !status1)
		return IRQ_NONE;

	atomic64_inc(&disp->irq_count);

	{
		u32 i;

		/*
		 * The link array is compacted by the VBIOS (a machine may only
		 * populate link 1), so each object is matched against the link
		 * number it was built for.  The vsync *bit* depends on the DC block
		 * that link scans through (manual 27.3: DC0 = eDP, DC1 = HDMI/DP),
		 * which is why it is looked up instead of being hardcoded to the
		 * link index.
		 */
		for (i = 0; i < disp->count; i++) {
			struct loonggpu_display_link *dl = &disp->link[i];

			if (!(status & loonggpu_link_vsync_status(hw,
								  dl->link)))
				continue;

			dl->vblank_irqs++;
			if (disp->hardware_vblank)
				loonggpu_flip_vblank(dl);
		}
	}

	if (status & LOONGGPU_DC_IRQ_HPD_MASK)
		hpd = true;

	/* Long HPD and short link-status pulses both require a reprobe. */
	if (status1)
		hpd = true;

	if (hpd) {
		atomic64_inc(&disp->hpd_irq_count);
		schedule_work(&disp->hpd_work);
	}

	return IRQ_HANDLED;
}

static u32 loonggpu_crtc_get_vblank_counter(struct drm_crtc *crtc)
{
	struct loonggpu_device *adev = to_loonggpu(crtc->dev);
	struct loonggpu_dc_hw *hw = adev->dc_hw;
	struct loonggpu_display_link *dl = loonggpu_crtc_to_link(crtc);
	u32 dc;

	/* A DC without a register layer (a generation whose init failed) has no
	 * counter to read; report 0 instead of dereferencing a NULL table. */
	if (!hw || !hw->regs || !hw->mmio ||
	    !adev->display->hardware_vblank)
		return 0;

	/* The counter is a per-DC register (0xD8 + 0x400 * dc). */
	dc = loonggpu_dc_crtc_index(hw->link_type, dl->link);

	return loonggpu_dc_read32(hw, hw->regs->crtc[dc].vsync_counter);
}

static int loonggpu_crtc_enable_vblank(struct drm_crtc *crtc)
{
	struct loonggpu_device *adev = to_loonggpu(crtc->dev);
	struct loonggpu_dc_hw *hw = adev->dc_hw;
	struct loonggpu_display_link *dl = loonggpu_crtc_to_link(crtc);

	/*
	 * Never arm an interrupt source without a handler: with dc_irq=0 the DC
	 * line is not requested, and an armed vsync enable would leave the line
	 * asserted for nobody to acknowledge. Use the core timer unless the
	 * hardware vblank source was successfully initialized.
	 */
	if (!adev->display->hardware_vblank)
		return drm_crtc_vblank_helper_enable_vblank_timer(crtc);
	if (!hw || !hw->irq_installed)
		return -ENODEV;

	loonggpu_link_set_vsync_irq(hw, dl->link, true);

	return 0;
}

static void loonggpu_crtc_disable_vblank(struct drm_crtc *crtc)
{
	struct loonggpu_device *adev = to_loonggpu(crtc->dev);
	struct loonggpu_dc_hw *hw = adev->dc_hw;
	struct loonggpu_display_link *dl = loonggpu_crtc_to_link(crtc);

	if (!adev->display->hardware_vblank) {
		drm_crtc_vblank_helper_disable_vblank_timer(crtc);
		return;
	}
	if (!hw || !hw->irq_installed)
		return;

	loonggpu_link_set_vsync_irq(hw, dl->link, false);
}

/* ---------------------------------------------------------------- */
/* Init                                                             */
/* ---------------------------------------------------------------- */

static int loonggpu_native_bridge_init(struct drm_device *drm,
				       struct loonggpu_display_link *dl, int type)
{
	struct loonggpu_native_bridge *native;
	int ret;

	/* The allocator's devm reference and the attachment reference are distinct.
	 * Registration is removed by encoder destruction, also on partial probe.
	 */
	native = devm_drm_bridge_alloc(drm->dev, struct loonggpu_native_bridge,
				       base, &loonggpu_bridge_funcs);
	if (IS_ERR(native))
		return PTR_ERR(native);
	native->dl = dl;
	native->base.type = type;
	dl->bridge = &native->base;
	drm_bridge_add(dl->bridge);
	ret = drm_bridge_attach(&dl->encoder, dl->bridge, NULL,
				DRM_BRIDGE_ATTACH_NO_CONNECTOR);
	if (ret)
		return ret;


	return 0;
}

static int loonggpu_display_link_init(struct loonggpu_device *adev,
					struct loonggpu_display_link *dl,
					u32 link)
{
	struct drm_device *drm = &adev->drm;
	struct loonggpu_dc_hw *hw = adev->dc_hw;
	struct i2c_adapter *ddc = NULL;
	int type = DRM_MODE_CONNECTOR_Unknown;
	int ret;

	dl->link = link;
	spin_lock_init(&dl->flip_lock);
	INIT_WORK(&dl->modeset_retry_work, loonggpu_modeset_retry_work);
	INIT_WORK(&dl->flip_release_work, loonggpu_flip_release_work);

	if (hw && hw->ops && hw->ops->get_ddc)
		ddc = hw->ops->get_ddc(hw, link);

	switch (hw ? hw->link_type[link] : LOONGGPU_DC_LINK_HDMI) {
	case LOONGGPU_DC_LINK_EDP:
		type = DRM_MODE_CONNECTOR_eDP;
		break;
	case LOONGGPU_DC_LINK_DP:
		type = DRM_MODE_CONNECTOR_DisplayPort;
		break;
	case LOONGGPU_DC_LINK_HDMI:
	default:
		type = DRM_MODE_CONNECTOR_HDMIA;
		break;
	}

	ret = drm_universal_plane_init(drm, &dl->primary, 0,
				       &loonggpu_plane_funcs,
				       loonggpu_primary_formats,
				       ARRAY_SIZE(loonggpu_primary_formats),
				       loonggpu_primary_modifiers,
				       DRM_PLANE_TYPE_PRIMARY, NULL);
	if (ret)
		return ret;
	drm_plane_helper_add(&dl->primary, &loonggpu_plane_helper_funcs);
	drm_plane_enable_fb_damage_clips(&dl->primary);

	ret = drm_universal_plane_init(drm, &dl->cursor, 0,
				       &loonggpu_cursor_plane_funcs,
				       loonggpu_cursor_formats,
				       ARRAY_SIZE(loonggpu_cursor_formats),
				       loonggpu_primary_modifiers, DRM_PLANE_TYPE_CURSOR, NULL);
	if (ret)
		return ret;
	drm_plane_helper_add(&dl->cursor, &loonggpu_cursor_helper_funcs);
	drm_plane_enable_fb_damage_clips(&dl->cursor);

	ret = drm_crtc_init_with_planes(drm, &dl->crtc, &dl->primary,
					&dl->cursor, &loonggpu_crtc_funcs,
					NULL);
	if (ret)
		return ret;
	drm_crtc_helper_add(&dl->crtc, &loonggpu_crtc_helper_funcs);

	/* A plane on this CRTC is the only scanout path it has. */
	dl->primary.possible_crtcs = drm_crtc_mask(&dl->crtc);
	dl->cursor.possible_crtcs = drm_crtc_mask(&dl->crtc);

	ret = drm_encoder_init(drm, &dl->encoder, &loonggpu_encoder_funcs,
			       DRM_MODE_ENCODER_TMDS, NULL);
	if (ret)
		return ret;
	dl->encoder.possible_crtcs = drm_crtc_mask(&dl->crtc);

	ret = loonggpu_native_bridge_init(drm, dl, type);
	if (ret)
		return ret;

	/*
	 * Only an HDMI connector gets a DDC adapter: that is the link whose EDID
	 * is read over i2c (VBIOS edid_method "i2c").  A DP/eDP link reads EDID
	 * over AUX or ships it in the VBIOS record, and the vendor driver creates
	 * no i2c adapter for the internal-panel link at all.
	 */
	if (ddc && type == DRM_MODE_CONNECTOR_HDMIA)
		ret = drm_connector_init_with_ddc(drm, &dl->connector,
						  &loonggpu_connector_funcs,
						  type, ddc);
	else
		ret = drm_connector_init(drm, &dl->connector,
					 &loonggpu_connector_funcs, type);
	if (ret)
		return ret;
	drm_connector_helper_add(&dl->connector,
				 &loonggpu_connector_helper_funcs);

	ret = drm_connector_attach_encoder(&dl->connector, &dl->encoder);
	if (ret)
		return ret;

	/*
	 * Fixed panels do not need connection polling. Keep a polling fallback
	 * for external connectors until an HPD handler is installed.
	 */
	if (type != DRM_MODE_CONNECTOR_eDP)
		dl->connector.polled = DRM_CONNECTOR_POLL_CONNECT |
				       DRM_CONNECTOR_POLL_DISCONNECT;
	if (type == DRM_MODE_CONNECTOR_HDMIA)
		dl->connector.polled |= DRM_CONNECTOR_POLL_HPD;

	return 0;
}

/*
 * File-scope storage: a block-scope compound literal has automatic storage
 * duration, and the mode-config callbacks outlive this function.  Storing
 * &(const struct ...){...} here left drm->mode_config.funcs pointing at a dead
 * stack frame; the first connector that actually had modes then dereferenced
 * it during mode validation and called a garbage function pointer (observed on
 * hardware 2026-11-10 as "Reserved instruction in kernel code" from
 * __drm_helper_update_and_validate() inside modetest).
 */
static int loonggpu_display_atomic_check(struct drm_device *drm,
					loonggpu_atomic_commit *state)
{
	struct loonggpu_device *adev = to_loonggpu(drm);
	struct loonggpu_display *disp = adev->display;
	struct drm_plane *plane;
	struct drm_plane_state *old_plane_state, *new_plane_state;
	unsigned int used = 0;
	int p;
	u32 i;

	int ret;

	/* Stride and format are shared by both banks, not latched per buffer. */
	for_each_oldnew_plane_in_state(state, plane, old_plane_state,
				      new_plane_state, p) {
		struct drm_crtc_state *cs;
		struct drm_framebuffer *old_fb = old_plane_state->fb;
		struct drm_framebuffer *new_fb = new_plane_state->fb;

		if (plane->type != DRM_PLANE_TYPE_PRIMARY || !old_fb || !new_fb ||
		    !new_plane_state->crtc)
			continue;
		if (old_fb->pitches[0] == new_fb->pitches[0] &&
		    old_fb->format->format == new_fb->format->format)
			continue;

		cs = drm_atomic_get_crtc_state(state, new_plane_state->crtc);
		if (IS_ERR(cs))
			return PTR_ERR(cs);
		cs->mode_changed = true;
	}

	/*
	 * Only modesets can change physical-DC ownership. Adding unrelated CRTC
	 * states to a page flip violates the core's !allow_modeset contract and
	 * unnecessarily serializes independent displays. The helper rejects any
	 * attempted routing/enable change without ALLOW_MODESET below.
	 */
	if (!state->allow_modeset || state->legacy_cursor_update)
		goto check;

	for (i = 0; i < disp->count; i++) {
		struct loonggpu_display_link *dl = &disp->link[i];
		struct drm_crtc_state *cs;
		u32 dc = loonggpu_dc_crtc_index(adev->dc_hw->link_type, dl->link);

		cs = drm_atomic_get_crtc_state(state, &dl->crtc);
		if (IS_ERR(cs))
			return PTR_ERR(cs);
		if (!cs->enable)
			continue;
		if (used & BIT(dc))
			return -EINVAL;
		used |= BIT(dc);
	}

check:
	ret = drm_atomic_helper_check(drm, state);
	/* Only in-place motion can bypass the old framebuffer drain. */
	if (!state->async_update)
		state->legacy_cursor_update = false;
	return ret;
}

static const struct drm_mode_config_funcs loonggpu_mode_config_funcs = {
	.fb_create = drm_gem_fb_create_with_dirty,
	.atomic_check = loonggpu_display_atomic_check,
	.atomic_commit = drm_atomic_helper_commit,
};

static void loonggpu_atomic_commit_tail(loonggpu_atomic_commit *state)
{
	struct drm_crtc *crtc;
	struct drm_crtc_state *old_state, *new_state;
	int i;

	/*
	 * The default tail waits for another vblank before releasing old BOs.
	 * hw_done/flip_done can both precede that wait, so normal dependencies
	 * alone let a following modeset stop the clock underneath it. Drain
	 * that CRTC's previous cleanup before disabling/reprogramming its pipe.
	 * Ordinary flips keep their overlap and the conservative BO wait stays.
	 * The old state owns this commit reference until our hw_done below.
	 */
	for_each_oldnew_crtc_in_state(state, crtc, old_state, new_state, i) {
		if (!old_state->active || !old_state->commit ||
		    !drm_atomic_crtc_needs_modeset(new_state))
			continue;

		if (!wait_for_completion_timeout(&old_state->commit->cleanup_done,
						 10 * HZ))
			drm_err(state->dev, "[CRTC:%d:%s] prior cleanup timed out\n",
				crtc->base.id, crtc->name);
	}

	/*
	 * The generic tail enables the CRTC before bridge pre_enable. This DC
	 * gets its pixel clock from the native transport, so prepare that first.
	 * Retain the core plane/fake-vblank/hw_done/retirement ordering.
	 */
	drm_atomic_helper_commit_modeset_disables(state->dev, state);
	drm_atomic_helper_commit_planes(state->dev, state, 0);
	drm_atomic_helper_commit_encoder_bridge_pre_enable(state->dev, state);
	drm_atomic_helper_commit_crtc_enable(state->dev, state);
	drm_atomic_helper_commit_encoder_bridge_enable(state->dev, state);
	drm_atomic_helper_commit_writebacks(state->dev, state);
	drm_atomic_helper_fake_vblank(state);
	/*
	 * Every CRTC event must be armed or sent before hw_done: the next commit
	 * waits on this one's flip_done, and an event that is still pending turns
	 * that wait into a 10 s timeout per object.  crtc_atomic_flush defers the
	 * event of a modeset to the bridge enable path; when a commit needs a mode
	 * set but does not take that path (the fbdev client restore is the common
	 * case), the event stays pending forever.  Flush whatever is left here.
	 */
	for_each_new_crtc_in_state(state, crtc, new_state, i) {
		if (new_state->event)
			drm_crtc_vblank_atomic_flush(crtc, state);
	}
	drm_atomic_helper_commit_hw_done(state);
	drm_atomic_helper_wait_for_vblanks(state->dev, state);
	drm_atomic_helper_cleanup_planes(state->dev, state);
}

static const struct drm_mode_config_helper_funcs loonggpu_mode_config_helpers = {
	.atomic_commit_tail = loonggpu_atomic_commit_tail,
};

static void loonggpu_display_irq_fini(struct loonggpu_display *disp,
				    struct loonggpu_dc_hw *hw)
{
	loonggpu_dc_irq_quiesce(hw);
	if (hw && hw->irq_installed) {
		free_irq(hw->irq, disp);
		hw->irq_installed = false;
	}
}

/* Preserve vblank enables and never acknowledge unrelated W1C status. */
static void loonggpu_display_hpd_set(struct loonggpu_display *disp,
				     struct loonggpu_dc_hw *hw, bool enable)
{
	unsigned long flags;
	u32 intr;

	if (!hw || !hw->irq_installed || !disp->hpd_enable)
		return;

	spin_lock_irqsave(&hw->irq_lock, flags);
	intr = loonggpu_dc_read32(hw, hw->regs->global.intr) &
		LOONGGPU_DC_IRQ_ENABLE_MASK;
	intr &= ~disp->hpd_enable;
	if (enable)
		intr |= disp->hpd_enable;
	loonggpu_dc_write32(hw, hw->regs->global.intr, intr);
	/* The mask must reach the device before synchronize_irq(). */
	loonggpu_dc_read32(hw, hw->regs->global.intr);
	spin_unlock_irqrestore(&hw->irq_lock, flags);
}

static void loonggpu_display_irq_init(struct loonggpu_display *disp,
				    struct loonggpu_dc_hw *hw)
{
	struct drm_device *drm = disp->drm;
	u32 i;
	int ret;

	/* Firmware can leave sources enabled even when our IRQ option is off. */
	loonggpu_dc_irq_quiesce(hw);
	if (!loonggpu_dc_irq)
		return;

	/* The PCI core may have assigned the line after dc_hw_init(). */
	if (hw && hw->pdev && hw->pdev->irq > 0)
		hw->irq = hw->pdev->irq;
	/* Keep the freshness flag in step with the line we are about to use: a
	 * late-assigned line would otherwise be rejected by a flag sampled before
	 * it appeared, and the warning below would blame the wrong cause. */
	if (hw)
		hw->irq_vectors = hw->irq > 0;
	if (!hw || hw->irq <= 0) {
		dev_warn(drm->dev, "DC irq requested but no line is available\n");
		return;
	}

	/* The display function has a dedicated INTx line on this platform. */
	ret = request_irq(hw->irq, loonggpu_dc_irq_handler, 0,
			  "loonggpu-dc", disp);
	if (ret) {
		dev_warn(drm->dev, "DC irq %d request failed: %d (using vblank timers)\n",
			 hw->irq, ret);
		return;
	}
	hw->irq_installed = true;
	if (loonggpu_dc_vblank && disp->count) {
		disp->hardware_vblank = true;
		drm->max_vblank_count = U32_MAX;
	}

	if (loonggpu_dc_hpd_irq) {
		for (i = 0; i < disp->count; i++) {
			struct loonggpu_display_link *dl = &disp->link[i];

			if (hw->link_type[dl->link] != LOONGGPU_DC_LINK_HDMI)
				continue;
			dl->connector.polled = DRM_CONNECTOR_POLL_HPD;
			disp->hpd_enable |= LOONGGPU_DC_IRQ_HDMI0_HPD_EN;
		}
	}
	loonggpu_display_hpd_set(disp, hw, true);
	dev_info(drm->dev, "DC irq %d installed, %u outputs%s\n",
		 hw->irq, disp->count,
		 disp->hardware_vblank ? "" : " (vblank timer)");
}

/* PM callers serialize these transitions; vblank stays live until modeset off. */
int loonggpu_display_suspend(struct loonggpu_device *adev)
{
	struct loonggpu_display *disp = adev->display;
	struct loonggpu_dc_hw *hw = adev->dc_hw;
	int ret;

	if (!disp || !disp->ready || adev->drm.mode_config.suspend_state)
		return 0;

	loonggpu_display_hpd_set(disp, hw, false);
	if (hw && hw->irq_installed)
		synchronize_irq(hw->irq);
	cancel_work_sync(&disp->hpd_work);

	ret = drm_mode_config_helper_suspend(&adev->drm);
	if (ret) {
		loonggpu_display_hpd_set(disp, hw, true);
		if (disp->hpd_enable)
			schedule_work(&disp->hpd_work);
		return ret;
	}

	loonggpu_dc_ddc_suspend(hw);
	loonggpu_dc_dp_aux_suspend(hw);
	/* All CRTCs are off; no display IRQ may outlive the powered device. */
	loonggpu_dc_irq_quiesce(hw);
	if (hw && hw->irq_installed)
		synchronize_irq(hw->irq);
	return 0;
}

/*
 * Suspend committed the disabled configuration. Replay the saved modes
 * against the current object states under the same locks as lastclose.
 * Replacing plane/CRTC states before taking these locks can destroy a
 * state still owned by a concurrent fbdev restore.
 */
static int loonggpu_display_restore_modeset(struct drm_device *drm)
{
	loonggpu_atomic_commit *state = drm->mode_config.suspend_state;
	struct drm_modeset_acquire_ctx ctx;
	struct drm_crtc_state *crtc_state;
	struct drm_crtc *crtc;
	int i, ret;

	DRM_MODESET_LOCK_ALL_BEGIN(drm, ctx, 0, ret);
	/* A client may have selected the saved mode while the device was
	 * suspended. The output still needs its full hardware programming. */
	for_each_new_crtc_in_state(state, crtc, crtc_state, i)
		if (crtc_state->enable)
			crtc_state->mode_changed = true;
	ret = drm_atomic_helper_commit_duplicated_state(state, &ctx);
	DRM_MODESET_LOCK_ALL_END(drm, ctx, ret);

	drm->mode_config.suspend_state = NULL;
	loonggpu_atomic_commit_put(state);
	drm_client_dev_resume(drm);
	if (drm->mode_config.poll_enabled)
		drm_kms_helper_poll_enable(drm);
	return ret;
}

int loonggpu_display_resume(struct loonggpu_device *adev)
{
	struct loonggpu_display *disp = adev->display;
	struct loonggpu_dc_hw *hw = adev->dc_hw;
	loonggpu_atomic_commit *restore;
	unsigned long flags;
	int ret;

	if (!disp || !disp->ready || !adev->drm.mode_config.suspend_state)
		return 0;

	/* Firmware may have changed masks. Modeset restores vblank as needed. */
	loonggpu_dc_irq_quiesce(hw);
	ret = loonggpu_dc_ddc_resume(hw);
	if (ret)
		return ret;
	ret = loonggpu_dc_dp_aux_resume(hw);
	if (ret) {
		loonggpu_dc_ddc_suspend(hw);
		return ret;
	}
	/*
	 * The helper consumes suspend_state and can resume clients before it
	 * returns. Hold a reference so no other commit can reuse its address,
	 * and record only errors from this exact blocking restore transaction.
	 */
	restore = loonggpu_atomic_commit_get(adev->drm.mode_config.suspend_state);
	spin_lock_irqsave(&disp->restore_lock, flags);
	disp->restore_error = 0;
	disp->restore_state = restore;
	spin_unlock_irqrestore(&disp->restore_lock, flags);

	ret = loonggpu_display_restore_modeset(&adev->drm);

	spin_lock_irqsave(&disp->restore_lock, flags);
	if (!ret)
		ret = disp->restore_error;
	disp->restore_state = NULL;
	spin_unlock_irqrestore(&disp->restore_lock, flags);
	loonggpu_atomic_commit_put(restore);
	loonggpu_display_hpd_set(disp, hw, true);
	/* A cable may have changed while HPD was masked, including on failure. */
	if (disp->hpd_enable)
		schedule_work(&disp->hpd_work);
	return ret;
}


int loonggpu_display_init(struct loonggpu_device *adev)
{
	struct drm_device *drm = &adev->drm;
	struct loonggpu_dc_hw *hw = adev->dc_hw;
	struct loonggpu_display *disp;
	u32 i, n = 0;
	int ret;

	disp = drmm_kzalloc(drm, sizeof(*disp), GFP_KERNEL);
	if (!disp)
		return -ENOMEM;

	adev->display = disp;
	spin_lock_init(&disp->restore_lock);
	atomic64_set(&disp->irq_count, 0);
	atomic64_set(&disp->hpd_irq_count, 0);
	/* Initialised unconditionally: the ISR path is optional, the work is not. */
	INIT_WORK(&disp->hpd_work, loonggpu_dc_hpd_work);

	ret = drmm_mode_config_init(drm);
	if (ret)
		return ret;

	drm->mode_config.min_width = 0;
	drm->mode_config.min_height = 0;
	drm->mode_config.max_width = LOONGGPU_DC_MAX_FB_WIDTH;
	drm->mode_config.max_height = LOONGGPU_DC_MAX_FB_HEIGHT;
	drm->mode_config.preferred_depth = 24;
	drm->mode_config.prefer_shadow = 0;
	drm->mode_config.funcs = &loonggpu_mode_config_funcs;
	drm->mode_config.helper_private = &loonggpu_mode_config_helpers;

	/* Firmware link order is independent of the hardware DC block number. */

	for (i = 0; hw && i < hw->links && i < LOONGGPU_DC_MAX_LINKS; i++) {
		if (hw->link_type[i] == LOONGGPU_DC_LINK_NONE)
			continue;

		ret = loonggpu_display_link_init(adev, &disp->link[n], i);
		if (ret)
			return ret;
		n++;
	}
	disp->count = n;

	disp->drm = drm;

	/*
	 * Remember the firmware's pipe setup before anything here can change it:
	 * this is what the console is scanning right now.
	 */
	loonggpu_boot_pipe_save(hw, disp);
	loonggpu_boot_dp_dump(hw);

	if (n) {
		ret = drm_vblank_init(drm, n);
		if (ret)
			return ret;
		disp->vblank_initialized = true;
	}

	drm_kms_helper_poll_init(drm);
	drm_mode_config_reset(drm);

	disp->ready = true;

	loonggpu_display_irq_init(disp, hw);

	return 0;
}


/*
 * Snapshot a primary plane's prepared storage and window for debugfs.
 * This is not a hardware capture: software state can precede the address latch,
 * and the panel/transport still needs independent observation.
 */
struct loonggpu_scanout {
	struct drm_framebuffer *fb;
	struct loonggpu_bo *bo;
	u64 offset;
	u32 width, height;
};

static int loonggpu_display_get_scanout(struct loonggpu_device *adev,
					struct loonggpu_scanout *scanout)
{
	struct loonggpu_display *disp = adev->display;
	int ret = -ENODATA;
	u32 i;

	if (!disp)
		return ret;

	drm_modeset_lock_all(&adev->drm);
	for (i = 0; i < disp->count; i++) {
		struct drm_plane_state *state = disp->link[i].primary.state;

		if (!state || !state->fb || !to_loonggpu_plane_state(state)->scanout_bo)
			continue;
		scanout->bo = to_loonggpu_plane_state(state)->scanout_bo;
		drm_gem_object_get(&scanout->bo->tbo.base);
		scanout->fb = state->fb;
		scanout->offset = loonggpu_plane_fb_offset(state);
		scanout->width = state->src_w >> 16;
		scanout->height = state->src_h >> 16;
		drm_framebuffer_get(scanout->fb);
		ret = 0;
		break;
	}
	drm_modeset_unlock_all(&adev->drm);
	return ret;
}

int loonggpu_display_scanout_geometry(struct loonggpu_device *adev, u32 *width,
				      u32 *height, u32 *pitch, u64 *addr,
				      u32 *format)
{
	struct loonggpu_scanout scanout;
	struct drm_framebuffer *fb;
	struct loonggpu_bo *bo;
	int ret;

	ret = loonggpu_display_get_scanout(adev, &scanout);
	if (ret)
		return ret;
	fb = scanout.fb;
	bo = scanout.bo;
	ret = ttm_bo_reserve(&bo->tbo, true, false, NULL);
	if (ret)
		goto out_put;
	*width = scanout.width;
	*height = scanout.height;
	*pitch = fb->pitches[0];
	*format = fb->format->format;
	*addr = loonggpu_bo_gpu_offset(bo) + scanout.offset;
	ttm_bo_unreserve(&bo->tbo);
out_put:
	drm_gem_object_put(&bo->tbo.base);
	drm_framebuffer_put(fb);
	return ret;
}

int loonggpu_display_scanout_copy(struct loonggpu_device *adev, void *dst,
				  size_t capacity, size_t *used)
{
	struct loonggpu_scanout scanout;
	struct drm_framebuffer *fb;
	struct loonggpu_bo *bo;
	struct iosys_map map = { };
	size_t size, offset, row_bytes;
	u32 y;
	long ret;

	ret = loonggpu_display_get_scanout(adev, &scanout);
	if (ret)
		return ret;
	fb = scanout.fb;
	bo = scanout.bo;
	/* The snapshot owns prepared local storage, including SG shadows. */
	if (bo->tbo.type == ttm_bo_type_sg) {
		ret = -EOPNOTSUPP;
		goto out_put;
	}
	offset = scanout.offset;
	row_bytes = (size_t)scanout.width * fb->format->cpp[0];
	size = (size_t)fb->pitches[0] * scanout.height;
	if (size > capacity) {
		ret = -ENOSPC;
		goto out_put;
	}
	/* GEM FB validation need not include trailing padding in the last row. */
	if (!scanout.height || offset > bo->size ||
	    (size_t)(scanout.height - 1) * fb->pitches[0] + row_bytes >
	    bo->size - offset) {
		ret = -EINVAL;
		goto out_put;
	}
	ret = ttm_bo_reserve(&bo->tbo, true, false, NULL);
	if (ret)
		goto out_put;
	ret = dma_resv_wait_timeout(bo->tbo.base.resv, DMA_RESV_USAGE_WRITE,
				    true, msecs_to_jiffies(1000));
	if (ret <= 0) {
		ret = ret ? ret : -ETIMEDOUT;
		goto out_unreserve;
	}
	/* Local TTM storage, already reserved across the mapping and copy. */
	ret = drm_gem_ttm_vmap(&bo->tbo.base, &map);
	if (ret)
		goto out_unreserve;
	memset(dst, 0, size);
	/* Keep the original pitch, but do not expose pixels outside the window. */
	for (y = 0; y < scanout.height; y++) {
		size_t row = (size_t)y * fb->pitches[0];

		iosys_map_memcpy_from(dst + row, &map, offset + row, row_bytes);
	}
	*used = size;
	drm_gem_ttm_vunmap(&bo->tbo.base, &map);
out_unreserve:
	ttm_bo_unreserve(&bo->tbo);
out_put:
	drm_gem_object_put(&bo->tbo.base);
	drm_framebuffer_put(fb);
	return ret;
}

/* A transport restore can fail before the DRM resume helper consumes this. */
static void loonggpu_display_suspend_state_fini(struct drm_device *drm)
{
	if (drm->mode_config.suspend_state) {
		loonggpu_atomic_commit_put(drm->mode_config.suspend_state);
		drm->mode_config.suspend_state = NULL;
	}
}

void loonggpu_display_fini(struct loonggpu_device *adev)
{
	struct loonggpu_display *disp = adev->display;
	u32 i;

	/*
	 * Unregister the KMS objects before the DC hardware layer goes away: the
	 * connectors hold the DDC adapters owned by that layer, so destroying the
	 * adapter first would leave freed memory behind a connector.
	 */
	if (disp && disp->ready) {
		struct loonggpu_dc_hw *hw = adev->dc_hw;

		/* Mask sources and drain the handler before cancelling its work. */
		loonggpu_display_irq_fini(disp, hw);
		cancel_work_sync(&disp->hpd_work);

		for (i = 0; hw && i < disp->count; i++) {
			struct loonggpu_display_link *dl = &disp->link[i];

			if (!dl->armed)
				continue;
			if (hw->ops->cursor_update)
				hw->ops->cursor_update(hw, dl->link, 0, 0, 0, false);
			if (hw->ops->plane_disable)
				hw->ops->plane_disable(hw, dl->link);
			dl->armed = false;
		}

		/*
		 * Tell the vblank core the pipes are gone before the interrupt state
		 * is destroyed.  drm_vblank_init_release() warns ("vblank->enabled &&
		 * DRIVER_MODESET") and leaves the vblank worker/timer unbalanced if a
		 * CRTC is still enabled when drm_vblank_init()'s cleanup runs at
		 * drm_dev_put, which rmmod hit on hardware as WARN
		 * drm_vblank.c:517 plus a refcount warning.
		 */
		if (disp->vblank_initialized) {
			for (i = 0; i < disp->count; i++)
				drm_crtc_vblank_off(&disp->link[i].crtc);
		}

		drm_kms_helper_poll_fini(&adev->drm);
		loonggpu_display_suspend_state_fini(&adev->drm);
		for (i = 0; i < disp->count; i++) {
			flush_work(&disp->link[i].flip_release_work);
			loonggpu_cancel_modeset_retry(&disp->link[i]);
			drm_connector_cleanup(&disp->link[i].connector);
			loonggpu_encoder_destroy(&disp->link[i].encoder);
		}
		disp->ready = false;
	}
	adev->display = NULL;
}

/*
 * Read-only KMS/DC state for debugfs: what the atomic layer last programmed,
 * read back from the registers, plus the interrupt/vblank counters.  The
 * register read-back alone cannot distinguish "the plane was never enabled"
 * from "the plane was disabled and the address zeroed", and the counters are
 * what makes "is this pipe actually scanning?" answerable without a camera.
 *
 * Called from the (already read-only) state file; no locking: every value is a
 * single MMIO read or counter load, and a torn 64-bit counter load would only
 * make a diagnostic line look odd for one read.
 */
/*
 * The sink's DPCD link state, read back over AUX.
 *
 * A retimed pipe can run its own raster normally and still leave the panel dark;
 * the difference then sits in what the source told the sink about the link.
 * These are exactly the registers the training path writes (link rate, lane
 * count, training pattern, spread, MSA) plus the sink's status block, so the
 * state after our training can be diffed against the state the firmware left
 * behind at boot - which is the only state known to display.
 */
static void loonggpu_dpcd_link_dump(struct loonggpu_dc_hw *hw, u32 link,
				    struct seq_file *m)
{
	u8 v;
	int addr;

	if (!hw->dp_sink[link])
		return;

	seq_printf(m, "dpcd_link: link %u", link);
	for (addr = 0x100; addr <= 0x10a; addr++) {
		if (loonggpu_dc_dpcd_read(hw, link, addr, &v, 1)) {
			seq_puts(m, " read-error\n");
			return;
		}
		seq_printf(m, " %02x=%02x", addr & 0xff, v);
	}
	seq_putc(m, '\n');

	seq_printf(m, "dpcd_sink: link %u", link);
	for (addr = 0x200; addr <= 0x207; addr++) {
		if (loonggpu_dc_dpcd_read(hw, link, addr, &v, 1)) {
			seq_puts(m, " read-error\n");
			return;
		}
		seq_printf(m, " %02x=%02x", addr & 0xff, v);
	}
	seq_putc(m, '\n');
}

void loonggpu_display_debugfs_state(struct loonggpu_device *adev,
				    struct seq_file *m)
{
	struct loonggpu_display *disp = adev->display;
	struct loonggpu_dc_hw *hw = adev->dc_hw;
	u32 i;

	if (!disp || !hw || !hw->regs || !hw->mmio)
		return;

	seq_printf(m, "dc_irq: installed %u handled %llu hpd %llu\n", hw->irq_installed,
		   (unsigned long long)atomic64_read(&disp->irq_count),
		   (unsigned long long)atomic64_read(&disp->hpd_irq_count));

	for (i = 0; i < disp->count; i++) {
		struct loonggpu_display_link *dl = &disp->link[i];
		u32 dc = loonggpu_dc_crtc_index(hw->link_type, dl->link);
		const struct loonggpu_dc_crtc_regs *crtc = &hw->regs->crtc[dc];
		/*
		 * This generation has two cursor blocks (one per DC); a link index
		 * past them must not be turned into a read of offset 0.
		 */
		const struct loonggpu_dc_cursor_regs *cur =
			dl->link < LOONGGPU_DC_MAX_LINKS ?
				&hw->regs->cursor[loonggpu_dc_crtc_index(
					hw->link_type, dl->link)] : NULL;
		u32 cfg = loonggpu_dc_read32(hw, crtc->cfg);
		u64 fbaddr0 = ((u64)loonggpu_dc_read32(hw, crtc->fbaddr0_hi)
			      << 32) |
			     loonggpu_dc_read32(hw, crtc->fbaddr0_lo);
		u64 fbaddr1 = ((u64)loonggpu_dc_read32(hw, crtc->fbaddr1_hi)
			      << 32) |
			     loonggpu_dc_read32(hw, crtc->fbaddr1_lo);
		u64 fbaddr = cfg & LOONGGPU_CRTC_CFG_FB_NUMBER ? fbaddr1 : fbaddr0;
		u32 ccfg = cur ? loonggpu_dc_read32(hw, cur->cfg) : 0;
		u64 caddr = cur ? (((u64)loonggpu_dc_read32(hw, cur->haddr)
				    << 32) |
				   loonggpu_dc_read32(hw, cur->laddr)) : 0;

		seq_printf(m,
			   "dc_plane: link %u dc%u primary_en %u fbaddr 0x%llx stride %u origin %u cursor_en %u cursor_addr 0x%llx cursor_pos 0x%08x\n",
			   dl->link, dc, !!(cfg & LOONGGPU_CRTC_CFG_ENABLE),
			   (unsigned long long)fbaddr,
			   loonggpu_dc_read32(hw, crtc->stride),
			   loonggpu_dc_read32(hw, crtc->fborigin),
			   !!(ccfg & LOONGGPU_CURSOR_FORMAT_MASK),
			   (unsigned long long)caddr,
			   cur ? loonggpu_dc_read32(hw, cur->position) : 0);
		seq_printf(m, "dc_cursor: link %u cfg 0x%08x\n", dl->link, ccfg);
		if (hw->link_type[dl->link] == LOONGGPU_DC_LINK_HDMI) {
			const struct loonggpu_dc_hdmi_regs *hdmi = &hw->regs->hdmi[0];

			/* Control and status registers already read by the PHY path. */
			seq_printf(m,
				   "dc_hdmi: link %u ctrl 0x%08x phy0 0x%08x phy1 0x%08x phy2 0x%08x monitor 0x%08x\n",
				   dl->link, loonggpu_dc_read32(hw, hdmi->ctrl),
				   loonggpu_dc_read32(hw, hdmi->phy_cfg0),
				   loonggpu_dc_read32(hw, hdmi->phy_cfg1),
				   loonggpu_dc_read32(hw, hdmi->phy_cfg2),
				   loonggpu_dc_read32(hw, hdmi->phy_monitor));
		}
		seq_printf(m, "dc_banks: link %u active %u switch %u bank0 0x%llx bank1 0x%llx\n",
			   dl->link, !!(cfg & LOONGGPU_CRTC_CFG_FB_NUMBER),
			   !!(cfg & LOONGGPU_CRTC_CFG_FB_SWITCH),
			   (unsigned long long)fbaddr0, (unsigned long long)fbaddr1);

		seq_printf(m,
			   "dc_vblank: link %u dc%u hw_counter 0x%08x core_count %llu handled %llu\n",
			   dl->link, dc,
			   loonggpu_dc_read32(hw, crtc->vsync_counter),
			   disp->vblank_initialized ?
			   (unsigned long long)drm_crtc_vblank_count(&dl->crtc) : 0ULL,
			   (unsigned long long)dl->vblank_irqs);

		/*
		 * The timing as programmed next to the firmware's, which is the mode
		 * that displays: a pipe whose raster runs but whose panel stays dark
		 * is diffed here first.
		 */
		seq_printf(m,
			   "dc_timing: link %u dc%u hdisplay 0x%08x hsync 0x%08x vdisplay 0x%08x vsync 0x%08x dither 0x%08x syncdev 0x%08x fborigin 0x%08x paneltim 0x%08x boot_valid %u boot %ux%u htotal %u hsync 0x%08x vdisplay 0x%08x vsync 0x%08x dither 0x%08x syncdev 0x%08x paneltim 0x%08x\n",
			   dl->link, dc,
			   loonggpu_dc_read32(hw, crtc->hdisplay),
			   loonggpu_dc_read32(hw, crtc->hsync),
			   loonggpu_dc_read32(hw, crtc->vdisplay),
			   loonggpu_dc_read32(hw, crtc->vsync),
			   loonggpu_dc_read32(hw, crtc->ditcfg),
			   loonggpu_dc_read32(hw, crtc->syncdev),
			   loonggpu_dc_read32(hw, crtc->fborigin),
			   loonggpu_dc_read32(hw, crtc->paneltim),
			   hw->boot_timing[dl->link].valid,
			   hw->boot_timing[dl->link].hdisplay &
			   LOONGGPU_CRTC_HPIXEL_MASK,
			   hw->boot_timing[dl->link].vdisplay &
			   LOONGGPU_CRTC_VPIXEL_MASK,
			   (hw->boot_timing[dl->link].hdisplay >>
			    LOONGGPU_CRTC_HTOTAL_SHIFT) &
			   LOONGGPU_CRTC_HTOTAL_MASK,
			   hw->boot_timing[dl->link].hsync,
			   hw->boot_timing[dl->link].vdisplay,
			   hw->boot_timing[dl->link].vsync,
			   hw->boot_timing[dl->link].ditcfg,
			   hw->boot_timing[dl->link].syncdev,
			   hw->boot_timing[dl->link].paneltim);

		loonggpu_dpcd_link_dump(hw, dl->link, m);
	}
}
