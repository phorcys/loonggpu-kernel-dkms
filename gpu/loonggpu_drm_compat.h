/* SPDX-License-Identifier: MIT */
#ifndef LOONGGPU_DRM_COMPAT_H
#define LOONGGPU_DRM_COMPAT_H

#include <linux/version.h>
#include <drm/drm_atomic.h>

/* Linux 7.2 renamed the global atomic transaction, not component state. */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 2, 0)
typedef struct drm_atomic_commit loonggpu_atomic_commit;
#define loonggpu_atomic_commit_get drm_atomic_commit_get
#define loonggpu_atomic_commit_put drm_atomic_commit_put
#else
typedef struct drm_atomic_state loonggpu_atomic_commit;
#define loonggpu_atomic_commit_get drm_atomic_state_get
#define loonggpu_atomic_commit_put drm_atomic_state_put
#endif

#endif
