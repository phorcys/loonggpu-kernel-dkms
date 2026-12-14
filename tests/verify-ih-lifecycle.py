#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Exercise the production IH and reset lifecycle on the host."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(root / "tools"))
from extract_pure import extract_function

gpu = root / "gpu"
ih = (gpu / "loonggpu_ih.c").read_text()
hw = (gpu / "loonggpu_hw.c").read_text()
vm = (gpu / "loonggpu_vm.c").read_text()
parts = [ih[ih.index("#define LOONGGPU_REG_HOST_INT"):ih.index("static void loonggpu_ih_set_rptr")]]
for source, names in (
    (ih, ("loonggpu_ih_sw_init", "loonggpu_ih_init", "loonggpu_ih_quiesce",
          "loonggpu_ih_sw_fini", "loonggpu_ih_process")),
    (vm, ("loonggpu_vm_invalidate_hw",)),
    (hw, ("loonggpu_hw_record_stop_error", "loonggpu_hw_stop_mmu",
          "loonggpu_hw_init", "loonggpu_hw_fini", "loonggpu_hw_reset")),
):
    parts.extend(extract_function(source, name) for name in names)

reset = (gpu / "loonggpu_reset.c").read_text()
parts.extend(extract_function(reset, name) for name in
             ("loonggpu_reset_failed_ring", "loonggpu_reset_rebuild"))

display = (gpu / "loonggpu_display.c").read_text()
dc_hw = (gpu / "loonggpu_dc_hw.c").read_text()
lg200 = (gpu / "loonggpu_dc_lg200.c").read_text()
dp = (gpu / "loonggpu_dc_dp.c").read_text()
display_parts = [display[display.index("#define LOONGGPU_DC_IRQ_VSYNC0"):
                         display.index("static void loonggpu_dc_hpd_work")],
                 extract_function(dp, "lg200_dp_read_revision"),
                 extract_function(lg200, "lg200_irq_quiesce"),
                 extract_function(lg200, "lg200_irq_install"),
                 extract_function(lg200, "lg200_irq_remove"),
                 extract_function(dc_hw, "loonggpu_dc_irq_quiesce")]
for name in ("loonggpu_record_restore_error", "loonggpu_link_vsync_status",
             "loonggpu_dc_irq_handler", "loonggpu_display_irq_fini",
             "loonggpu_display_hpd_set", "loonggpu_display_irq_init",
             "loonggpu_display_suspend", "loonggpu_display_restore_modeset",
             "loonggpu_display_resume", "loonggpu_display_suspend_state_fini"):
    display_parts.append(extract_function(display, name))

pm = (gpu / "loonggpu_pm.c").read_text()
exec_source = (gpu / "loonggpu_exec.c").read_text()
prepare = [extract_function(exec_source, name) for name in
           ("loonggpu_native_job_finished", "loonggpu_track_native_job")]
prepare.append(extract_function(pm, "loonggpu_pm_prepare"))

with tempfile.TemporaryDirectory(prefix="loonggpu-ih-") as directory:
    path = Path(directory)
    for fixture, include, functions in (("ih-lifecycle-v2.c", "production.inc", parts),
                                         ("dc-irq.c", "dc-irq.inc", display_parts),
                                         ("pm-prepare.c", "pm-prepare.inc", prepare)):
        (path / include).write_text("\n".join(functions))
        binary = path / "test"
        subprocess.run([os.environ.get("CC", "cc"), "-std=gnu11", "-Wall", "-Wextra",
                        "-Werror", "-Wno-unused-parameter", "-UNDEBUG", "-fsanitize=undefined",
                        "-fno-sanitize-recover=all", "-I", directory,
                        root / "tests" / fixture, "-o", binary], check=True)
        subprocess.run([binary], check=True, timeout=15)
