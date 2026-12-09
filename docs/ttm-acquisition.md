# TTM acquisition and failed probe cleanup

TTM device initialization owns a workqueue and global-list membership before
either placement manager exists. Each manager allocation can fail, so the
driver must release the successfully acquired prefix even though its managed
cleanup action has not yet been registered.

VRAM-manager failure releases the TTM device. TT-manager failure releases VRAM,
then the device. Once both managers exist, `drmm_add_action_or_reset()` takes
responsibility for cleanup: its own failure invokes the full action immediately,
and successful registration defers it. The registration-error branch must not
invoke cleanup a second time. Each failure preserves its original errno.

`tests/verify-ttm-init-v2.py` compiles the real init/action/fini functions with
modeled resource ownership and failure injection. It covers initial-device,
VRAM-manager, TT-manager and managed-action failure, plus successful acquisition
and eventual cleanup with or without the optional boot framebuffer guard.
Guard allocation and pin failures, successful unpin-before-put, reservation
ownership, cleared ownership on repeated helper calls, and delayed deletion
are covered. The latter models the core queue; it does not execute real TTM
reclaim or prove hardware DMA retirement.

The optional boot framebuffer guard is private to TTM initialization. Once
pinned successfully, it owns one BO reference and one pin until final TTM
cleanup. The release helper takes its sole reservation non-interruptibly with
no ww acquisition context, drops the pin, unlocks, clears the device pointer,
and drops the reference before either placement manager is finalized. Failure
to allocate or pin never installs the pointer. There is no user handle, mapping
or submitted work associated with this guard.

Pinned TTM resources live on the unevictable list. Manager eviction therefore
cannot stand in for dropping the guard's pin; even a successful eviction return
does not establish that the range allocator is empty. Radeon and AMDGPU release
their private stolen/firmware reservations before manager teardown too.

Core TTM finalization already handles delayed deletion: manager eviction can
clean resources of deleted BOs, then ttm_device_fini drains/destroys its worker
queue before releasing the pool. This is not a reason to add an unbounded driver
wait, nor a proof that arbitrary late users are safe. A manager-finalization
failure cannot be repaired by merely returning from a final DRM action: the
containing device would still be freed. Remaining live-owner and failed-DMA
retirement cases require a complete ownership/recovery protocol.

The file-unplug runner's optional idle-gtt mode retains six native GTT handles
through GPU unbind and closes them afterwards. It has no user mappings, exports,
foreign fences or submissions. This covers late core GEM release after GART
withdrawal, not concurrent active translations or pending GPU DMA. Initial TT
placement does not by itself prove that GART PTEs were installed. Its supervisor
checks empty VM state, unchanged engine state, a finite unbind/close/rebind,
released TTM BO counts, old minor reuse and known-copy readback after rebind.
Hardware acceptance and any remaining limitations are in WORKLOG.


The GART table and safe-page cleanup now share loonggpu_bo_unpin, like the ring
and IH backing. The old private helper took its reservation interruptibly and
retained the BO on failure, but a final drmm action has no retry owner: TTM
manager cleanup would follow with the pin still installed. A non-interruptible,
context-free reservation removes the signal-induced failure. This relies on
the lifecycle owner excluding new hardware use and does not prove DMA drain.

The mapping-unplug runner extends healthy lifetime coverage to six populated
native GTT CPU mappings, or six mappings of PRIME-exported native GTT BOs.
All GEM handles and render/export FDs close before readiness. Native VMAs keep
two DRM files alive; PRIME VMAs keep six dma-buf files, each with the core export
DRM and module references, while the original DRM files have already closed.
There are no GPUVM objects, bindings, submissions, foreign attachments or fences.

DRM unplug revokes these PTEs through the shared anon-inode mapping. Core TTM
fault handling enters the unplug gate and maps zero dummy pages when unplugged.
The supervisor checks complete original patterns, complete post-unplug zeros,
retained object/reference counts before final munmap, final TTM-instance removal,
minor reuse and post-rebind copy readback. The zero snapshots are revocation
observations, not readback of the old BO contents. Actual results are in WORKLOG;
this does not establish active-DMA retirement or foreign import/attachment cleanup.
