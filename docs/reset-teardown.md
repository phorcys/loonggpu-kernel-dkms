# Recovery work must end before its scheduler and rings

Reset recovery and system resume share a liveness gate for the mandatory GPIPE
and every ready optional ring (CPIPE/BPIPE/XDMA). A successful hardware rebuild
alone does not make all queues usable: the existing bounded NOP/read-pointer
probe must pass for each enabled ring before GPUVM's shared completion is reset
and scheduler dispatch is restored. Disabled optional rings are not probed;
an unready mandatory GPIPE fails the gate. The reset writer covers all probes.

A failed reset probe returns `-ENODEV`, closes MMU retry admission, keeps the
shared GPUVM update fence and generation state, and leaves submission WEDGED.
The scheduler is restarted only to reject pending jobs through that access
gate. Per-client failed-use fences remain failed even after successful rebuild.
The same helper keeps system resume and timeout/IRQ recovery from diverging.
Its result establishes command consumption only; it does not establish native
engine/cache/DMA retirement, and it does not enable a new queue class.

The reset fixture executes both production callers and enumerates all eight
optional-ring subsets against healthy and each failing-ring result, including
disabled-ring controls and unready GPIPE. It checks asynchronous recovery,
writer exclusion, scheduler rejection and GPUVM ownership. NOP execution and
hardware rebuild are modeled; real reset and per-engine recovery require
hardware validation.

Faults reported after a timeout or IRQ worker claims PREPARING invalidate that
recovery. A spinlock-protected latch covers scheduler stop, rebuild, probes and
scheduler restart. Notifications while SCHEDULED coalesce before rebuilding;
notifications while WEDGED do not start another recovery. A fault seen before
restart selects its error path; a fault during restart is checked again at the
final state commit. Both leave WEDGED, close MMU retry admission before releasing
the access writer, retain the shared GPUVM completion/generations, and return
`-EIO` unless a hardware/probe error already supplies the cause. There is no
automatic retry loop against a device that faults during recovery.

An expired native MQ dispatch requests recovery from the dispatch worker.
The recovery owner joins this worker before rebuilding the hardware, so an
expiry reported during that join belongs to the old dispatch. The worker
keeps polling for the ring drain budget. It can complete the job through its
original tail, sequence and dispatch receipt in the same hardware generation.
If completion is still missing, the worker returns `-ETIMEDOUT` and retains
the failed VM's ownership. Hardware fault notifications still set the fault
latch during PREPARING.

When switching native queues between GPUVMs, withdrawal requires completion
of the previous dispatch. If the UNMAP doorbell was acknowledged but its HIQ
writeback timed out, the driver appends a single WB64 with a fresh sequence
while holding the control lock. Its receipt confirms that the same HIQ
consumed the earlier UNMAP. An uncertain doorbell or a failed confirmation
retains the owner, bans the affected VM and requests recovery before further
native queue operations.

The owner keeps PREPARING until `drm_sched_start()` returns. That function can
run fence callbacks and is called without the reset spinlock. Publishing IDLE
earlier would allow the next recovery's stop to be undone by this owner's
start. The final spinlocked decision publishes IDLE only if no fault was
latched. GPUVM cleanup then runs under the still-held access writer; it takes
its own mutex and drops the shared fence outside the reset spinlock. A fault
after this decision queues a new recovery, whose writer cannot enter until
cleanup finishes. The previous owner performs no further scheduler operation
or state publication, so it cannot erase the new owner.

A fault inside scheduler restart can arrive after its errno argument was
chosen. Forced parent errors and detached-parent cancellation remain errors;
queued dispatch cannot pass the access writer and subsequently sees WEDGED.
PM continues to use its separate deferred-fault path while submission is not
ACTIVE. Final resume now checks that deferred fault and publishes ACTIVE plus
scheduler restart under the same spinlock. A fault already pending at this
handoff leaves QUIESCED, returns `-EIO`, and takes the existing hardware-stop /
WEDGED failure path without clearing shared GPUVM state. Suspend rollback still
hands its deferred fault to the reset worker.

After a successful resume handoff, GPUVM cleanup runs with the access writer
still held, outside the spinlock. Dispatch readers and a new reset writer cannot
observe partially cleared state. A fault arriving after publication owns a new
reset, which the prior resume must not erase. The host fixture checks both sides
of this PM handoff, exact shared fence references/generations, blocked dispatch,
and the subsequent recovery. This ordering is not a proof of DMA retirement.

The production-source fixture injects repeated faults at nine pre-commit sites
for both synchronous and asynchronous recovery, checks post-commit queueing and
the next recovery, preserves the original rebuild errno, and runs a concurrent
fault producer against a paused worker. Scheduler/workqueue/hardware services
are modeled; these results do not establish real IRQ or GPU recovery behavior.

IRQ/fault handling and the native MQ watchdog queue the driver's reset
work. The scheduler timeout worker calls recovery synchronously. Both paths can
finish by restarting scheduler work. Removal must exclude both before freeing
the runqueues and hardware backing they can access.

The reset managed action uses `disable_work_sync()`, not cancellation alone.
IRQ and scheduler teardown occur later, so producers can still attempt a queue
after this action returns. Permanent work disable rejects those attempts and
waits for an executing callback to return. No reset/access lock is held over
the drain; a running recovery needs those locks. The work is never reenabled
within this device's lifetime. A new probe allocates a new reset object.

Scheduler teardown first uses `disable_delayed_work_sync()` on every ring
scheduler's `work_tdr`, before detaching any entity or freeing any runqueue.
It then detaches registered entities and finalizes schedulers in reverse order. Linux 7.2.2 core
fini stops submission and frees runqueues before its own TDR cancellation. A
callback still executing the driver's recovery could otherwise call
`drm_sched_start()` and restart submission after the runqueues were freed.
Disabling TDR first also prevents newly completed or dispatched work from
rearming it during teardown. The earlier reset action has already drained the
separate asynchronous recovery path. Scheduler/IRQ resources remain valid
through both drains, including failed-probe managed-action unwinding.

This follows the permanent reset-work disable used by Panthor device cleanup,
while accounting for this driver's synchronous TDR path. Xe also explicitly
cancels scheduler timeout work in queue teardown; its GuC ownership model is
different. The workqueue disable APIs provide cancel-and-drain plus rejection
of future queue attempts; ordinary cancel alone provides no such rejection.

The actual reset coordinator fixture covers idle, queued and running recovery
at finalization and a late queue attempt after successful recovery returns to
IDLE. The actual queue lifecycle fixture holds a modeled timeout callback while
fini waits and checks that runqueue cleanup follows its exit. These pthread
models check driver ordering with modeled workqueue guarantees, not Linux
workqueue internals or real GPU hangs. Compiled negatives restore cancellation
alone and omit the early TDR drain; both must fail at runtime.

Neither change proves DMA retirement. Failed hardware stop still needs a
resource-retention and recovery protocol; forced error fences are not proof of
quiescence. In particular, `hw_up == false`, CP RUN-bit writes and an unbind
command timeout cannot authorize freeing memory still reachable by hardware.
Finite hardware regression and untested failure paths are recorded in WORKLOG.

## VMID ownership and hardware installation epochs

Returning one client's VMID does not invalidate the device hardware epoch.
Destroy and close first ban that VM and retire its consumers; failed or pending
consumers retain its owner entry and allocation. New VMs start with
`vmid_programmed == -1`, so reuse of the same numeric ID requires installing the
new root. Queued jobs still reference the banned old VM. Owner-table removal is
conditional on object identity under `vmid_lock`.

Incrementing the global epoch on release could overlap another VM's maintenance
wait: successful completion would then return `-EAGAIN` as though hardware had
been reset. Only `loonggpu_vm_invalidate_hw()` advances that epoch, before actual
hardware stop/rebuild/reset. GART table mutations retain their separate version
and invalidation contract.

The VM-use fixture executes actual registration, destroy/close, unregistration
and maintenance functions. Deterministic wait hooks cover release of each other
client ID during client and identity maintenance. Reuse covers every client ID,
new root installation, failed staging, stale owner exclusion, later hardware
epoch invalidation and retained owners after failed/unfinished use. VM creation,
BO teardown, MMIO and locking are modeled; this does not establish simultaneous
ioctl scheduling, native-engine/TLB drain or attribution of delayed IH faults
after numeric VMID reuse.

## Mapping withdrawal before VM ownership release

VM_DESTROY and file close treat page-table withdrawal as fallible. They ban
new dispatch, drain bind work and retire existing use/tickets before calling
`loonggpu_vm_unmap_all()`. Bind drain drives yielding journal withdrawal through
its fixed deadline, releasing runtime locks between steps. A signaled request
still retained in the FIFO reports failed relock rather than successful drain.
Only then is redundant delayed work cancelled. The queued EXEC scheduler may
retain external dependencies after file close; the driver must neither signal
those producers nor free their retained resources to force cancellation.
Empty, non-quarantined VMs need no hardware access.
A populated VM first obtains unarmed maintenance-fence storage using the same
required-allocation helper as synchronous pure UNMAP: consume a per-VM raw
reserve, otherwise try ordinary allocation, and finally allocate one object
with `GFP_KERNEL | __GFP_NOFAIL`. Its compile-time size is limited to PAGE_SIZE.
This preparation occurs outside reset/VM/BO locks. Explicit destroy holds its
per-VM admission mutex with the file collection lock released. File cleanup
holds its per-file cleanup mutex and per-VM admission mutex. Orphan reaping
also holds per-VM admission, with the device collection lock released. Required
allocation can block indefinitely under pressure, so this is not a bounded-close
or reclaim guarantee. Empty VMs allocate nothing.
The populated VM then acquires reset access before its writer and any BO/PT lock.
The first pass clears every PTE/GART interval while retaining all GPUVA nodes,
BO associations and pins. Only successful retirement maintenance permits the
second pass to unlink and unpin. BO reservations are held one at a time, with
no VM reservation nesting and none held during the final maintenance wait.

Pre-arm failures return unarmed storage to the reserve (or free surplus); arming
clears the caller's pointer and transfers the storage to independent dma-fence
ownership, including when completion fails. An armed fence never returns to the
reserve and can outlive VM destruction. MAP/REPLACE cannot borrow this reserve
or use the required-allocation fallback. Ordinary raw-fence allocation failure
alone no longer forces final withdrawal into retained ownership.

Reset-access, PTE-clear, maintenance timeout and fence errors leave
all mapping ownership intact. Some PTEs may already be zero, so the VM stays
banned; this is not rollback to a usable address space. Explicit destroy keeps
its IDR reference and VMID, returning the error. Its final withdrawal and IDR
removal are serialized by the per-VM bind admission mutex, with short file-IDR
locks for identity checking and removal. Workers and reset never acquire that
admission mutex. A retry is possible only if the existing retirement
rules permit it. Failed/unfinished hardware fences are not cleared by retry.
File close cannot report rejection to its caller, so it transfers the same
ownership into the retained-VM/device protocol. A subsequent guarded VM_CREATE
rechecks these orphans before allocating a VMID or identity GART slice. Under
`file_lock`, it takes a stable reference from the VMID registry, then drops
that collection lock. It trylocks per-VM admission, skipping an owner already
being reaped or stopped, and rechecks retained state: a competing reaper may
have removed that object and reused its numeric VMID after lookup. It skips
live or unbanned VMs, outstanding bind/EXEC/mapping completions, rollback quarantine,
pending or failed per-engine use, and outstanding ticket callbacks. It does not
wait for an external producer just to obtain new VM capacity. Eligible VMs drain
the embedded bind-work tail, pass the normal idle check and complete final
mapping withdrawal before the registry/VMID/retained owner is released. One
ineligible VM does not stop the scan of other independent owners.

Final registry removal, VMID release and retained accounting occur under a
short `file_lock` section. The retained reference is then dropped, per-VM
admission is unlocked, and the stable lookup reference is put last. A read-only
diagnostic holding `file_lock` still owns a temporary reference backed by the
retained owner; it cannot become the final VM/TTM destructor. Withdrawal may
run concurrently with diagnostic sections protected by the VM/pin/PT locks.

After the last orphan retires, a short serialized accounting step removes the PCI
reprobe exclusion and drops exactly one retained DRM/module reference pair.
For a VM_CREATE caller, the live file independently pins both until the ioctl
returns. The delayed worker instead relies on PCI binding ownership and the
removal drain described below. Both enter DRM's unplug SRCU gate. Retained
publication and final pin accounting serialize on `file_lock`. A new orphan can
acquire a fresh reference pair after an earlier pair was released. No allocation is added to orphan scanning itself;
normal withdrawal retains its required-fence allocation and maintenance waits.

Orphan publication also queues a device-owned delayed worker, which retries
normal retirement at one-second intervals while retained ownership remains.
This permits progress after the last file closes, without a subsequent VM_CREATE.
The worker uses a separate `WQ_UNBOUND | WQ_MEM_RECLAIM` queue with one active
worker: retirement can drain bind work, so it must not share that queue's worker
capacity. Queue and managed-action allocation failures unwind before publication.
The delay is a retry interval, not a bound on withdrawal or required allocation.

Removal permanently disables and synchronously drains the delayed work before
file cleanup and scheduler/maintenance teardown, holding no file/reset/VM lock.
A close during removal may retain ownership but cannot queue the disabled work.
The explicit drain also covers the callback tail after its SRCU exit. The PCI
binding's DRM ownership remains live through that drain; module exit unregisters
the PCI driver and waits for removal, so dropping the last retention module pin
inside the worker cannot free its executing code. The early registered drmm
action destroys the queue on final device release or failed probe; no queued
worker exists before device publication. Requeue races with a new orphan keep
the new retry and reference pair, even if the preceding owner just retired.

Pending use, failed hardware fences, rollback quarantine, or failed withdrawal
remain owned. Retrying does not clear an error or perform reset recovery.
Unplug rejects new worker entry and stops retries. Native DMA/TLB strength and
reset/unplug recovery remain unproven; an unrecoverable owner may require reboot.
The file-lifetime fixture executes worker/queue lifecycle with modeled workqueue
and retirement services, including pthread races at retirement, SRCU exit and
concurrent close; it does not execute Linux reclaim, module unloading or a GPU.

The GPUVA/BO fixture executes actual two-pass teardown over multiple BOs and
mappings, injecting reset access, each clear position and maintenance failure;
it checks intact ownership and successful maintenance before the first unlink.
A reserve/allocator matrix covers absent, empty and populated reserves with and
without ordinary OOM, raw return on reset/first-middle-last clear/pre-arm errors,
and independent storage on successful or failed arm/completion. NOFAIL allocation
asserts the reset/VM/BO locks are absent. The actual fence lifetime fixture checks
both reserve-backed and NOFAIL-backed fences across VM disposal and delayed RCU
release. Allocator eventual success and maintenance completion remain modeled.
The VM-use fixture executes actual destroy/close errno and IDR/VMID ownership
paths, alongside the existing actual maintenance failure cases. The two fixtures
model each other's service boundaries; they are not a combined kernel execution,
real reset/close concurrency or proof of native TLB/DMA drain.
The retained-VM fixture executes the production reaper and close paths across
all four engine slots, pending/error/quarantine and cleanup failures, mixed
eligible/ineligible owners and later normal completion. The device fixture uses
pthread schedules for two reapers, close publication and unplug against an
admitted reaper, checking reference pairs and reprobe exclusion. Its VM reaper
service is modeled separately. The creation fixture verifies reclaimed capacity
is used before either VMID or identity-slice allocation; it models the device
reclamation service. These tests are not a complete kernel/GPU integration run.

## Submission ticket callback handoff

Destroy/close exclude new hardware submissions and wait for their VM's tickets.
A zero atomic count alone is insufficient: the last callback decrements under
`tickets_lock`, then still accesses the lock inside the VM when releasing it.
Every wait path that can report zero, including the deadline path, must acquire
and release that same lock before allowing VM storage to be released. The normal
scan snapshots the count, list and retained fence together under the lock. Fence
waiting and timeout sleeps remain outside it.

After unlocking, the callback touches only its independently allocated ticket
and its retained fence; it must not access the VM again. A waiter need not wait
for that independent tail. Nonzero timeout results retain tickets, references
and VM backing under the existing close/destroy contract. This handoff orders
CPU access to VM storage, not hardware DMA retirement.

`verify-vm-ticket-drain-v2.py` executes production registration, callback and wait
functions with real pthreads and modeled spinlock/fence delivery. Controlled
interleavings pause the callback between its final decrement and unlock at both
the initial and deadline observations; wait must not return zero early. It also
covers independent callback-tail lifetime, duplicate and independent tickets,
timeout retention, allocation failure and completion during callback registration.
Real IRQ/spinlock scheduling, full ioctl concurrency and GPU retirement remain
outside this fixture's evidence.

## Stop errors are persistent device state

`hw_up` only admits runtime hardware access. Clearing it before teardown does
not prove the teardown succeeded. The hardware lifecycle owner now records the
first failed ring/MMU/CP stop in `hw_stop_error`. A first shutdown still attempts
all stages. Repeated fini returns that saved error without reissuing commands
through a possibly stopped controller; init and reset reject before touching
hardware or changing GPUVM generations. Duplicate init of running hardware
returns EBUSY. The owner serializes these fields through probe/remove or the
reset/PM writer; no new per-engine address-space state is introduced.

Initialization unwinding records stop failures separately from the original
initialization errno. Thus probe/resume sees the primary failure, while the
later managed hardware action also sees any failed cleanup. A failed init whose
cleanup succeeds remains retryable. Ordinary successful sleep/rebuild and
idempotent fini are unchanged. There is deliberately no in-lifetime clearing
operation: none of the currently supported hardware commands establishes that
an uncertain stop has been repaired.

The IH/hardware actual-source host fixture crosses five failed-init stages with
all combinations of four ring, MMU and CP shutdown errors. It separately crosses
all shutdown errors through reset, then repeats fini/init/reset after removing
the injected errors. Rejection must retain the exact first errno, perform no
additional stop/load operations and leave the GPUVM generation unchanged. Host
backing cleanup in this fixture is not a DMA-retirement model.

This is comparable to Xe's persistent wedged admission state, not to its FLR or
rebind recovery procedure. Vendor BPIPE hw_fini is empty; XDMA is_idle and
wait_for_idle return literal success. BPIPE's CP DONE check does not establish
native-engine/cache drain. None justifies a new hardware idle predicate.

UNRESOLVED: this state is not a reference or a retention protocol. Explicit
remove still needs to preserve reachable IH/ring/GART/client backing, the
containing device/module and required software resources before final references
are released. Probe unwind and reprobe exclusion must also be covered. A fresh
device's zero-initialized error field does not prove the old hardware stopped;
rebind cannot be advertised as recovery on this evidence. No hardware stop
failure is injected during the normal-load regression.

## Administrator-triggered recovery

The device's `loonggpu/recover` debugfs file is write-only (0200) and additionally
requires `CAP_SYS_ADMIN`. Writing a true boolean requests one synchronous
recovery through the existing `reset_begin` / `reset_recover` path, using
`-ECANCELED` for hardware parents interrupted by that request. Empty writes do
nothing; false or invalid input is rejected. A device already claimed by reset,
parked for PM, or wedged returns `-EBUSY`; unplug returns `-ENODEV`. Recovery
errors are returned unchanged. This is a diagnostic interface, not a stable
userspace ABI or an alternative hardware reset mechanism.

The callback holds the DRM unplug guard through completion and deliberately
holds no reset reader. Recovery stops dispatch before obtaining its access
writer. Removal waits for this operation through the DRM guard; debugfs removal
also drains file operations. Opening the file alone does not trigger recovery.
There is no automatic retry and no attempt to recover a WEDGED device through
this interface.

`verify-debugfs-access-v2.py` executes the real callback with modeled permission,
parsing, DRM lifetime and reset services. It covers authorization, empty/false/
invalid input, unplug, failed ownership, success and exact error propagation;
it also asserts that recovery never enters while holding the reset reader.
Existing reset state-machine fixtures cover the underlying owner protocol.

Finite LG200 hardware evidence is in `tmp/nvk-reset-hw-20261116/`: an idle reset
followed by a known XDMA copy, then a reset retaining a fully retired client VM.
The second case keeps BOs and addresses, clears only the old destination before
reset, compares all storage before/after, and resubmits the same exact copy.
The same page-directory identity survives while its hardware installation
advances to the new device epoch. This does not establish recovery of outstanding
DMA, a hung engine, concurrent fault IRQs, pending dependency jobs, or CPIPE.


## Preserve the interruption reason across scheduler restart

Stopping the DRM scheduler removes callbacks from unfinished hardware parents
and drops those parent references from its pending jobs. Force-completing the
ring fences afterward is still required, but those detached jobs no longer see
the parent error. Passing zero to `drm_sched_start()` gives them its default
`-ECANCELED`, even when a timeout caused recovery. Reconstruction success must
not be used as the pending-job completion status.

The reset coordinator now passes the same causal error to ring completion and
scheduler restart: timeout uses `-ETIMEDOUT`, an administrator request uses
`-ECANCELED`, and asynchronous device failure uses `-ENODEV`. Reconstruction or
probe failure is independently returned by recovery and wedges future dispatch.
It does not overwrite the cause of already interrupted work. Queued jobs which
never reached the scheduler pending list remain subject to the existing access
gate when dispatched; a successful reset does not cancel them merely because
restart carries an error for the interrupted pending list.

The actual coordinator fixture covers these three causes across healthy reset,
failed reconstruction and failed ring probes, alongside the existing late-fault
handoff cases. The former zero argument, unconditional cancellation and
unconditional device-loss mutations are rejected at runtime. Scheduler service
and hardware remain modeled there. A finite LG200 reproduction stages a known
XDMA copy with `stall_kick` enabled, so no IB frame is published; the scheduler
really times out and rebuilds hardware. This checks software error delivery and
recovery of that unpublished work, not recovery or retirement of hung DMA.


## Retained VM delayed-worker integration evidence

`tmp/nvk-retained-reaper-hw/` exercises the bound-device reaper with real DRM,
GPUVM, TTM, dma-buf and workqueue lifetimes. A completed fixed XDMA copy leaves
three mapped BOs. An isolated root-only `retirement_hold` parameter makes final
withdrawal for VMID1 return EAGAIN before any PTE edit. Closing the original
file transfers ownership; its GEM VMAs have already been removed, leaving only
independent dma-buf observations. After 1250 ms, both the initial retention and
a background retry are present in the kernel log, with the same banned VM/root,
three pins and correct installed mappings. No new DRM ioctl triggers that retry.

Clearing the hold permits the worker to withdraw and release the orphan. The
runner waits for registry removal through read-only PT observations before any
new VM_CREATE. Separate cases keep an independent VMID2 mapped after its copy completes or perform a
healthy reset before release. In all cases, old backing stays intact and a new
VMID1 owner copies correctly. The three cases provide 75 complete 32KiB images;
normal unload/reload and a final production managed copy also pass. Observed
retry times are measurements, not allocator/retirement latency guarantees.
The diagnostic changes no fence error, PT content or reset/stop protocol and is
absent from production. This closes the finite autonomous-retry integration gap,
not real reclaim, concurrent removal, failed-DMA/reset/unplug recovery or general
native DMA/TLB retirement validation.

## Native-engine retirement evidence boundary

The historical 5ms VM-close and BO-release delays are now **off by default**
(`vm_close_delay_ms = 0`, `bo_destroy_wait_ms = 0`); the parameters remain so the
historical behaviour can be reproduced. Earlier comments asserted a measured
1–4ms lag of native pipeline writes behind the CP fence and said no BO
reservation fences existed. Those claims are not current evidence: managed jobs
retain BOs and publish reservation fences, and the later texture investigation
explicitly failed to attribute its corruption to BO release ordering. A fixed
delay neither proves DMA drain nor retires an errored hardware fence, so the
default path now relies only on the fences it already waited for. The
native-engine retirement contract (does a CP fence cover the pipe's last write)
remains **UNRESOLVED**; it is the open question behind KC-006/023.

With the defaults at zero the machine's hardware probes still pass: ten Vulkan
probes (device, triangle, MRT, dynamic rendering, depth+blend, textured, query,
WSI, cache) and both Gallium probes (render + texture smoke), after an
unload/reload of the module built from this tree.

The checked vendor paths do not supply a missing failed-engine stop contract.
`loonggpu/loonggpu_xdma.c` marks the ring unready when stopping, while its idle
callbacks return success without an independent native DMA observation; pipeline
sync polls a previous fence. BPIPE finalization and command-port-done polling
likewise do not establish general native-engine retirement after failure. The
GPIPE fence sequence agrees with the admitted v2 sequence, but this equivalence
is not a new drain guarantee. GSYNC/BSYNC symbol names alone cannot justify an
invented packet. Firmware reload, clearing PCI bus mastering, arbitrary sleeps,
and a completed error fence must not be substituted for that missing protocol.

These unresolved native/foreign DMA and failed-reset/unplug contracts remain
separate from successful normal-copy, temporary-retention and frontend queue
integration tests. The latter can proceed with established zero-IB completion
frames without claiming to close the hardware-stop gap.


## Independent ring credits and device-wide recovery

Each physical ring has its own DRM scheduler and one execution credit. Queue
creation selects the scheduler by the resolved physical ring, not the UAPI
queue class. GFX and the compatibility COMPUTE class therefore still share
GPIPE. This does not implement firmware CPIPE/MQD queues or advertise native
compute support. GPUVM continues to own every page table, VMID and installation
epoch; no such state is duplicated in scheduler objects.

Initialization tracks the successful scheduler prefix. A later initialization
failure finalizes only that prefix, in reverse order, then releases bind and
CPU-sync workqueues. Reset still reconstructs the whole device, so it stops and
restarts every initialized scheduler, carrying the same causal error. PM parks
and unparks all of them. Partial probe cleanup uses the same initialized count.

The execution preparation queue also owns deferred final dispatch. Preparation
is not a reservation: a maintenance change before `run_job()` must still be
revalidated. That callback takes one step and returns a prepaid completion while
the worker finishes maintenance and emission. Stop/park drains this queue before
the access writer or hardware teardown; cancellation joins the producer before
force-completing hardware fences. Cleanup joins it before cancelling fallback
and releasing owners. Its completion retains scheduler credit, so this does not
establish same-ring bypass, failed-DMA retirement or a full PM validation.

Core removes a timed-out job from the pending list before calling timedout_job.
A competing TDR that loses the reset claim must finish core's NO_HANG reinsertion
before the owner walks the list. Stop-all therefore disables and synchronously
drains every other TDR before stopping any scheduler. For its own TDR, it uses
non-waiting disable to prevent rearming without joining itself. Only the job's
own scheduler receives the bad-job pointer. Start-all balances each disable
before restarting that scheduler. The access writer remains held and PREPARING
remains claimed throughout restart; run_job cannot see partial reconstruction.
This also covers a reset requested from debugfs or the asynchronous fault worker,
where every TDR must be joined. A mutex only inside timedout_job would not cover
the subsequent core reinsertion.

`verify-sched-rings-v2.py` compiles the actual lifecycle/fanout functions with
core-service shims. It covers all initialization failure positions, all prefixes
and bad-job owners, paired TDR disable/enable, per-ring error delivery and the
all-TDR-before-any-fini ordering. Queue routing and threaded detach/TDR teardown
remain covered by their existing fixtures. These host checks model workqueue
service guarantees; they do not inject simultaneous real engine hangs.

The LG200 hardware comparison in `tmp/nvk-per-ring-scheduler/` holds CPU
completion after a successful hardware parent, with a three-second fallback.
The shared-scheduler baseline blocks the independent other-ring copy for 500ms;
the per-ring candidate completes it while the first credit remains occupied,
in both directions. Complete backing checks cover 126 32KiB images. The
production module has no hold parameter. Its default/async cross-engine alias,
caller-release and VA-reuse regressions, input-gated MAP success/error across
healthy reset, and RTC deep sleep with post-resume copies also pass. This
establishes finite healthy scheduling/lifecycle behavior, not simultaneous
real TDR injection, active-DMA reset or failed native/foreign DMA drain.

## Retirement waits without the page-table lock

VM destroy, file close and retained-VM reaping keep a VM reference while waiting
for its emitted users. `loonggpu_vm_wait_idle()` now takes `pt_lock` only to
check failed rollback state and snapshot an owned pending hardware fence through
GPUVM. It waits outside that lock, then rescans every engine, including GPIPE
maintenance. A single two-second deadline covers all snapshots. Wait slices are
at most 20 ms so a late error on another engine or a newly quarantined journal
is observed without waiting for the initially selected engine to finish. These
are scheduling intervals, not a DMA-drain bound or a hard real-time guarantee.

Before releasing each snapshot reference, the waiter inspects its status. A
newer `last_use` slot therefore cannot hide an error on the exact older fence.
Success on one snapshot merely triggers another scan; it does not establish
that replacement users or another engine are idle. Snapshot replacement is
covered even though the ordinary destroy/close callers ban new dispatch before
entry. Reset remains allowed to change hardware epoch and report failure; this
wait does not clear errors or bypass quarantine.

A timeout or error still prevents withdrawal and freeing: destroy retains the
IDR owner for a possible safe retry, and file close transfers that owner to the
retained VMID entry. The historical post-success delay is unchanged and remains
separate from actual successful PTE withdrawal. Neither that delay nor releasing
PT during the wait establishes native/foreign failed-DMA safety.

The actual-production fixture reproduces the old PT-held wait and checks
completion, late other-engine error, error after slot replacement, a replacement
pending user, rollback failure, reset error, one deadline across engines/jiffies
wrap, and actual destroy/close owner retention. The concurrent-destroy fixture
now uses a genuinely pending fence rather than injecting an interleave into an
already-completed wait. Its deterministic fence clock decrements remaining
latency across slices. These are software interleaving/lifetime tests, not an
active-DMA reset experiment. Evidence is in `tmp/astra-r05-retire-wait/`.

The complete 97 host contracts, 922 source checks and eight compiled runtime
negative variants pass, and the native module/MODPOST build matches production
source. Candidate `ADC7CF7E0948B5F6B2F8836` passes seven finite normal hardware
controls: default/experimental async small-copy and two-process PRIME lifetime
cases, restored-default copy, and public Vulkan cross-submit on both memory
types. Full images/canaries total 9,043,968 bytes; 22 XDMA operations agree with
hardware writeback deltas. All client VMIDs are reclaimed, original parameters
are restored, and no new kernel/MMU/IH/DC error remains. No real late-error or
active-DMA reset was injected; those interleavings remain host evidence only.


## Temporary PM refusal during cancelled bind withdrawal

Banning a VM prevents new users; it does not mean temporarily quiesced hardware
will never resume. The async worker therefore retries `-EBUSY` after cancellation
for a fixed two-second access budget, without holding reset, VM, PT or reservation
locks. It retains the original observed input/hardware error across those retries.
Normal non-banned work keeps its existing PM-resume policy. `-ENODEV`, persistent
refusal past the deadline, or an already failed rollback takes the retention
path. Descendants of that failed withdrawal do not each start another budget.
The budget is neither a system-wide stop deadline nor evidence of DMA shutdown.

Deterministic actual-worker fixtures cover resume, persistent refusal, permanent
unavailability, already-yielding withdrawal, clock wrap and a replaced engine
slot whose exact older fence fails before close. Such schedules are host
interleaving evidence. Real sleep with pending MAP/EXEC/UNMAP checks the admitted
small-command resume and lifetime path, but freezing ordinarily prevents the
worker from executing throughout suspend; that test alone cannot prove that the
specific banned-worker `-EBUSY` branch executed on hardware.

## Host-only retained-VM observations

The administrator-only `loonggpu/retirement` debugfs file remains readable when
reset/PM admission rejects the hardware-bearing `state` and `pt` files. It uses
the DRM unplug guard and never reads MMIO, PTE contents or BO contents, calls a
fence operation, waits for work, or initiates recovery/reaping. Unplug still
returns `-ENODEV`; this is not a post-removal crash dump or a stable UAPI.

Only VMs retained after failed file close receive details. The existing
`file_lock` excludes retained publication and final registry removal, so each
diagnostic reference is released while the retained owner still exists. Including live VMs would
allow their last diagnostic put to run VM/TTM teardown, violating this read's
host-only scope. The registry spinlock protects lookup/reference acquisition;
formatting occurs after releasing it. All sleeping locks use trylock: a busy
registry, VM, pin list or PT section is explicitly unavailable, not empty.

Output contains current bind/ticket counts, logical/installed/PT generations,
rollback/update flags, root and installed/reserved/detached table ownership,
and mapping/update/per-ring fence observations. Fence state uses only the
already-published signaled bit and error, without invoking `signaled()` or
arming callbacks. A pending bit may be stale relative to hardware, and a
signaled fence, including success, is not an independent DMA-stop proof.
The original failed-close stage (`bind`, `use`, `tickets` or `unmap`) and
exact error are saved before retained publication under `file_lock`. Later
reaper refusal or fence completion does not overwrite that original cause;
the accompanying fence and generation sections describe current observations.

Each list walk is capped at 4096 entries; `truncated 1` means counts and bytes
are lower bounds. Pin bytes sum GEM sizes once per pin reference, including
aliases and journal-held mappings; they are not unique physical or exclusively
retained bytes. PT bytes are likewise ownership accounting, not residency or
system memory pressure. Counters and sections can change independently and do
not form a global atomic snapshot. No address or user buffer data is printed.

`verify-vm-retirement-dump-v2.py` executes the production dump with ownership,
lock and fence shims. It covers balanced references while a retained owner is
present, live-VM omission, every busy section, pending/success/error/absent
fences, alias accounting, exact/truncated list limits, and unchanged VM state.
`verify-debugfs-access-v2.py` covers privilege, unplug and reset/PM admission.
`verify-vm-use-v2.py` additionally checks all four close failure stages and
unchanged original causes after later reaper refusal. These tests do not
establish real failed-DMA retirement or real wedged-device
operation; the lifetime and device services are modeled.

## Per-file cleanup and unplug ownership

Open initializes one kref for the DRM file. Postclose takes that file's cleanup
mutex without holding the device collection lock. The registry entry stays
visible while queue entity detachment, bind draining, last-use/ticket waits and
page-table withdrawal run. Only after those operations finish is the entry
removed under the short collection lock. No allocation is needed on cleanup.

After unplug drains open/ioctl SRCU readers, removal stops the registered VMs'
bind work and then takes a temporary kref for the first file under file_lock.
It drops file_lock before joining that file's cleanup mutex and drops the kref
after cleanup. A concurrent postclose cannot free the wrapper or its mutex
while removal waits. Conversely, removing the entry before cleanup would let
removal miss an active close and release hardware prematurely. Late postclose
finds an empty registry link and drops only the file reference. Final kref
release destroys all three per-file mutexes, after no cleanup caller holds them.

File VM cleanup and the removal all-VM stop pass use the existing per-VM bind
admission mutex around draining/cancelling embedded work. The stop pass snapshots
referenced VMs under vmid_lock, bans all VMs, then serializes each drain without
a file collection lock. Async bind workers do not acquire this mutex.

Failed close publishes the device retention pin, original cause, retained bit
and leaked count under file_lock. It unlocks the per-VM admission mutex before
releasing file_lock: once publication is visible, normal reaping may drop the
transferred VM owner immediately. There is no close access to that VM afterward.
Pending/failed DMA backing, PTs and VMIDs retain their existing lifetime rules.

Actual file open/cleanup/remove/postclose code runs with pthread locks and kref
shims in the host fixture. A paused close permits another file to open and close;
both close/remove orders hold two references while contending and clean exactly
once. Existing unplug, retained-worker and late-close races remain covered.
The actual VM fixture checks all close failure stages and immediate normal
reaping at publication; the async-bind fixture checks per-VM serialization
through all seven stop/drain slots. These models do not establish hardware DMA
stop, real removal faults or memory-pressure fairness. Orphan reaping likewise
releases file_lock over withdrawal; the diagnostic fixture additionally runs
the actual reaper with pthread schedules for a paused withdrawal, a competing
reaper skipping that VM and retiring another, numeric VMID reuse after a delayed
lookup, a diagnostic holding its reference while final removal waits, and a
reader after removal but before the reaper puts its references. The file
fixture checks that close can publish another orphan while reaping is paused,
without releasing/reacquiring the device pin pair prematurely. Hardware
withdrawal and VM/TTM destruction remain controlled services in these tests.
