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
main = (gpu / "loonggpu_main.c").read_text()
probe = extract_function(main, "loonggpu_pci_probe")
assert (probe.index("loonggpu_dc_hw_init(adev)") <
        probe.index("loonggpu_dc_hw_fini_action") <
        probe.index("loonggpu_probe_fail_inject(2)") <
        probe.index("loonggpu_display_init(adev)"))
dc_resources = [extract_function(dc_hw, name) for name in
                ("loonggpu_dc_irq_quiesce", "loonggpu_dc_release",
                 "loonggpu_dc_hw_init", "loonggpu_dc_hw_fini")]
display_parts = [lg200[lg200.index("#define LOONGGPU_DC_IRQ_VSYNC0"):
                         lg200.index("static bool lg200_scanout_position")],
                 extract_function(dp, "lg200_dp_read_revision"),
                 extract_function(lg200, "lg200_irq_ack"),
                 extract_function(lg200, "lg200_hpd_supported"),
                 extract_function(lg200, "lg200_hpd_set"),
                 extract_function(lg200, "lg200_irq_quiesce"),
                 extract_function(lg200, "lg200_irq_install"),
                 extract_function(lg200, "lg200_irq_remove"),
                 extract_function(lg200, "lg200_irq_sync"),
                 extract_function(dc_hw, "loonggpu_dc_irq_quiesce")]
for name in ("loonggpu_record_restore_error",
             "loonggpu_dc_irq_handler", "loonggpu_display_irq_fini",
             "loonggpu_display_hpd_set", "loonggpu_display_irq_init",
             "loonggpu_display_suspend", "loonggpu_display_restore_modeset",
             "loonggpu_display_resume", "loonggpu_display_suspend_state_fini"):
    display_parts.append(extract_function(display, name))

pll = lg200[lg200.index("static bool lg200_calc_phy_clk("):
            lg200.index("/*\n * The PHY handshake")]
hdmi_cr = [lg200[lg200.index("static enum drm_mode_status\nlg200_hdmi_clock_valid"):
                  lg200.index("static enum drm_mode_status\nlg200_dc_mode_valid")]]
for name in ("lg200_tx_clkdiv_field", "lg200_tx_rate_field", "lg200_hdmi_cr_program",
             "lg200_hdmi_global_lock", "lg200_hdmi_global_unlock",
             "lg200_hdmi_pll_program_locked"):
    hdmi_cr.append(extract_function(lg200[lg200.index("static u32 lg200_tx_clkdiv_field"):], name))
hdmi_enable = [line for line in lg200.splitlines() if line.startswith("#define LG200_CRTC_RESET")]
hdmi_enable += [extract_function(lg200[lg200.index("static u32 lg200_tx_clkdiv_field"):], name)
                for name in ("lg200_hdmi_global_lock", "lg200_hdmi_global_unlock")]
hdmi_enable += [extract_function(lg200, name) for name in
               ("lg200_crtc_reset", "lg200_dc_crtc_enable", "lg200_dc_link_enable")]

timing = [extract_function(lg200, name) for name in
          ("lg200_pixelclk_select", "lg200_format_from_fourcc", "lg200_dc_crtc_mode_set",
           "lg200_dc_flip_bank", "lg200_dc_plane_bank_active", "lg200_dc_plane_update")]
pm = (gpu / "loonggpu_pm.c").read_text()
exec_source = (gpu / "loonggpu_exec.c").read_text()
prepare = [extract_function(exec_source, name) for name in
           ("loonggpu_native_job_finished", "loonggpu_track_native_job")]
prepare.append(extract_function(pm, "loonggpu_pm_prepare"))

with tempfile.TemporaryDirectory(prefix="loonggpu-ih-") as directory:
    path = Path(directory)
    header = (gpu / "loonggpu_dc_hw.h").read_text()
    start = header.index("struct loonggpu_dc_flip_notify {")
    (path / "flip-notify.inc").write_text(header[start:header.index("};", start) + 2])
    for fixture, include, functions in (("ih-lifecycle-v2.c", "production.inc", parts),
                                         ("dc-irq.c", "dc-irq.inc", display_parts),
                                         ("dc-resources.c", "dc-resources.inc", dc_resources),
                                         ("dc-supplier.c", "dc-supplier.inc", [
                                             extract_function(dc_hw, "lg200_dc_link_supplier")]),
                                         ("dc-timing.c", "timing.inc", timing),
                                         ("dc-scanout.c", "scanout.inc", [
                                             extract_function(lg200, "lg200_scanout_position"),
                                             extract_function(display, "loonggpu_crtc_get_scanout_position")]),
                                         ("dc-hdmi-pll.c", "hdmi-pll.inc", [pll]),
                                         ("dc-hdmi-cr.c", "hdmi-cr.inc", hdmi_cr),
                                         ("dc-hdmi-enable.c", "hdmi-enable.inc", hdmi_enable),
                                         ("pm-prepare.c", "pm-prepare.inc", prepare)):
        (path / include).write_text("\n".join(functions))
        binary = path / "test"
        subprocess.run([os.environ.get("CC", "cc"), "-std=gnu11", "-Wall", "-Wextra",
                        "-Werror", "-Wno-unused-parameter", "-UNDEBUG", "-fsanitize=undefined",
                        "-fno-sanitize-recover=all", "-I", directory,
                        root / "tests" / fixture, "-o", binary], check=True)
        subprocess.run([binary], check=True, timeout=15)
