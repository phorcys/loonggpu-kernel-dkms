# SPDX-License-Identifier: MIT
# External-module entry point for the active driver only.
#
# The driver sources live in gpu/ and build the single module this tree
# delivers.  The vendor/KCD/bridge prototypes, the conftest machinery and the
# legacy headers were removed from this tree; they remain reachable through
# the frozen-vendor-refs tag (see BASELINE.md).
LG_KERNEL_MODULES ?= gpu
ifneq ($(strip $(LG_KERNEL_MODULES)),gpu)
$(error Only LG_KERNEL_MODULES=gpu is supported; see docs/native-build.md)
endif
include $(src)/gpu/gpu.Kbuild
