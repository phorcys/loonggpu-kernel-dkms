# Input fences, timeline points and completion

VM_BIND and EXEC capture references during admission, before waiting or publishing
any output. A later reset, replacement or destruction of a syncobj cannot change
the captured dependency. This is a per-entry snapshot, not an atomic snapshot of
the whole array against concurrent userspace changes.

With ioctl flags zero, both sync arrays retain the original `__u32` binary-handle
ABI. `DRM_LOONGGPU_FEATURE_TIMELINE_SYNCS` advertises the optional
`DRM_LOONGGPU_SUBMIT_SYNCS` format: both arrays then contain 16-byte
`drm_loonggpu_sync` entries (handle, flags, 64-bit point). Each entry is binary
(flags and point zero) or timeline (`DRM_LOONGGPU_SYNC_TIMELINE`, nonzero point).
The input/output counts remain bounded by the UAPI. Ioctl sizes do not change.
`DRM_LOONGGPU_FEATURE_LARGE_SYNC_INPUTS` raises only the native input limit to
4096. Older kernels, legacy handle arrays and all output arrays retain the
16-entry limit. Each captured input keeps its selected ordering fence and
payload error independently; no merge or same-context pruning is performed.
The first 16 snapshots remain inline. Overflow snapshot and wait-callback
storage is allocated with `GFP_KERNEL_ACCOUNT` before user copies or output
publication; failure returns `-ENOMEM` without changing mappings or outputs.
Native descriptors are copied once in 16-entry chunks, with partial failure
releasing every previously acquired reference. Moving a captured snapshot to
an EXEC job transfers its overflow allocation, without pointing into old stack
storage. Synchronous fallback waits allocate nothing after capture.
The native format rejects duplicate output syncobjs, including distinct handles
that alias the same object. Reusing one object as an input and an output is legal:
inputs are captured before the output is published. Legacy duplicate outputs
retain their original behavior.

A timeline input must already have a submitted fence for the requested point;
there is no implicit WAIT_FOR_SUBMIT or host wait for a future userspace submit.
Callers must externally serialize signaling a shared timeline and use strictly
increasing output points. Binary replacement/reset discards that object's
timeline history. The feature bit advertises point-aware synchronization, not
asynchronous VM_BIND admission, an engine or a hardware generation.

## Admission, errors and ownership

Empty inputs are rejected with `-EINVAL`; nonexistent handles use `-ENOENT`.
Malformed descriptors, timeline point zero and binary entries with nonzero points
are rejected. A failed input observed at admission returns its error. Output
references and all timeline chain nodes are prepared before publication. A copy,
lookup, allocation or mapping-admission failure leaves the old outputs unchanged;
callers must check the ioctl result instead of waiting on an old output as if it
belonged to the rejected request.

A native EXEC can request `DRM_LOONGGPU_EXEC_DEP_ERROR_FENCE` when the
matching feature bit is advertised. Capture then retains each selected input
and its payload even when it has already signaled an error. The scheduler's
pre-dispatch check propagates that status to the EXEC completion. This lets
a threaded submitter publish a fence for commands it has already accepted.
Descriptor lookup, output validation and resource admission can still fail
synchronously. The flag requires `DRM_LOONGGPU_SUBMIT_SYNCS`.

`drm_syncobj_find_fence()` only transfers ownership on success. Its error path
may leave a non-owned pointer in the output argument; capture therefore adopts
only successful results. The input retains the complete selected chain as its
ordering dependency. DRM chain completion does not itself copy the contained
fence's error. Both legacy handle arrays and native descriptors keep a borrowed
pointer to the selected point's immutable payload, using the same chain-unwrapping
helper. A zero-point binary lookup can return a timeline chain head, so the
legacy format must preserve its selected payload too. The retained chain
owns that payload. Once dependencies complete, both bind and EXEC check its
status before any mapping installation or hardware dispatch.

This does not promise permanent error history: DRM can garbage-collect completed
older points and return a signaled stub. An already discarded historical payload
cannot be reconstructed. Earlier points' errors also do not become an unbounded
error ledger for all later points. The contract covers the selected payload
actually captured at admission and late errors on that retained payload.

Output chain nodes are allocated by the explicit admission-prepare step and are
passed to `drm_syncobj_add_point()` only at the non-failing publication boundary.
The syncobj then owns them; request cleanup frees only unpublished nodes and
releases its syncobj references. Published completion can
outlive request, queue, VM and DRM file. The ordinary DRM timeline wrapper still
has core timeline semantics; users requiring a detailed task error can request a
binary output alongside the timeline point. The driver itself checks the captured
payload before using it as an input.

Default VM_BIND waits captured inputs outside the admission/VM/reset locks, then
runs the transaction synchronously. This wait registers callbacks using bounded stack storage and preallocated
overflow rows on every captured ordering fence and distinct selected payload, without a new
allocation. Any input or selected-payload error wakes the caller even if another
input or an older chain point is still pending. Payload success alone cannot
satisfy chain ordering. The caller sets its interruptible task state before
polling, handles spurious wakes, and removes every registered callback before
returning success, the exact fence error, or `-ERESTARTSYS` for interruption.
No task or stack callback remains borrowed after return. This same wait serves
the synchronous resource fallback; it does not alter normal async admission.

Experimental `async_bind=1` accepts pending
captured dma-fences: admission polls all inputs for known errors, rechecks before
logical preparation, and publishes a pending logical view and completion. The
worker arms callbacks on every pending dependency of the current FIFO head:
explicit ordering fences, selected timeline payloads, previous mapping and old
EXEC users. A later dependency's error therefore wakes the worker while unrelated
peers remain pending. It never occupies a worker or holds submission locks to
wait. Success still requires every ordering dependency; a payload notification
alone cannot make a chain ready. Timeline
payload failure is terminal even while an older point keeps its chain pending;
payload success must still await the chain. Source syncobj reset/replacement does
not change either captured dependency. The worker removes and synchronizes every
registered callback before rescanning, retiring or cancelling a request. Close
also detaches callbacks on signaled fences whose callback may still be running,
without signaling producers. Requests beyond the FIFO head are not installed or
individually monitored until they reach the head.

Old EXEC users are captured with the locked reservation iterator on both private
and pressure paths. Unlike `dma_resv_get_fences()`, this includes signaled fences
still present in the reservation. A first pass checks errors and sizes private
storage; a second checks again while retaining each reference. Partial capture
is owned by normal request cleanup. Known errors reject before logical preparation
and output publication; later errors remain worker failures. A dependency's
`-ENOMEM` or `-E2BIG` is terminal, not a resource-fallback request. The private
snapshot has no 4097-entry pressure limit; the pressure array remains bounded.
An empty private snapshot needs no allocation. Completed success fences remain
in the exact snapshot; removed historical errors and opaque child errors are not
reconstructed. Signaling can race either scan, so this is not an atomic error
snapshot of all producers.

The async record contains 32 inline input callback slots and one previous-mapping
slot. Larger input vectors reuse their capture-time overflow callback storage;
synchronous fallback and async execution never use it concurrently. Old EXEC
callback storage is allocated before logical publication, or borrowed together
with the pressure request's 4097-entry users reserve. Allocation failure preserves
mappings and outputs and may select pure-UNMAP synchronous fallback. The worker
allocates no callback storage and clears every borrowed slot before reuse.

The upstream requirement to wait before ioctl return applies to **memory fences**,
which lack the dma-fence completion-time contract. This UAPI exposes neither
memory-fence inputs nor long-running VM mode. A captured dma-fence may gate the
published bind dma-fence. Known admission errors preserve the old output and VM
state; errors after publication ban/withdraw the VM and fail its output and queued
descendants. Neither error signaling nor withdrawal failure proves DMA stopped.

Pure-UNMAP resource fallback still may block. If explicit inputs remain pending,
it drops the admission mutex and obsolete owner-array reference before waiting,
then reacquires current owner capacity. Already-ready inputs permit retaining
locked preparation until an internal mapping/EXEC wait is needed. That wait
also releases admission serialization so another bind publisher can proceed;
reentry revalidates owner capacity and the current mapping/EXEC set. Sufficient
private arrays and the prepared maintenance fence are reused, while a pressure
borrower follows a replaced spare generation. An interrupted or banned reentry
does not publish this request's output or apply its mappings. The shared pressure
slot remains borrowed, and sustained publication can prolong the rescan; this is
not a bounded-progress guarantee. The private fallback result is positive, so a real negative
fence error such as `-EAGAIN`, `-ENOMEM` or `-E2BIG` cannot select that path. The
point-aware format works with either mode and does not enable the experiment.

EXEC keeps its input references through job cleanup and gives additional
references to the scheduler. Scheduler readiness proves signaling, not successful
completion. Input errors are checked before VM preparation, cache operations or
ring emission. EXEC publishes a self-contained fence that mirrors scheduler
completion, including error and timestamp, without retaining scheduler metadata.
Consumers need finished execution and CPU visibility, including across engines;
this output cannot be substituted with a scheduler's scheduled fence. Internal
scheduler fences retain `DRM_SCHED_FENCE_DONT_PIPELINE`. See
[external fence lifetime](fence-external-lifetime.md). Page tables and mapping
generations remain centrally owned by GPUVM.

Explicit inputs also need full completion when an imported binary syncobj holds
a direct scheduler finished fence. Core can elide same-entity dependencies, or replace a
same-scheduler finished dependency with its scheduled fence. This driver's
dispatch cannot use that optimization: it checks the original input status and
would reject an otherwise valid still-pending producer. Explicit and KERNEL
dependencies therefore share the completion wrapper helper described below.
Ordinary fences and existing timeline chains retain their original ordering
objects. Each direct scheduler finished input costs one fresh-context single-node chain;
the driver does not change producer flags or block admission waiting for it.
Wrapper/add failure returns before publication, and normal job cleanup releases
the complete original input snapshot independently of partial scheduler-owned
dependencies. This does not convert an explicitly supplied scheduled fence into
its finished sibling: the API waits the exact fence supplied by the producer.

A direct scheduled fence remains unwrapped. Normal dispatch waits the supplied
scheduled event (with same-entity FIFO scheduling handled by core), but core's
never-dispatched job cancellation has a stronger retirement rule: it recognizes
scheduled dependencies and takes the finished sibling before dropping the
scheduled reference. Wrapping scheduled in a chain would hide that identity and
allow cancellation to retire resources while the producer is still executing.
Keeping the original object preserves the upstream wait, including its RCU-safe
handling when the finished reference has already disappeared. This does not
promote scheduled to finished during normal submission, change producer flags,
or invent a bounded cancellation deadline. Existing opaque containers are not
unwrapped to reconstruct a hidden scheduled/finished relationship.

EXEC also retains the exact `DMA_RESV_USAGE_KERNEL` fences present in every
locked VM/BO reservation at admission. Scheduler same-context reduction is an
ordering optimization, so its remaining dependency vector is not an error
record. Two locked passes count and capture these references into one job-owned
array; there is no arbitrary native-sync input-count limit on this internal
snapshot. Known errors reject before output publication, allocation and partial
dependency-add failures unwind with the job, and errors appearing later are
checked before reset access, VM preparation, CPU cache operations or IB emission.
Direct scheduler finished fences enter the scheduler through a single-node chain with a
fresh context. This prevents both same-entity elision and scheduled-only
pipelining without changing another producer's flags; the retained original
provides error status even though a chain does not copy payload errors. Ordinary
fences keep their existing scheduler ordering path. Chain allocation failure is
an admission error, and core chain ownership handles the wrapper and payload
references even if adding the dependency fails.
Pending peers do not hide a known error during that final check. The scheduler
still controls when a job becomes runnable; this does not introduce early
cancellation of a job blocked on another dependency.

The snapshot survives reservation replacement and scheduler pruning, including
duplicate fences from distinct BO reservations. Job teardown releases each
captured reference and its storage, independently of scheduler-owned references.
This checks each captured fence's own reported status; it does not invent child
error propagation for opaque fence containers or reconstruct fences already
removed from a reservation before capture. READ/WRITE/BOOKKEEP user fences do not
become implicit dependencies. The check does not establish foreign DMA retirement,
memory coherence, reset recovery or a bounded dependency wait.

## Verification

Host checks execute the production sync capture/publication, bind worker and EXEC
routing functions with modeled kernel interfaces:

```sh
python3 tests/verify-sync-inputs-v2.py
python3 tests/verify-sync-wait-v2.py
python3 tests/verify-sync-native-v2.py
python3 tests/verify-vm-bind-v2.py
python3 tests/verify-vm-bind-async-v2.py
python3 tests/verify-vm-bind-dependencies-v2.py
python3 tests/verify-exec-routing-v2.py
python3 tests/verify-exec-kernel-deps-v2.py --kernel-source /path/to/linux
python3 tests/verify-job-resources-v2.py
python3 tests/verify-job-submit-v2.py
python3 tests/verify-sync-timeline-runner.py
```

They cover fixed count bounds, mixed formats, 64-bit point preservation,
reference/chain allocation failures, source replacement, duplicate/aliased output
rejection, publication without allocation, retained completion lifetime, and
successful chain wrappers containing failed payloads. The legacy publication
fixtures use an explicitly named adapter; the native helper fixture separately
executes the real publisher, including its legacy branch. These modeled DRM
interfaces do not establish core chain behavior or hardware execution.

Legacy capture additionally covers 1..16 duplicate chain inputs, already-failed
and late-failing selected payloads, successful and pending chain wrappers, source
syncobj replacement, nested payloads and partial lookup cleanup. A retained chain
keeps its payload alive after the source drops its reference; cleanup releases
each owned chain reference exactly once, without separately releasing its borrowed
payload. The pthread wait fixture also captures legacy handles through the actual
helper before testing a late payload failure behind pending peers and successful
payload completion that must still await the full chain. Core chain traversal and
ownership are modeled; this is not kernel or GPU execution evidence.

The input-wait fixture executes the actual helper with real pthread wait/wake
interleavings and modeled task/fence primitives. It covers binary and selected
payload errors behind pending peers, up to 4096 paired inputs and 8192 callbacks, duplicate fences,
registration and poll-to-sleep races, interruption and callback removal. The
actual async-to-sync UNMAP fallback fixture additionally checks that late errors
preserve mappings and old outputs, release admission/owner storage, and leave
the VM usable. Neither fixture establishes hardware progress or real reclaim.

The async worker fixture also exercises late errors from all four source classes
behind pending peers, 2/17/4096 explicit inputs, exact output/descendant errors,
old-EXEC callback allocation failure and reserved-slot reuse. The dependency
fixture executes actual registration/removal with pthread fence locks, including
a callback held in flight while another thread disarms it, all registration
positions, duplicate fences and success only after every ordering source. These
are host models, not real kernel workqueue scheduling or hardware acceptance.

The EXEC kernel-dependency fixture runs capture, status, actual engine dispatch
and snapshot cleanup with modeled reservation locks and scheduler pruning. It
covers empty and 1/17/4096/4097-element sets, usage filtering, reservation
replacement, duplicate references from distinct reservations, late errors from
older same-context operations completed in context order, partial snapshot/add
failures, and independent completion wrappers for scheduler fences. The resource
fixture also checks that the actual job teardown invokes snapshot cleanup.
These do not replace real core callback, ioctl, workqueue or GPU execution tests.

The same dependency fixture executes the actual explicit-input loop from the
EXEC ioctl and Linux's `drm_sched_entity_add_dependency_cb()` decision, with
modeled callback registration and fence state. It covers same/different entities
and schedulers, producer flags, scheduled-before-finished progress, success and
five errors on all three dispatch engines, 0/1/16/17/4096 inputs, duplicate
references, ordinary/timeline fences without redundant wrapping, and each
wrapper/add failure. It does not run the complete ioctl, core callback delivery,
or the kernel scheduler; synthetic imported scheduler fences establish this
admission contract, not an observed cross-driver hardware failure.

The fixture also executes Linux's killed-job worker and dependency callback with
modeled xarray, work delivery, fence references and completion signaling. Explicit
and KERNEL scheduled inputs must hold cancellation until the finished sibling,
even when scheduled is already signaled. It covers pending/success/error/expired
finished references, ordinary and wrapped finished inputs, duplicated scheduled
inputs mixed with failed and pending peers, and scheduler-add failure. Normal
submission keeps exact scheduled ordering without allocating a chain. These
checks do not execute entity kill/close concurrently or prove hardware retirement.

`tools/loonggpu-sync-timeline.c` reuses the known LG200 XDMA packet and bounded
software producer from the binary async runner. Its fixed hardware cases are:

- `timeline-admission`: malformed/missing points and outputs on bind and EXEC,
  preserving the seeded output point without hardware work.
- `timeline-copy` (**async_bind=1 only**): MAP and dependent EXEC both return
  before the first producer point completes; all four outputs stay pending for
  150 ms with unchanged BOs. Reset the captured source syncobj, release MAP,
  then let an independent queue consume that completed point while the newer
  EXEC remains gated by a second producer. Release EXEC and verify copy/UNMAP.
- `timeline-late-error` (**async_bind=1 only**): publish MAP and dependent EXEC
  behind a pending point, verify all four outputs pending and unchanged BOs,
  then fail the producer. Binary MAP and EXEC completions must report `-ENOENT`
  without copying data. This exercises post-publication failure and withdrawal.
- `timeline-exec-error`: completed MAP followed by a copy whose timeline input
  fails; unchanged BO data and the binary completion establish error propagation.
- `timeline-sync-copy`: MAP/copy/UNMAP through native points, with host waits at
  the observation boundaries; suitable for the default synchronous bind path.

The runner compares entire BOs, uses output sync-file status and point queries,
checks completion after VM destruction and reallocates all client VMIDs.
`tools/verify-sync-timeline.py` independently reconstructs the data. Transfers
used for producer setup and exporting test observations are not part of the
native bind/EXEC submit path. Results, module identity and failures belong in the
workspace WORKLOG and sealed campaign artifacts. These cases do not establish
UNMAP resource-pressure guarantees, arbitrary sharing/reset/unplug safety or
LG210 execution.

The older `tools/loonggpu-sync-admission.c` runner remains available for the
binary empty/error/output and late-error cases; it uses zero IBs and preserves
an old pending output on admission rejection. Run either runner only under a
bounded supervisor with kernel-log capture and case quarantine.

The current timeline oracle requires the MAP/EXEC pending marker before producer
release, and checks the binary MAP result separately. Earlier artifacts that
released explicit inputs before MAP do not satisfy these checks. Building the
runner or checking synthetic oracle fixtures is not hardware acceptance.
