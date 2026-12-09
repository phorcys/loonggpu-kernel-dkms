# VM_BIND logical edits and PTE replay

GPUVM owns both the software VA tree and the hardware page tables. The
transaction separates logical edits from leaf PTE writes so a later operation's
mapping conflict does not require undoing earlier leaf writes. BPIPE and XDMA
consume this common VM; neither engine owns a page-table version or cache.

Each mapping stores the captured UAPI access intent separately from hardware
PTE attributes. MAP/REPLACE assigns the new intent; remap survivors inherit the
old mapping's intent, and rollback restores the original mapping object. Pending
async transactions retain their own captured intent, not a later userspace array.
IB admission requires EXEC on every mapping covering the submitted byte range,
including adjacent mappings and the final partial page. Holes, reserved ranges,
zero/overflowing ranges and missing EXEC are rejected before PTE snapshot
allocation or output publication. Mapping-presence queries do not require EXEC.

This is a software indirect-buffer admission rule, not hardware NX or command
validation. It does not inspect nested IB payloads or prove privileged-command
isolation. LOW_VA selects a smaller client VA range; the separate per_vmid=0
bring-up parameter selects the shared VMID0 identity model. Neither the EXEC
intent bit nor a client-window bounds check establishes isolation for arbitrary
commands or shader accesses.


## Lock order

Every path that takes more than one runtime lock follows one hierarchy: a lock
may only be taken downwards, and no wait may happen while holding a lock above
it.  The table is the order the code actually takes today; the notes after it
record where that order comes from, which edge is forbidden, and which pieces
are still open.  The audit baseline is HEAD `fea4d67`; the function names are
the stable reference.

| # | Lock | Scope | Where it is taken | Dropped before waiting |
|---|---|---|---|---|
| 1 | `vm->bind_admission_lock` | publishing one logical transaction and the final dispatch window | `loonggpu_vm_bind_admission_prepare()` (bind ioctl), `loonggpu_vm_lock_capture()` (EXEC capture), `mutex_trylock()` in `loonggpu_job_trylock_vm()` (EXEC dispatch) | released on dispatch contention and before an admission dependency wait |
| 2 | `adev->reset.access` reader | keeping reset/PM from changing hardware state | reset read access in bind, retirement and MMU retry, trylock in EXEC dispatch | yes: every maintenance/old-user wait ends the reader first |
| 3 | `vm->lock` | writer edits the GPUVA tree and installs PTEs; reader admits EXEC and walks the tree | writer: `loonggpu_vm_bind_request_run()`/`loonggpu_vm_bind_work()`; reader: `loonggpu_vm_lock_capture()`, `loonggpu_job_lock_vm()`, MMU fault worker, debugfs | yes: input waits and every install/retry step drop it |
| 4 | `drm_exec` ww ticket (VM `r_obj` resv first, then mapped-object resvs) | the reservation set one transaction touches | `loonggpu_vm_bind_lock()` (bind), `drm_gpuvm_exec_lock()` (`loonggpu_job_prepare_resvs()`, EXEC) | yes: `loonggpu_vm_bind_exec_fini()` / `drm_gpuvm_exec_unlock()` before any fence wait |
| 5 | `vm->pt_lock` | the page-table plan, the PTE words and the maintenance records | PTE helpers, `loonggpu_vm_prepare_update()`, the rebind path | yes on the install/retry paths; see the sync entry in "Open points" |
| 6 | `gart->update_lock` | programming the shared GART/VMID translation | `loonggpu_vm_prepare_update()` | yes: dropped across the completion wait |
| 7 | `adev->vmid_lock`, `adev->mmu_fault_lock` (spinlocks) | vmid/fault lookups and fault-queue admission only | bind teardown, MMU fault handler | n/a: no sleep and no nested runtime lock |

**The single direction.** The driver's own VM lock sits *above* the ww ticket:
`vm->lock` (3) -> `drm_exec` (4) -> `pt_lock` (5).  This is the same direction
Xe takes for VM_BIND (`down_write(&vm->lock)` at `xe/xe_vm.c:4250` with
`lockdep_assert_held_write(&vm->lock)` at the exec-lock site `xe/xe_vm.c:3558`).
What upstream calls "resv first" is the order *inside* the ticket:
`drm_gpuvm_exec_lock()` locks the VM's reservation object before the mapped
objects' reservations (`drm_gpuvm.c:1356-1390`), and this driver reuses exactly
that helper and the `drm_gpuvm_sm_*_exec_lock()` split/merge locking callbacks.
A total order with the ticket above `vm->lock` is rejected on purpose:

* The object set is *discovered* from the GPUVA tree.  The `sm_*_exec_lock`
  helpers run the split/merge traversal with lock-only callbacks while the
  writer is held, so the set cannot change between lock attempts.  A ticket
  acquired first would need a lock-free pre-pass and a revalidation loop, and
  every ww retry (`drm_exec_until_all_locked()` drops and reacquires all object
  locks) would have to drop and reacquire `vm->lock` too, allowing the tree to
  change in between.
* The ww ticket is task-owned, retried and finalized by the same task that
  published the logical edit.  Keeping it below the writer is what lets bind,
  EXEC capture and retirement share one serialization point without turning
  ww retries into VM-tree retries.

**The forbidden edge.** A BO reservation must never be held while
`vm->lock` is taken.  TTM's eviction path is the reason: it holds the BO
reservation and calls the driver's `->move` callback.  `loonggpu_bo_move()`
only binds/unbinds GART entries and copies memory
(`gpu/loonggpu_ttm.c`, `loonggpu_bo_move_inner()`); it never takes
`vm->lock` or `pt_lock`.  Because that edge does not exist, TTM's
reservation-first order and the bind path's VM-writer-first order cannot form
an ABBA cycle.  This is the load-bearing precondition of the whole table: any
future move/evict callback that needs to edit page tables has to express the
work as a deferred rebind under the VM lock (the K1 residency change does this
in EXEC admission), never by taking `vm->lock` from the callback.

**Which waits drop what.**

* Explicit input syncobjs are waited outside every runtime lock: the bind ioctl
  polls before admission and waits after dropping admission
  (`loonggpu_vm_bind_request_run()`), the async worker arms fence callbacks
  before it takes the writer (`gpu/loonggpu_vm_bind_async.c`).
* Maintenance and old-user waits end the ww ticket, the writer and the reset
  reader before sleeping, then re-enter and revalidate capacity and the ban
  state: `loonggpu_vm_bind_install_sync()` releases the ticket with
  `loonggpu_vm_bind_exec_fini_reserved()`, then `up_write()` and
  `loonggpu_reset_read_unlock()` before the wait, and re-enters through
  `loonggpu_vm_bind_sync_reenter()`.  The EXEC dispatch path does the same
  through the non-blocking GPUVM steps in `loonggpu_job_lock_vm()`; retirement
  does it in `loonggpu_vm_lock_retirement()`.
* Admission and retirement wait on owned fence references outside the VM
  writer and page-table mutex. Before modifying a PTE,
  `loonggpu_vm_require_idle_locked()` checks every ring under `pt_lock`.
  A pending user returns `-EBUSY` before the edit. A failed user preserves
  its fence error. Even a zero-timeout DMA fence wait establishes a lockdep
  dependency on the signaller and is unsuitable for this check.
* `loonggpu_vm_flush_step()` and the async install loop always run the
  maintenance step with `nonblock = true`; when the step reports
  WAIT/RETRY/ALLOC the caller drops its locks and retries.  The only blocking
  variant left is `loonggpu_vm_flush_sync()`; see "Open points".

The order is a software invariant, not a hardware contract.  A new path that
needs to sleep under (1)-(6) must either drop the lock or extend this table and
the matching `lockdep_assert_*` checks in the same change.

**Assertions that enforce the table.**

| Assertion | Location | Enforces |
|---|---|---|
| `lockdep_assert_held(&vm->bind_admission_lock)` | `loonggpu_vm_bind_admission_end()` | the `admission_locked` flag really means the outermost lock is held |
| `lockdep_assert_held_write(&vm->lock)` + `lockdep_assert_held(&vm->bind_admission_lock)` | `loonggpu_vm_bind_transaction_prepare()`, `..._transaction_apply()`, `loonggpu_vm_bind_install_sync()` | a logical edit/install can only run inside the published transaction |
| `lockdep_assert_held_write(&ctx->vm->lock)` | `loonggpu_sm_step_map/remap/unmap()`, `loonggpu_vm_bind_prepare_map()/map_fini()`, `loonggpu_vm_bind_rollback()/commit()/discard()` | GPUVA-tree and journal mutations are writer-only |
| `lockdep_assert_held(&vm->pt_lock)` | `loonggpu_vm_note_use()`, `loonggpu_vm_check_last_use()`, `loonggpu_vm_pending_use()`, `loonggpu_vm_complete_gart_locked()`, `loonggpu_vm_complete_update_locked()` | the maintenance records and the `last_use` slots |
| `loonggpu_reset_assert_held()` / `loonggpu_reset_assert_exclusive()` | `loonggpu_vm_prepare_update()`, `loonggpu_reset_recover()` and helpers | reset access is the caller's obligation, and hardware programming only happens under it |

The K1 residency work adds the remaining asserts (writer held in the rebind
path, no VM lock from the move callback); they belong to that change, not to
this table.

**Open points (implementation today vs. target).**

1. `bind_admission_lock` is not universal.  The MMU fault worker and the debugfs
   page-table dump take `vm->lock` without it, and the retirement path
   (`loonggpu_vm_lock_retirement()` -> `loonggpu_vm_flush_step()`) takes reset
   access and the writer without it.  The mutex is the *publish boundary*
   between bind and EXEC admission, not a global serializer; a path that needs
   both must still take admission before `vm->lock`.
2. EXEC capture holds the ww ticket until `drm_sched_entity_push_job()` in
   `loonggpu_job_submit()`.  No lock above it (admission/reset/VM writer) and no
   wait may be added inside that window; the target is to end the ticket before
   the push or to document the window as deliberate.
3. `loonggpu_vm_flush_sync()` is the one blocking maintenance entry: it waits
   for the fence with the writer and `pt_lock` held.  Both callers of
   `loonggpu_vm_bind_transaction_apply()` pass `nonblock = true`, so the branch
   that reaches it is unreachable today.  Target: delete it, or assert that it is
   only called without a ww ticket; a synchronous bind must not reintroduce a
   resv-held wait.
4. The in-flight residency change (K1) calls `drm_gpuvm_validate()` and a
   deferred rebind inside the same EXEC capture window: the ww ticket may then
   call `ttm_bo_validate()` (and therefore `loonggpu_bo_move()`) while the VM
   reader is held.  That is safe only while the move callback keeps the
   no-VM-lock rule above; lockdep cannot assert it directly because the callback
   has no VM pointer, so it stays a code-audit invariant and K1 owns the
   matching comments/asserts.
5. `loonggpu_vm_pte_write_locked()` is shared by the bind replay and the rebind
   path but has no `pt_lock` assertion yet; the K1 change adds it together with
   the writer assertion on its rebind entry point.

`DEVICE_QUERY(MAX_VMS)` reports the current device-wide **software admission
bound**, derived by GPUVM from the VMID pool (excluding the kernel slot) and,
for identity mode, the additional GART slice pool. It is not an availability
snapshot, a per-file reservation, a memory budget, or a proven hardware VMID
limit. Live VMs and retained VMs share these pools. A successful query does not
reserve a slot; `VM_CREATE` still returns `ENOSPC` on exhaustion and can fail for
other resource reasons below the bound. Closing a file or receiving an error
fence does not imply that its VMID is available. Eligible retained owners use the
existing normal retirement path before creation retries allocation; querying
capacity never triggers retirement or touches hardware.

Old kernels return `EINVAL` for the new parameter. Mesa treats only this
optional-query error as an unknown bound, preserves other failures and publishes
the complete query result only on success. It does not invent a per-process
quota or spin/retry VM creation. The existing mutex allocator provides exclusive
slots, not a starvation guarantee or VMID scheduling; those require the wider
residency and retirement work.

The captured request embeds a transaction owning the aggregate journal,
per-operation preparation, shared page-table plan and preallocated maintenance
fence. Logical preparation, PTE installation and retirement are separate
functions; none stores pointers into the ioctl's stack. The VM reference and
`bind_inflight` remain owned by the request through all resource cleanup.

Capture also allocates the bounded per-operation contexts and raw GPUVA/pin
slots before any reset-access, VM or BO reservation lock. MAP and REPLACE
reserve a new VA, a standalone MAP journal entry and two survivor VA/pin pairs;
pure UNMAP reserves only the survivor pairs. These raw slots hold no BO,
association or GPUVA-tree reference. Capture cancellation and early admission
failure can therefore free them without a VM or BO lock. Once residency
preparation starts, its normal locked retirement releases prepared associations
and pins before freeing the remaining raw slots. A separate logical-started
flag distinguishes allocated storage from a transaction needing rollback.

Ordinary nonempty capture allocates its own request, copied operations,
per-operation contexts and independent raw GPUVA/undo/pin objects. MAP/REPLACE
also captures incoming GEM references; pure UNMAP needs no incoming GEM array.
Capture does not claim the per-VM pressure slot when ordinary allocation succeeds,
so a subsequent nonempty ioctl can capture while an earlier request is pending.
The pressure slot is exclusively for pure UNMAP. If request or operation-array
allocation fails before a private snapshot exists, a bounded stack operation is
used to check eligibility across the user vector. Any MAP, REPLACE or other
operation returns `-ENOMEM` without borrowing or waiting for the slot. Otherwise
MAP could depend on a borrower still awaiting an external producer, and that
producer could itself need the failed MAP. The check acquires no runtime lock,
GEM reference or synchronization reference and publishes nothing.

Eligibility is not an accepted snapshot: after obtaining the slot, capture
copies the complete array and checks again that every operation is UNMAP. Normal
range/flag validation and input/output capture then use only that owned copy.
A user change to MAP during the slot wait is rejected, a copy fault releases the
slot, and later user writes cannot alter the captured request. This is an early
resource-policy check followed by one authoritative capture, not permission to
use fields from different user snapshots in one transaction.

A valid pure UNMAP whose context/raw allocation fails after capture keeps its
heap request, copied operations and sync references, and borrows only the
missing reserve storage; that path never rereads user arrays. MAP/REPLACE retains
ordinary request/object/context/raw allocation errors. VM creation reserves only
the two survivor GPUVAs and two pins per operation; it no longer allocates unused
MAP-only new-VA/journal objects (2048 small allocations per VM). Required UNMAP
split objects, completion reserves and replenishment remain intact.

`bind_admission_lock` serializes owner-capacity preparation through logical
publication. Normal async admission polls explicit dma-fences without waiting;
synchronous input waits occur before taking this mutex. The
lock order is admission mutex, reset access, VM writer, then BO reservations;
capacity counting takes the VM reader and drops it before allocation. The worker
never needs the admission mutex. Async success releases it after publishing the
logical transaction, before waking the worker; synchronous execution releases it
when execution/error cleanup returns. Prepublication async-to-sync fallback
retains it in the same calling task only if inputs are already complete. Pending
explicit inputs require releasing it and the obsolete owner snapshot before
waiting, then recalculating current owner capacity on reentry. Waiting old internal
mapping/EXEC dependencies also releases admission, reset, VM and BO locks: a
producer may need to publish another bind before it signals the old dependency.
On return, admission recounts the owner bound before reacquiring reset/VM/BO
locks. Sufficient private owner storage is reused; otherwise it is replaced,
with the existing pure-UNMAP pressure fallback on allocation failure. A pressure
borrower selects the current spare generation, releasing its old reference only
after the old reservation ticket has been finalized. The request retains its
capture/maintenance storage, not a freeze of the VM's mapping set, during a wait.

A zero-op barrier has a fixed reservation set: the VM root only. Its request
contains inline admission/worker tracking arrays (including the DRM ww retry
spare) and one retained-owner slot. Both DRM contexts initialize outside runtime
locks; optional initializer allocation failure cannot consume this storage.
Reservation capture checks the one-owner bound before retaining a reference.
Worker cleanup ends its ticket before the request and inline arrays are freed.
This adds no allocation to synchronous input-only zero-op calls, does not borrow
UNMAP emergency storage, and does not change barrier dependencies or PTE state.

Old EXEC dependency vectors and their callback records are sized together before
reference capture. Under VM/reservation locks admission checks every observed
error and counts the list. Insufficient private capacity requests a rescan;
no dependency reference or predecessor is adopted on that pass. Admission ends
both DRM contexts, drops admission/reset/VM/reservation locks, then allocates
both arrays with `kvcalloc`. Growth publishes the new pointers only after both
allocations succeed; failure preserves the old arrays for cleanup or the existing
pure-UNMAP synchronous fallback. Later growth doubles capacity where needed.

Reentry repeats admission/owner-capacity preparation and starts fresh unused DRM
contexts against the current generation. Another MAP may have published while
allocation ran. Dependency references and the predecessor are captured only on
the final locked pass, with explicit inputs rechecked before logical publication.
Completed errors still take priority over reserved-capacity fallback, and errors
racing the final two passes unwind all partially adopted references. Reserved
UNMAP vectors/callbacks keep their fixed capacity and select synchronous fallback
on overflow rather than growing emergency storage. Additive MAP still checks
errors without capturing queued EXEC dependencies. No output is published or
GPUVA edited while metadata growth is in progress.

The VM owns a prepaid spare owner-storage generation, initially
`LOONGGPU_VM_BIND_INITIAL_RESV` (4097 entries). Under admission serialization,
MAP/REPLACE counts existing non-null GPUVAs under the VM reader and adds the VM
reservation plus one owner per incoming MAP/REPLACE. It grows the spare outside
VM/BO locks before admitting a new owner. Later admissions cannot introduce an
owner between that count and publication. Worker retirement can remove old
resources; a failed restoration bans the VM before another transaction can edit
it. Aliases and multiple mappings may share a reservation, so this count is an
upper bound. UNMAP cannot add a distinct reservation owner and never grows the
spare; splitting may add GPUVA nodes but not owners.

Normal requests allocate a private generation sized to the current conservative
bound. A pressure borrower takes a reference to the current prepaid generation
at admission, not at capture: mappings may have changed while its inputs waited.
If a normal pure UNMAP cannot allocate private owner arrays, it drops admission
serialization before waiting for the pressure slot, then reacquires it, rechecks
ban and selects the current spare. Otherwise it could deadlock an earlier slot
borrower which still needs to enter admission. This fallback does not discard or
recapture heap operations, contexts or sync references. Cleanup distinguishes
borrowed and heap pointers explicitly.

One reference-counted owner-storage generation owns retained-owner,
admission-lock and worker-relock arrays plus capacity, with one spare slot in
each `drm_exec` array. Growth replaces only the VM's spare reference after the
entire replacement has allocated; failure preserves the original. Requests use
their own snapshot throughout admission, worker execution and cleanup. The last
reference frees the arrays after worker tracking and retained GEM references
have retired. A generation has at most one borrowing request; references protect
lifetime, not simultaneous writes. Only the pressure slot is retained through
request retirement, so normal requests can coexist with it using private arrays.

All nonempty requests use their prepaid owner generation for both admission
and worker tracking. MAP/REPLACE uses private storage; pure UNMAP may use private
or emergency storage. Neither allocates a second tracking array inside runtime
locks. Tracking uses the public `drm_exec_init(exec, flags, 1)` interface,
then frees its temporary array and installs the prepaid array. An optional
one-pointer allocation failure does not reject an already prepaid request.
This preserves DRM's unstarted ww-ticket state without using the private `DRM_EXEC_DUMMY` sentinel.
Both admission and worker contexts are initialized before reset/VM/BO locks;
the worker performs no initialization allocation. Early reset/VM-lock failures
finalize the unused admission context; request cleanup owns the worker context.
Synchronous fallback reinitializes outside those locks on each rescan, so it may
attempt this small allocation again, but does not allocate dependency arrays or
replace its retained raw maintenance fence. The admission mutex may be held.

The host fixtures execute actual capture plus async admission/worker code for
three nonempty requests published behind one pending EXEC, checking distinct
storage and FIFO retirement. Another captured request's input producer submits
and retires a second bind while the first is in synchronous resource-fallback
input waiting; the returning request recalculates its owner capacity. Allocation fault matrices
cover ordinary request/ops/context/raw capture, all private-owner allocations,
heap/reserve cleanup and interrupted admission. A deterministic pressure handoff
lets the preceding borrower enter admission while the waiter has released the
mutex; retry selects a replacement owner generation. GPUVA effects, hardware
and lock scheduling remain modeled; simultaneous ioctl stress, reclaim and
hardware async acceptance remain separate gates.

Every nonempty admission bounds root, incoming MAP and overlapping GPUVA owner
tracking before calling DRM. At capacity, aliases of an already locked reservation
remain valid; an additional owner returns `-E2BIG` before DRM can reallocate and
invalidate the generation's base pointer. This is a defensive invariant, not a
fixed 4097-owner limit. One extra array entry accommodates DRM's contended-object
prelock during ww retry. Admission locks incoming and overlapping reservations
without reserving fence slots: bind publishes no fence there. Residency/TTM move
preparation remains a separate allocation boundary.

For the prepaid MAP path, bounded locking visits the new owner and all non-null
old mappings intersecting the range. This is the owner set visited by Linux's
split/merge lock callbacks. All operations' locks are collected against the
unmodified tree before any logical edits, so earlier operations' incoming owners
are already included when a later operation can touch them. The test executes
actual Linux GPUVM traversal and `drm_exec` with modeled VA indexing/ww mutexes:
9072 mixed pairs compare exact reservation sets and errors across ranges, holes,
shared objects/reservations and contention retry on old or incoming owners.
The Linux comparison retains its one-slot preparation, while bounded admission
forbids every allocation and requests no fence slots. Four additional MAP/REPLACE
and shared-reservation cases force that upstream slot request to fail; lock-only
admission still locks every required owner and releases all references/tickets.
Twelve additional cases deliberately undersize capacity and verify root/incoming
rejection and alias acceptance without changing storage pointers. Worker replay
uses the same captured owner generation after admission has ended its task ticket.

Request cleanup snapshots the VM and reserve pointers before releasing any
ownership. It finishes all request/array accesses before clearing the reserve's
busy bit: another capture may immediately reuse and overwrite that same request
address, even before the old cleanup returns from wakeup. Only the saved VM and
reserve pointers may be used across that handoff. The old VM reference remains
held through wakeup and inflight retirement; its final put may destroy both the
VM and the VM-owned request storage. The actual request fixture exercises a
successor capture at that boundary, verifies its complete record/context remain
intact, then executes and retires it. Cancellation, partial capture failure and
completed transactions use the same handoff. A separate final-reference case
models VM destruction invalidating the reserve after cleanup.

Raw objects are individual allocations, not elements of a contiguous object
array. The reserve stores their pointers in `raw_slots`; a pressure capture first fills all
required holes outside VM/BO locks, then transfers pointers into the request's
contexts and clears the pool entries. MAP/REPLACE need six objects per operation;
UNMAP needs only the two survivor VA/pin pairs and leaves MAP-only objects alone.
Failure while replenishing a slot frees only objects allocated by that attempt,
preserving its pre-existing spares and any earlier replenished slots. No batch
pointer transfer or GPUVA/PTE mutation occurs until the entire batch is ready.

Callbacks clear a context pointer when transferring its object into GPUVA,
journal or pin ownership. That object then follows the existing individual
`kfree()` paths; it has no reserve/VM allocator backpointer. Retirement or
cancellation returns only unconsumed context pointers to the exclusively owned
pool. A later capture may reuse context storage and unused raw allocations,
but cannot reuse or clear a transferred live mapping, survivor, journal or pin.
VM teardown frees only raw pointers still held by the pool. An initial reserve
is filled at VM creation. MAP/REPLACE replenishment remains fallible. A valid
nonempty pure-UNMAP batch fills missing survivor objects with fixed-size blocking
allocations if ordinary allocation fails; see the resource policy below. The
reserve itself remains finite, and live objects never become pool storage.

The combined actual-source GPUVA fixture executes reserve storage allocation
and cleanup with the real MAP/remap/UNMAP, commit/rollback and unmap-all functions.
It checks two-operation MAP batches, later capture while old mappings remain
live, MAP rollback, split commit/rollback, subsequent UNMAP, and live-node
independence from spare-pool teardown. Allocation tracking rejects interior,
duplicate and foreign frees. It also enumerates every allocation failure in a
two-operation refill, preserves pre-existing spares, and retries/cancels the
batch. This closes the previous gap between modeled transaction callbacks and
individually allocated callback tests; it remains host evidence, not hardware
resource-pressure acceptance.

Ordinary requests allocate their async record and dependency snapshot; failure
can select synchronous pure-UNMAP execution before publication. A pressure
borrower instead uses the reserve's reusable async record and pointer array for dependency
fences, independently bounded by `LOONGGPU_VM_BIND_MAX_DEPS` (4097). An older
BOOKKEEP set beyond that bound is rejected before publication
and can use the synchronous pure-UNMAP fallback. The async record is used only
by the pending queue and callback path and is held until request retirement.
Two independent raw maintenance fences are also allocated at VM creation for
pure UNMAP installation and published-view withdrawal. Admission removes each
borrowed pointer from the reserve. Arming transfers it to ordinary ring-fence
ownership, with no pointer back to the VM; GART, syncobjs and other users may
retain it after request or VM teardown. Unarmed cancellation returns storage to
an empty reserve slot, freeing surplus storage when both slots are full.
Admission attempts to replenish consumed slots before reset/VM/reservation
locks. Refill failure leaves existing reserves usable, and MAP/REPLACE cannot
consume the UNMAP reserve. If asynchronous maintenance allocation fails, pure
UNMAP falls back before publication. Synchronous UNMAP can block to allocate its
one required maintenance fence outside reset/VM/BO locks. Published fences are
never recycled or waited on to replenish the pool.
Each VM also preallocates one standalone raw async completion fence and
`LOONGGPU_VM_BIND_MAX_SYNCS` (16) standalone raw timeline chains. Pure UNMAP
borrows them before reset/VM/reservation locks; MAP/REPLACE allocate their own
output metadata. Completion initialization transfers storage to the ordinary
dma-fence lifetime even if admission later fails before publication. Initialized
completions never return to the VM reserve. Publication transfers chains to the
syncobj and clears the request's pointers, so published chains cannot return
either. Both kinds of exported object can outlive the VM without a backpointer.

Unpublished chains return to vacant output-indexed slots at request cleanup.
If preparing a partially populated UNMAP output set fails, all unpublished
loans return before the synchronous fallback can retry. Preparation skips
already populated slots, preserving chains across an async-to-sync fallback
caused by another resource. Surplus unpublished storage is freed outside the
reserve spinlock. Admission tries to replenish missing raw slots outside
reset/VM/reservation locks, without waiting for exported fences. An exhausted
completion reserve can select synchronous UNMAP, which needs no async completion
object. Missing mandatory timeline chains can then use individual blocking
allocations; only a nonempty pure UNMAP may select this policy. The VM-owned
`drm_exec` object arrays for both initial admission and worker relock are also
reserved at VM creation and grown or privately allocated during capture.

Before any logical edit, preparation copies the successfully acquired `drm_exec`
reservation set into an independently referenced array. This includes old
mapping reservation owners as well as incoming BOs and the VM reservation
object. A future execution phase must reacquire this retained set, rather than
traverse a newer GPUVA tree which may have lost the removed BOs. Distinct GEM
objects can share a reservation: the array retains its lock owner, while the
journal and per-operation records independently retain the actual mappings,
BO associations and residency pins. It is not an inventory of every mapped BO.
Nonempty requests use the prepaid owner array because an UNMAP can span more
old mappings than the ioctl operation count. Zero-operation requests use their inline root-owner slot; any nonempty
owner-capacity allocation failure precedes logical edits.

Retirement requires the VM writer and affected reservations: rollback or
quarantine precedes freeing per-operation preparation, releasing plan references
and committing the retained journal. A temporary maintenance yield can end the
lock context earlier because the request separately owns all preparation,
journal nodes and exact reservation-owner references. The request destructor drops reservation-owner references and the unused raw
maintenance fence after retirement. Successful PTE installation transfers that
fence to the existing completion owner. No held reservation lock or active ww ticket crosses tasks.

The default path returns synchronously but yields reset/VM/reservation locks
between maintenance steps, retaining admission to exclude unpublished views from
EXEC capture/dispatch. It uses the original locked installer only if optional
retention metadata could not be prepaid before edits. The opt-in `async_bind` path below now separates publication from installation.
The host fixture separately returns from preparation, destroys temporary lock
storage and drops an old external BO reference, reacquires the retained set,
and either applies or cancels. That tests phase storage and ownership only:
it holds the VM writer throughout and does not publish a pending generation,
interleave another logical transaction, or test a scheduler. Reclaim checks the current GPUVA tree, retained plans and installed leaf contents;
rollback is valid only before publication.
The experimental queue adds the generation, dependency and post-publication
failure/close handling described below; it is not enabled by default.

The synchronous path performs each mutation/retirement phase under the VM writer
and affected BO reservations, after waiting for captured inputs. Maintenance
retries release those locks and reenter the exact retained set:

1. Use the already captured operation slots to prepare BO associations,
   residency pins and page-table backing. Missing zeroed tables belong to GPUVM's shared `pt_reserved` list,
   deduplicated by `(parent, index)` across plans. Each transaction holds one
   reference to every table on its prepared paths, including installed parents
   and leaves. Preparation never publishes a PDE or PTE.
   It no longer explicitly waits for prior VM hardware use; allocation and
   residency can still wait for their own resources.
2. Apply all GPUVA operations to the software tree, retaining the old and new
   nodes in an ordered journal. The callbacks do not map or clear leaf PTEs.
   A conflict reverses only this logical journal and releases unused preparation.
3. Wait for prior hardware use before installing the plan. Validate every
   parent slot before the first directory write, including exact links of
   already-installed shared tables. Transfer new tables to the VM's installed
   list in parent-before-child order with write readbacks. A shared table another
   plan installed is validated, not written again.
   Replay the journal forward into leaf PTEs. MAP uses its retained BO, offset,
   range and flags; remap clears only the removed interval. Replay does not look
   up a VA in the final software tree: a later operation may already have split
   or removed that MAP's node. Journal ownership keeps its descriptor alive.
4. Release this plan's references after successful PTE replay, then reclaim
   empty leaves and execute maintenance. Only successful maintenance
   permits commit to release removed mappings and publish the output fence.

Each journal entry is marked as touched **before** its PTE operation, including
an operation that may return an error after a partial write. On failure, reverse
replay restores PTEs only for those entries; logical edits are reversed for the
whole journal. Pending table reclamation is restored only after directory
installation has succeeded and PTE replay has started. A logical-only failure
must not enter that fallible hardware restore path. Reverse replay requires no new nodes, pins or associations. If restoration
fails, the VM is banned and the remaining journal/resources stay quarantined.
Plan cancellation releases references in child-before-parent order, with no
hardware writes. The last reference to an uninstalled table removes it from
`pt_reserved` and releases its BO; other plans retain their references. Installed
tables stay VM-owned even when no plan refers to them. Parent links remain
recorded after installation and after rollback reattachment.

Leaf reclamation requires both the logical GPUVA window and the installed leaf
contents to be empty. It skips tables held by any plan and records a deferred
range. The next successful nonempty transaction revisits those ranges after
releasing its own plan and rechecks the logical tree, plan references and all
installed leaf entries before staging retirement. A nonzero installed entry
outside the requested unmap range also prevents reclaim: a later published UNMAP
can empty the logical tree before an earlier EXEC has consumed those entries.
Future MAPs retain complete table paths through their plans. A later UNMAP may
therefore find an already retired empty leaf; clearing a missing leaf is a no-op.
No engine stores its own page-table lifetime or installed occupancy.
A cancelled plan never detaches a hardware link. If no later transaction occurs,
an empty retained table stays cached until VM destruction. Rollback reattaches
staged leaves and marks them for a later recheck. A later MAP may retain the
same empty leaf in `pt_free_pending`. Preparation neither allocates a competing
leaf nor republishes its parent link. The GPUVM `retiring` owner protects that
leaf even if every later plan is cancelled. Successful maintenance clears this
owner and either frees an unreferenced leaf or transfers it to `pt_reserved` for
the remaining plans. Rollback instead restores the exact saved link and clears
the retiring owner while retaining plan references.

Installation validates every plan reference before writing any parent link. A
still-retiring reference returns `EAGAIN` without publishing a prefix; the normal
async FIFO waits for the previous bind's successful completion before this step.
A failed previous bind propagates failure, not permission to reattach a table.
Failed maintenance leaves pending tables and their plan references retained.

| Table state | GPUVM list | Plan references | Hardware ownership |
|---|---|---|---|
| Reserved | `pt_reserved` | One or more | No published parent link |
| Installed | `pt_list` | Zero or more | Exact saved parent link |
| Detached, awaiting retirement | `pt_free_pending` | Zero or more | No parent link; old walker/cache use may remain |

Here "installed" means a parent PDE has been published in the hierarchy; it is
separate from VMID/reset-epoch programming and the update completion fence.
Only leaf tables are reclaimed during a VM lifetime. Each plan's owner must hold
its VM reference and `bind_inflight` until releasing the plan, which keeps the
root and lifecycle owner alive. VM writer and `pt_lock` serialize shared topology,
reference changes and installation; references allow preparation and installation
to be separated by another transaction's writer critical section.

The default ioctl still waits inputs before preparing a logical transaction and
holds its writer through installation. The experimental queue exercises pending
logical views using the same table ownership. Hardware admission, resource-pressure
guarantees and winsys integration remain required. Installing shared empty directories out of
order in a host test does **not** authorize out-of-order mapping/PTE execution.

## Withdrawal of a banned VM

A published bind can fail because its input fence fails, even though no hardware
fault occurred. Banning the VM must prevent consumers from dispatching, while
still allowing the maintenance needed to withdraw its installed translations.
Published journal withdrawal uses `loonggpu_vm_bind_discard()` as a nonblocking
GPUVM step. It requires the VM writer, a persistent ban and no earlier failed
withdrawal. Before any PTE edit it polls the exact retained dependency and checks
every engine's last-use fence. A pending user returns an owned dependency;
failed use quarantines the journal. Once users are successful, it clears retained
intervals once and records `withdrawal_cleared` in the GPUVM context. The common
maintenance step runs with retirement permission, retaining the same GART, reset,
raw-fence and dirty-generation contracts as ordinary installation. It does not
clear the ban or forgive a failed hardware fence. Only successful current
maintenance permits journal commit. Failed clear, maintenance, unavailable
hardware or timeout keeps the journal, pins, page tables and VMID.

Final mapping withdrawal uses `loonggpu_vm_lock_retirement()`. After clearing
PTEs, `loonggpu_vm_unmap_all()` drops reset access and the VM writer before
maintenance. Each step reacquires them, checks the persistent ban and failed
journal state, and calls the common GPUVM retirement step. WAIT/RETRY/ALLOC drops
all runtime locks; an exact owned dependency survives shared-slot replacement.
Errors are checked before another access attempt so later PM refusal cannot hide
the original failure. The first incomplete step starts one fixed 200 ms budget,
including reset-induced reinstallations and capacity retries; lock acquisition
and the guaranteed allocation path are not time-bounded by this budget.

Only success returns with reset reader and VM writer held through unlink/unpin.
Failure returns with neither held and preserves the complete GPUVA tree, BO
associations, pins, page tables and VMID. Raw-fence replenishment uses the
existing UNMAP reserve/required allocation outside runtime locks. A successful
older frame after reset cannot retire the new epoch: GPUVM performs any required
second installation before ownership is released.

The callers serialize final withdrawal. VM_DESTROY uses the existing per-VM
admission mutex after ban, with short file-IDR locks for identity checking and
removal; it does not hold the collection mutex during unmap. Postclose/removal
use a per-file cleanup mutex, with normal DRM file/ioctl lifetimes excluding
close against an in-flight destroy. Close also holds per-VM admission to exclude
a simultaneous removal drain. Orphan reaping uses the same per-VM admission
mutex, acquired by trylock with a post-lookup retained-state recheck. Its device
file mutex only covers lookup and final removal/accounting. Reaping only visits
retained VMs outside a live file IDR. No reset/VM/PT/BO lock is held during
hardware waits. Banned dispatch and drained bind work keep the tree immutable
between steps. Diagnostic readers retain the collection lock through their
put, excluding final retained-owner removal without blocking on the reaper
admission mutex. This does not remove synchronous transaction rollback waits
or prove failed-DMA shutdown.

Ordinary preparation continues to reject banned VMs. An EXEC admitted before a
bind failure reports its captured mapping fence's negative status even when the
VM has since been banned; a ban without that causal fence error still rejects
it as unavailable. Both paths return before hardware preparation or emission.
This distinguishes successful withdrawal of a software failure from recovery of
an uncertain DMA completion.

## EXEC mapping expectation

GPUVM records `mapping_seq` (published logical view), `installed_seq` (completed
PTE installation), `last_destructive_seq` (latest installed nonempty batch
containing UNMAP/REPLACE), and `mapping_fence` (that logical view's completion).
`update_fence` remains the separate hardware maintenance/reset completion.
The current synchronous bind advances both generations together only after
maintenance and journal retirement, and retains its completed fence as
`mapping_fence`. Failed/rolled-back binds and zero-op synchronization advance
neither generation. Exhaustion fails with `EOVERFLOW` before mapping edits.
Reset reprograms hardware without changing either logical mapping identity.

EXEC captures the logical generation and an owned reference to its exact
`mapping_fence` under the same VM reader used for BO/resource capture. It gives
a second reference to the scheduler; allocation failure and every cleanup path
release their own references. Dispatch checks this completion's error/pending
status, then compares the captured generation with **installed_seq**. A later
logical publication alone does not invalidate the old installed view. A future
view returns `EAGAIN`; a view older than `last_destructive_seq` returns
`ESTALE`. Installed MAP-only batches preserve all earlier translations and do
not invalidate an older captured view. The floor belongs to GPUVM, not engines.
These are guards, not the mechanism for ordering jobs.

Each IB additionally captures every page's **BO identity, object-relative offset
and PTE attributes** from the logical view under VM/reservation locks. Each page
owns a GEM reference, including pages of adjacent mappings and a partial last
page. Bounds checks cover the actual last-page byte count, not a rounded extra
read. The per-IB limit remains 4 MiB and EXEC still limits the number of IBs.
Partial allocation/capture failures release every acquired page reference.

Installed views are checked immediately; a newer logical view does not require
its PTEs to exist yet. Before any GPU maintenance, cache sync or ring staging,
dispatch resolves the captured object/offset/attributes against that object's
current backing and compares **all** pages with the installed hierarchy. It never
queries the newer logical tree. A missing backing is rejected even when the
installed entry is also zero. The capture-time PTE remains an immutable timeout
breadcrumb, not the equality criterion after a future backing migration. The
fallback identity walker reads the bounded kernel-GART slice, not the unused
client root.

This separates logical source identity from physical placement; it does **not**
enable eviction. Mappings remain pinned, so their backing is still stable for
these reads. Removing pins requires the complete TTM move/notification,
reservation, GPUVA invalidation, rebind/update-fence and failed-DMA retirement
contract, including residency serialization across the final dispatch check.
The existing logical generation/destructive floor checks remain independent;
no engine acquires installation state and no snapshot is authority to free old
backing.

The debug inline path also uses a retained single-mapping BO and captured offset,
including `gem.offset`. If an IB spans mappings, native fetching is allowed but
the inline path remains unsupported for it. Both partial admission and job
retirement release the page array and all page/inline BO references. Page-table
diagnostics use the same BO-to-PTE resolver with the current logical tree and
defer comparison when the view is pending rather than claiming corruption.

Pure nonempty MAP-only batches install without waiting for queued, not yet
emitted EXECs. The ordinary path still completes installation before returning;
this does not turn it into asynchronous VM_BIND. Both paths preserve the previous
mapping completion and reject observed reservation errors. UNMAP/REPLACE/mixed
batches still wait accepted EXECs; async zero-op barriers retain their ordered
semantics. Synchronous explicit-input-only zero-op binds remain unchanged.

Safety has two separate parts. Logical plain MAP checks for overlaps before
`drm_gpuvm_sm_map()` and cannot remove an existing mapping. Physical PTE writes
still hold the VM writer and `pt_lock`, and wait/check every emitted engine's
`last_use` before modification. Installation/maintenance and failed-DMA ownership
are unchanged. Thus an already emitted task must finish; an un-emitted task can
later use its preserved translations. Its own exact bind fence, the installed
sequence bound, destructive floor, and full captured IB translation all remain checked.
An asynchronously observed EXEC failure after additive admission is not a new
logical MAP dependency; hardware last-use errors and VM ban still prevent unsafe
PTE changes. No failed DMA backing is released by this optimization.

Only successful installation advances the destructive floor. Failed preparation,
rollback or failed asynchronous installation cannot make an obsolete view valid.
A previous pending destructive bind remains a dependency of a later MAP even
though that MAP does not independently snapshot old EXECs. This change addresses
the staging-allocation cycle where an old EXEC waits for an external producer
which itself needs to add a mapping. It does not address all maintenance waits
under VM/reset/GART locks, destructive-edit over-serialization, residency/VMID
pressure, or production acceptance of `async_bind`.

## Experimental asynchronous queue

`async_bind=1` is a read-only module option, **off by default**. It adds no UAPI
capability claim. The fixed hardware cases below cover selected ordering and
software-error/close paths; their results do not establish production acceptance.
The normal path
remains the synchronous fallback. Both paths share validation, reservation locking,
logical preparation, PTE replay and transaction resources.

Admission polls captured explicit dma-fences for known errors, allowing pending
inputs. It prepares the complete logical transaction under the VM writer and its
reservations, captures the VM reservation's **older** BOOKKEEP fences for
destructive batches and ordered zero-op barriers, plus the previous mapping
completion in every case, and retains the explicit-input snapshot. Pure nonempty
MAP-only batches check BOOKKEEP errors but do not retain queued EXEC dependencies. A second
error check precedes logical preparation; an error first observed after
publication follows the asynchronous ban/withdrawal path.
The new request's fence is not in that snapshot. Once preparation succeeds,
publication performs no further allocations: it assigns a logical generation,
links the request into the VM FIFO, updates `mapping_fence` and publishes binary
fences or prepared timeline points. The ioctl then returns. Before publication,
admission prepares the worker's `drm_exec` context. Nonempty requests use
their prepaid owner upper bound; zero-op barriers use their inline root-only
arrays, also before taking runtime locks. A metadata-growth
rescan finalizes both unused contexts before recomputing that bound. This
storage has no ww ticket yet: DRM starts the task-owned ticket at the first
`drm_exec_until_all_locked()` in
the worker. No held locks or active admission ticket are transferred.
EXEC can capture this pending logical view using the existing complete IB/resource
snapshot; it waits for the exact mapping completion before hardware dispatch.

The dummy VM reservation records EXEC lifetimes. VM_BIND locks it to capture
older users but does not append its own completion there or reserve a new slot.
The bind FIFO and `async->previous` retain prior mapping completions directly;
EXEC's `loonggpu_job_prepare_resvs()` captures `mapping_fence` and adds that exact
fence as a scheduler dependency. Both sources are needed: the older EXEC set
protects mappings still in use, and the mapping completion protects later EXECs
from dispatching before installation. Keeping the bind fence only in its
canonical mapping timeline removes a fallible reservation-slot allocation from
pure UNMAP, including an empty VM reservation, without touching dma_resv internals
or relying on unused capacity surviving an unlock/debug reset.

Destroy admission checks `bind_inflight`, then the current `mapping_fence` under
the VM reader, then the independent EXEC reservation. The mapping check keeps
the final request-cleanup-to-signal window busy. Close still bans and drains the
bind worker before waiting for hardware retirement or releasing tables. An error
fence is not proof of hardware retirement; those existing checks remain separate.
MAP/REPLACE uses lock-only owner collection too. Its completion is also in
`mapping_fence`; TTM reserves any move fences during validation, and EXEC reserves
its own BOOKKEEP slots before publication. This does not supply a foreign dma-buf synchronization
contract or change how EXEC publishes BOOKKEEP fences to its VM and BOs.

A single delayed-work instance per VM handles requests in order. Dependency waits
arm every pending explicit ordering fence, selected payload, previous mapping
and captured older EXEC of the current FIFO head, outside reset/VM/reservation locks.
Any of those sources can wake a rescan; a later error cannot remain hidden behind
an earlier pending source. Pending waits do not occupy a worker. A signal racing
callback registration is rechecked, and the workqueue's non-reentrance keeps a
racing callback wake from concurrently retiring the same request. Only the
worker removes requests; the closing file bans and drains it. Before freeing a
waiting request, all registered callbacks are removed under their fence locks,
including signaled fences with a callback already executing.
The embedded work is cancelled synchronously before the IDR/lookup owner releases
the VM. Fence storage is separate from request/VM storage, so a retained output
syncobj can outlive close without keeping a callback into freed request memory.

Explicit input callback records use 32 inline slots plus the snapshot's existing
overflow wait storage. One inline slot tracks the previous mapping. Old EXEC
callback records are allocated alongside their captured dependency vector before
logical publication; a pressure borrower uses the matching preallocated
4097-record reserve. Failure selects the existing prepublication pure-UNMAP
fallback or preserves MAP/REPLACE's resource error. Armed storage never returns
to the reserve, and the worker performs no allocation to register or remove
callbacks. This adds metadata capacity, not a hardware resource-progress proof.

Installation uses that preallocated context to reacquire the original
reservation-owner set. Only `drm_exec_lock_obj()` is needed: it neither reserves
new fence slots nor grows an array whose capacity covers every retained owner.
Contention cleanup and slow locking reuse the same storage; alias reservations
and prelocked objects do not exceed the owner count. The worker initializes and
finalizes its ww ticket in the same task, then marks the context consumed.
Installation applies retained journal entries and completes maintenance before advancing `installed_seq`.
Success is signalled **after** request resources and `bind_inflight` are retired.
For destructive edits the ordering is old EXEC → bind installation → new EXEC.
An EXEC between two publications remains runnable on its installed generation;
a second destructive bind captures it as an older user. A second additive MAP
can install first while preserving that EXEC's view. Future EXECs never enter an earlier
bind's dependency snapshot. A zero-operation bind is an ordered pending barrier;
in this branch it also advances the generation, after prior users have finished,
without changing PTEs.

Pre-publication errors use the original rollback. After publication, rollback is
forbidden: descendants may have consumed or removed the new logical nodes.
Unexpected errors ban the VM. FIFO withdrawal clears every journal interval,
including mappings already absent from the latest tree, yields while invalidation
is pending, then commits old-node retirement without reversing GPUVA edits. A second raw
maintenance fence is allocated before publication for this error path. Failed
hardware retirement retains journals/pins in `failed_bind`; failed reservation
reacquisition retains the whole request and fails all pending outputs. Such an
unexpected lock error finalizes the attempted context in the worker; later drain
attempts do not reuse its finished ticket or allocate replacement storage. The
failed VM remains retained. This is not an online recovery mechanism. Error
signalling never certifies DMA retirement. Close reports incomplete drain to its
caller, which retains the VM/tables/VMID rather than reclaiming live resources.
Drain now drives the bounded withdrawal steps until the FIFO is empty or a
signaled-but-retained relock failure is visible. It sleeps outside VM/reset/BO/PT
locks between attempts and removes the final redundant work wake only afterward.
It cannot cancel the first delayed step and call that a completed drain.

Bind work runs on the device-owned `vm_bind_wq`, allocated with
`WQ_UNBOUND | WQ_FREEZABLE | WQ_MEM_RECLAIM`. Both dependency wakeups and PM/reset
retries target this queue. The reclaim flag reserves an execution context under
memory pressure; it does not guarantee replacement raw objects, fences or chains.
The queue is separate from `cpu_sync_wq`: bind retirement can depend on CPU-visible
completion, so sharing their sole reserved execution context could block progress.
This follows the execution-context and dependent-work guidance in Linux
`Documentation/core-api/workqueue.rst`.

Scheduler initialization creates the CPU queue, then the bind queue, before
initializing the scheduler or publishing the device. Failure unwinds every queue
already created. Scheduler cleanup is registered immediately after successful
initialization; probe failure cannot publish a VM without these resources.

The worker acquires reset read access before hardware mutation. Temporary
reset/PM `EBUSY` leaves a healthy VM queued for retry;
it does not ban the VM. A permanently unavailable device or failure to withdraw
keeps hardware resources quarantined. These rules have deterministic host
coverage, **not real suspend/reset or callback concurrency acceptance**.

Synchronous and experimental asynchronous binds use the same reclaim path.
Checking the installed leaf scans at most one table per candidate window and
adds no allocation, generation counter or engine state. This is a correctness
bound, not a performance claim. Parent directories remain allocated until VM
destruction; disabling reclaim or retaining a table through a cancelled plan can
also leave an empty leaf cached until another nonempty transaction or destruction.

Worker reservation tracking no longer allocates after publication. If an
async-only admission allocation fails before logical preparation, a pure UNMAP
is withdrawn from the experimental queue and retried through the synchronous
path; MAP and REPLACE retain their resource-error result. This ordered fallback
checks the previous mapping completion and the VM reservation's EXEC BOOKKEEP
fences under the VM writer and reservation locks before any logical edit or
generation allocation. It retains at most one pending fence, releases all
reservation/VM/reset locks, waits interruptibly, then reacquires locks and scans
again. EXECs accepted during the wait are included in the new scan; the final
check and mapping edits share the same locks. The scan requires no dependency
array allocation and has no 4097-fence snapshot limit. It still propagates any
failed fence visible in the locked scan, even behind a pending fence, and checks
the selected fence's final status after waiting. Error, interruption or a VM ban
on retry leaves mapping state and output publication unchanged. A prepared
maintenance fence remains owned across retries rather than being reallocated.

A zero-op fallback observes the same older-user ordering, then publishes a
completed barrier without a PTE update or generation increment. It differs from
a zero-op admitted to the async FIFO, which publishes a pending generation.
Nonempty destructive default synchronous binds also use this internal-user wait.
Pure MAP-only binds still scan for errors and wait preceding bind completion, but
skip pending queued EXECs and their active relay count. They preserve the older
view because no existing translation changes; emitted tasks remain protected by
`last_use` at the physical PTE layer. A zero-op default bind retains its
explicit-input contract and does not wait for unrelated VM users. Continued
EXEC admission can prolong a destructive synchronous wait; the rescan is a
correctness mechanism, not a bounded latency or starvation guarantee.

Dependency sets beyond the async cap use the ordered synchronous scan. Depleted
mandatory survivor, timeline and maintenance reserves can block in allocation
before taking submit locks; optional async-only metadata can select this fallback.
Invalid input, failed dependencies, VM ban, interruption and hardware errors still
propagate. This does not provide a wait-time bound or hardware-pressure acceptance.
Eviction/rebind, full teardown under memory pressure, broader hardware
ordering/error/close coverage, real PM tests and shared winsys adoption remain
open. Passing a software-input failure does not establish safe retirement
after a hardware fault.

## Verification

`tests/verify-vm-bo-v2.py` executes production callbacks/replay with independent
PTE and lifetime models. It covers logical-only rollback, complete replay,
partial forward writes, retained intermediate mappings, reverse failure and
allocation-free replay. `tests/verify-vm-bind-v2.py` executes the production
request/transaction code and checks phase ordering and output publication.
It also executes the ioctl's fallback routing with injected async admission
failure: old mapping/EXEC waits, EXEC admission during an unlocked wait, 4098
dependencies, failed/late-error fences, interruption, VM ban, zero-op barriers
and both default and fallback routing. Default MAP/REPLACE/UNMAP also exercise
pending success and late error, while zero-op default binds retain their separate
contract. Wait hooks check unchanged
logical/PTE/generation/output state, released locks and reuse of prepared storage.
The async fixture additionally executes actual dependency-cap failure and partial
snapshot cleanup followed by the production synchronous fallback for both UNMAP
and a zero-op barrier. It also publishes a second bind while waiting on either
old mapping or EXEC completion, verifies that the publisher returns before the
old dependency signals, and refreshes private/reserved owner generations before
applying the first request. Four private-owner allocation failures, interrupted
or banned reentry, and a newly published pending mapping are covered. The large
dependency regressions require no new dependency-storage allocation when capacity
is unchanged; each reserved context initialization may attempt the optional
one-pointer allocation described above.
The pressure slot remains exclusively borrowed across the wait; this change
does not guarantee progress for a producer that also needs that same slot.
These host models do not establish real scheduling fairness or hardware retirement.
`tests/verify-vm-pt-plan-v2.py` executes the actual table allocator/planner,
installed-only walker and installer: node/BO/reference allocation failures,
shared paths across transactions, creator cancellation, either cancellation and
installation order, refcount exhaustion, exact parent/attribute checks, no
publication before install, late parent conflict, prior-use failure,
allocation-free install and cancellation beside live mappings. It also executes
actual reclaim code to verify a retained installed path, delayed reclaim after
release, and exclusion of detached/unretired slots. The reclaim fixture checks
rollback restores both the exact PDE and the deferred-recheck obligation.

The fixed `tools/loonggpu-bind-replay.c` hardware runner uses the production XDMA
copy encoder and four 64 KiB BOs on LG200 with 16 KiB pages. Its cases are:

- `split`: replace the middle two pages, preserving both original edge pages.
- `conflict`: perform that logical replacement, then reject an overlapping MAP;
  copying the full source VA must still read the entire original BO.
- `remap`: UNMAP/MAP an alternate BO, split it and map original middle pages in
  the same batch; replay must retain the intermediate full mapping descriptor.
- `directories`: the split case with source, destination and IB in top-level
  slots 5, 6 and 7; the source copy crosses a 32 MiB leaf-table boundary.
- `ib-offset`: the same single copy packet at BO offset 16 KiB, replacing the
  first page at the IB VA with that offset.
- `ib-pages`: 257 repetitions of the known copy packet; 256 fill the first
  fetched page at IB BO offset 16 KiB, and one occupies a page of the alternate
  BO at offset 32 KiB. The IB crosses two logical mappings/BOs; all four BOs,
  including guards and unused IB bytes, are checked independently.

`tools/verify-bind-replay.py` reconstructs all four BOs and the exact packet
independently, including unused IB bytes. `tests/verify-bind-replay.py` validates
the runner's preparation and negative oracle checks without GPU access. Actual
hardware outcomes and source/module hashes are recorded in the workspace
WORKLOG and campaign artifacts; synthetic host output is not hardware evidence.
These cases do not establish asynchronous operation, fault/DMA retirement or
LG210 behavior.

The following pending mapped-EXEC cases record an older stale-rejection
contract. Their producer ordering assumes a destructive bind returns before
releasing the old EXEC input, which is incompatible with the current default
wait-before-edit path as well as the async path. They are historical evidence,
not current hardware admission cases; migrate their ordering/expectations before
running them again. Use the separately validated additive-MAP runner for the
new progress case.

- `pending-replace`: capture an EXEC behind a software fence, replace two source
  pages, release the fence and require `-ESTALE` with all BOs unchanged.
- `pending-conflict`: roll back a conflicting replacement batch, then allow the
  previously captured EXEC to copy the original source successfully.
- `pending-noop`: zero-op bind leaves the queued generation usable.
- `pending-error`: close the software timeline, requiring `-ENOENT` and no write.

The recorded four cases observed output dependencies pending for 150 ms. State samples bracket
producer release **after** bind admission. These particular cases isolate
internal old-EXEC dependencies; they do not cover pending explicit bind inputs. For software rejection, engine pointers/writebacks
and GPIPE fence sequence must stay unchanged. These software failures do not
establish hardware-fault DMA retirement. Host fixtures execute the actual VM
capture/check, resource cleanup, dispatch and bind functions; generation/update
errors must precede every modeled hardware effect, and dependency allocation
failure must release both BO and snapshot references.

`tests/verify-ib-snapshot-v2.py` runs the production logical capture, installed
walker/check, generation/fence capture and inline emitter with a separate
mapping/PTE/BO model. It covers later-page attribute corruption, holes, allocation
failure, bounds, adjacent mappings, pending logical admission, older installed
views, maintenance-fence separation and the optional inline source lifetime.
These are host contracts, not evidence of a running asynchronous bind queue.

`tests/verify-vm-bind-async-v2.py` executes actual experimental publication, worker,
dependency callbacks and drain with deterministic fences/work scheduling. It tests
old/future EXEC separation, an EXEC between publications, zero-op barriers, close
with an unresolved internal dependency, late errors, temporary PM quiescence, registration races,
retained relock failures, synchronous admission failures and the pure-UNMAP resource
fallback boundary. Transaction internals
are separately mocked in that fixture; `verify-vm-bo-v2.py` executes actual
published withdrawal across three separately owned, overlapping journals and
checks pin retention on unavailable hardware, partial clear or failed invalidate.
Neither fixture emulates GPU execution or real workqueue/ww-mutex concurrency.
The asynchronous fixture forbids allocation during modeled worker execution.
It additionally covers all four late-error source classes behind pending peers,
large input vectors, callback-storage OOM and reserved-slot reuse.
`tests/verify-vm-bind-dependencies-v2.py` executes the real callback helpers with
pthread fence locking. It holds callbacks in flight across concurrent disarm,
checks registration races, alias slots and all-source success. The model does
not establish real workqueue/ww-mutex fairness, reclaim, PM or hardware progress.
`tests/verify-bind-relock-v2.py --kernel-source <tree>` additionally executes the
specified upstream `drm_exec.c` and its header macros with the actual driver
relock helpers. Its allocator denies all worker allocations; modeled task/ww
locks exercise cold-context transfer, prelocked retry, shared reservations,
capacities beyond the default array and admission allocation failure. The ww
mutex itself is a model, so this does not establish real contention acceptance.

The fixed `tools/loonggpu-bind-async.c` runner uses the existing 16DW XDMA copy
packet and five 64 KiB BOs. Its finite cases are an older EXEC blocking a later
REPLACE, old EXEC before REPLACE before new EXEC, a pending REPLACE followed by
UNMAP/MAP with an EXEC between them, an internal dependency error, and close with
an unresolved internal dependency. Its pending windows exercise retained VM/EXEC
ordering; the native timeline runner separately tests pending explicit bind
inputs and dependent EXEC before producer release. The `reclaim-pipeline` case maps four regions in one leaf, queues
removal of an unused region, captures a copy EXEC and queues removal of all
remaining regions. The final logical tree is empty before the first removal
executes, and neither pending UNMAP holds a MAP plan. The middle copy must still
use the installed leaf. Final unmap must retire that leaf; remapping and another
copy then exercise its replacement. PT snapshots distinguish retained, retired
and recreated tables; the independent full-BO oracle checks both copies.
Build this runner with `tools/build-bind-replay.py --suite async --output <path>`;
it requires experimental `async_bind=1` and the existing external supervisor.
The first independent software producer gates the old EXEC. In `ordered-replace`
a second producer gates REPLACE; in `queued-unmap-map` and `reclaim-pipeline` it
gates the middle EXEC. Only after the old EXEC (and, in the latter cases, first
mapping update) completes is the intermediate snapshot taken. The second producer
is then released. A single released producer cannot establish that later work
remains pending, and the old destination already contains the first copy at this
checkpoint. The offline verifier checks distinct producer reports, release order,
and pending windows in addition to BO contents. For `reclaim-pipeline` it checks
logical/installed generations 3/1 → 3/2 → 3/3 → 4/4, leaf counts 1 → 1 → 0 → 1,
freed count 0 → 0 → 1 → 1, and all recreated PTEs.

Each producer forks before GEM mappings and closes its inherited DRM file, so it
cannot keep the tested file alive through inherited VMAs. Each pending interval
is observed for 150 ms; logical and installed generations are sampled read-only.

`tools/verify-bind-async.py` independently reconstructs all BO contents and packet
bytes. The close case compares buffers only before close, checks driver VM_BIND
cancellation and an unchanged external producer, then releases that producer
before waiting for the killed EXEC. Scheduler kill work retains its dependencies;
requiring its finished fence before releasing the input would form a test-owned
wait cycle. Queued EXEC cancellation accepts the exact scheduler ESRCH or relayed
ECANCELED outcomes; VM_BIND requires ECANCELED. All seven client VMIDs must be
available afterward. It makes no post-close BO readback claim. The host runner fixture
checks fixed inputs and corruption rejection, not GPU execution. The production
maintenance fixture exercises banned withdrawal, normal-path ban rejection,
prior-use/shared-update errors, unavailable rings, emission failure and timeouts;
the routing fixture checks causal error propagation on all three supported rings.
These tests do not establish resource-pressure guarantees, real PM/reset races,
hardware-fault retirement or LG210 behavior. Results and sealed inputs are in the
workspace WORKLOG and campaign artifacts.

## Device removal and synchronization boundaries

Device removal must stop bind work while reset access, rings, GART and completion
interrupts still exist. After `drm_dev_unplug()` excludes protected entry points,
`loonggpu_vm_bind_stop_all()` takes references from the VMID registry, including
VMs retained outside file IDRs. It bans all of them before draining each worker.
Drain synchronizes/removes the input callback and cancels delayed work even when
request retirement fails. Every VM is visited; one retained request must not
leave another VM's work alive during device teardown.

`loonggpu_file_close_all()` takes stable file references under the collection
lock and releases that lock before joining per-file cleanup. Entries remain
registered until cleanup completes; removal cannot miss an active postclose.
The all-VM stop serializes drain with close through per-VM admission. After it returns, scheduler cleanup destroys the
bind queue before stopping scheduler entities and the CPU completion queue. Even
retained VMs must have no attached dependency callback or delayed retry at that
point: flushing a workqueue alone cannot exclude future callback submissions.
Late postclose only frees the detached file wrapper. Failed hardware retirement
still retains VM/BO/VMID ownership; stopping software work does not prove DMA idle
or implement recovery of those retained objects.

Host fixtures execute scheduler initialization with mutex, either queue allocation
and scheduler failure injection, and exercise actual stop/drain with delayed
retries and retained VMs. Producer fences signal after queue destruction to check
callback detachment. The queue-lifetime fixture checks bind-before-scheduler/CPU
teardown. Workqueue allocation, scheduling and destruction are modeled; these
checks do not prove real reclaim, freezer or callback concurrency behavior.

Bind input handles capture only `struct dma_fence` through DRM syncobjs. They
are not the user-memory fences defined in `drm-vm-bind-async.rst`; there is no
address/value memory-fence input or long-running VM mode in this UAPI. The
upstream pre-return waiting requirement applies to memory fences, not these
dma-fences. Default synchronous bind waits them; experimental async bind retains
pending inputs for callback-driven worker execution. It checks every known input
error before waiting on any dependency. Selected timeline payloads are awaited
before their containing chains so payload failure wakes the worker even while
older points remain pending; success still requires chain ordering. Dependency
callbacks hold no reset/VM/reservation lock and consume no worker while pending.
Close detaches them before cleanup. Preparation errors remain synchronous;
unexpected errors after publication require output errors and VM ban/withdrawal.
Native timeline-point submission is separate from core syncobj transfer/wait
operations. `DRM_LOONGGPU_FEATURE_TIMELINE_SYNCS` advertises the optional
`DRM_LOONGGPU_SUBMIT_SYNCS` descriptor format; flags-zero arrays retain binary
replacement semantics. Capture retains output syncobj references and points; the
explicit admission-prepare step acquires all unpublished output chains before
logical publication, borrowing reserved storage for pure UNMAP and allocating
for other operations. Inputs retain the selected point's chain and its payload
error check; worker dependency completion is rechecked before installation. See
[input fences and completion](input-fence-contract.md) for ownership, caller
serialization, rejected descriptors and the limits of historical error retention.
This capability does not advertise asynchronous bind admission.

Admission validates captured inputs with the dma-fence status convention: zero
means pending, positive means successful completion, and every negative value is
a terminal error. Async admission accepts pending inputs and scans all captured
inputs for terminal errors; in particular a completed `-EAGAIN` must never be
accepted as "still pending" or confused with resource fallback. The private
fallback result is positive and distinct from every fence errno.
A selected timeline payload can already have failed while its chain waits on an
older point. That error is terminal, but a successful payload does not bypass
chain ordering. The dispatch helper converts pending to an error because dispatch
requires successful dependencies; it must not be used to distinguish pending
from failed input during asynchronous admission.

Default synchronous execution and resource fallback use the same all-input
error rule while sleeping: callbacks in stack or capture-owned overflow storage listen to every ordering fence and
distinct selected payload, so a late failure cannot remain hidden behind a
different pending fence. Successful payloads still await their ordering chains.
The wait allocates no storage, holds no admission/VM/reset/reservation lock,
and detaches all callbacks before success, error or interrupt return. The
pthread input-wait fixture covers wakeup races; the fallback fixture covers
preserved mappings/outputs and owner cleanup on late binary/payload failure.

An error observed before logical preparation leaves mappings, generations and
outputs unchanged, without banning the VM. The worker can observe late explicit
input, internal dependency or hardware errors after publication. The deterministic
fixture covers nonempty pending-input admission, aliased input/output syncobjs,
selected payload failure with a pending chain, successful payload followed by
chain completion, zero-op barriers, close cancellation, exact error propagation
and the synchronous fallback's unlocked input wait and owner-capacity recapture.
The independent timeline runner checks pending MAP and dependent EXEC before
producer release with a full BO oracle; it still requires hardware acceptance.

## Shared-object process concurrency and resource-pressure boundary

`tools/loonggpu-bind-parallel.c` is a finite two-process runner. Both workers
inherit one DRM file and its GEM handles, but create separate VMs, XDMA queues
and completion syncobjs. They map the two immutable source BOs in opposite
orders. Each round queues MAP, copy EXEC, source/destination REPLACE, another
copy EXEC, then UNMAP, without a host fence wait between those five phases.
A barrier starts both workers each round; a worker may rewrite only its own
outputs after all preceding fences complete. The shared IB uses the same known
16DW copy as the single-process runner.

The independent oracle checks complete source, IB and destination snapshots,
including IB padding. It validates both workers' phase ordering, successful
fences and explicit teardown, and reports overlapping ioctl intervals. The
parent additionally allocates all client VMIDs together after both workers
exit. Child/parent alarms, bounded pipe/fence waits and an external supervisor
bound each case. This tests shared-file process concurrency; it does not cover
independent DRM opens with PRIME import, prove a particular ww retry happened,
or establish scheduling fairness, PM/reset races or hardware fault retirement.
The companion host fixture checks both source parities, every binding stage,
exact packet bytes and corrupt-snapshot rejection before hardware admission.

Build either runner with the production XDMA encoder:

```sh
python3 tools/build-bind-replay.py --suite parallel --output /path/to/bind-parallel
# Omitting --suite preserves the single-process replay runner.
```

Create `worker0` and `worker1` inside a fresh artifact directory before each
`bind-parallel RENDER_NODE parallel-{1,4,16} ARTIFACT_DIRECTORY` invocation.
Run it under an external process supervisor and capture kernel health and page
tables before/after, then run `tools/verify-bind-parallel.py CASE DIRECTORY`.
The finite shared-file cases have hardware evidence with both default and
experimental async binding; this does not establish memory-pressure progress,
independent-file interoperability or recovery after reset. Evidence and current
acceptance limits are indexed in the workspace `WORKLOG.md` and status ledger.

The `prime-{1,4,16}` variants reopen the render node in each worker, drop every
inherited CPU mapping and DRM file reference, and import five BOs into each
independent file. An opaque syncobj export succeeds in the original file but
fails with `EINVAL` in each fresh file before creating any new syncobjs; this
is a control against accidentally sharing a file via `dup`. The parent drops
all exporter mappings, GEM handles, dma-buf FDs and its DRM file before either
worker submits. Each worker also closes all inherited dma-buf FDs after import.

After the concurrent rounds, worker 1 installs an additional mapping and waits.
Only then may worker 0 tear down its VM/queue/BOs and exit. The parent waits for
that process to exit before letting worker 1 execute, replace and unmap its
surviving view. The oracle checks this order plus every complete BO image. A new
DRM file then allocates all seven client VMIDs to check reclaim. Same-device
PRIME can return the original GEM object; these cases do not establish foreign
attachment/cache behavior, cross-driver retirement or memory-pressure progress.

The separate `tests/verify-bind-relock-v2.py` fixture executes the production
capacity prepayment, bounded UNMAP admission and worker relock functions with
upstream `drm_exec.c`. It covers 4096/4097/4098/8195 mapped owners, lock-contention
retry, aliases and splits at capacity, range edges, every growth allocation
failure and interruption. Public initialization is exercised with and without
its optional allocation succeeding, and unused contexts are finalized from a
different modeled task without creating a ww ticket. Tracking allocations and
calls to `dma_resv_reserve_fences()` are forbidden during UNMAP locking and
worker replay; optional initialization allocations occur before those phases.
The async fixture executes the production mapping capture/check and VM-idle
consumers with an empty EXEC reservation, a pending previous bind, success and
failure. The VM-use fixture executes actual destroy admission during the final
bind signal window and with an independently pending EXEC reservation. These
fixtures prove the source ownership/ordering paths, not hardware retirement.

Linux `Documentation/gpu/drm-vm-bind-async.rst` requires that unbind not fail due
to resource constraints, and permits synchronous execution under memory pressure.
A finite reserve cannot satisfy repeated consumption by itself: partial UNMAP
can increase the live GPUVA count, and exported completion/chain objects can
remain externally owned indefinitely. Waiting for those owners or reusing their
storage would introduce an ownership or progress dependency on userspace.

The implemented allocation policy for a valid **nonempty pure UNMAP** is:

| Resource | Policy |
|---|---|
| request/ops/objects/context arrays | ordinary private allocation first; failures borrow the VM-owned slot outside admission/reset/VM/BO locks, held through retirement; copied operations/syncs are retained; bounds are 1024 operations, 4096 native inputs (16 inline) and 16 outputs |
| native overflow input snapshot/callbacks | ordinary contiguous allocation first, with fixed 16-row blocks as fallback for validated nonempty pure UNMAP. Failure of both layouts returns `-ENOMEM` before descriptor capture or publication |
| survivor GPUVAs and pin records | ordinary refill first; on failure allocate only missing objects with `GFP_KERNEL` and `__GFP_NOFAIL`, before any batch pointer transfer or VM/BO lock |
| retained owner/admission/worker arrays | private generation for ordinary requests; on failure, UNMAP borrows the current spare prepaid by MAP/REPLACE under admission serialization; no reservation-fence slot request |
| async record/dependency snapshot | ordinary allocation or exclusive pressure reserve; failure/overflow selects synchronous scanning outside reset/VM/BO locks |
| async completion/second maintenance fence | finite independent reserves; allocation failure before logical preparation selects synchronous execution |
| synchronous maintenance fence | one individually allocated required object; blocking allocation on ordinary allocation/reserve exhaustion, before reset access or VM/BO locks |
| native timeline output chains | reuse only unpublished spares; async allocation failure returns all loans before fallback; synchronous UNMAP blocks for missing chains, before locks or publication |
| PTEs/journal | no new page tables for UNMAP; removed VAs embed their undo records; split survivors and pin records are already prepared |

Every blocking allocation is for one fixed-size object with a compile-time
`sizeof(object) <= PAGE_SIZE` assertion. No allocation of a batch array, owner
array, arbitrary userspace size, MAP-only object or optional async completion
uses `__GFP_NOFAIL`. Initial VM creation, MAP/REPLACE, mixed batches and empty
barriers remain fallible. Pure UNMAP does not allocate a MAP undo/new-VA object.
The first 16 input fence pointers and output capture records are embedded;
legacy handles use a bounded stack copy. Publication itself allocates nothing.
Native input counts 17–4096 first try a contiguous overflow snapshot and
callback array. A failed allocation for a validated nonempty pure UNMAP now
uses fixed small blocks: one pointer table and as many 16-row objects as needed.
Each fallback object is memcg charged and statically bounded to 4096 bytes.
Snapshot allocation can fail before admission. Operation and range validation
occur before this fallback is available to pure UNMAP.
All snapshot and callback storage is allocated before copying any sync descriptor
or looking up its exact point, so allocation fallback cannot reread mutable input,
drop a dependency, or reuse a live callback. The request owns the blocks through
synchronous wait or async retirement; partial capture failure releases all blocks
and acquired fence references. A single accessor serves both storage layouts.
The prior 17-input ENOMEM reproducer remains preserved in
`tmp/nvk-bind-fallback/large-input-gap/`; the fix and evidence are in
`tmp/nvk-unmap-input-storage/`.

This policy uses the documented small blocking allocation contract in Linux
`include/linux/gfp_types.h`, rather than an open-coded retry loop. All calls are
in process context, before reset/VM/reservation/spin locks and before publication;
the slot's preceding request has retired before another capture owns it. The
allocator may reclaim or wait indefinitely for the required retirement objects.
An oversized sync snapshot can fail before admission, when the caller can retry
the same request and all of its dependencies. Every accepted request already
owns its complete snapshot and callback storage.

Host fixtures model ordinary allocations failing persistently and required
allocations eventually succeeding. They execute 24 consecutive splits plus six
rollbacks while earlier survivors remain live, and verify exact PTEs, pins,
allocation/free ownership and zero mutation-phase allocations. Native-sync cases
exercise each of 16 missing chain slots and three generations of 16 outputs,
keeping all 48 published chains live beyond modeled VM destruction. The actual
async-admission/synchronous-runner fixture checks maintenance exhaustion and
fallback without premature output publication; the ioctl fixture also covers
default synchronous UNMAP and unchanged output on invalid ranges/failed inputs.
MAP/REPLACE and mixed-batch OOM keep their original error behavior.

These tests prove allocation-policy routing, ordering and ownership under the
host model; they do not simulate the Linux allocator, OOM killer, reclaim,
concurrent RCU, actual unplug or hardware pressure. Production async acceptance
still requires those relevant lifecycle/progress checks, foreign retirement and
reset/VMID epoch contracts. Ordinary captures and pending requests now coexist;
pressure borrowers still serialize on the bounded reserve through retirement.
The host proof does not establish concurrent ioctl fairness, real allocator
progress or production async admission. `async_bind` remains experimental and
disabled by default.

### Maintenance ring capacity

Before emitting its first packet, GPUVM waits for room for the entire maintenance
frame, including final 16-DWORD alignment padding and one mandatory empty ring
slot. The payload bounds are 10 DWORD for a VMID0 flush plus the maximum fence,
or 23 DWORD with VM_BIND, PGD low/high and the client-VM flush included. The
maximum fence bound covers both settings of the optional fence VMID switch.
Actual MMU and fence builders are exercised by the host fixture so these bounds
do not depend solely on a second handwritten encoder.

`loonggpu_ring_check_space()` requires reset access and `emit_lock` and makes
one MMIO capacity observation without staging or waiting. Success keeps the
lock through staging and kick/undo, so another producer cannot consume that
room. An impossible frame rejects before MMIO; temporary lack of capacity
returns `-EAGAIN`. That result has not allocated a sequence, armed a completion
or published any packet. GPUVM has staged no part of its frame at this point;
a producer with an already staged partial frame must finish or undo it before
releasing its publication lock.

GPUVM handles `-EAGAIN` by releasing both `emit_lock` and GART `update_lock`,
sleeping 50–100 us, then reentering shared-state validation. It rechecks errors,
completed generations and the entire current frame capacity under both locks.
A prior capacity observation is never a reservation across the unlocked interval.
The caller retains its raw prepared fence, PT and reset protection, and any
outer VM/BO reservation locks. New consumers cannot enter the protected client
VM, but an independent producer can publish while capacity is unavailable.

Synchronous GPUVM maintenance now shares one 200 ms jiffies deadline across
pending shared updates, the VM's own previous installation, ring capacity and
its newly published completion. The first such wait starts it; replacement of
the shared fence cannot grant another budget. Once it expires, a previously
completed current generation can still satisfy the request, but available ring
capacity cannot authorize a new frame. A frame already published can still
succeed at the deadline, including completion discovered by writeback polling.
A single clock snapshot determines each remaining interval, avoiding subtraction
underflow if a tick advances between the expiry test and subtraction.

This limits maintenance waiting rather than guaranteeing whole-call latency:
mutex scheduling, allocation and old-consumer draining retain their independent
contracts. The default installer now yields maintenance under the admission/
dispatch visibility contract described at the end of this document. Retention
metadata pressure now selects prepaid UNMAP storage, and rollback checks pending
users through the same lock-free wait/reentry boundary. The existing published async worker remains the intended
normal production path, subject to its outstanding acceptance conditions. Low
memory UNMAP keeps its required synchronous fallback; this change does not add
a second installation owner or enable experimental async by default.

Unused raw storage is freed exactly once when locally allocated, or remains
caller-owned when supplied. This applies to success through another producer's
completed-generation fast path and to new shared errors/timeouts. A capacity
timeout publishes no new completion and preserves the prior completion, dirty
state and installed epochs. Existing rollback and failed-retirement retention
remain unchanged. Normal ring emission still checks its own bounds; this change
is specific to GPUVM maintenance admission, not every producer's wait policy.

Capacity proves only that the frame fits under the established rptr contract;
it is not DMA retirement, TLB drain or a guarantee of fairness. The ring fixture
covers 42,240 deterministic boundaries (64/128/512 DWORD rings, every wptr, ten
payload sizes, staged counts 0/3 and three free-space boundaries), fresh
observations after hardware/producer movement, and actual MMU/fence packet
lengths. The production VM fixture covers 24 retry interleavings across client
and kernel callers, owned and prepaid raw storage, independent producer
success/error, and pending-fence budget exhaustion, plus finite full-ring retry
including jiffies wrap. MMIO, clock and locks are host models; they do not prove
real hardware pressure, scheduler fairness or reset concurrency.

### Live VMID capacity and independent progress

`tools/build-bind-replay.py --suite capacity --output <path>` builds the finite
`live-capacity` runner. Seven independently opened DRM files each own a VM/queue
and private BOs at the same three virtual addresses. Distinct source contents
make a wrong address-space selection observable. All seven VMs are mapped when
an eighth creation must return `-ENOSPC` without publishing output fields.

A bounded software producer holds client 0's known XDMA copy pending. The other
six copies must finish before that producer is released. Client 6 then withdraws
its mappings, destroys its VM, and creates a new VM with different source data;
all other VMs remain alive, including the pending client. The new VM and the five
surviving runnable clients perform copies before client 0 is released. Fresh
allocation of all seven VMIDs after cleanup checks that capacity was returned.

The independent verifier checks 110 complete 64 KiB BO snapshots, exact copy
bytes and padding, the three pending observations, ordered producer release,
7/6/7/0 PT ownership counts, unchanged surviving page-directory owners, and all
mapped PTEs. CPU preflight checks eight distinct inputs, 110 damaged-BO negatives
and nine lifecycle negatives. The runner and producer have finite deadlines;
external supervision and kernel/PT/health capture are still required. The two
expected exhaustion diagnostics report zero retained VMIDs and are distinguished
from unexpected kernel errors. This tests finite VMID capacity and isolation,
not allocation OOM, reclaim fairness, retained-owner retirement, reset recovery,
or foreign DMA completion. It introduces no new packet format.

### Synchronous old-user completion notifications

A synchronous mutation or async fallback registers one stack waiter before
scanning the locked VM reservation and mapping fence. It then drops admission,
reset, VM and reservation locks before sleeping. Every accepted EXEC completion
relay and published asynchronous bind contributes one active source to a small,
reference-counted VM wait state. Completing any source wakes registered callers;
the first error observed by each caller remains latched across admission retries
and reservation replacement. Success still requires a fresh locked scan of all
current users and no outstanding completion notifications. A successful peer
cannot authorize mutation while another old user remains pending.

This replaces waiting on one selected fence, which hid a later peer's failure
behind an indefinitely pending first EXEC. It uses no dependency array, new
allocation at wait time, user-count cap or polling. The wait state is allocated
at VM creation; each source holds a reference until notification. The active
count covers the interval between signaling the exact fence and sending its
notification, so a caller registering during that interval cannot miss an error.
No fence signal or status query runs under the notification spinlock. Per-caller
errors are not permanent VM poison, and failed completion is not DMA retirement.

The state contains no VM/device pointer. EXEC and bind relays clear their state
pointer before exposing a signaled fence; a local reference finishes notification
and is then dropped. VM teardown can release its owner while a completion tail
still runs. Caller unregistration joins notification under the same spinlock
before its stack storage disappears. Output publication and page-table ownership
remain unchanged. The existing direct-fence scan also rejects already completed
errors still present in reservations before this caller registered.

`vm-wait-v2` executes this notifier using pthread locks/completions: later-peer
success/errors, rescan error retention, two callers and 4100 sources, wake before
sleep, registration during completion, interrupt/unregister and VM-owner release.
Compiled mutations remove error retention, wakeup or source references and must
fail at runtime. Transaction fixtures retain their separate deterministic fence
models; those models do not establish notification concurrency on their own.

Finite LG200 hardware validation is sealed in `tmp/nvk-bind-wakeup-fix/`.
The exact earlier late-error binary now observes `ENOENT` while the first EXEC
is still pending, with unchanged mapping and no bind output publication. Its
success control still waits for both jobs. Ordinary managed XDMA copy, async
MAP/EXEC/UNMAP success and late-error chains, and a restored-default control also
pass full-buffer/PT oracles. This does not establish arbitrary foreign retirement,
reclaim, fault/reset/PM races or production async admission.


Finite asynchronous-to-synchronous fallback evidence is preserved in
`tmp/nvk-bind-fallback/`. An isolated diagnostic module returns NULL once at
(1) async completion acquisition or (2) captured-EXEC callback allocation.
These are controlled allocation outcomes, not actual allocator exhaustion.
Both sites pass success and late-peer-error cases with the real kernel: the
UNMAP task stack is in `loonggpu_vm_bind_request_run`, an independent pending
EXEC cannot hide the other EXEC's ENOENT, and a failed bind leaves outputs and
mappings unchanged. In successful cases a same-VM empty bind is admitted while
UNMAP waits; UNMAP later rescans and retires generation 3 after both users finish.
The diagnostic parameter is absent from the restored production module.
This covers those prepublication cleanup/wait branches; it does not cover the
separately validated large-input capture fallback, shared reserve exhaustion, global reclaim,
hardware ring-capacity pressure, or hung-DMA retirement.


The block-backed capture fixture exercises 17/32/33/4096 inputs under persistent
ordinary-allocation failure, including exact point/payload references, snapshot
ownership transfer and final-descriptor copy/validation/lookup/payload failures.
Pthread fixtures cover late errors, interrupted synchronous waits and running
async callback teardown through the same accessor. Four compiled negative
controls reject missing fallback, aliasing rows, leaked blocks and disabled policy.

Finite LG200 hardware evidence uses an isolated root-only one-shot diagnostic
that makes only the ordinary overflow allocation return ENOMEM. Both default
and experimental async modes pass 17/4096 inputs with success and a late final
input ENOENT while the first input remains pending. Caller syncobj payloads are
reset and handles destroyed after confirmed capture. Default errors preserve
mapping generation 1/1 and leave output unpublished; async errors retain logical
2/installed 1, ban the VM and retire the withdrawn mapping's pin, with the empty
leaf released at VM destruction. Success reaches 2/2 with no pins/leaves.
Three full 32KiB BO snapshots per case remain unchanged. Each case destroys its
VM and leaves no client VM or new MMU/IH/DC error. These eight cases use two
independent producers and repeated descriptor rows, not 4096 independent producers.

The final production module has no diagnostic parameter. Ordinary 4096-input
success/error and managed XDMA copy controls validate its normal path. This is
allocation-outcome injection, not actual global OOM/reclaim or a bounded allocator
progress guarantee. It does not establish hung-DMA retirement or production async
admission; async remains disabled by default.


## Emitted users outside bind runtime locks

GPUVM remains the sole owner of `last_use` and page-table state. With the VM
writer held, `loonggpu_vm_pending_use()` checks every engine for errors and
returns an owned reference to one pending hardware fence. Synchronous bind
releases admission, reset access, VM, reservations and PT locks before waiting,
then recomputes owner capacity and rescans all users before making any edit.
New dispatch during the unlocked interval is therefore not silently omitted.
The physical PTE layer retains its last-use backstop; this change does not
allow concurrent PTE mutation and engine execution.

The experimental async worker snapshots before reacquiring reservations. It
keeps the prepared transaction and unused exec context, arms an owned callback,
and returns without runtime locks. A 20 ms rescan observes other-engine errors
and enforces a two-second deadline started on the first pending observation.
The timer is armed before callback registration so it cannot replace an immediate
completion wake. Callback teardown joins an executing callback before dropping
its fence reference. Close, PM refusal and post-publication failure retain the
existing ban/discard/failed-DMA ownership rules. The default path remains
synchronous; this is not production async acceptance. Own maintenance completion
and failure retirement still contain locked waits and remain separate work.

Host evidence covers synchronous success/error/timeout/new-user/reset refusal,
async sequential engines/late error/deadline/close/PM/immediate completion, and
pthread callback teardown. These do not establish successful hardware overlap.
The first emitted-work experiment used an unvalidated 512 KiB IB containing
8192 repeated 16-DW XDMA copies. It reached the pending-hardware branch, timed
out, and automatic reset failed its XDMA ring probe. The case is quarantined in
`tmp/astra-r05-hardware-wait/quarantine/`; its runner was removed from the Mesa
suite. Do not retry it as a control. Root cause remains UNRESOLVED. That failure
required reboot; retained DMA backing/tables/VMID/module must not be forced free.

Timeout translation diagnostics now use the same GPUVM expected-PTE helper as
admission, including DMA addresses, mapping permissions and BO offsets. The
previous timeout-only calculation used a GART VA and unconditional WRITEABLE,
so its reported discrepancy was not evidence of translation corruption. This
is a diagnostic correction, not a fix for the XDMA timeout.


After reboot, the earlier stable module and the final candidate both passed the
existing two-copy control. A separate diagnostic build then deferred exactly
one XDMA fence notification for 300 ms only after hardware writeback had already
advanced; the existing per-job fallback was enabled at 700 ms to deliver it.
No new packet, large IB, PTE edit, force completion or freed DMA owner was used.
Default bind reached the pending-use branch and completed after notification;
experimental async returned immediately, kept its output pending, rescanned and
completed through its callback path. Both checked full images and retirement.
These are real-kernel fence-lifetime/wakeup checks with delayed delivery, not
proof of long-running DMA overlap or an explanation of the quarantined hang.

The diagnostic build was unloaded normally. The final uninstrumented candidate,
with original parameters and async disabled, passed the native two-copy control
and public Vulkan cross-submit plus explicit-dependency transfer cases on both
host-visible memory types. The original 8192-copy case remains quarantined and
its root cause unresolved. Exact versions, trace cleanup and evidence reside in
`tmp/astra-r05-recovery/`; production async and remaining locked maintenance
waits are still open.

## Shared GART maintenance waits

The global GART `update_lock` protects the shared completion reference and
installation generations. It no longer covers waits for old VM consumers,
an already published maintenance fence, or the caller's own maintenance fence.
The caller retains reset exclusion and, for a client VM, its PT lock; callers
may also retain VM and BO reservation locks. This is a narrower critical section,
not a fully asynchronous installation protocol.

A pending predecessor is referenced under the shared lock, then waited outside
it. Success reenters and recomputes shared generations and errors before staging
anything; failure returns the exact referenced predecessor. The old-consumer
wait likewise reenters and recomputes state. The retained PT lock prevents a new
consumer of that VM from slipping into this interval. The completed-generation
fast path still avoids waiting for an unrelated pending consumer when no update
is needed.

After kick, the producer waits for its own owned fence outside the shared lock.
An independent producer can now run after that hardware fence completes, even
before the original waiter returns. The original waiter publishes captured
global generations only if the shared fence still names its own frame, and
returns its own completion reference rather than the shared successor. Thus it
cannot overwrite newer success/error/pending state. Its VM installation remains
protected by the PT lock. A successor racing completion accounting can emit a
redundant maintenance frame; this change prioritizes correct state and ownership
over eliminating that redundancy.

The actual-production C fixture reproduces the old shared-lock obstruction and
exercises client/kernel callers with a successful, failed or pending successor,
old-user waits with a new shared error, predecessor success/error/timeout,
reference ownership and the completed-generation fast path. Six compiled
mutants fail runtime assertions. These deterministic CPU interleavings prove
the software boundary; they do not establish hardware DMA drain or fairness.

Hardware evidence and build/source hashes are in `tmp/astra-r05-gart-wait/`.
Default and experimental async modes pass the existing small-copy control and
two-process PRIME MAP/EXEC/REPLACE/EXEC/UNMAP test, including exporter exit and
one worker continuing after its peer closes. Exact image and fence checks pass,
and all seven client VMIDs can be reclaimed. Natural ioctl overlap does not
prove that every unlocked branch ran; the host fixture covers those branches.
After restoring default parameters, the small-copy control and public Vulkan
cross-submit test pass on both host-visible memory types: the second submission
publishes fresh staging and native output while the first input is still pending.
The seven finite cases check 9,043,968 bytes of complete BO images and canaries;
22 XDMA operations match the hardware writeback increments. No client VM or new
kernel/MMU/IH/DC error remains. No diagnostic hook is present in this candidate.

The later capacity retry change described above also releases both producer
locks between observations. Reset/PT/VM/reservation waits, failure retirement,
allocator pressure, fairness and production async acceptance remain open.
Failed-DMA backing and table ownership are unchanged.
The quarantined 8192-copy hang remains UNRESOLVED and was not rerun.


Capacity retry evidence is in `tmp/astra-r05-capacity/`. The old production
maintenance caller fails a lock-availability assertion at its modeled capacity
sleep; the new caller and actual nonblocking ring helper pass the deterministic
fixtures. Eight compiled negative variants are rejected at runtime, covering
both producer locks, deadline restart, repeated raw allocation, pending-peer
budget, unpublished-storage cleanup, padding and the mandatory empty slot.
The initial new lock oracle exposed a missing device backpointer in the host
fixture; that fixture initialization was corrected without changing production
behavior. The preserved initial failure is not a driver failure.

The complete 97 host contracts and 922 source checks pass; the native 7.1.7
module/MODPOST build matches the three production source files. Seven finite
hardware regressions on candidate `5186E2F9186E52958B6EB99` pass: default and
experimental async two-copy plus two-process PRIME controls, then the restored
default control and public Vulkan cross-submit cases on both memory types.
All 9,043,968 bytes of snapshots/canaries match; 22 XDMA operations match hardware
writeback increments. Original parameters are restored, with no client VM or
new kernel/MMU/IH/DC error. These normal-size cases do not manufacture a full
hardware ring and therefore do not establish pressure/fairness acceptance.

## Asynchronous installation steps

The experimental async worker now separates PTE application, maintenance and
journal retirement. `txn.pt_applied` prevents replay or repeated leaf reclamation
when a callback or watchdog resumes a request. Physical editor backstops still
check GPUVM `last_use`; old compatible EXEC views still pass the canonical
installed-sequence and exact-IB-PTE checks. Journals, reservation owners and
backing remain retained until successful retirement or failure quarantine.

GPUVM owns a persistent record pairing the exact maintenance fence with the
submitted PTE generation, reset epoch and whether the VMID was programmed. Each
PTE/PDE dirtiness site increments `pt_gen`. Successful completion clears dirty
state only if that snapshot is still current. A pre-reset completion cannot
establish the current installation; a current successful update is required
before detached tables can be freed. Generations are equality tokens, including
zero after wrap, not ordered fence sequence numbers. No pending frame permits
an unbounded number of physical edits through the existing last-use backstop.

Shared GART has its own captured table/reset generations paired with its fence.
Any preparer may account a successfully completed shared frame; the original
publishing task need not resume first. An old returning caller cannot overwrite
a successor's metadata. A failed or pending frame does not publish success.
Reset rebuild clears the shared record only after liveness checks and continues
to retain client failure/use fences. This supersedes the earlier optimization
limitation about redundant maintenance before the original caller accounts it.

`loonggpu_vm_flush_async()` performs one nonblocking maintenance step and polls
GPIPE writeback to cover delayed/lost IRQ delivery. Zero means the current
installation is complete. Positive `WAIT`, `RETRY` and `ALLOC` mean an owned
dependency, unavailable ring capacity, or a needed raw fence allocation. Every
negative errno is a failure, including `-EAGAIN` or `-ENOBUFS` reported by a
fence. The synchronous wrappers retain their zero/negative contract.

Before yielding, the worker finalizes its active ww ticket in the acquiring
task, retaining the tracking array. After dropping VM and reset locks it uses
public `drm_exec_init()` again and substitutes that saved array. The initializer's
optional temporary allocation may fail without losing the prepaid storage.
The next worker task starts a fresh ticket and reacquires the exact retained
owner set. This does not copy an active ww context or depend on DRM's private
initializer sentinel. The retained array's original private/reserve ownership
continues to determine final freeing.

The completion callback and a one-millisecond rescan wake installation progress.
A fixed 200ms installation watchdog starts at the first incomplete step;
contention and normal wakeups do not restart it. A hardware reset epoch change
starts a new watchdog budget, without replaying PTEs. This is not a hard realtime
bound on lock acquisition or scheduling. The prior owned dependency is rechecked by GPUVM after polling, before it can
account or free a newer installation. Pending snapshots survive shared-slot
replacement; their eventual errors also survive a temporary reset/PM refusal.

A second frame may be needed after reset or a later GART mutation. Allocate its
raw fence only when GPUVM requests it and outside runtime locks. Pure UNMAP uses
the existing reserve/required allocation path; MAP/REPLACE may fail allocation
and follow post-publication ban/discard semantics. No reverse logical replay is
allowed after publication. Completion is signaled only after retirement, and
error/cancel paths retain the existing failed-DMA protection.

Synchronous transaction maintenance and rollback readiness now yield runtime
locks, including retention-metadata pressure fallback. TTM/residency/PT
allocation and remaining collection serialization need separate work. Engine
preparation and final VM withdrawal yield runtime locks; scheduler preparation
and final dispatch also yield their worker when maintenance is pending.
Full pressure/fairness, active-DMA reset and PM/close acceptance remain
outstanding, so `async_bind` remains experimental and default
settings are unchanged. The quarantined 8192-copy hang remains UNRESOLVED.
Software and finite hardware evidence for this change is recorded separately
in `tmp/astra-r05-install-split/`; normal small-copy success does not establish
DMA-drain or all low-memory/PM guarantees.

Validation for the installation split uses the actual production maintenance,
transaction and async-worker functions, plus upstream Linux 7.2.2 `drm_exec`.
The upstream fixture switches worker tasks three times while denying the
optional initializer allocation, retaining the same tracking array and checking
all ticket/BO ownership. Deterministic cases cover generation wrap, old/reset
snapshots, exact pending/error dependencies after slot replacement, idempotent
replay/reclaim, capacity, requested raw allocation, UNMAP reserve, cancellation,
watchdog and temporary reset refusal. Eleven compiled mutants are rejected only
after their positive baselines pass.

The complete host suite initially exposed fixture adaptations; a later 96/97
run caught a real missing terminal release of the newly retained dependency.
After fixing that path, the complete async fixture and the final positive
baselines pass, giving 97/97 combined contracts. The final ready-guard fixture,
922 source checks and native module/MODPOST build also pass. Intermediate
failures and pre-fix mutation results remain separate from final evidence.

Candidate `31BCC366C3FFFBC80683405` passes nine finite hardware controls: default
and experimental async small-copy and two-process PRIME cases, public Vulkan
cross-submit cases on both memory types in both modes, and the restored-default
small-copy control. Independent full-image/canary oracles check 15,335,424 bytes;
26 XDMA operations match writeback increments. Read-only kretprobes observe 33
WAIT, 30 completed and one ALLOC step in async mode. These observations do not
prove hardware capacity saturation, all scheduling interleavings or DMA drain.
Four successful cases from the earlier development candidate are kept separate.

The final candidate has no diagnostic source hooks. All original parameters
are restored (`async_bind=N`, `stall_kick=N`, fallback disabled), tracing is
removed, and no client VM or new kernel/MMU/IH/DC error remains. Mesa source was
unchanged; all public Vulkan cases use the same fixed API 1.3.0 manifest in both
ICD variables with shader caching disabled. No reset, reboot, sleep, display
pattern or quarantined large-IB retry was performed.


### Retiring-leaf admission regression

The actual-C planning fixture covers two later MAP plans joining the same detached
leaf, both cancellation orders before and after maintenance, allocation failure
for either path reference, no partial publication when another new path precedes
the retiring reference, failed old use, exact rollback restoration, and eight
reuse cycles. The actual flush fixture separately checks successful handoff to
plan owners and retention on ENOMEM/EIO/ETIMEDOUT. These are deterministic host
interleavings with modeled completion, not hardware DMA-drain evidence.


The native candidate `53EFAE986DAA7307B47BCDC` passed ten bounded hardware cases:
default/async small-copy and two-process PRIME controls, both public Vulkan split
memory types in both modes, async `reclaim-pipeline`, and final default control.
The independent full-BO oracles checked 16,973,824 bytes; all 29 XDMA completions
matched writeback deltas. The reclaim case verifies ordered retained/retired/new
leaf states and a successful copy through the recreated table. It does not force
a later MAP into the hardware pending-retirement window; that admission branch
is established by the deterministic host fixture above. The full host suite
passed 97/97, source checks 922/922, and six compiled lifetime-rule mutants were
rejected after a successful positive baseline. Evidence is archived in
`tmp/astra-r05-leaf-reuse/` in the workspace. Default parameters were restored;
no client VM, diagnostic hook or new kernel/MMU/IH/DC error remained. Experimental
async remains gated; synchronous/withdrawal lock waits, pressure, fairness and
complete PM/close acceptance remain open.


### Published failure withdrawal steps

The worker preserves the original bind error separately from withdrawal progress.
WAIT, RETRY and ALLOC are positive internal steps, never substituted for that
public error. Each yield finishes the acquiring task's ww ticket, retains the
tracking array and journal/BO owners, and releases VM/reset/reservation/PT locks.
The exact returned dependency survives resumption even if no PTE was applied.
Raw storage replenishment targets the abort fence during withdrawal, with the
existing required UNMAP allocation policy. A fixed two-second withdrawal budget
begins at its first incomplete step and is not restarted by reset or polling.
It bounds retries, not lock acquisition, scheduling or required allocation.
Temporary reset/PM refusal (`-EBUSY`) does not immediately quarantine a cancelled
request. Once the VM is banned, its first access refusal starts a separate fixed
two-second access budget. Retries release all runtime locks, keep journal/BO
owners, and do not renew that deadline. Access restored at the deadline can
proceed; continued refusal at the deadline must retain resources. A previously
failed rollback already requires retention and bypasses this retry budget, so
each descendant does not incur another delay. Permanent unavailability
(`-ENODEV`) is terminal. The access budget is per request, not a global close
latency bound, and the maintenance-step budget remains independently enforced.

An error observed before PM refusal, or from the exact owned hardware fence,
keeps priority over later close cancellation. Once withdrawal begins its saved
public error is independent of later cleanup errors. Failure to obtain safe
access or finish withdrawal retains ownership; it does not certify DMA idle or
authorize freeing failed hardware resources.

Host fixtures execute actual GPUVM discard and worker/drain code separately:
old-use gating, clearing once, exact error preservation, original public errno,
shared-slot replacement, capacity retries, reset, raw-fence replenishment/failure,
close/drain and retained relock failure. The common actual-C GPUVM maintenance
matrix runs both ordinary and banned-retirement modes. These modeled failures do
not prove real failed-DMA shutdown. Production async remains experimental.


### EXEC maintenance and scheduler preparation

`prepare_job()` and dispatch share `loonggpu_job_lock_vm()`, which calls the
GPUVM nonblocking `loonggpu_vm_prepare_step_locked()` interface. The preparation
callback takes one step. A ready VM returns immediately after unlocking. WAIT,
RETRY or ALLOC releases reset/VM/PT before returning an independently allocated
fence to DRM scheduler; a device-wide unbound reclaim workqueue then completes
the bounded maintenance loop. Thus a job waiting for maintenance does not hold
its engine's scheduler worker or execution credit. Ready jobs require neither
that extra fence nor preparation work. This is one shared workqueue, not one
thread per job, and it is separate from CPU completion and cleanup workqueues.

The job owns only its exact dependency, unused raw storage, retry budget and
preparation completion/error. GPUVM still owns PTE generations, VMID programming,
submitted maintenance and installation completion. No engine/job gets an
installation cache. Every attempt rechecks explicit and captured kernel errors,
device access/readiness, VM ban, captured mapping generation and every IB page.
The exact previous maintenance error takes priority over later close/reset
refusal. The first incomplete step starts a fixed 200 ms retry budget spanning
preparation, worker scheduling and final dispatch; this does not bound lock
acquisition or memory allocation. The worker polls WB as well as IRQ completion.
It signals the private completion only after dropping all runtime locks and
publishing its final error. DRM's ordinary dependency callback wakes the entity;
the fence has a private context and cannot be elided or pipelined by the core.

Preparation is not a reservation across the scheduler's callback boundary.
`run_job()` must recheck under reset/VM/PT, retain those locks through the single
IB publication, and reject stale/failed resources before staging anything. A
new change in that gap returns WAIT, RETRY or ALLOC from one nonblocking
maintenance step. `run_job()` then queues final dispatch on the existing
preparation workqueue and returns the job's prepaid CPU completion fence. The
worker performs the bounded retry and complete revalidation before emission;
it relays hardware completion through the existing CPU completion path, even
when CPU cache work is disabled or the VM has no data BOs. Pre-publication
failure signals the exact error without publishing an IB. Ready submissions
with CPU sync disabled still return their raw hardware fence directly.

Admission prepays this independent completion allocation for every job, so the
final callback needs no new completion allocation. It contains no job/device
pointer and may outlive cleanup. Unlike preparation, deferred final dispatch
retains its scheduler execution credit until completion: this frees the
scheduler worker but does not permit another same-ring job to bypass that
credit. Ordinary mutex acquisition, emission and memory pressure remain outside
this nonblocking-maintenance claim; these results do not establish full fairness.

Entity kill can skip preparation and does not wait on its private returned
fence. Job cleanup first joins final dispatch before cancelling fallback work,
then joins preparation and CPU completion before releasing raw storage,
dependency, VM, BO, device or module owners. Cancellation joins or cancels the
final producer before force-completing hardware fences; an unstarted producer's
software completion gets ECANCELED without inventing hardware retirement. The
completion allocation can survive the job. PM first parks every scheduler and
drains preparation plus final dispatch while PARKING still permits reset readers, then takes the access writer and enters
QUIESCED. Otherwise an ordinary suspend could turn a queued preparation into a
spurious EBUSY failure. Reset stops dispatch and joins both work types before taking
its writer. Teardown destroys the preparation queue after schedulers can no
longer enqueue work and before ring/CPU resources are released. Probe unwind
releases every successfully created queue. PM/reset ordering here has host
model coverage; no new automatic sleep experiment is permitted.

The diagnostic `vm_flush_every_job` must not force another frame each time the
same step resumes. An exact dependency equal to GPUVM's current update fence
satisfies that request's force intent, while dirty PTE/GART/reset generations
still require their normal maintenance. A new caller without that dependency
continues to force a frame. ALLOC and capacity RETRY return no completion fence:
no new frame was submitted, and returning the old completed shared fence would
incorrectly label it as fulfillment of the new request. WAIT and error paths
retain their exact pending/failed dependencies and failure ownership. Successful
preparation carries this exact dependency to final dispatch, avoiding a redundant
force request in that gap.

Deterministic actual-C fixtures cover unlocked waits/allocation, scheduler
callback yielding, a modeled ready peer, exact errors, timeout including queued
time, transient access refusal, close, stale views, kill cleanup with an external
completion owner, all queue allocation failures and PM/reset/teardown drains.
Final callback/worker cases cover all three physical rings, exact failures,
wrap-safe shared deadlines, allocation refusal after admission and raw-parent
relay. Resource tests cover cancellation before/after emission, immediate
completion, errors and successful CPU visibility; a pthread lifetime test holds
the final producer while cleanup and module teardown wait. The actual Linux
scheduler dependency decision checks both pending and already completed private
fences. GPUVM's maintenance matrix separately covers normal
install, banned withdrawal and dispatch. These are software interleavings, not
proof of failed-DMA shutdown, real memory pressure or full scheduler fairness.


Final-withdrawal fixtures execute both the lock-yielding maintenance helper and
the actual unmap/owner-removal path with separate service models. They cover
pending/completed/failed exact fences, shared-slot replacement, reset plus
required storage replenishment, persistent rollback failure, unavailable access,
capacity, fixed deadline and clock wrap. Every returned dependency reference is
accounted independently of backing ownership. The old implementation fails the
unlocked-wait assertion. Successful finite close/VMID reuse is evidence for
normal retirement only; failed-DMA isolation and real low-memory progress remain
separate requirements.


Synchronous budget regression evidence is in `tmp/astra-r05-sync-budget/`.
The actual GPUVM function is exercised through 56 deterministic sequences over
client, identity and kernel-only callers, with clock wrap, shared-slot churn,
independent VM predecessor completion, capacity delay, exact-boundary success,
and own-frame timeout. The elapsed-time oracle does not use the production
budget helper. Before-publication expiry preserves raw storage and state;
after-publication expiry retains fence/DMA owners and the client ban. Initial
mutation testing exposed missing sensitivity to an overlong VM predecessor;
that case was added, and its oracle corrected to expect the exact VM fence,
not the unrelated shared fence. Five compiled negative variants now fail runtime
assertions. These modeled delays are not hardware pressure measurements.


Pressure capture eligibility is exercised through the actual capture and reserve
claim/release routines. Twelve request/vector allocation-failure cases cover
mixed MAP/REPLACE/unknown operations with both idle and occupied slots. Six
interleavings change the vector, fault its final copy, ban the VM or fail its
slot wait; 44 boundary/fault cases cover powers of two from 1 through 1024
operations. They assert no premature GEM lookup, mutation/publication, borrow or
wakeup for rejected non-UNMAP, and exact ownership cleanup. The previous source
fails this oracle. Existing required-allocation, owner-generation, handoff and
input-order tests continue to run, with reserved-request handoff using actual
UNMAP rather than MAP borrowing. The async fixture executes real VM reserve
initialization and checks all survivor/pin spares exist without MAP-only spares.
These are deterministic allocation models; normal hardware regressions do not
establish physical-memory-exhaustion progress or failure-DMA shutdown.


Prepaid MAP/REPLACE admission and worker setup also run through 24 actual-queue
cases: private MAP, private REPLACE, private UNMAP and borrowed UNMAP, each with
optional initializer OOM and normal/reset-refused/interrupted-writer outcomes.
The previous implementation fails the lock-free-initialization assertion. No
claim is made that all asynchronous admission allocation or lock waits have
been eliminated: dependency callback storage has a separate growth path
(described above), while residency and page tables
retain their separate allocation/error contracts.


The dependency-growth fixture executes the actual async admission/worker for
30 deterministic interleavings across REPLACE, pure UNMAP and zero-op barriers.
It adds or replaces old users while all locks are released, injects late EXEC
and explicit-input errors, ban/reset/admission failures, and fails both first
and later callback growth. An intervening additive MAP changes the predecessor
and owner bound; the returning request uses the new owner arrays and final
predecessor. Tests retain the old generation to detect stale-pointer use and
assert no active DRM context or premature reference capture at allocation.
Existing 4098-user, reserved-storage reuse, partial-reference-capture error,
callback teardown and synchronous fallback tests remain active. These are modeled
scheduling and allocation faults, not physical-memory-exhaustion evidence.

Zero-op coverage additionally checks the actual transaction's inline root
retention and overflow rejection, six async optional-init-OOM/reset/interrupt
combinations, and actual Linux DRM ww retry/alias/overflow and worker transfer
with allocations disabled inside locked phases. Dependency growth concurrent
with another MAP retains inline storage while adopting the final predecessor;
the barrier itself emits no PTE change. This does not prove physical OOM progress
or close the residency/PT allocation contracts for nonempty requests.

## Lock-only MAP/REPLACE admission

All bind operations now collect owners through `drm_exec_lock_obj()`. The
canonical completion remains `mapping_fence`; no bind path publishes a BO
reservation fence, so requesting one unused slot introduced a fallible allocation
under reset/VM/reservation locks without protecting a consumer. The non-prepaid
tracking fallback also uses the same owner traversal. Do not substitute
`drm_exec_prepare_obj(..., 0)`: Linux 7.2.2 `dma_resv_reserve_fences()` rejects zero.

This does not remove TTM's move fences: `ttm_bo_alloc_resource()` reserves
`TTM_NUM_MOVE_FENCES` during placement, before any move-fence publication. It also
does not change EXEC's BOOKKEEP publication, foreign access ordering, mappings,
rollback, retained owners or hardware maintenance. Full low-memory progress,
residency allocation and synchronous installation/rollback lock waits remain
separate contracts. Host tests compile actual Linux DRM locking/traversal and
the production bind collector, with modeled locks and allocation failures; they
do not prove real reclaim, scheduling fairness or failed-DMA retirement.

## Explicit destroy and collection progress

Destroy takes a lookup reference under the file-IDR lock, then releases that
lock before checking VM idle state or acquiring the PT lock to ban dispatch.
The idle check does not wait on a bind fence, but its VM reader acquisition can
wait for a writer; even this initial wait must not hold the collection lock.
Busy rejection drops only the lookup reference without banning or removing the
VM. Old consumer/ticket waits retain their previous ordering. The existing
per-VM `bind_admission_lock` serializes bind drain, the final IDR identity check, withdrawal and removal for
competing destroys of that VM. It is acquired without reset/VM/PT/reservation or
file collection locks. The async worker does not acquire it.

The file's VM collection mutex is released before `loonggpu_vm_unmap_all()`,
including its raw maintenance storage allocation and exact completion waits.
The IDR owner remains until withdrawal succeeds; on failure it and the VMID stay
installed for an explicit retry. On success the IDR entry is removed under its
collection lock, then the VMID and IDR reference are released. The last lookup
put follows admission unlock, so the serialization mutex cannot be freed under
its owner. A waiting destroy rechecks object identity, not merely the numeric
ID, before any withdrawal/removal: a replacement VM at that ID is unaffected.

Actual-ioctl pthread tests pause withdrawal while another VM in the same file
completes destroy; they also cover two callers of one VM, failed withdrawal
followed by successful retry, ID reuse and exact final references. Hardware
retirement is a controlled stub in this fixture. Existing GPUVM retirement
tests separately exercise the maintenance state machine and failure retention.
The same fixture now pauses both initial per-VM lock acquisitions. In each
case another VM completes independently; a competing destroy can also remove
and reuse the first numeric ID before the paused caller resumes. The lookup
reference keeps the old object alive, and the final identity check protects the
replacement. A busy idle check leaves the IDR owner and ban state unchanged.
These controlled pthread schedules do not prove real DMA shutdown or kernel
memory-pressure fairness. Per-file cleanup now also releases the collection
lock during waits (see reset-teardown.md), as does orphan withdrawal.
Synchronous bind installation/rollback waits remain separate work.


### Unpublished transaction boundary for EXEC

EXEC capture now acquires the existing per-VM `bind_admission_lock` before the
VM reader and holds both through reservation publication. It releases BO
reservations, then the reader, then admission. Interrupted acquisition releases
any already acquired lock. The post-lock ban check still precedes GPUVA/IB
capture. A bind waiting on explicit inputs or old users must release admission
before that wait: those producers may need to submit EXEC in the same VM.

Scheduler preparation and final dispatch try to acquire reset read access,
admission, the VM reader and the page-table mutex. Contention releases the
whole set. The worker checks dependencies and retries at 1–2 ms intervals.
A worker that still cannot get access after 2 s terminates the EXEC fence
with `-ETIMEDOUT`. This bounds the case where an allocating lock holder
enters reclaim and waits for the published EXEC. The maintenance frame keeps
its own deadline. Admission allocates the prepare fence, a raw maintenance
fence and the hardware parent before publishing the job. If another
maintenance frame is required, its worker uses non-reclaiming allocation.

The async installation worker remains outside
admission: its already published ordered transactions use their existing owner
and mapping completion contracts.

The consumer-side pthread cases model a transaction releasing the VM writer
while retaining admission and prove capture observes only final commit/rollback/
ban state, plus independent-VM progress and interrupted acquisition cleanup.
Those cases alone are not hardware installation or rollback evidence. The
producer implementation below now uses this same admission boundary.

## Default synchronous maintenance yielding

Before entering reset/VM/reservation locks, a nonempty synchronous request
prepays an existing async-record container (or borrows its exclusive UNMAP
reserve). It uses no second installation owner, worker, public fence or mapping
generation. If private retention metadata allocation fails, MAP/REPLACE return
ENOMEM before logical edits, PTE writes or output publication. A pure UNMAP
releases admission and claims the existing per-VM emergency capture slot. Its
previous borrower can therefore acquire admission to retire; cancellation or a
banned VM returns without editing mappings. After the claim, admission rechecks
the ban state and selects the current prepaid owner-array generation. The
request keeps the slot through normal retirement or exceptional retention.
No new NOFAIL allocation or separate recovery owner is introduced. Both private
and borrowed records use the same yielding installer and rollback readiness
path; there is no metadata-OOM branch into locked maintenance waits.

After logical preparation and initial PTE replay, the default installer uses
GPUVM's nonblocking flush step. WAIT/RETRY/ALLOC ends the drm_exec ww ticket,
releases reservations, the VM writer and reset reader, and keeps admission plus
the request's immutable retained-owner set. It sleeps briefly or replenishes
raw maintenance fence storage outside runtime locks. Resume initializes a fresh
noninterruptible ww ticket over the prepaid tracking array and reacquires the
exact retained set, including detached old BOs, before mutation or retirement.
No ticket crosses a yield; the optional drm_exec initialization allocation can
fail without losing the prepaid array. The same retained-lock helper serves the
experimental worker and default caller.

A single 200ms maintenance budget spans all steps and allocations; it does not
bound reservation/mutex acquisition or required UNMAP allocation. At expiry the
caller does not authorize another installation step/frame. Exact dependency
errors take precedence over timeout, reset refusal and relock failure. GPUVM
keeps owning and rechecking the physical installation generation; the caller
stores only its wait deadline and owned dependency. Success retires the journal
before publishing mapping_seq/installed_seq and user output.

If access is refused on reentry, or exact reservations cannot be reacquired,
there is no safe rollback/free assumption. The caller bans the VM, leaves the
entire request in the existing bind_pending FIFO and returns its causal error.
The container's private signaled stub is only drain's terminal-retention marker:
it is never published to users or used as installation success. The worker
recognizes this retained request and does not try to use an uninitialized ticket;
request_free leaves it intact, and drain returns EBUSY. Consequently normal
close retains VMID/backing/device owners through the existing failed-close
contract. The original error is recorded in the retained container and kernel
log. No forced-free or online recovery path is introduced. Temporary PM
`-EBUSY` now retries outside runtime locks within a fixed two-second access
budget. An exact dependency error arriving during refusal is retained; the
200ms installation budget is not restarted. Access returning after installation
expiry leads to rollback, not another frame. Persistent refusal or relock
failure still retains the whole request. This is not full PM/reset acceptance.

Ordinary errors with access and reservations available first call GPUVM's
nonblocking rollback-readiness check. Logical-only rollback needs no hardware
check. If PTE writes began, it polls the exact dependency and all VM last_use
fences before permitting reverse replay. Pending users cause the caller to end
the ww ticket and yield reset/VM/reservation locks, retaining admission and the
journal. Reentry uses the same exact-owner helper and a fixed two-second cleanup
budget, including temporary access refusal. Cleanup never overwrites the causal
ioctl error. Successful readiness under writer/reset/admission excludes new
hardware use until reverse replay; the old low-level last_use checks are then
immediately ready.

A failed dependency or expired cleanup budget quarantines the journal through
GPUVM's existing no-hardware discard branch. It neither edits PTEs nor frees
journal pins. All reservations are available, so unused preparation can retire;
the failed journal/backing remains VM-owned. Access/relock failure instead
retains the entire request, since even preparation cannot safely be freed.
No error fence or timeout is treated as DMA retirement. TTM/residency/PT
allocation, pressure fairness and failed-DMA recovery remain separate unfinished
work. This change does
not enable async_bind or prove DMA retirement. Zero-op default semantics and
pre-edit input/old-user waits are unchanged.

The actual default runner/installer and FIFO/drain are executed by the async
host fixture with modeled GPUVM services: 22 private/reserved cases cover
WAIT, RETRY, ALLOC, fixed deadline, ban, exact old-fence errors after slot
replacement, access refusal and relock failure. It checks no runtime locks or
ww context survive the sleep, admission remains held, outputs stay unpublished
until retirement, and failed owners survive drain. Retention-metadata pressure cases additionally check pre-edit refusal and
UNMAP reserve borrowing. The transaction fixture executes the actual
request destructor's retained guard; the separate upstream drm_exec fixture
executes the shared retained-set traversal and modeled ww contention. These
layers do not substitute for native DMA/PM/pressure evidence.


The synchronous retirement extension is covered by 28 installer cases and 18
rollback cases in the actual runner/FIFO fixture. These include access returning
before/after the installation deadline, a late exact error while access is
denied, rollback completion/error/timeout, clock wrap, changed last_use slots,
close ban, and access/relock failure. The fixture rejects reverse replay while
any modeled hardware user is pending or failed. A separate actual GPUVM
readiness helper test checks logical-only bypass, exact dependency precedence,
all-user readiness and no state mutation, alongside the existing real
commit/rollback/quarantine lifetime fixture. These are deterministic host
models; physical PM denial and failed-DMA cleanup remain unverified.


The metadata-pressure extension repeats the installer and rollback matrices
with a private UNMAP request whose retention allocation always fails: 42
installation and 27 rollback cases in total across private, preborrowed and
late-borrowed storage. It also verifies MAP/REPLACE refusal preserves prior
output and mapping generations, UNMAP cancellation/ban leaves no edits, and
owner-array growth while admission is released selects the new reserve
generation. The reserve-claim service in this fixture is modeled; the separate
transaction fixture executes the production slot wait/release and destructor.
These cases establish local ownership/lock contracts, not physical reclaim
fairness, sustained memory-pressure progress or failed-DMA retirement.


## Exact residency pin ownership

A preparation and each GPUVA (live or detached in a journal) now hold the exact
`loonggpu_vm_pin *` they own. MAP transfers the handle from its bind context to
the new GPUVA and clears the context handle. Split survivors consume distinct
preallocated records; the removed node keeps its original record until commit
or safe withdrawal. Reverse replay preserves that original handle. Cancellation
and node release consume only their own handles, under the BO reservation, and
clear them before putting the GEM reference.

The GPUVM pin list remains the common inventory for EXEC capture, cache work,
diagnostics and final teardown. It is not another VA map or an engine's
installation state. There is no search for the first record with the same BO:
aliases and preparations can have the same BO but distinct owners. Previously
all records were interchangeable resident pins, so equal aggregate counts hid
this distinction; the old behavior is not evidence of an observed migration
failure. Exact handles are a prerequisite for eventually giving preparation,
residency and accepted-use holds different lifetimes.

This change does **not** remove permanent mapping pins or permit TTM movement.
Before doing so, TTM eviction must revoke and retire installed translations,
GPUVM validation must reinstall the captured backing, and accepted/failed jobs
must retain storage for their full hardware use. Signaled BOOKKEEP fences may
have been pruned from a reservation; neither `ttm_bo_wait_ctx()` success nor a
scan of remaining signaled fences can establish that failed DMA has stopped.
Reverse BO-reservation to VM/reset acquisition must also avoid blocking against
the normal VM-to-reservation order. These are still open residency contracts.

The host GPUVA fixture executes the actual pin attach/add/remove functions as
well as the transaction callbacks. It checks record identity through all six
removal orders for three same-BO aliases, cancellation of a later preparation,
failed split preparation, reverse replay and retained journal paths, alongside
pin/GEM/VM_BO reference counts and allocation-free callback guarantees. TTM and
hardware services are modeled; these tests do not prove eviction, cache
visibility or failed-DMA retirement on a device.
