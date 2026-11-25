/* SPDX-License-Identifier: MIT */
#ifndef _LOONGGPU_DC_SHADOW_H_
#define _LOONGGPU_DC_SHADOW_H_

struct drm_framebuffer;
struct loonggpu_bo;
struct loonggpu_device;
struct loonggpu_dc_shadow;

/* Prepare mappings only; copying must follow the atomic input-fence wait. */
struct loonggpu_dc_shadow *
loonggpu_dc_shadow_create(struct loonggpu_device *adev, struct drm_framebuffer *fb);
/* Borrowed storage; the shadow owns its reference, mapping and scanout pin. */
struct loonggpu_bo *loonggpu_dc_shadow_bo(struct loonggpu_dc_shadow *shadow);
/* Failure leaves a blank target which must still replace the old scanout. */
int loonggpu_dc_shadow_copy(struct loonggpu_dc_shadow *shadow);
void loonggpu_dc_shadow_destroy(struct loonggpu_dc_shadow *shadow);

#endif
