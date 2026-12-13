// SPDX-License-Identifier: MIT
typedef struct fixture_atomic_commit loonggpu_atomic_commit;
/* Actual enable/notification functions with scripted hardware and workqueue. */
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

typedef unsigned int u32;
typedef unsigned long long u64;
#include "flip-notify.inc"
#define TTM_PL_VRAM 2
#define TTM_PL_TT 3
#define BIT(n) (1u << (n))
#define container_of(p, type, member) ((type *)((char *)(p) - offsetof(type, member)))
#define DRM_MODE_LINK_STATUS_BAD 1
#define DRM_ERROR(...) ((void)0)
#define drm_dbg_kms(...) ((void)0)
#define drm_err_ratelimited(...) ((void)0)
struct work_struct { bool pending, disabled; };

struct drm_device { int unused; };

struct drm_connector { int refs, status, events; };

struct drm_display_mode { int hdisplay, vdisplay; };

struct drm_pending_vblank_event {
	struct drm_crtc *crtc;
	unsigned int armed, sent;
};

struct drm_crtc_state {
	struct drm_display_mode adjusted_mode;
	bool active, mode_changed, active_changed, connectors_changed;
	struct drm_pending_vblank_event *event;
};

struct drm_format_info { u32 format, cpp[4]; };

struct drm_framebuffer {
	struct drm_format_info *format;
	u32 pitches[4], offsets[4];
	void *obj[4];
};

struct drm_plane_state {
	struct drm_framebuffer *fb;
	struct drm_crtc *crtc;
	u32 src_x, src_y;
	int crtc_x, crtc_y;
	bool visible;
};

struct drm_plane { struct drm_device *dev; };
struct loonggpu_bo;

struct drm_crtc { struct drm_device *dev; struct drm_plane *primary; };

struct fixture_atomic_commit { struct drm_plane_state *old_plane; };

struct drm_bridge { int unused; };

struct loonggpu_display_link {
	struct drm_crtc crtc;
	struct drm_connector connector;
	struct drm_plane cursor;
	struct work_struct modeset_retry_work;
	u32 link;
	bool armed, output_prepared, raster_enabled;
};

struct loonggpu_native_bridge {
	struct drm_bridge base;
	struct loonggpu_display_link *dl;
};

struct loonggpu_dc_hw;
struct hw_ops {
	int (*crtc_mode_set)(struct loonggpu_dc_hw *hw, u32 link,
			     const struct drm_display_mode *mode, u32 format);
	int (*crtc_enable)(struct loonggpu_dc_hw *hw, u32 link, bool on);
	int (*link_enable)(struct loonggpu_dc_hw *hw, u32 link, bool on);
	int (*plane_update)(struct loonggpu_dc_hw *hw, u32 link,
			    u64 address, u32 pitch, u32 format,
			    const struct loonggpu_dc_flip_notify *notify);
	int (*cursor_update)(struct loonggpu_dc_hw *hw, u32 link,
			     u64 address, int x, int y, bool enable);
	bool (*plane_bank_active)(struct loonggpu_dc_hw *hw, u32 link, u32 bank);
	void (*cursor_move)(struct loonggpu_dc_hw *hw, u32 link, int x, int y);
};

struct loonggpu_dc_hw { struct hw_ops *ops; bool irq_installed; u32 link_type[2]; };

struct loonggpu_display {
	bool vblank_initialized, hardware_vblank;
	int restore_lock, restore_error;
	struct fixture_atomic_commit *restore_state;
};

static bool locked;
#define spin_lock_irqsave(lock, flags) do { \
	(void)(lock); assert(!locked); locked = true; (flags) = 0; \
} while (0)
#define spin_unlock_irqrestore(lock, flags) do { \
	(void)(lock); assert(locked); locked = false; (void)(flags); \
} while (0)

struct loonggpu_device {
	struct loonggpu_dc_hw *dc_hw;
	struct loonggpu_display *display;
};

static struct loonggpu_device device;
static struct drm_crtc_state crtc_state;
struct loonggpu_dc_shadow { int error; };
static struct loonggpu_dc_shadow shadow;
static int shadow_copies;

static int loonggpu_dc_shadow_copy(struct loonggpu_dc_shadow *s)
{
	if (!s)
		return 0;
	shadow_copies++;
	return s->error;
}

#include "plane-state.inc"
static struct loonggpu_plane_state lg_plane_state;
#define plane_state lg_plane_state.base
static bool loonggpu_dp_boot_clone;
static u32 loonggpu_dc_vsync_arm;
static int mode_error, enable_error, mode_calls, enable_calls, vblanks, irqs;
static int plane_error, plane_calls;
static int link_error, link_calls;
static bool raster_on, transport_on;
static bool cursor_in_commit, notified;
static int disarms;
static int cursor_calls, cursor_moves, cursor_x, cursor_y;
static bool cursor_enabled;
static u64 scanout_address;

static struct drm_plane_state *
drm_atomic_get_old_plane_state(loonggpu_atomic_commit *state,
				       struct drm_plane *plane)
{
	(void)plane;
	return state->old_plane;
}

static int loonggpu_flip_hold_old(struct loonggpu_display_link *dl,
				  struct loonggpu_bo *bo)
{
	(void)dl;
	(void)bo;
	return 0;
}
static bool vblank_enabled;
static struct drm_crtc *vblank_stopped;
static unsigned int irq_mask;
static struct drm_pending_vblank_event *pending_event;

struct ttm_resource { unsigned int mem_type; };

struct loonggpu_bo { struct { struct ttm_resource *resource; } tbo; };

static u64 loonggpu_bo_gpu_offset(struct loonggpu_bo *bo) { return 0x4000400000ULL; }

static struct loonggpu_device *to_loonggpu(struct drm_device *drm) { return &device; }

static struct loonggpu_display_link *loonggpu_crtc_to_link(struct drm_crtc *crtc)
{
	return container_of(crtc, struct loonggpu_display_link, crtc);
}

static struct drm_crtc_state *
drm_atomic_get_new_crtc_state(struct fixture_atomic_commit *s, struct drm_crtc *crtc)
{
	return &crtc_state;
}

static struct drm_plane_state *
drm_atomic_get_new_plane_state(struct fixture_atomic_commit *s, struct drm_plane *plane)
{
	if (plane_state.crtc &&
	    plane == &loonggpu_crtc_to_link(plane_state.crtc)->cursor)
		return cursor_in_commit ? &plane_state : NULL;
	return &plane_state;
}

static bool schedule_work(struct work_struct *work)
{
	if (work->pending || work->disabled)
		return false;
	work->pending = true;
	return true;
}

static bool disable_work_sync(struct work_struct *work)
{
	bool cancelled = work->pending;

	work->pending = false;
	work->disabled = true;
	return cancelled;
}

static void drm_connector_get(struct drm_connector *c) { c->refs++; }

static void drm_connector_put(struct drm_connector *c)
{
	assert(c->refs > 1);
	c->refs--;
}

static void drm_connector_set_link_status_property(struct drm_connector *c, int status)
{
	assert(c->refs > 1);
	c->status = status;
}

static void drm_sysfs_connector_hotplug_event(struct drm_connector *c)
{
	assert(c->status == DRM_MODE_LINK_STATUS_BAD && c->refs > 1);
	c->events++;
}

static void loonggpu_boot_dp_diff(struct loonggpu_dc_hw *hw,
				  struct loonggpu_display *display, u32 link)
{
}

static void loonggpu_boot_dp_clone(struct loonggpu_dc_hw *hw,
				   struct loonggpu_display *display, u32 link)
{
	assert(false);
}

static u32 loonggpu_dc_crtc_index(u32 *types, u32 link) { return link; }

static void drm_crtc_vblank_on(struct drm_crtc *crtc)
{
	assert(transport_on && raster_on);
	vblanks++;
	vblank_enabled = true;
}

static void drm_crtc_vblank_off(struct drm_crtc *crtc)
{
	assert(!pending_event);
	vblank_stopped = crtc;
	vblank_enabled = false;
}

static bool drm_atomic_crtc_needs_modeset(struct drm_crtc_state *state)
{
	return state->mode_changed || state->active_changed || state->connectors_changed;
}

/* Model the core helper's off/send versus on/arm choice, not IRQ timing. */
static void drm_crtc_vblank_atomic_flush(struct drm_crtc *crtc,
					 struct fixture_atomic_commit *state)
{
	struct drm_pending_vblank_event *event = crtc_state.event;

	crtc_state.event = NULL;
	if (!event)
		return;
	assert(event->crtc == crtc && !event->armed && !event->sent);
	if (vblank_enabled) {
		assert(!pending_event);
		pending_event = event;
		event->armed++;
	} else {
		event->sent++;
	}
}

static void vblank_tick(void)
{
	if (!pending_event)
		return;
	assert(vblank_enabled && !pending_event->sent);
	pending_event->sent++;
	pending_event = NULL;
}

static void loonggpu_link_set_vsync_irq(struct loonggpu_dc_hw *hw, u32 link, bool on)
{
	if (on) {
		irqs++;
		irq_mask |= BIT(link);
	} else {
		irq_mask &= ~BIT(link);
	}
}

static int mode_set(struct loonggpu_dc_hw *hw, u32 link,
		    const struct drm_display_mode *mode, u32 format)
{
	mode_calls++;
	return mode_error;
}

static int enable(struct loonggpu_dc_hw *hw, u32 link, bool on)
{
	if (!on) {
		raster_on = false;
		return 0;
	}
	assert(!mode_error);
	enable_calls++;
	raster_on = !enable_error;
	return enable_error;
}

static int link_enable(struct loonggpu_dc_hw *hw, u32 link, bool on)
{
	if (!on) {
		assert(!raster_on && !vblank_enabled);
		transport_on = false;
		return 0;
	}
	assert(raster_on && !mode_error && !enable_error);
	link_calls++;
	transport_on = !link_error;
	if (link_error)
		raster_on = false;
	return link_error;
}

static void cursor_move(struct loonggpu_dc_hw *hw, u32 link, int x, int y)
{
	cursor_moves++;
	cursor_x = x;
	cursor_y = y;
}

static int cursor_update(struct loonggpu_dc_hw *hw, u32 link,
			 u64 address, int x, int y, bool enable)
{
	cursor_calls++;
	scanout_address = address;
	cursor_x = x;
	cursor_y = y;
	cursor_enabled = enable;
	return 0;
}

static int plane_update(struct loonggpu_dc_hw *hw, u32 link,
			u64 address, u32 pitch, u32 format,
			const struct loonggpu_dc_flip_notify *notify)
{
	struct loonggpu_display_link *dl = loonggpu_crtc_to_link(plane_state.crtc);

	assert(dl->armed && dl->link == link);
	assert(pitch == 7680 && format == 4);
	scanout_address = address;
	notified = !!notify;
	plane_calls++;
	return plane_error;
}

#include "flip-context.inc"
static void loonggpu_flip_arm(void *data, u32 bank)
{
	assert(false); /* The ops in this fixture do not offer bank reads. */
}
static void loonggpu_flip_disarm(struct loonggpu_flip_context *ctx)
{
	assert(ctx->dl == loonggpu_crtc_to_link(plane_state.crtc));
	assert(ctx->state == &crtc_state);
	disarms++;
}
static bool bank_active(struct loonggpu_dc_hw *hw, u32 link, u32 bank)
{
	assert(false); /* IRQ sampling is tested in dc-flip-event. */
	return false;
}
#include "modeset-retry.inc"

static void bridge_commit_enable(struct drm_crtc *crtc, struct fixture_atomic_commit *state)
{
	struct loonggpu_native_bridge bridge = { .dl = loonggpu_crtc_to_link(crtc) };
	struct drm_pending_vblank_event *event = crtc_state.event;
	unsigned int sent = event ? event->sent : 0, armed = event ? event->armed : 0;

	loonggpu_bridge_pre_enable(&bridge.base, state);
	loonggpu_crtc_atomic_enable(crtc, state);
	/* Neither preparation nor raster enable may publish the event. */
	assert(crtc_state.event == event);
	if (event)
		assert(event->sent == sent && event->armed == armed);
	loonggpu_bridge_enable(&bridge.base, state);
}

static void bridge_commit_disable(struct drm_crtc *crtc, struct fixture_atomic_commit *state)
{
	struct loonggpu_native_bridge bridge = { .dl = loonggpu_crtc_to_link(crtc) };

	loonggpu_crtc_atomic_disable(crtc, state);
	loonggpu_bridge_post_disable(&bridge.base, state);
	assert(!bridge.dl->output_prepared && !bridge.dl->raster_enabled);
	assert(!transport_on && !raster_on && !vblank_enabled);
}

static void run_work(struct loonggpu_display_link *dl)
{
	assert(dl->modeset_retry_work.pending);
	dl->modeset_retry_work.pending = false;
	loonggpu_modeset_retry_work(&dl->modeset_retry_work);
}

static void test_modeset_event(struct loonggpu_display *display,
			       struct fixture_atomic_commit *state, unsigned int link,
			       int cause, bool hardware, int failure)
{
	struct loonggpu_display_link dl = { .link = link };
	struct drm_pending_vblank_event event = { .crtc = &dl.crtc };

	dl.connector.refs = 1;
	crtc_state = (struct drm_crtc_state) {
		.active = true, .event = &event,
		.mode_changed = cause == 0,
		.active_changed = cause == 1,
		.connectors_changed = cause == 2,
	};
	display->hardware_vblank = hardware;
	mode_error = failure == 1 ? -5 : 0;
	enable_error = failure == 2 ? -110 : 0;
	link_error = failure == 3 ? -5 : 0;
	vblank_enabled = false;
	loonggpu_crtc_atomic_flush(&dl.crtc, state);
	assert(crtc_state.event == &event);
	vblank_tick();
	assert(!event.armed && !event.sent);
	bridge_commit_enable(&dl.crtc, state);
	assert(!crtc_state.event);
	assert(event.armed == !failure && event.sent == !!failure);
	vblank_tick();
	assert(event.sent == 1);
	loonggpu_crtc_atomic_flush(&dl.crtc, state);
	vblank_tick();
	assert(event.sent == 1);
	if (failure)
		run_work(&dl);
	assert(dl.connector.refs == 1);
}

static void test_commit_events(struct loonggpu_dc_hw *hw,
			       struct loonggpu_display *display,
			       struct fixture_atomic_commit *state)
{
	/* Full modeset, ACTIVE toggle and routing changes all call enable. */
	for (unsigned int link = 0; link < 2; link++) {
		for (int cause = 0; cause < 3; cause++)
			for (int hardware = 0; hardware < 2; hardware++)
				for (int failure = 0; failure < 4; failure++)
					test_modeset_event(display, state, link, cause,
							   hardware, failure);
		/* No enable callback follows a flip or a disabling commit. */
		for (unsigned int active = 0; active < 2; active++) {
			struct loonggpu_display_link dl = { .link = link };
			struct drm_pending_vblank_event event = { .crtc = &dl.crtc };

			crtc_state = (struct drm_crtc_state) {
				.active = active, .active_changed = !active, .event = &event,
			};
			vblank_enabled = active;
			loonggpu_crtc_atomic_flush(&dl.crtc, state);
			assert(!crtc_state.event && event.armed == active && event.sent == !active);
			vblank_tick();
			assert(event.sent == 1);
			loonggpu_crtc_atomic_flush(&dl.crtc, state);
			assert(event.sent == 1);
		}
	}
	/* Defensive early exits must also consume an event deferred by flush. */
	for (int missing = 0; missing < 3; missing++) {
		struct loonggpu_display_link dl = {};
		struct drm_pending_vblank_event event = { .crtc = &dl.crtc };
		struct hw_ops *saved_ops = hw->ops;
		struct drm_framebuffer *saved_fb = plane_state.fb;

		crtc_state = (struct drm_crtc_state) {
			.active = true, .mode_changed = true, .event = &event,
		};
		vblank_enabled = false;
		loonggpu_crtc_atomic_flush(&dl.crtc, state);
		assert(crtc_state.event == &event);
		if (missing == 0)
			device.dc_hw = NULL;
		else if (missing == 1)
			hw->ops = NULL;
		else
			plane_state.fb = NULL;
		bridge_commit_enable(&dl.crtc, state);
		assert(!crtc_state.event && !event.armed && event.sent == 1);
		device.dc_hw = hw;
		hw->ops = saved_ops;
		plane_state.fb = saved_fb;
	}
}

/* A stopped pipe cannot produce the IRQ that would complete a pending flip. */
static void test_flip_failure(struct loonggpu_dc_hw *hw,
			      struct loonggpu_display *display,
			      struct fixture_atomic_commit *state)
{
	struct drm_plane plane = {};

	for (unsigned int link = 0; link < 2; link++) {
		for (unsigned int hardware = 0; hardware < 2; hardware++) {
			for (unsigned int failure = 0; failure < 2; failure++) {
				struct loonggpu_display_link dl = { .link = link };
				struct drm_pending_vblank_event event = { .crtc = &dl.crtc };
				struct drm_pending_vblank_event retry = { .crtc = &dl.crtc };

				dl.connector.refs = 1;
				plane_state.crtc = &dl.crtc;
				crtc_state = (struct drm_crtc_state) {
					.active = true, .event = &event,
				};
				display->hardware_vblank = hardware;
				hw->irq_installed = hardware;
				irq_mask = BIT(0) | BIT(1);
				vblank_enabled = true;
				vblank_stopped = NULL;
				plane_error = failure ? -110 : 0;
				display->restore_error = 0;
				loonggpu_plane_atomic_update(&plane, state);
				assert(display->restore_error == plane_error);
				assert(vblank_enabled == !failure);
				assert(vblank_stopped == (failure ? &dl.crtc : NULL));
				/* The other physical DC must keep its interrupt enabled. */
				assert(irq_mask == ((BIT(0) | BIT(1)) &
						    ~(failure && hardware ? BIT(link) : 0)));
				loonggpu_crtc_atomic_flush(&dl.crtc, state);
				assert(!crtc_state.event);
				assert(event.armed == !failure && event.sent == failure);
				if (!failure)
					vblank_tick();
				assert(event.sent == 1 && !pending_event);
				if (failure) {
					run_work(&dl);
					assert(dl.connector.status == DRM_MODE_LINK_STATUS_BAD);
					assert(dl.connector.events == 1);
				}
				assert(dl.connector.refs == 1);

				/* A userspace modeset retry restores normal event pacing. */
				mode_error = enable_error = link_error = 0;
				crtc_state.mode_changed = true;
				crtc_state.event = &retry;
				loonggpu_crtc_atomic_flush(&dl.crtc, state);
				assert(crtc_state.event == &retry && !retry.sent);
				bridge_commit_enable(&dl.crtc, state);
				assert(vblank_enabled && retry.armed && !retry.sent);
				if (hardware)
					assert(irq_mask == (BIT(0) | BIT(1)));
				vblank_tick();
				assert(retry.sent == 1 && !pending_event);
			}
		}
	}
	plane_state.crtc = NULL;
}

int main(void)
{
	struct hw_ops ops = { mode_set, enable, link_enable, plane_update, cursor_update,
			      NULL, cursor_move };
	struct loonggpu_dc_hw hw = { .ops = &ops, .irq_installed = true };
	struct loonggpu_display display = { .vblank_initialized = true,
		.hardware_vblank = true };
	struct drm_format_info format = {};
	struct drm_framebuffer fb = { .format = &format };
	struct fixture_atomic_commit state = {};
	struct loonggpu_display_link links[2] = {};
	struct ttm_resource resource = { .mem_type = TTM_PL_VRAM };
	struct loonggpu_bo bo = { .tbo.resource = &resource };
	struct loonggpu_bo source_bo = { 0 };
	struct drm_plane plane = {};

	plane_state.fb = &fb;
	device.dc_hw = &hw;
	device.display = &display;
	for (int failure = 0; failure < 4; failure++) {
		memset(links, 0, sizeof(links));
		links[0].connector.refs = 1;
		links[1].connector.refs = 1;
		mode_calls = 0;
		enable_calls = link_calls = 0;
		vblanks = 0;
		irqs = 0;
		mode_error = failure == 1 ? -5 : 0;
		enable_error = failure == 2 ? -110 : 0;
		link_error = failure == 3 ? -5 : 0;
		display.restore_state = &state;
		display.restore_error = 0;
		bridge_commit_enable(&links[0].crtc, &state);
		assert(display.restore_error == (mode_error ?: enable_error ?: link_error));
		assert(mode_calls == 1 && enable_calls == !mode_error);
		assert(link_calls == !(mode_error || enable_error));
		assert(vblanks == !failure && irqs == !failure);
		assert(links[0].modeset_retry_work.pending == !!failure);
		assert(!links[0].connector.events && !links[0].connector.status);
		if (failure) {
			assert(links[0].connector.refs == 2);
			loonggpu_queue_modeset_retry(&links[0]);
			assert(links[0].connector.refs == 2);
			run_work(&links[0]);
			assert(links[0].connector.events == 1);
			assert(links[0].connector.status == DRM_MODE_LINK_STATUS_BAD);
		}
		assert(links[0].connector.refs == 1);
		assert(links[1].connector.refs == 1 && !links[1].connector.events);
		assert(!links[1].connector.status);
		bridge_commit_disable(&links[0].crtc, &state);
	}
	display.restore_state = NULL;
	/* Userspace clears BAD in the retry state; a successful enable leaves it GOOD. */
	links[0].connector.status = 0;
	mode_error = link_error = 0;
	enable_error = 0;
	bridge_commit_enable(&links[0].crtc, &state);
	assert(!links[0].connector.status && !links[0].modeset_retry_work.pending);
	assert(links[0].connector.events == 1);
	loonggpu_queue_modeset_retry(&links[0]);
	loonggpu_queue_modeset_retry(&links[1]);
	loonggpu_cancel_modeset_retry(&links[0]);
	assert(links[0].connector.refs == 1);
	assert(links[1].connector.refs == 2);
	/* A late failing commit after unregister cannot enqueue new work. */
	enable_error = -110;
	bridge_commit_enable(&links[0].crtc, &state);
	assert(!links[0].modeset_retry_work.pending && links[0].connector.refs == 1);
	loonggpu_cancel_modeset_retry(&links[0]);
	assert(links[0].connector.refs == 1);
	run_work(&links[1]);
	loonggpu_cancel_modeset_retry(&links[1]);
	assert(links[1].connector.refs == 1 && links[1].connector.events == 1);

	format.format = 4;
	format.cpp[0] = 4;
	fb.obj[0] = &source_bo; /* Not the prepared, resident scanout BO. */
	lg_plane_state.scanout_bo = &bo;
	fb.pitches[0] = 7680;
	fb.offsets[0] = 256;
	plane_state.crtc = &links[0].crtc;
	display.restore_state = &state;
	for (int failure = 0; failure < 2; failure++) {
		memset(links, 0, sizeof(links));
		links[0].connector.refs = 1;
		links[0].link = 1;
		plane_calls = 0;
		plane_error = failure ? -110 : 0;
		display.restore_error = 0;
		loonggpu_plane_atomic_update(&plane, &state);
		assert(plane_calls == 1 && links[0].armed);
		assert(scanout_address == 0x4000400100ULL);
		assert(display.restore_error == plane_error);
		assert(links[0].modeset_retry_work.pending == !!failure);
		if (failure) {
			assert(links[0].connector.refs == 2);
			run_work(&links[0]);
			assert(links[0].connector.status == DRM_MODE_LINK_STATUS_BAD);
			assert(links[0].connector.events == 1);
		}
		assert(links[0].connector.refs == 1);
		assert(!links[1].connector.events);
	}
	/* A source window and an FB byte offset must select the same pixel. */
	plane_error = 0;
	for (unsigned int cpp = 2; cpp <= 4; cpp += 2) {
		format.cpp[0] = cpp;
		for (unsigned int x = 1; x <= 65; x++) {
			u64 cropped;

			/* Cross both 32- and 64-pixel boundaries without rounding. */
			plane_state.src_x = x << 16;
			plane_state.src_y = 17 << 16;
			fb.offsets[0] = 256;
			loonggpu_plane_atomic_update(&plane, &state);
			cropped = scanout_address;

			plane_state.src_x = 0;
			plane_state.src_y = 0;
			fb.offsets[0] = 256 + 17 * 7680 + x * cpp;
			loonggpu_plane_atomic_update(&plane, &state);
			assert(cropped == scanout_address);
		}
	}
	/* Rejected placement must not touch the backend or take over firmware state. */
	for (int missing = 0; missing < 3; missing++) {
		lg_plane_state.scanout_bo = missing == 2 ? NULL : &bo;
		resource.mem_type = 0;
		bo.tbo.resource = missing ? NULL : &resource;
		links[0].armed = false;
		plane_calls = 0;
		loonggpu_plane_atomic_update(&plane, &state);
		assert(!plane_calls && !links[0].armed);
		assert(!links[0].modeset_retry_work.pending);
	}
	/* Cursor consumes prepared storage too, preserving clipping and movement. */
	resource.mem_type = TTM_PL_VRAM;
	bo.tbo.resource = &resource;
	lg_plane_state.scanout_bo = &bo;
	plane_state.visible = true;
	plane_state.crtc_x = -32;
	plane_state.crtc_y = 100;
	fb.offsets[0] = 256;
	cursor_calls = 0;
	loonggpu_cursor_atomic_update(&plane, &state);
	assert(cursor_calls == 1 && cursor_enabled);
	assert(scanout_address == 0x4000400100ULL);
	assert(cursor_x == -32 && cursor_y == 100);
	/* Only an uninterrupted move of the same pinned cursor can skip setup. */
	for (unsigned int bits = 0; bits < 128; bits++) {
		struct loonggpu_plane_state old = lg_plane_state;
		struct drm_framebuffer other = fb;

		old.base.visible = !(bits & 1);
		if (bits & 2)
			old.base.crtc = &links[1].crtc;
		if (bits & 4)
			old.base.fb = &other;
		if (bits & 8)
			old.scanout_bo = &source_bo;
		crtc_state = (struct drm_crtc_state) {
			.active = !(bits & 16), .mode_changed = !!(bits & 32),
		};
		ops.cursor_move = bits & 64 ? NULL : cursor_move;
		old.base.crtc_x = 12;
		state.old_plane = &old.base;
		cursor_calls = cursor_moves = cursor_x = cursor_y = 0;
		loonggpu_cursor_atomic_update(&plane, &state);
		assert(cursor_moves == !bits && cursor_calls == !!bits);
		assert(cursor_x == -32 && cursor_y == 100);
		state.old_plane = NULL;
	}
	ops.cursor_move = cursor_move;
	crtc_state = (struct drm_crtc_state) {};
	puts("Atomic cursor: move without blanking and full update fallbacks PASS");
	lg_plane_state.scanout_bo = NULL;
	loonggpu_cursor_atomic_update(&plane, &state);
	assert(cursor_calls == 1);
	plane_state.visible = false;
	loonggpu_cursor_atomic_update(&plane, &state);
	assert(cursor_calls == 2 && !cursor_enabled && !scanout_address);

	/* A failed post-swap copy must still program the new, blank target. */
	lg_plane_state.scanout_bo = &bo;
	lg_plane_state.shadow = &shadow;
	shadow.error = -5;
	display.restore_state = &state;
	display.restore_error = 0;
	plane_calls = 0;
	loonggpu_plane_atomic_update(&plane, &state);
	assert(plane_calls == 1 && shadow_copies == 1);
	assert(display.restore_error == -5 && links[0].modeset_retry_work.pending);
	run_work(&links[0]);
	plane_state.visible = true;
	cursor_calls = 0;
	display.restore_error = 0;
	loonggpu_cursor_atomic_update(&plane, &state);
	assert(cursor_calls == 1 && cursor_enabled && shadow_copies == 2);
	assert(display.restore_error == -5 && links[0].modeset_retry_work.pending);
	run_work(&links[0]);
	lg_plane_state.shadow = NULL;

	for (unsigned int bits = 0; bits < 32; bits++) {
		bool eligible = bits == 3; /* hw vblank, active; no modeset/cursor/missing op */

		display.hardware_vblank = bits & 1;
		crtc_state = (struct drm_crtc_state) {
			.active = !!(bits & 2), .mode_changed = !!(bits & 4),
		};
		cursor_in_commit = bits & 8;
		ops.plane_bank_active = bits & 16 ? NULL : bank_active;
		disarms = 0;
		loonggpu_plane_atomic_update(&plane, &state);
		/* A successful backend keeps an armed event for the vblank handler;
		 * disarm is reserved for an actual backend failure. */
		assert(notified == eligible && disarms == 0);
	}
	ops.plane_bank_active = NULL;
	cursor_in_commit = false;
	puts("Flip tracking: hardware/active/modeset/cursor/backend eligibility matrix PASS");
	test_commit_events(&hw, &display, &state);
	test_flip_failure(&hw, &display, &state);
	puts("DC modeset: failures, stopped-pipe events/retry, work refs and source windows PASS");
	return 0;
}
