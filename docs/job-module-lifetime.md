# Pending jobs keep their implementation loaded

A DRM file pins the module through `DEFINE_DRM_GEM_FOPS`, but file close may
return while a scheduler-canceled job still waits for a foreign fence. GPUVM's
DRM device reference retains object memory, not module code. The scheduler's
killed-job work can later invoke our `free_job`, which also uses GPUVM and TTM
callbacks. Completed output fence detachment does not protect this pending path.

Each accepted EXEC takes one module reference before arming/publishing/pushing
the job. The submitting file already pins the module, so `__module_get()` is
valid and cannot introduce an admission failure at publication. Earlier refusal
paths take no job module reference. Queue destruction or file close does not
drop it: the job may still own dependency callbacks and resources.

Scheduler `free_job` transfers cleanup to a module-wide reclaim-capable workqueue.
For core killed-job callbacks, `free_job` detects `current_work() ==
&job->base.work`; cleanup first flushes that producer work. This waits for the
module callback to return even if cleanup starts before `queue_work()` returns,
without depending on compiler tail-call optimization. Ordinary scheduler workers
are drained by scheduler fini; process-context teardown must not wait on itself.
The worker first joins deferred final dispatch, which can still arm fallback
and CPU-sync work. Only then does it cancel fallback and join preparation and
CPU-sync work, release BO/input/output/IB state,
clean the scheduler job, drop GPUVM/queue references and free the job, then
drop its module reference. Cleanup cannot depend on a work item embedded in
the device surviving explicit device removal. The queue exists before PCI
driver registration and is destroyed after both PCI drivers unregister; init
failures unwind it as well.

The queue is also an execution barrier. If module exit starts immediately after
the last worker's `module_put()`, destroying the queue waits for that worker to
return before module text can disappear. A bare last-reference put without a
drainable callback owner would not establish that boundary. Scheduler fini
flushes already queued cleanup before destroying CPU-sync/ring resources.
This flush does not wait for killed jobs whose foreign dependencies have not yet
signaled; their module references still prevent ordinary module unload.

Consequently normal `rmmod` returns busy while an accepted, unretired job remains,
even after every DRM file has closed. Once dependencies resolve and cleanup
finishes, that extra reference disappears. A completed externally retained
sync_file does not itself retain this module pin. No foreign fence is forced to
signal, and cancellation preserves the scheduler's dependency ordering.

Host tests execute the actual publisher, cleanup and module init/exit code. A
pthread schedule first holds the killed-job producer tail, then separately
holds the deferred dispatch producer while cleanup retains the module reference.
It finally stops the last worker immediately after its module put and
checks that module exit waits for its tail. Separate resource/publication tests
check ordering and balanced acquisition. The fixed `loonggpu-job-module` runner
submits only the known zero-IB control, closes its DRM file while an input remains
pending, then waits for a bounded supervisor command to resolve that input.
The supervisor may attempt only ordinary non-forced unload after checking that
the job is the remaining module reference; it must abort if that pin is absent.

This protects normal module unload, not arbitrary live-handle PCI unbind. PCI
removal can still explicitly finalize hardware subsystems while jobs/files own
software objects. The file registry now drains queue/VM collections before explicit teardown,
but core GEM release, hardware-stop failure and DMA retirement, late cleanup's
subsystem access, TTM/boot guard handling and the
complete unplug protocol remain separate requirements. The module pin must not
be presented as proof that those device resources remain usable.
