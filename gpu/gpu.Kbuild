# Kbuild fragment for the LoongGPU DRM driver (loonggpu.ko).
#
# The driver sources live in gpu/ and build the single module this tree
# delivers.  The prototype sources in loonggpu/ are kept as the frozen
# reference implementation and are no longer part of the build.
#
# Include paths are per-object: a global -I$(src)/gpu would shadow
# include/loonggpu_drv.h for anything else that includes that name.
obj-m += loonggpu.o
ccflags-$(CONFIG_DRM_LOONGGPU_DEBUG) += -DLOONGGPU_DIAGNOSTICS
loonggpu-y := gpu/loonggpu_main.o gpu/loonggpu_device.o gpu/loonggpu_ttm.o \
	      gpu/loonggpu_gem.o gpu/loonggpu_vm.o \
	      gpu/loonggpu_vm_update.o \
	      gpu/loonggpu_vm_bind.o gpu/loonggpu_vm_bind_async.o gpu/loonggpu_sync_native.o gpu/loonggpu_exec.o gpu/loonggpu_exec_fence.o gpu/loonggpu_fwq.o gpu/loonggpu_cpipe.o \
	      gpu/loonggpu_cmd.o gpu/loonggpu_ring.o gpu/loonggpu_fence.o \
	      gpu/loonggpu_ih.o gpu/loonggpu_mmu.o gpu/loonggpu_gart.o \
	      gpu/loonggpu_fw.o gpu/loonggpu_irq.o gpu/loonggpu_hw.o gpu/loonggpu_ids.o gpu/loonggpu_display.o gpu/loonggpu_dc_hw.o gpu/loonggpu_dc_shadow.o gpu/loonggpu_dc_lg200.o gpu/loonggpu_dc_lg210.o gpu/loonggpu_dc_i2c.o gpu/loonggpu_dc_dp.o gpu/loonggpu_dc_vbios.o gpu/loonggpu_dc_backlight.o gpu/loonggpu_vram.o gpu/loonggpu_debugfs.o gpu/loonggpu_pm.o gpu/loonggpu_reset.o \
	      gpu/loonggpu_fbdev.o gpu/loonggpu_bpipe.o gpu/loonggpu_bpipe_test.o \
	      gpu/loonggpu_xdma.o

LOONGGPU_INCLUDES := -I$(src)/gpu -I$(src)/include/uapi -I$(src)/include
CFLAGS_gpu/loonggpu_main.o += $(LOONGGPU_INCLUDES)
CFLAGS_gpu/loonggpu_device.o += $(LOONGGPU_INCLUDES)
CFLAGS_gpu/loonggpu_ttm.o += $(LOONGGPU_INCLUDES)
CFLAGS_gpu/loonggpu_gem.o += $(LOONGGPU_INCLUDES)
CFLAGS_gpu/loonggpu_vm.o += $(LOONGGPU_INCLUDES)
CFLAGS_gpu/loonggpu_vm_update.o += $(LOONGGPU_INCLUDES)
CFLAGS_gpu/loonggpu_vm_bind.o += $(LOONGGPU_INCLUDES)
CFLAGS_gpu/loonggpu_vm_bind_async.o += $(LOONGGPU_INCLUDES)
CFLAGS_gpu/loonggpu_exec.o += $(LOONGGPU_INCLUDES)
CFLAGS_gpu/loonggpu_exec_fence.o += $(LOONGGPU_INCLUDES)
CFLAGS_gpu/loonggpu_fwq.o += $(LOONGGPU_INCLUDES)
CFLAGS_gpu/loonggpu_cpipe.o += $(LOONGGPU_INCLUDES)
CFLAGS_gpu/loonggpu_cmd.o += $(LOONGGPU_INCLUDES)
CFLAGS_gpu/loonggpu_ring.o += $(LOONGGPU_INCLUDES)
CFLAGS_gpu/loonggpu_fence.o += $(LOONGGPU_INCLUDES)
CFLAGS_gpu/loonggpu_ih.o += $(LOONGGPU_INCLUDES)
CFLAGS_gpu/loonggpu_mmu.o += $(LOONGGPU_INCLUDES)
CFLAGS_gpu/loonggpu_gart.o += $(LOONGGPU_INCLUDES)
CFLAGS_gpu/loonggpu_fw.o += $(LOONGGPU_INCLUDES)
CFLAGS_gpu/loonggpu_irq.o += $(LOONGGPU_INCLUDES)
CFLAGS_gpu/loonggpu_hw.o += $(LOONGGPU_INCLUDES)
CFLAGS_gpu/loonggpu_ids.o += $(LOONGGPU_INCLUDES)
CFLAGS_gpu/loonggpu_display.o += $(LOONGGPU_INCLUDES)
CFLAGS_gpu/loonggpu_dc_hw.o += $(LOONGGPU_INCLUDES)
CFLAGS_gpu/loonggpu_dc_lg200.o += $(LOONGGPU_INCLUDES)
CFLAGS_gpu/loonggpu_dc_lg210.o += $(LOONGGPU_INCLUDES)
CFLAGS_gpu/loonggpu_dc_i2c.o += $(LOONGGPU_INCLUDES)
CFLAGS_gpu/loonggpu_dc_dp.o += $(LOONGGPU_INCLUDES)
CFLAGS_gpu/loonggpu_dc_vbios.o += $(LOONGGPU_INCLUDES)
CFLAGS_gpu/loonggpu_dc_backlight.o += $(LOONGGPU_INCLUDES)
CFLAGS_gpu/loonggpu_vram.o += $(LOONGGPU_INCLUDES)
CFLAGS_gpu/loonggpu_debugfs.o += $(LOONGGPU_INCLUDES)
CFLAGS_gpu/loonggpu_pm.o += $(LOONGGPU_INCLUDES)
CFLAGS_gpu/loonggpu_reset.o += $(LOONGGPU_INCLUDES)
CFLAGS_gpu/loonggpu_fbdev.o += $(LOONGGPU_INCLUDES)

CFLAGS_gpu/loonggpu_bpipe.o += $(LOONGGPU_INCLUDES)
CFLAGS_gpu/loonggpu_bpipe_test.o += $(LOONGGPU_INCLUDES)
CFLAGS_gpu/loonggpu_dc_shadow.o += $(LOONGGPU_INCLUDES)

CFLAGS_gpu/loonggpu_xdma.o += $(LOONGGPU_INCLUDES)

CFLAGS_gpu/loonggpu_sync_native.o += $(LOONGGPU_INCLUDES)
