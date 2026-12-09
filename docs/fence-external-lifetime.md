# External fences and driver teardown

The fence allocation and the objects reached through its ops or lock have
different lifetimes. A sync_file, syncobj or reservation may retain a completed
fence after the submitting job and file disappear.

Linux 7.2.2 detaches `dma_fence.ops` on signal when both `release` and `wait` are
NULL. The default release uses `kfree_rcu()`. This permits a completed fence to
outlive its issuing module, but it does not revoke pointers already obtained by
an RCU reader. The dma-fence contract requires a grace period between signaling
and freeing external data. The installed 7.1.7 dma-fence header documents the
same contract; source comparison alone is not an execution test of kernel RCU.

Hardware fences use the ring's lock and obtain their timeline name through the
ring. Their fini now force-completes the remaining fences, drops the completion
list lock, then calls `synchronize_rcu()`. The caller must already exclude new
submissions and stop completion work. The wait is unconditional: an empty list
can still have readers that captured pointers before an earlier completion.
This is a storage-teardown wait, not a wait added to ordinary completion or
reset's force-complete operation. Xe's `xe_hw_fence_irq_finish()` uses the same
grace-period boundary for its external fence lock.

The VM_BIND completion fence owns no VM/request reference, embeds its lock and
has the dma-fence as its first member. Its former custom release only performed
the same deferred free as core, yet prevented ops detachment. It now uses the
default release, as the hardware and CPU-visibility fences already do. Both
failure before publication and a late final put still free the entire allocation
through the core. Completion status and synchronization ordering are unchanged.

The host fixture executes the actual hardware fence implementation and actual
VM_BIND/CPU fence types and ops. Its deterministic RCU model checks a reader that
captured ops/lock before completion, pending and already-completed teardown,
detachment, deferred last-put release and existing completion/drain behavior.
It is not a real kernel concurrency or module-unload stress test. The async
worker fixture also supports default release and detached ops; its resource
accounting model has no concurrent RCU readers.

This is not complete device-removal support. In particular, core scheduler
fences have custom release callbacks and do not detach. Their timeline getter
dereferences the scheduler, and the core name helper has no separate signaled
guard when ops remain attached. EXEC now publishes an independent completion
fence to both syncobjs and reservations, rather than exposing that metadata.

The output allocation contains only its base fence and callback. The lock is
core-inline, names are static, and release/wait are default. Admission allocates
it before publication. Each queue has a separate output context; under the submit
mutex, arm copies the scheduler sequence and installs a callback before exposing
the output or pushing the job. Output sequence numbers retain 64-bit comparison.
The callback copies the scheduler's error and exact timestamp, then signals and
drops its own reference. It has no job pointer and owns no parent reference.
Thus job cleanup and external final put may race callback completion safely.
Before-publication failure drops only the job's reference; there is no callback
to cancel. The callback reads the already-published error directly because its
parent's lock is held; calling `dma_fence_get_status()` there would recurse on it.

Success still means hardware completion plus CPU visibility. Dispatch errors,
queued cancellation and reset errors flow through the scheduler finished fence
to the output without a separate success path. Native timeline points retain
their existing payload-error semantics. Consumers cannot replace this independent
fence with a scheduler's scheduled fence. Internal tickets may retain scheduler
fences while their owning VM retains the device; they are not user output fences.

The output does not implement optional deadline hints. Current hardware/CPU
fences have no deadline handler either; the former scheduler callback recorded
and forwarded hints but did not change this driver's hardware scheduling. Any
future deadline implementation must preserve detached lifetime, rather than add
an unowned parent pointer to the output.

`exec-fence-v2` runs the real relay with a modeled core, including already-signaled
and registration-race cases, negative errors, timestamps, callback/job reference
interleavings and retained output after poisoning parent storage. Publication,
resource cleanup and parallel submission fixtures check integration separately.
The fixed `loonggpu-fence-retain` runner closes every DRM handle and retains only
a completed sync_file, verifies core-detached metadata, then waits for a bounded
supervisor command to recheck it after normal module reload. This is distinct
from unplug with live DRM handles or pending jobs.

Accepted jobs now retain the module through drainable cleanup, as described in
[job module lifetime](job-module-lifetime.md). Late killed-job callbacks and
pending software producers still need their explicitly removed device resources
accounted for before a live-handle unplug test. A grace period does not
prove DMA retirement or fix failed hardware shutdown, retained file objects or
TTM cleanup.

The EXEC completion relay additionally retains a VM completion-notification
state while pending. That allocation contains only a refcount, spinlock, active
count and caller wait-list, with no pointer to the VM, job, scheduler or device.
Before signaling the output the relay clears its stored pointer; after signaling
it notifies registered VM_BIND callers and drops the local reference. The active
source remains counted through this tail so registration racing signal cannot
miss a failed completion. A retained signaled sync_file owns neither the state
nor any VM lifetime. Async bind completions follow the same detach/notify rule.
