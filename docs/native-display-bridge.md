# Native LG200 output bridges

Each firmware display link has one native `drm_bridge` between its encoder and
its existing connector. This represents the integrated eDP/DP or HDMI transport,
not an external bridge chip. Connector discovery, EDID, mode admission and HPD
remain with the existing connector implementation. Attach uses
`DRM_BRIDGE_ATTACH_NO_CONNECTOR`; the bridge does not create another connector.
This change does not establish LG210 display support.

The integrated hardware couples timing writes, pixel-clock selection, soft reset
and DP training / HDMI PLL programming. Bridge `atomic_pre_enable` owns this
ordered preparation transaction. CRTC `atomic_enable` gates the raster; bridge
`atomic_enable` gates HDMI TX / optional native backlight and checks startup.
Vblank and the deferred modeset event are published only after output startup.
On failure, connector retry and PM restore-error attribution are retained; the
event unblocks commit dependencies without being a success indication.

The generic atomic tail enables CRTCs before bridge pre-enable. This DC requires
the native transport's pixel clock first, so its custom tail explicitly invokes
bridge pre-enable, CRTC enable, then encoder/bridge enable. It preserves the
previous-cleanup drain, plane programming, fake vblank, hw_done, final vblank wait
and plane cleanup. Shutdown uses CRTC disable followed by bridge post-disable,
retaining raster-before-TX/backlight order. Backend startup failure stops both
fetch and transport before returning an error.

The target kernel uses `drm_atomic_state` bridge callbacks. The Linux 7.2.2
comparison tree uses `drm_atomic_commit`; its signatures must not be copied into
this build without a port. Bridge allocation uses `devm_drm_bridge_alloc`.
Registration and attachment each hold references; encoder destruction first lets
core cleanup detach the bridge and destroy its atomic state, then removes its
registration. The allocator reference can outlive encoder teardown, or be dropped
first during failed-probe devres cleanup. Neither order frees an attached bridge.
The same encoder destructor covers normal teardown and mode-config probe unwind.

`python3 tests/verify-dc-contracts.py` exercises production lifecycle functions,
preparation/raster/output failures, delayed and exactly-once events, PM error
attribution, backend startup shutdown, commit ordering and prior cleanup waits.
Hardware acceptance uses bounded generic KMS tests, bridge-chain debugfs state,
normal unload/reload, and primary framebuffer readback after completed events and
output fences. Readback proves stored pixels, not an independent capture of the
physical wire. Versioned results and the remaining deferred DC scope are recorded
in the workspace WORKLOG. This acceptance does not reopen Gamma, hotplug or S3
campaigns deferred by the user.

Display experiment parameters are isolated in the explicit diagnostic build
and fixed at load time; see [display diagnostics](display-diagnostics.md).
The native bridge, bank completion, supplier device lifetime and asynchronous
link-failure reporting retain their existing ownership and ordering. Default
programming is not replaced by the diagnostic policy, and neither a completed
modeset event nor a software-timer vblank is proof of successful wire output.

## PCI and failure notification ownership

The DC function has its own PCI supplier driver. That driver enables the
function so PCI core establishes its IRQ mapping. The GPU consumer owns the
single DRM device and takes a second enable reference, the DC BAR regions and
mapping, and the KMS IRQ handler. The managed supplier link makes consumer
unbind precede supplier removal and orders system PM. Consumer teardown stops
HPD/work and KMS access, releases the handler, unmaps/releases the DC resources
and balances its PCI references. Supplier remove balances only its own enable;
PCI core releases the IRQ mapping. The `drmm` DC wrapper outlives the teardown
actions that use it. These layers do not create two DRM display devices.

Atomic bridge callbacks cannot return an error to userspace or reacquire the
modeset locks. A startup failure stops the backend fetch/transport, attributes
failure to an in-progress PM restore when applicable, and schedules the existing
per-link retry work. That work holds a connector reference, sets `link-status`
to BAD and emits a connector hotplug notification. It does not recursively
invoke a kernel-client modeset or claim that the failed frame was displayed.
The event still releases commit dependencies; link status and restore error
carry the failure. Teardown drains the work before destroying KMS objects.
