/* SPDX-License-Identifier: MIT */
#ifndef _LOONGGPU_DIAG_H_
#define _LOONGGPU_DIAG_H_

#include <linux/moduleparam.h>

/* Experimental display overrides are not a runtime configuration interface.
 * Kbuild enables these only for CONFIG_DRM_LOONGGPU_DEBUG. Even that build
 * fixes them at module load, before probe/atomic/HPD/PM can consume them.
 * Ordinary builds retain the driver's defaults and read-only debugfs data.
 */
#ifdef LOONGGPU_DIAGNOSTICS
#define loonggpu_diag_param(name, value, type, description) \
	module_param_named(name, value, type, 0444); \
	MODULE_PARM_DESC(name, "Diagnostic, load-time only: " description)
#else
#define loonggpu_diag_param(name, value, type, description)
#endif

#endif
