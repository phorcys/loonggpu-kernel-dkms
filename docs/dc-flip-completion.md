# Primary bank flip completion

LG200 updates a live primary plane by writing the inactive framebuffer bank,
requesting a switch, and polling `FB_NUMBER`. Arming a DRM vblank event only after
that poll can miss the interrupt for the actual switch and report the following
frame. The warning in `drm_crtc_arm_vblank_event()` describes this ordering race.

Calling `drm_crtc_accurate_vblank_count()` from the commit worker and immediately
sending the event is not a valid workaround. Our hardware timestamp callback
returns false: the scan origin is not established. In this case DRM can consume
an advanced hardware count outside IRQ and store a zero timestamp. A subsequent
IRQ with no further count increment leaves that timestamp unchanged. This
approach failed a real Weston presentation test and must not be reinstated.

## Event ownership

For an active hardware-vblank primary update without a modeset or cursor update:

1. The backend fills the inactive bank, then calls an optional synchronous
   notification immediately before writing the switch request. It supplies the
   target bank, not a guessed vblank target. Stopped-pipe programming does not
   invoke the notification. LG210 does not implement this contract.
2. KMS gets a vblank reference and moves the event from the CRTC state to its
   display link, recording the current cached DRM sequence. It does not refresh
   the hardware counter. The backend does not retain the notification pointer.
3. In the IRQ handler, KMS samples the active bank **before** handling vblank.
   After `drm_crtc_handle_vblank()`, it sends the pending event only if the target
   bank was active, the sequence has advanced, and the cached timestamp is valid.
   It uses the ordinary DRM event helper and releases its vblank reference.
4. When the synchronous backend update returns, KMS takes back any event not yet
   delivered and releases the pending reference. Ordinary `atomic_flush` then
   handles it. This covers polling winning the IRQ race, a missing interrupt,
   and a failed switch. Failure handling still stops scanout, disables vblank,
   and completes through the existing stopped-pipe recovery path.

The link's `flip_lock` serializes registration, IRQ sampling/completion, and
fallback. Lock order is `flip_lock` before DRM event/vblank locks. The global
MMIO IRQ lock is released before this path; no code takes `flip_lock` from a
DRM vblank enable/disable callback. Vblank get/put are outside `flip_lock`.
The per-link lock is initialized before interrupts are installed.

No pending event survives `plane_atomic_update`. The IRQ does not retain an
atomic-state or stack pointer. Standard commit dependencies wait for both
hardware programming and flip completion before a later commit programs the
same CRTC; an early event does not bypass `hw_done`. Modeset, timer, mixed cursor,
and cursor-only commits retain the normal completion path. There is no new
userspace API.

## Modesets following a completed event

The default commit tail signals `hw_done` before its final vblank wait and old
framebuffer cleanup. A flip event can therefore let the next commit start while
the previous worker still needs another vblank. Disabling that CRTC immediately
can strand the previous wait. Upstream IGT `kms_flip` exposed this as successful
userspace subtests followed by kernel `vblank wait timed out` warnings at teardown.

Our commit-tail hook waits for the previous CRTC commit's `cleanup_done` before
a modeset of an active CRTC. It then preserves core plane/fake-vblank/hw_done/
vblank-wait/cleanup ordering, but enables the native bridge's clock and transport
preparation before CRTC raster enable. It does not invoke the generic tail:
that tail's CRTC-before-bridge ordering does not suit this DC. See
[native bridges](native-display-bridge.md) for the exact enable transaction.
The core has already waited for normal commit dependencies before this hook.
The old CRTC state owns the previous commit reference during the wait. The hook
adds no global lock. A blocking ioctl can still hold its caller's modeset locks;
the previous worker's cleanup does not acquire those locks. Ordinary flips do
not acquire this extra dependency. A previous multi-CRTC commit can make the
wait include its other outputs' cleanup as well. The wait has the core's
ten-second cleanup timeout policy and logs
an error on timeout. It does not remove or shorten the existing old-buffer wait,
delay ordinary flip events, or substitute bank status for a DMA retirement proof.

## Events deferred by a mode set

`crtc_atomic_flush` defers the event of a commit that needs a mode set to the
bridge enable path, because the default tail flushes planes before the CRTC's
timing and transport are programmed: sending the event there would complete a
modeset before its output exists.  Not every mode-set commit reaches
`atomic_enable` though.  The fbdev client restores its mode whenever the last
DRM client closes, and that commit carries a mode set without taking the enable
path, so its event stayed in the CRTC state forever.  Every following commit
then waited for the old `flip_done` in
`drm_atomic_helper_wait_for_dependencies()`: ten seconds each for the CRTC,
connector and plane, plus the final vblank waits, about 66 s per close, with a
`vblank wait timed out` warning first.

The tail therefore flushes any event still pending right before
`drm_atomic_helper_commit_hw_done()`.  It is a no-op for commits whose event a
normal path already armed or sent.  The modeset fixture models exactly this
step: the event must be flushed between `fake_vblank` and `hw_done`, and an
eventless tail must not call the flush.  A real client open/close cycle is the
hardware check: no vblank, commit or flip_done warning appears, and the display
pixel probe still round-trips its colour.

## Validation and limits

Host fixtures extract the production functions and enumerate event ownership,
bank/IRQ ordering, invalid timestamps, stale counts, failed vblank acquisition,
disabled scanout, and fallback/refcount balance. Backend tests check notification
before the switch write and its absence for stopped-pipe programming. These
models cannot establish physical latch time or scanout precision.

The modeset fixture models an event completing while old-buffer cleanup still
needs a running clock. It checks disable/retrain ordering, already completed
cleanup, independent flips, inactive states and bounded timeout reporting.
Use the unchanged upstream IGT cases in `../tools/loonggpu-igt-smoke.md` to
exercise real teardown and timestamp checks. A userspace SUCCESS is insufficient:
check each case's kernel-log delta for vblank and cleanup timeouts before moving
to the next case. Preserve the failing baseline as well as the repaired run.

Real validation uses the bounded Weston/Pixman presentation test described in
`../tools/loonggpu-weston-smoke.md`, with DRM trace events and per-CPU trace loss
statistics. Compare sequence/timestamp monotonicity, normal compositor exit,
and recovered consoles before comparing latency. The trace field `high-prec`
only tests whether a timestamp callback exists in the DRM core used here; it
does not prove our callback returned a precise timestamp.

Polling can still win and retain the conservative extra-frame path. No constant
latency or sustained frame-rate guarantee follows from a short test. The default
commit-tail wait before old framebuffer cleanup is unchanged. A bank switch and
a presentation event do not establish general DMA retirement, cursor retirement,
or precise scan-origin timing. Gamma remains unimplemented pending clarification.

The fallback can still cause a transient zero **cached core timestamp** when the
normal arm helper consumes a count before its IRQ. That is different from
publishing a zero-time completion: the queued event targets the following count.
Trace analysis must correlate delivered events with their sequence and timestamp,
and distinguish userspace events from internal `file=NULL` events during console
restoration. Do not claim every raw vblank trace record has a valid timestamp.
