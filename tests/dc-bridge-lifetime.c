// SPDX-License-Identifier: MIT
/* Exercise production allocation/attach/destruction, including partial probe. */
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
#define IS_ERR(p) ((uintptr_t)(p) >= (uintptr_t)-4095)
#define PTR_ERR(p) ((intptr_t)(p))
#define DRM_BRIDGE_ATTACH_NO_CONNECTOR 1
struct drm_device { void *dev; };
struct drm_bridge { int refs, type; bool registered, attached; };
struct drm_encoder { struct drm_bridge *attached; };
struct loonggpu_display_link { struct drm_encoder encoder; struct drm_bridge *bridge; };
struct loonggpu_native_bridge { struct drm_bridge base; struct loonggpu_display_link *dl; };
static struct loonggpu_native_bridge storage;
static int alloc_error, attach_error, cleanups;
static struct loonggpu_native_bridge *alloc_bridge(void)
{
	if (alloc_error)
		return (void *)(intptr_t)alloc_error;
	memset(&storage, 0, sizeof(storage));
	storage.base.refs = 1; /* devm allocator reference */
	return &storage;
}
#define devm_drm_bridge_alloc(...) alloc_bridge()
static void drm_bridge_add(struct drm_bridge *b)
{
	assert(b->refs == 1 && !b->registered);
	b->registered = true;
	b->refs++;
}
static int drm_bridge_attach(struct drm_encoder *e, struct drm_bridge *b,
			     void *previous, int flags)
{
	assert(!previous && flags == DRM_BRIDGE_ATTACH_NO_CONNECTOR);
	assert(b->registered && b->refs == 2);
	if (attach_error)
		return attach_error;
	b->refs++;
	b->attached = true;
	e->attached = b;
	return 0;
}
static void drm_encoder_cleanup(struct drm_encoder *e)
{
	cleanups++;
	if (e->attached) {
		assert(e->attached->refs >= 2 && e->attached->attached);
		e->attached->attached = false;
		e->attached->refs--;
		e->attached = NULL;
	}
}
static void drm_bridge_remove(struct drm_bridge *b)
{
	assert(b->refs >= 1 && b->registered && !b->attached);
	b->registered = false;
	b->refs--;
}
#include "bridge-lifetime.inc"
int main(void)
{
	struct drm_device dev = {};

	for (int fail = 0; fail < 3; fail++) {
		for (int early_devm = 0; early_devm < 2; early_devm++) {
			struct loonggpu_display_link dl = {};
			int ret;

			alloc_error = fail == 1 ? -ENOMEM : 0;
			attach_error = fail == 2 ? -EINVAL : 0;
			cleanups = 0;
			ret = loonggpu_native_bridge_init(&dev, &dl, 11);
			assert(ret == (alloc_error ?: attach_error));
			if (!alloc_error) {
				assert(storage.dl == &dl && storage.base.type == 11);
				if (early_devm)
					storage.base.refs--;
			}
			/* Same callback on normal teardown and mode_config probe unwind. */
			loonggpu_encoder_destroy(&dl.encoder);
			assert(cleanups == 1 && !dl.bridge && !dl.encoder.attached);
			if (!alloc_error) {
				if (!early_devm)
					storage.base.refs--;
				assert(!storage.base.refs && !storage.base.registered);
			}
		}
	}
	puts("Native bridge: allocation/attach failures, encoder detach, devm lifetime PASS");
}
