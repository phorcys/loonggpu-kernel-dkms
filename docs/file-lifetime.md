# File collection ownership during removal

DRM minor acquisition and the driver open callback are separate operations.
Open therefore holds the DRM unplug SRCU gate until it has initialized and
registered the file-private object. Removal cannot finish draining that gate
while an admitted open is still publishing its queue/VM collection.

A DRM-managed file mutex protects the driver's file list and the transfer of
collection ownership between postclose and removal. It survives PCI detach
until the final DRM-device reference is dropped. Each linked file owns its
queue/VM IDRs; unlinking means those collections have already been cleaned.
The wrapper and its own mutexes remain owned by the DRM file until postclose.

After unplug drains open/ioctl readers, removal takes the file mutex. While
scheduler, VMID and maintenance resources still exist, it bans/drains all VMs,
including retained VMs outside file IDRs, and then cleans each file's queues
before its VMs. Existing VM close retains resources whose DMA retirement fails;
this change does not replace that with unconditional freeing. Normal postclose
uses the same mutex and cleanup helper. It either finishes before removal, or
finds its collections already unlinked and releases only the wrapper. It does
not skip owned IDRs merely because the unplug flag is set.

Lock order is file mutex before entity/VM/reservation operations. Worker and
final queue/VM destructors do not acquire the file mutex. Removal first waits
for the SRCU readers, without holding the file mutex; open takes SRCU before
the file mutex. This avoids waiting for an admitted open while blocking its
registration. Postclose's cleanup and the global bind drain are serialized by
the same file mutex, so they cannot independently drain the same VM concurrently.

Host tests execute the driver open/close/registry and teardown functions with
modeled DRM/queue/VM services. Deterministic pthread schedules cover open against
unplug and both close/removal lock orders, plus failure unwind and late close.
Queue/VM inner retirement and real SRCU are covered separately, not established
by this model. The idle-file hardware runner creates two empty VM/queue pairs,
without user GEM handles, mappings, jobs or foreign dependencies. A supervisor
may remove the device only after verifying this exact state; the runner checks
that guarded ioctls return ENODEV, then closes both files before rebind.

Full live-object unplug remains a separate requirement. In particular DRM core
releases GEM handles before postclose, outside this mutex. Exported BOs, mappings,
late job cleanup after explicit subsystem teardown, failed hardware shutdown,
retained-VM recovery and busy TTM managers need their own lifetime/retirement
contracts. Empty-file acceptance cannot certify those cases. GPUVM remains the
sole owner of mapping/page-table state; this adds no per-engine mapping state.

## Failed VM retirement retains the containing device

A failed close already preserves the VM's mapping pins, tables, fences and VMID.
The former file-IDR GPUVM reference now explicitly belongs to its retained
`vmid_vm` entry, marked by `vm->retained`. This entry stays in the GPUVM registry
so bind-work draining and diagnostics can still find it. No extra per-engine
mapping state is added. Linux 7.2.2 `drm_gpuvm_init()` itself holds a DRM-device
reference until after the driver's vm_free callback returns; a GEM pointer alone
would not provide that guarantee.

Before file cleanup returns, the driver acquires one permanent module reference
and one independent DRM-device reference per affected device. A module-wide
mutex serializes the allocation-free operation and publishes a list entry keyed
by PCI domain, bus and devfn. The caller is specifically file VM cleanup: the
DRM file still pins its fops module during postclose, including removal racing
close. Linux file_table.c calls fops_put only after f_op->release returns.
Neither final drmm cleanup nor module exit may call this acquisition helper.
It must not resurrect zero-ref devices or a module whose exit already began.
The extra device owner makes retention independent of later VM refactoring.

On PCI remove, reset/display/scheduler cleanup and the best-effort hardware stop
still run. If failed VM retirement was recorded, only software ring work and
MMU fault work are drained afterward. IH/ring/GART/VMID actions remain registered;
the permanent device reference also prevents final TTM and MMIO cleanup. TTM
callbacks therefore keep their containing device and module, and pinned backing
retains its owner. This branch is reached whether the failed VM was closed
earlier or discovered by remove's file cleanup. It does not infer retirement
from successful CP stop or from error-signalled fences.

Reprobe through this driver checks the retained address list before linking the
DC supplier, enabling PCI, setting bus mastering or allocating new buffers. A
new pci_dev object for the same domain/bus/function is also refused; unrelated
addresses remain admissible. This check is not a guarantee about another driver
or an administrator overriding the driver binding.

While the device remains bound, the delayed reaper and guarded VM_CREATE path
can release an orphan once the normal retirement checks succeed. They never
clear failed fences or rollback quarantine to obtain capacity. After the last
orphan retires, the device/module retention pair and reprobe exclusion are dropped.
See `reset-teardown.md` for locking, delayed-worker ownership and removal drain.

No forced release/recovery operation exists for failed native DMA retirement or
a permanently unplugged retained owner. Reboot may still be required in that
state, and normal module unload remains blocked while the retention pin exists.
Recovery must first prove native DMA retirement, then drain callbacks and release
storage/device/module references in order. A successful CP reload or an arbitrary
delay cannot authorize release of failed hardware ownership.

Host fixtures execute actual retention, probe-address checking, remove branching,
ring software quiesce and VM-close ownership calls. They cover both close/remove
orders, eight concurrent repeat retainers, exact-once reference acquisition,
last external reference loss, same-address replacement versus unrelated devices,
and successful teardown without retention. Inner DRM/module/PCI primitives are
modeled. Normal hardware regression exercises healthy close/remove/rebind only;
no failed-DMA retention or arbitrary active-DMA unplug is claimed as HW-tested.

Still unresolved: an empty-device hardware-stop failure during module exit and
failed probe before any user VM exists cannot acquire ownership through this
file-lifetime path. Generic TTM-manager failure and full live imported/exported
BO teardown are also separate. The persistent stop errno exposes those errors
but does not yet protect all their backing. Do not widen this scoped protocol
into a claim that every failed hardware shutdown is safe.


Finite integration evidence in `tmp/nvk-retained-reaper-hw/` covers temporary
final-withdrawal failure after a completed LG200 XDMA copy. An isolated diagnostic
rejects VMID1 withdrawal with EAGAIN before any PTE edit; file close retains the
mapped VM, then a real delayed-worker retry observes the same failure. Clearing
that diagnostic permits normal maintenance and ownership release without a new
userspace ioctl. The old BOs remain mapped only through independent dma-buf
observers, so the original GEM VMAs cannot postpone postclose.

Three cases cover autonomous reaping, independent VMID2 copy while VMID1 is
retained, and healthy reset while the orphan remains retained. Full source,
destination and IB images are unchanged after retirement and numeric VMID reuse;
new copies complete correctly. Normal module unload/reload after all observers
close also succeeds, checking that the extra retention module pin was released.
These are transient pre-edit retirement failures, not failed/unfinished hardware
fences, allocator reclaim, active-DMA unplug or a hung-engine recovery proof.
