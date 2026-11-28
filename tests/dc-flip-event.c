// SPDX-License-Identifier: MIT
/* Deterministic bank/IRQ interleavings using the production event functions.
 * This models core timestamp invalidation, not physical scanout timing.
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

typedef uint32_t u32;
typedef uint64_t u64;
typedef uint64_t ktime_t;
#define ktime_to_ns(t) (t)
#define WARN_ON(x) (assert(!(x)), false)
struct lock { bool held; };
static unsigned int lock_depth;
static void spin_lock(struct lock *lock)
{
	assert(!lock->held);
	lock->held = true;
	lock_depth++;
}
static void spin_unlock(struct lock *lock)
{
	assert(lock->held && lock_depth);
	lock->held = false;
	lock_depth--;
}
#define spin_lock_irqsave(lock, flags) do { (flags) = 0; spin_lock(lock); } while (0)
#define spin_unlock_irqrestore(lock, flags) do { (void)(flags); spin_unlock(lock); } while (0)
struct drm_device { struct lock event_lock; };
struct drm_crtc {
	struct drm_device *dev;
	unsigned int hw_count, core_count, time, refs;
	bool enabled, get_error;
};
struct drm_pending_vblank_event { unsigned int sent, count, time; };
struct drm_crtc_state { struct drm_pending_vblank_event *event; };
struct loonggpu_bo;
struct work_struct { int unused; };
struct loonggpu_display_link {
	struct drm_crtc crtc;
	u32 link, flip_bank;
	u64 flip_sequence;
	struct lock flip_lock;
	struct drm_pending_vblank_event *flip_event;
	bool flip_pending;
	struct loonggpu_bo *flip_release_bo;
	struct work_struct flip_release_work;
};
struct loonggpu_dc_hw;
struct hw_ops {
	bool (*plane_bank_active)(struct loonggpu_dc_hw *hw, u32 link, u32 bank);
	void (*plane_bank_clear_switch)(struct loonggpu_dc_hw *hw, u32 link);
};
struct loonggpu_dc_hw { struct hw_ops *ops; bool enabled; u32 bank; };
struct loonggpu_device { struct loonggpu_dc_hw *dc_hw; };
static struct loonggpu_device device;
static struct loonggpu_device *to_loonggpu(struct drm_device *dev) { return &device; }
static bool sampled, in_irq;
static unsigned int clock_tick;
static bool schedule_work(struct work_struct *work)
{
	(void)work;
	return true;
}

/* drm_update_vblank_count: without high precision, consuming a hardware
 * increment outside IRQ stores zero. A later redundant IRQ does not fix it.
 */
static void update_count(struct drm_crtc *crtc, bool irq)
{
	if (crtc->hw_count != crtc->core_count) {
		crtc->core_count = crtc->hw_count;
		crtc->time = irq ? ++clock_tick : 0;
	}
}
static u64 drm_crtc_vblank_count(struct drm_crtc *crtc)
{
	return crtc->core_count;
}
static u64 drm_crtc_vblank_count_and_time(struct drm_crtc *crtc, ktime_t *time)
{
	*time = crtc->time;
	return crtc->core_count;
}

static int drm_crtc_vblank_get(struct drm_crtc *crtc)
{
	assert(!lock_depth);
	if (crtc->get_error)
		return -1;
	crtc->refs++;
	return 0;
}
static void drm_crtc_vblank_put(struct drm_crtc *crtc)
{
	assert(!lock_depth && crtc->refs);
	crtc->refs--;
}
static bool bank_active(struct loonggpu_dc_hw *hw, u32 link, u32 bank)
{
	assert(lock_depth == 1 && in_irq && !sampled);
	sampled = true;
	return hw->enabled && hw->bank == bank;
}
static void clear_switch(struct loonggpu_dc_hw *hw, u32 link)
{
	(void)hw;
	(void)link;
}
static bool drm_crtc_handle_vblank(struct drm_crtc *crtc)
{
	assert(lock_depth == 1 && in_irq && !crtc->dev->event_lock.held);
	if (!crtc->enabled)
		return false;
	update_count(crtc, true);
	return true;
}
static void drm_crtc_send_vblank_event(struct drm_crtc *crtc,
				     struct drm_pending_vblank_event *event)
{
	assert(lock_depth == 2 && in_irq && sampled);
	assert(crtc->dev->event_lock.held && crtc->refs);
	assert(!event->sent && crtc->time);
	event->sent++;
	event->count = crtc->core_count;
	event->time = crtc->time;
}
#include "flip-context.inc"
#include "flip-event.inc"

static void irq(struct loonggpu_display_link *dl)
{
	in_irq = true;
	sampled = false;
	loonggpu_flip_vblank(dl);
	in_irq = false;
	assert(!lock_depth);
}

int main(void)
{
	struct drm_device drm = {};
	struct hw_ops ops = { bank_active, clear_switch };
	struct loonggpu_dc_hw hw = { .ops = &ops };
	unsigned int cases = 0;

	device.dc_hw = &hw;
	/* Both targets, get failure, missing/early/late IRQ, stopped scanout,
	 * and vblank-off. An event must be sent once OR returned, never lost.
	 */
	for (unsigned int bits = 0; bits < 96; bits++) {
		unsigned int bank = bits & 1, get_error = !!(bits & 2);
		unsigned int stopped = !!(bits & 4), off = !!(bits & 8);
		unsigned int order = bits >> 4;
		struct loonggpu_display_link dl = {
			.crtc = { .dev = &drm, .hw_count = 10, .core_count = 10,
				.time = 1, .enabled = !off, .get_error = get_error },
		};
		struct drm_pending_vblank_event event = {};
		struct drm_crtc_state cs = { .event = &event };
		struct loonggpu_flip_context ctx = { &dl, &cs };
		bool delivered = !get_error && !stopped && !off && order < 2;

		hw.enabled = true;
		hw.bank = bank ^ 1;
		irq(&dl); /* Old IRQ before registration must not consume event. */
		assert(cs.event == &event && !event.sent);
		loonggpu_flip_arm(&ctx, bank);
		assert(dl.crtc.refs == !get_error);
		irq(&dl); /* IRQ before the switch, still the old bank. */
		assert(!event.sent);
		hw.enabled = !stopped;
		hw.bank = bank;
		dl.crtc.hw_count++;
		if (order == 4)
			update_count(&dl.crtc, false); /* Advanced but invalid timestamp. */
		if (order == 5)
			dl.crtc.hw_count--; /* Bank observed before the counter advances. */
		if (order < 2 || order >= 4) {
			irq(&dl); /* IRQ wins the race with polling. */
			if (order == 1)
				irq(&dl); /* A redundant IRQ must not send twice. */
		}
		loonggpu_flip_disarm(&ctx);
		assert(!dl.flip_event && !dl.crtc.refs);
		assert(event.sent == delivered);
		assert(cs.event == (delivered ? NULL : &event));
		if (delivered)
			assert(event.count == 11 && event.time);
		if (order == 2)
			irq(&dl); /* Poll won: IRQ may no longer access this event. */
		assert(event.sent == delivered);
		cases++;
	}
	/* Counterexample to the discarded worker-side accurate-count candidate. */
	{
		struct drm_crtc crtc = { .hw_count = 2, .core_count = 1, .time = 9 };

		update_count(&crtc, false);
		assert(crtc.core_count == 2 && !crtc.time);
		update_count(&crtc, true);
		assert(!crtc.time); /* diff==0 cannot reconstruct the missed timestamp. */
		crtc.hw_count++;
		update_count(&crtc, true);
		assert(crtc.time);
	}
	/* Eventless flips still retire their held BO, without a vblank reference. */
	{
		struct loonggpu_display_link dl = {
			.crtc = { .dev = &drm, .hw_count = 20, .core_count = 20,
				.time = 1, .enabled = true },
		};
		struct drm_crtc_state cs = { .event = NULL };
		struct loonggpu_flip_context ctx = { &dl, &cs };

		hw.enabled = true;
		hw.bank = 1;
		loonggpu_flip_arm(&ctx, 1);
		assert(dl.flip_pending && !dl.flip_event && !dl.crtc.refs);
		dl.crtc.hw_count++;
		irq(&dl);
		assert(!dl.flip_pending && !dl.flip_event && !dl.crtc.refs);
	}
	printf("Bank events: %u interleavings, fallback/ref/invalid time PASS\n", cases);
	return 0;
}
