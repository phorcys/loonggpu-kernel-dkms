// SPDX-License-Identifier: MIT
typedef struct fixture_atomic_commit loonggpu_atomic_commit;
/* Exercise real IRQ ownership code against W1C registers and early delivery. */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint8_t u8;
typedef uint32_t u32;
typedef int irqreturn_t;
#define DRM_CONNECTOR_POLL_HPD 1
#define IRQ_NONE 0
#define IRQ_HANDLED 1
#define atomic64_inc(p) (++*(p))
#define BIT(n) (1u << (n))
#define U32_MAX UINT32_MAX
#define dev_info(...) ((void)0)
#define dev_warn(...) ((void)0)
#define LOONGGPU_DC_LINK_HDMI 1
#define LOONGGPU_DC_LINK_DP 2
#define LOONGGPU_DC_LINK_EDP 3
#include "../gpu/loonggpu_dc_reg.h"
struct drm_crtc_state { bool enable, mode_changed; };
struct fixture_atomic_commit { int refs; struct drm_crtc_state crtcs[2]; };
struct drm_device {
	u32 max_vblank_count;
	struct { struct fixture_atomic_commit *suspend_state; bool poll_enabled; } mode_config;
};
static struct fixture_atomic_commit saved_state;
static struct fixture_atomic_commit *loonggpu_atomic_commit_get(struct fixture_atomic_commit *state)
{
	assert(state->refs > 0);
	state->refs++;
	return state;
}

static void loonggpu_atomic_commit_put(struct fixture_atomic_commit *state)
{
	assert(state->refs > 0);
	state->refs--;
}
struct drm_crtc { unsigned int events; };
struct pci_dev { int irq; };
typedef irqreturn_t (*irq_handler_t)(int, void *);
struct loonggpu_dc_hw;
struct test_ops {
	void (*irq_quiesce)(struct loonggpu_dc_hw *);
	int (*irq_install)(struct loonggpu_dc_hw *, irq_handler_t, void *);
	void (*irq_remove)(struct loonggpu_dc_hw *, void *);
	void (*irq_sync)(struct loonggpu_dc_hw *);
	bool (*irq_ack)(struct loonggpu_dc_hw *hw, u32 *vblank_links, bool *hpd);
	bool (*hpd_supported)(struct loonggpu_dc_hw *hw, u32 link);
	void (*hpd_set)(struct loonggpu_dc_hw *hw, bool enable);
	void (*vblank_set)(struct loonggpu_dc_hw *hw, u32 link, bool enable, bool trace);	bool vblank_counter;
	u32 max_vblank_count;
};
struct loonggpu_dc_hw {
	const struct test_ops *ops;
	struct { bool valid; } boot_link[2];
	const struct loonggpu_dc_regs *regs;
	void *mmio;
	struct pci_dev *pdev;
	int irq, irq_lock;
	bool irq_vectors, irq_installed;
	u32 links;
	u8 link_type[2];
};
struct loonggpu_display_link {
	u32 link;
	unsigned long vblank_irqs;
	struct drm_crtc crtc;
	struct { unsigned int polled; } connector;
};
struct loonggpu_display;
struct loonggpu_device {
	struct drm_device drm;
	struct loonggpu_dc_hw *dc_hw;
	struct loonggpu_display *display;
};
static struct loonggpu_device device;
static struct loonggpu_device *to_loonggpu(struct drm_device *drm)
{
	return &device;
}
struct loonggpu_display {
	struct drm_device *drm;
	u32 count;
	bool hardware_vblank, ready;
	u32 hpd_enable;
	struct loonggpu_display_link link[2];
	unsigned long irq_count, hpd_irq_count;
	unsigned int hpd_work;
	int restore_lock, restore_error;
	struct fixture_atomic_commit *restore_state;
};
static bool loonggpu_dc_irq, loonggpu_dc_vblank, loonggpu_dc_hpd_irq;
static u32 mmio[3];
static bool locked, flushed, requested;
static int requests, releases, request_error, writes;
#define spin_lock_irqsave(lock, flags) do { \
	(void)(lock); assert(!locked); locked = true; (flags) = 0; \
} while (0)
#define spin_unlock_irqrestore(lock, flags) do { \
	(void)(lock); assert(locked); locked = false; (void)(flags); \
} while (0)
static u32 loonggpu_dc_read32(struct loonggpu_dc_hw *hw, u32 reg)
{
	assert(locked);
	if (!reg)
		flushed = true;
	return mmio[reg];
}
static void loonggpu_dc_write32(struct loonggpu_dc_hw *hw, u32 reg, u32 val)
{
	assert(locked);
	writes++;
	flushed = false;
	if (!reg) {
		if (val & 0xffff0000)
			assert(requested);
		mmio[0] = (val & 0xffff0000) | ((mmio[0] & 0xffff) & ~val);
	} else if (reg == 1) {
		mmio[1] &= ~val;
	} else {
		assert((val & 0xfffffff0) == 0xcc000000); /* AUX ownership survives. */
		if (val & 15)
			assert(requested);
		mmio[2] = val;
	}
}
static void assert_quiet(void)
{
	assert(!locked && flushed && writes >= 4);
	assert(mmio[0] == 0 && mmio[1] == 0 && mmio[2] == 0xcc000000);
}
static irqreturn_t loonggpu_dc_irq_handler(int irq, void *data);
static void loonggpu_flip_vblank(struct loonggpu_display_link *dl)
{
	assert(!locked);
	dl->crtc.events++;
}
static void schedule_work(unsigned int *work)
{
	assert(!locked);
	++*work;
}
static int request_irq(int irq, int (*handler)(int, void *),
		       unsigned long flags, const char *name, void *data)
{
	assert_quiet();
	assert(irq == 17);
	assert(!handler(irq, data)); /* request_irq may invoke it before returning. */
	requests++;
	requested = !request_error;
	return request_error;
}
static void free_irq(int irq, void *data)
{
	assert_quiet();
	assert(requested && irq == 17);
	requested = false;
	releases++;
}
static int syncs, cancels, mode_phase, suspend_error, resume_error;
static bool late_hpd;

static void synchronize_irq(int irq)
{
	assert(irq == 17 && !locked && flushed);
	assert(!(mmio[0] & BIT(29)));
	syncs++;
	/* A handler that read HPD before masking can still enqueue its work. */
	if (late_hpd) {
		schedule_work(&device.display->hpd_work);
		late_hpd = false;
	}
}

static void cancel_work_sync(unsigned int *work)
{
	assert(!locked && !mode_phase);
	assert(syncs == (device.dc_hw->irq_installed ? 1 : 0));
	*work = 0;
	cancels++;
}

static bool ddc_suspended, aux_suspended;
static int ddc_error, aux_error;

static void loonggpu_dc_ddc_suspend(struct loonggpu_dc_hw *hw)
{
	assert(mode_phase == 1 && !suspend_error);
	ddc_suspended = true;
}

static int loonggpu_dc_ddc_resume(struct loonggpu_dc_hw *hw)
{
	assert_quiet();
	assert(ddc_suspended);
	if (!ddc_error)
		ddc_suspended = false;
	return ddc_error;
}

static void loonggpu_dc_dp_aux_suspend(struct loonggpu_dc_hw *hw)
{
	assert(mode_phase == 1 && ddc_suspended);
	aux_suspended = true;
}

static int loonggpu_dc_dp_aux_resume(struct loonggpu_dc_hw *hw)
{
	assert_quiet();
	assert(aux_suspended && !ddc_suspended);
	if (!aux_error)
		aux_suspended = false;
	return aux_error;
}

static int drm_mode_config_helper_suspend(struct drm_device *drm)
{
	assert(drm == &device.drm && !locked && cancels == 1);
	assert(!device.display->hpd_work && !(mmio[0] & BIT(29)));
	if (device.display->hardware_vblank) {
		/* Both vblank sources still serve the disabling atomic commit. */
		assert((mmio[0] & (BIT(18) | BIT(16))) == (BIT(18) | BIT(16)));
		assert(mmio[0] & BIT(2)); /* Masking HPD did not ack vblank. */
		assert(mmio[0] & BIT(5)); /* Nor unrelated W1C status. */
	}
	assert(!mode_phase++);
	if (!suspend_error) {
		assert(!drm->mode_config.suspend_state);
		saved_state.refs = 1;
		saved_state.crtcs[0] = (struct drm_crtc_state){ .enable = true };
		saved_state.crtcs[1] = (struct drm_crtc_state){0};
		drm->mode_config.poll_enabled = true;
		drm->mode_config.suspend_state = &saved_state;
		mmio[0] &= ~(BIT(18) | BIT(16));
	}
	return suspend_error;
}

static void loonggpu_record_restore_error(struct loonggpu_display *disp,
					  struct fixture_atomic_commit *state, int error);
static int restore_stage_error, restore_stage_second_error;

struct drm_modeset_acquire_ctx { int locked; };
#define DRM_MODESET_LOCK_ALL_BEGIN(drm, ctx, flags, ret) ((ctx).locked = 1)
#define DRM_MODESET_LOCK_ALL_END(drm, ctx, ret) ((ctx).locked = 0)
#define for_each_new_crtc_in_state(state, crtc, cs, i) \
	for ((i) = 0; (i) < 2 && ((crtc) = &device.display->link[i].crtc, \
		 (cs) = &(state)->crtcs[i], (crtc) != NULL); ++(i))

static int drm_atomic_helper_commit_duplicated_state(loonggpu_atomic_commit *state,
						     struct drm_modeset_acquire_ctx *ctx)
{
	struct fixture_atomic_commit unrelated = {};
	struct loonggpu_display *disp = device.display;

	assert(ctx->locked && state == &saved_state);
	assert(mode_phase == 1 && !ddc_suspended && !aux_suspended);
	assert_quiet();
	assert(disp->restore_state == &saved_state && saved_state.refs == 2);
	assert(saved_state.crtcs[0].mode_changed && !saved_state.crtcs[1].mode_changed);
	assert(!disp->restore_error);
	loonggpu_record_restore_error(disp, &unrelated, -ENXIO);
	loonggpu_record_restore_error(disp, &saved_state, restore_stage_error);
	loonggpu_record_restore_error(disp, &saved_state, restore_stage_second_error);
	mode_phase++;
	return resume_error;
}

static void drm_client_dev_resume(struct drm_device *drm)
{
	struct fixture_atomic_commit unrelated = {};

	assert(!drm->mode_config.suspend_state && saved_state.refs == 1);
	loonggpu_record_restore_error(device.display, &unrelated, -ENODEV);
	if (device.display->hardware_vblank)
		mmio[0] = BIT(18) | BIT(16) | BIT(2);
}

static void drm_kms_helper_poll_enable(struct drm_device *drm)
{
	assert(drm->mode_config.poll_enabled && !drm->mode_config.suspend_state);
}

#define DPCD_REV 0
#define dev_dbg(...) ((void)0)
static int aux_error, aux_busy, aux_waits;
static void lg200_dp_restore_source(struct loonggpu_dc_hw *hw, int link)
{
	assert(hw->boot_link[link].valid);
	aux_waits++;
}
static void lg200_dp_aux_power_on(struct loonggpu_dc_hw *hw, int link)
{
	assert(aux_waits);
}
static int lg200_aux_xfer_locked(struct loonggpu_dc_hw *hw, int link, bool read,
				  u32 addr, u8 len, u8 *buf)
{
	assert(read && !addr && len == 1);
	if (aux_busy-- > 0)
		return aux_error;
	*buf = 0x12;
	return 0;
}
#include "dc-irq.inc"

static void test_panel_wakeup(void)
{
	struct loonggpu_dc_hw hw = { .link_type = { LOONGGPU_DC_LINK_EDP,
						 LOONGGPU_DC_LINK_DP } };
	u8 revision;

	hw.boot_link[0].valid = true;
	aux_busy = 1;
	aux_error = -EIO;
	assert(!lg200_dp_read_revision(&hw, 0, &revision));
	assert(revision == 0x12 && aux_waits == 1);
	aux_waits = 0;
	aux_busy = 10;
	assert(lg200_dp_read_revision(&hw, 1, &revision) == -EIO && !aux_waits);
	aux_error = -ETIMEDOUT;
	assert(lg200_dp_read_revision(&hw, 1, &revision) == -ETIMEDOUT && !aux_waits);
	assert(lg200_dp_read_revision(&hw, 0, &revision) == -ETIMEDOUT && aux_waits == 1);
	aux_waits = 0;
	aux_busy = 1;
	assert(!lg200_dp_read_revision(&hw, 0, &revision) && aux_waits == 1);
	aux_waits = 0;
	aux_busy = 10;
	aux_error = -EPROTO;
	assert(lg200_dp_read_revision(&hw, 0, &revision) == -EPROTO && !aux_waits);
	aux_error = -EIO;
	assert(lg200_dp_read_revision(&hw, 0, &revision) == -EIO && aux_waits == 1);
}

static void reset(struct loonggpu_display *disp, struct loonggpu_dc_hw *hw)
{
	mmio[0] = 0xffffa5a5;
	mmio[1] = 15;
	mmio[2] = 0xcc00000f;
	locked = flushed = requested = false;
	requests = releases = request_error = writes = 0;
	hw->irq = 3; /* PCI core's current line must replace this stale value. */
	hw->irq_installed = false;
	loonggpu_dc_irq = loonggpu_dc_vblank = loonggpu_dc_hpd_irq = false;
	disp->hardware_vblank = false;
	disp->hpd_enable = 0;
}
int main(void)
{
	test_panel_wakeup();
	const struct loonggpu_dc_regs layout = {
		.global = { .intr = 0, .intr_1 = 1, .intr_en = 2 },
	};
	struct pci_dev pci = { .irq = 17 };
	struct drm_device drm = { 0 };
	const struct test_ops ops = { lg200_irq_quiesce, lg200_irq_install,
				      lg200_irq_remove, lg200_irq_sync, lg200_irq_ack, lg200_hpd_supported,
				      lg200_hpd_set, lg200_vblank_set, true, U32_MAX };
	struct loonggpu_dc_hw hw = { .ops = &ops, .regs = &layout, .mmio = mmio, .pdev = &pci,
		.irq_vectors = true, .links = 2, .link_type = { LOONGGPU_DC_LINK_EDP, LOONGGPU_DC_LINK_HDMI } };
	struct loonggpu_display disp = { .drm = &drm, .count = 2,
		.link = {{ .link = 0 }, { .link = 1 }} };

	device.dc_hw = &hw;

	reset(&disp, &hw);
	loonggpu_display_irq_init(&disp, &hw);
	assert_quiet();
	assert(!requests && !hw.irq_installed);
	/* No Linux handler does not mean firmware left the device masked. */
	mmio[0] = 0x20002000;
	mmio[1] = 5;
	mmio[2] |= 15;
	loonggpu_display_irq_fini(&disp, &hw);
	assert_quiet();
	assert(!releases);
	for (int fail = 0; fail < 2; fail++) {
		reset(&disp, &hw);
		loonggpu_dc_irq = loonggpu_dc_vblank = true;
		request_error = fail ? -EBUSY : 0;
		loonggpu_display_irq_init(&disp, &hw);
		assert(requests == 1 && hw.irq_installed == !fail);
		if (fail) {
			assert_quiet();
			assert(!disp.hardware_vblank);
		} else {
			assert(mmio[0] == 0 && mmio[1] == 0);
			assert(mmio[2] == 0xcc000000);
			assert(disp.hardware_vblank && drm.max_vblank_count == U32_MAX);
		}
		loonggpu_display_irq_fini(&disp, &hw);
		assert_quiet();
		assert(releases == !fail && !hw.irq_installed);
		loonggpu_display_irq_fini(&disp, &hw);
		assert(releases == !fail);
	}
	reset(&disp, &hw);
	loonggpu_dc_irq = loonggpu_dc_hpd_irq = true;
	loonggpu_display_irq_init(&disp, &hw);
	assert(hw.irq_installed && !disp.hardware_vblank);
	assert(mmio[0] == BIT(29) && mmio[1] == 0);
	assert(disp.link[1].connector.polled == DRM_CONNECTOR_POLL_HPD);
	assert(!disp.link[0].connector.polled);
	assert(mmio[2] == 0xcc000000); /* No DP/eDP sources enabled. */
	loonggpu_display_irq_fini(&disp, &hw);
	assert_quiet();
	assert(releases == 1);
	reset(&disp, &hw);
	loonggpu_dc_irq = true;
	/* No line anywhere: neither the stale flag nor the PCI device has one. */
	hw.irq = 0;
	hw.pdev->irq = 0;
	hw.irq_vectors = false;
	loonggpu_display_irq_init(&disp, &hw);
	assert_quiet();
	assert(!requests);
	/* A line assigned after dc_hw_init() must be adopted, and the flag sampled
	 * before it appeared must not reject it (KP-031). */
	hw.pdev->irq = 17;
	loonggpu_display_irq_init(&disp, &hw);
	assert(requests == 1 && hw.irq == 17 && hw.irq_vectors);
	loonggpu_display_irq_fini(&disp, &hw);
	assert_quiet();
	loonggpu_display_irq_init(&disp, NULL);
	loonggpu_display_irq_fini(&disp, NULL);
	/* Simultaneous vsync sources must not become hotplug notifications. */
	reset(&disp, &hw);
	loonggpu_dc_irq = loonggpu_dc_vblank = true;
	hw.irq_vectors = true;
	loonggpu_display_irq_init(&disp, &hw);
	mmio[0] = BIT(2) | BIT(0) | BIT(13);
	ops.vblank_set(&hw, 1, true, false);
	assert(mmio[0] == (BIT(16) | BIT(2) | BIT(0) | BIT(13)));
	ops.vblank_set(&hw, 0, true, false);
	assert(mmio[0] == (BIT(18) | BIT(16) | BIT(2) | BIT(0) | BIT(13)));
	mmio[1] = 15; /* Masked DP/eDP pulses must not dispatch. */
	assert(loonggpu_dc_irq_handler(17, &disp) == IRQ_HANDLED);
	assert(disp.link[0].crtc.events == 1 && disp.link[1].crtc.events == 1);
	assert(disp.irq_count == 1 && !disp.hpd_irq_count && !disp.hpd_work);
	assert(mmio[0] == (BIT(18) | BIT(16) | BIT(13)) && mmio[1] == 15);
	assert(loonggpu_dc_irq_handler(17, &disp) == IRQ_NONE);
	/* The pending HDMI status is acknowledged once it is enabled. */
	mmio[0] |= BIT(29);
	assert(loonggpu_dc_irq_handler(17, &disp) == IRQ_HANDLED);
	assert(disp.irq_count == 2 && disp.hpd_irq_count == 1 && disp.hpd_work == 1);
	assert(disp.link[0].crtc.events == 1 && disp.link[1].crtc.events == 1);
	assert(loonggpu_dc_irq_handler(17, &disp) == IRQ_NONE);
	loonggpu_display_irq_fini(&disp, &hw);
	assert_quiet();
	/* Suspend, rollback and resume use the actual production transitions. */
	device.display = &disp;
	disp.ready = true;
	for (int fail = 0; fail < 9; fail++) {
		reset(&disp, &hw);
		loonggpu_dc_irq = loonggpu_dc_vblank = loonggpu_dc_hpd_irq = true;
		loonggpu_display_irq_init(&disp, &hw);
		syncs = cancels = mode_phase = 0;
		ddc_suspended = aux_suspended = false;
		aux_error = fail == 4 ? -ENXIO : 0;
		ddc_error = fail == 3 ? -EIO : 0;
		suspend_error = fail == 1 ? -EIO : 0;
		resume_error = fail == 2 ? -EINVAL : 0;
		restore_stage_error = fail >= 5 ? -EIO : 0;
		restore_stage_second_error = fail >= 6 ? -ETIMEDOUT : 0;
		if (fail == 7)
			resume_error = -EINVAL;
		if (fail == 8)
			restore_stage_error = 0;
		late_hpd = true;
		disp.hpd_work = 1;
		mmio[0] |= BIT(18) | BIT(16) | BIT(2) | BIT(13) | BIT(5);
		assert(loonggpu_display_suspend(&device) == suspend_error);
		assert(cancels == 1);
		if (suspend_error) {
			assert(!ddc_suspended && !aux_suspended);
			assert(syncs == 1 && disp.hpd_work == 1);
			assert(mmio[0] == (BIT(29) | BIT(18) | BIT(16) |
					   BIT(2) | BIT(13) | BIT(5)));
		} else {
			assert_quiet();
			assert(syncs == 2 && !disp.hpd_work);
			/* Firmware may change these while the system sleeps. */
			mmio[0] = 0xffffa5a5;
			mmio[1] = 15;
			mmio[2] |= 15;
			assert(ddc_suspended && aux_suspended);
			if (ddc_error || aux_error) {
				assert(loonggpu_display_resume(&device) ==
				       (ddc_error ?: aux_error));
				assert(ddc_suspended && aux_suspended &&
				       mode_phase == 1 && !disp.hpd_work);
				assert_quiet();
				/* Repeated suspend must preserve the original atomic state. */
				assert(!loonggpu_display_suspend(&device));
				assert(mode_phase == 1 && saved_state.refs == 1);
				ddc_error = aux_error = 0;
			}
			disp.restore_error = -EBADF; /* A previous cycle must not leak in. */
			assert(loonggpu_display_resume(&device) ==
			       (resume_error ?: restore_stage_error ?: restore_stage_second_error));
			assert(!disp.restore_state && !saved_state.refs);
			assert(mmio[0] == (BIT(29) | BIT(18) | BIT(16) | BIT(2)));
			assert(disp.hpd_work == 1 && mode_phase == 2);
		}
		loonggpu_display_irq_fini(&disp, &hw);
	}
	restore_stage_error = 0;
	restore_stage_second_error = 0;
	/* Timers, vblank-only IRQs and HPD-only IRQs keep independent policy. */
	for (int policy = 0; policy < 3; policy++) {
		reset(&disp, &hw);
		loonggpu_dc_irq = policy != 0;
		loonggpu_dc_vblank = policy == 1;
		loonggpu_dc_hpd_irq = policy == 2;
		loonggpu_display_irq_init(&disp, &hw);
		syncs = cancels = mode_phase = suspend_error = resume_error = 0;
		disp.hpd_work = 1;
		if (disp.hardware_vblank)
			mmio[0] |= BIT(18) | BIT(16) | BIT(2) | BIT(5);
		assert(!loonggpu_display_suspend(&device));
		assert(syncs == (policy ? 2 : 0) && cancels == 1 && !disp.hpd_work);
		assert(!loonggpu_display_resume(&device));
		assert(disp.hpd_work == (policy == 2));
		assert(mmio[0] == (policy == 0 ? 0 : policy == 1 ?
				  BIT(18) | BIT(16) | BIT(2) : BIT(29)));
		loonggpu_display_irq_fini(&disp, &hw);
		assert_quiet();
	}
	/* Removal after a failed transport restore drops the saved BO references. */
	saved_state.refs = 1;
	device.drm.mode_config.suspend_state = &saved_state;
	loonggpu_display_suspend_state_fini(&device.drm);
	assert(!saved_state.refs && !device.drm.mode_config.suspend_state);
	loonggpu_display_suspend_state_fini(&device.drm);
	int before = writes;

	assert(!loonggpu_display_resume(&device));
	assert(writes == before); /* No saved state: no transport reprogramming. */

	device.display = NULL;
	assert(!loonggpu_display_suspend(&device));
	assert(!loonggpu_display_resume(&device));
	device.display = &disp;
	disp.ready = false;
	assert(!loonggpu_display_suspend(&device));
	assert(!loonggpu_display_resume(&device));
	puts("DC IRQ: quiesce, ownership, W1C, sleep rollback and AUX preservation PASS");
	return 0;
}
