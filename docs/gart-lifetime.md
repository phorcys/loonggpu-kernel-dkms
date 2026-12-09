# GART publication and CPU backing lifetime

TTM calls `delete_mem_notify` before destroying a BO's TT pages and resource.
This can run during core GEM release, before driver postclose, or from delayed
TTM deletion. The file registry mutex therefore cannot protect GART table
access. Checking `ready` before accessing `bo` also leaves a window in which
teardown can unmap or free the table after the check.

The owned `gart.bo` and the RCU-published `gart.active_bo` have different roles.
Initialization publishes the latter only after the table and safe page are
mapped, pinned and initialized. Bind, unbind, mapped checks and legacy VMID0
PTE reads capture this alias within an RCU read section and finish all backing
accesses before leaving it. These helpers neither sleep nor take a reservation
or maintenance mutex. The table size and safe-page address stay unchanged
until all captured readers have finished.

Finalization withdraws the alias, waits with `synchronize_rcu()`, then releases
the update fence and unmaps/unpins/frees the owned BOs. Late callbacks see no
active table. Failed initialization never publishes one. The table and safe page use the shared BO unpin helper, which takes a
non-interruptible reservation without a ww context. A pending signal cannot
leave their pins behind during final managed cleanup. Lifecycle
callers must exclude concurrent init/fini and new hardware work. The containing
device must also remain alive: this alias does not acquire a device reference.

This protocol protects CPU backing pointers. It does not serialize overlapping
PTE changes, retire GPU DMA, flush GPU translation caches, or recover a failed
hardware stop. GPUVM still owns mapping serialization and shared table/update
generations. No engine owns its own copy of page-table validity. Diagnostic
raw table readers retain their existing unplug/reset or scheduler/probe
lifecycle exclusion; the RCU helpers cover callbacks outside those gates.

Linux 7.2.2 comparisons:

- `ttm/ttm_bo.c:ttm_bo_cleanup_memtype_use` establishes the deletion callback
  ordering, including delayed destruction.
- `amd/amdgpu/amdgpu_gart.c:amdgpu_gart_unbind` uses `drm_dev_enter` to exclude
  unplug. That gate alone does not cover this driver's local initialization
  cleanup without an unplug event.
- `xe/xe_hw_fence.c:xe_hw_fence_irq_finish` waits for RCU readers before
  discarding externally captured storage. This is an ownership comparison,
  not evidence that Xe has the same GART implementation.

`verify-gart-lifetime-v2.py` compiles the actual GART implementation and struct
against a host model. It covers six allocation/map/pin failure points, final cleanup under a modeled pending
signal, bounded PTE operations, and four deterministic schedules where
bind/unbind/read/mapped access crosses table retirement. It checks that old
accessors finish before unmap and late accesses reject the unpublished table.
The pthread model is not a proof of kernel RCU or hardware DMA concurrency.
Hardware results and their exact scope are recorded in the root WORKLOG.
