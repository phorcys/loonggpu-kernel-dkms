# Display defaults and diagnostic overrides

Normal builds use the display defaults in the LG200 backend. Timing, PHY,
DDC routing, IRQ backend selection and firmware-register overrides are not
production module parameters. `CONFIG_DRM_LOONGGPU_DEBUG=y` explicitly builds
the 19 experimental display parameters for controlled diagnosis. Even that
build registers them with mode `0444`: values are selected at module load,
before probe, and cannot change through sysfs during atomic check/commit,
training, HPD work or suspend/resume. This avoids check/enable using different
link settings and makes a running display configuration reproducible.

The native snapshot builder defaults to `CONFIG_DRM_LOONGGPU_DEBUG=n` and
records the choice in its build result. Use `--diagnostics` for the diagnostic
variant. A direct external-module build can pass `CONFIG_DRM_LOONGGPU_DEBUG=y`
to Kbuild. This affects display overrides only: engine admission parameters and
read-only debugfs observations have their own contracts. No module is loaded by
the build tool. Loading an ordinary module with one of these obsolete parameter
arguments is not a supported configuration; remove it or use the explicit
diagnostic build. There is no new ioctl, userspace ABI or runtime tuning API.

| Override | Normal default and rationale |
|---|---|
| `dc_ddc_index` | `-1`: LG200 HDMI DDC controller 0, following the vendor routing; VBIOS records are not proof that another controller is wired. |
| `panel_cfg_clk_pol` | `-1`: use panel bus flags, with the existing vendor fallback when flags are unavailable. |
| `clear_dither`, `clear_syncdev` | Off: preserve firmware values; clearing them previously blacked the tested panel. |
| `vsync_fix` | On: retain the existing LG200 DP/eDP pulse adjustment, with its documented link/timing conditions. |
| `boot_timing_shortcut` | On: retain the existing exact boot-timing reuse checks. |
| `dp_force_lanes`, `dp_force_rate` | Zero: choose through normal source/sink capability and mode bandwidth admission. |
| `dp_reset_sink` | Off: normal training does not force the experimental D3 cycle. |
| `dp_phy_cfg0`, `dp_phy_cfg2`, `dp_phy_cfg7` | `-1`: do not overwrite the training result with raw register values. |
| `dp_tu_size` | Zero: use the computed transfer-unit size. |
| `dc_irq`, `dc_hpd_irq`, `dc_vblank` | On: use hardware IRQ/vblank and the implemented HDMI hotplug path. |
| `dc_vsync_arm` | Zero: no extra diagnostic vsync arming. |
| `dp_boot_clone` | Off: do not overwrite native programming with saved firmware DP/PHY registers. |
| `vbios_hexdump` | Off: use read-only debugfs instead of unconditional binary dumps to the kernel log. |

Removing parameter registration does not change these defaults or the display
programming/ownership logic. Defaults carry the existing LG200/vendor/panel
scope; they do not establish behavior on LG210 or an expanded sink matrix. A
forced diagnostic configuration is not a supported output mode merely because
the parameter parser accepted it. Gamma and deferred hotplug/sink campaigns
remain outside this change.

`tests/verify-display-params-v2.py` compiles the actual declarations and helper
in both configurations, checking an independent default inventory and read-only
registration. Optional `--production-module` and `--diagnostic-module` arguments
check the real `.ko` parameter metadata. The module service in the host test is
a shim; module metadata is build evidence, not actual output or sleep evidence.
Display behavior is covered separately by the existing DC, bridge, atomic and
flip fixtures. Current test/build/hardware results belong in WORKLOG.
