# Display mode admission

The CRTC `mode_valid` callback checks source limits: progressive timing fields,
pixel-clock generation and the supported transport table. Connector validation
adds receiver limits: HDMI's EDID TMDS ceiling, or DP/eDP's known DPCD maximum
link rate and lane count. These checks also apply to atomic TEST_ONLY requests;
an impossible receiver configuration should not first fail in a void hardware
enable callback after the atomic state has been published.

LG200 currently sends RGB at 8 bpc. DP validation looks for a source-table tuple
that fits both receiver limits and has enough 24-bpp payload capacity. For
example, one 2.7-Gbit/s lane provides 90 MHz of pixel bandwidth after 8b/10b
encoding; a 148.5-MHz mode needs more lanes. A faster receiver cannot increase
the source table's maximum bandwidth. Lane-count capability flags are masked
before interpreting the count.

The receiver capability bytes are read during hardware initialization, before
KMS registration. Validation uses that immutable cache without AUX transactions.
The training path still reads the live receiver and checks the selected tuple,
including debug overrides; cached admission does not guarantee link training.
If probing failed, firmware-only panel modes retain the existing source-only
fallback. Unknown capabilities are not evidence of unlimited receiver bandwidth.

External DP sink replacement is not established by this cache. A future external
DP hotplug path must invalidate and refresh receiver capabilities before
publishing a new sink, with appropriate synchronization. Do not reuse a previous
receiver's limits across a cable change. The fixed eDP panel and the HDMI HPD
path tested on this machine do not verify external DP hotplug.

Host regressions extract the production admission functions. They check source
and receiver limits independently, each supported rate/lane capacity and its
adjacent boundary, capability flag masking, unknown-receiver fallback and
connector routing. Negative controls must reject an implementation that ignores
either the rate or lane limit, and the old connector callback that never checked
DP receiver limits. Hardware validation checks native-mode admission, ordinary
scanout and console recovery; it does not substitute for a low-bandwidth receiver
fixture or establish precise scanout timestamps or DMA retirement.
