# Queue objects and scheduler entities have different lifetimes

A submitted job owns a queue reference, and a queue owns a GPUVM reference.
Closing a DRM file therefore cannot depend on the final queue reference to
detach its scheduler entity: a pending foreign fence may keep that reference
alive indefinitely. Conversely, detaching an entity must not free resources
still owned by jobs waiting for their dependencies.

Each initialized entity is registered in the device's `entities` list before
its queue ID becomes visible. `entity_lock` serializes registration, entity
finalization and the last queue reference's cleanup. It is a DRM-managed mutex,
so it outlives the scheduler's explicit remove action. GPUVM's own reference to
the DRM device keeps this lock's containing allocation alive while queues/jobs
retain the VM.

The list owns no extra queue reference. A last-reference destructor takes the
same lock before unlinking or freeing the queue; a device-wide traversal can
therefore safely visit even a queue whose kref has reached zero while its
destructor waits for the lock. Finalization removes the node and is idempotent.
The last job subsequently releasing the queue never touches an already-freed
runqueue. The lock is released before dropping the queue's GPUVM reference.

File close finalizes each entity still in its queue IDR before dropping the IDR
reference and before VM close. It does not call `drm_sched_entity_flush()`, whose
non-exiting-task path is an unbounded wait. Core entity fini removes the entity
from the scheduler and synchronizes with an active scheduler dispatch, then
arranges asynchronous cancellation of queued jobs. Those jobs still wait for
their captured dependencies before completing with `-ESRCH` and freeing driver
resources. A canceled output remaining pending after file close is intentional.

Explicit `QUEUE_DESTROY` retains its existing asynchronous contract: removing
the handle does not cancel already accepted jobs, and the final job releases
the entity. Such queues stay in the device entity list even though no file IDR
contains them. Scheduler teardown finalizes every remaining registered entity
before calling `drm_sched_fini()`, including these queues. Teardown's caller has
already excluded new ioctls; ordinary queue destroy does not race entity fini
against an EXEC that has already captured a queue reference.

`queue-lifetime-v2` executes the actual registration, close, destroy, final
release and scheduler teardown functions. Its host model covers pending job
references, both last-release/device-stop lock orders and late cleanup after
runqueues are gone. `queue-lifetime-runner` checks the known XDMA packet inputs
and the independent observation-file plumbing. The hardware runner uses an
independent DRM file with PRIME-shared observation BOs, so its CPU mappings do
not postpone postclose on the submitting file. It keeps the producer bounded
and compares all BO bytes before close, while pending and after completion.

This implements entity ordering, not complete live-handle device removal.
Removal now drains registered file-owned queue/VM collections before subsystem
teardown; late postclose frees only the wrapper. See [file lifetime](file-lifetime.md)
for serialization and the empty-object test scope. Accepted jobs pin the module
through a drainable cleanup worker, so normal module unload cannot
discard their pending callback code; see [job module lifetime](job-module-lifetime.md).
Hardware-error DMA retirement and late callback access to explicitly removed
subsystems still need the remaining GPUVM/TTM removal protocol before testing arbitrary live-object
unplug. Detaching entities does not prove that previously emitted DMA stopped.
