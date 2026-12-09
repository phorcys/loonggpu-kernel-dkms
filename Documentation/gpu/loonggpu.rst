.. SPDX-License-Identifier: MIT

=====================
LoongGPU LG200 driver
=====================

The ``loonggpu`` driver supports the graphics and display controller functions
of the Loongson LG200 GPU as found in the 2K3000/3B6000M SoCs.  One PCI device
exposes both functions; the driver binds the GPU function and consumes the
display-controller function through a device link, and registers a single DRM
device that provides KMS and render nodes.

UAPI
====

The userspace ABI is ``include/uapi/drm/loonggpu_drm.h`` and consists of nine
ioctls:

``DEVICE_QUERY``
	Static device facts (family, CU count, VA bits, GPU page size, VRAM/GTT
	size, queue limit, feature bits, software VM admission limit).

``GEM_CREATE`` / ``GEM_MMAP``
	Buffer objects.  A GEM handle is not a GPU address: it becomes visible to
	the GPU only through ``VM_BIND``.

``VM_CREATE`` / ``VM_DESTROY``
	A logical VM owns its page tables and borrows a host VMID on dispatch.
	``VM_CREATE`` also returns the client VA window it manages.

``VM_BIND``
	The only way to establish, replace or remove mappings.  A request is an
	array of operations plus optional input and output syncobjs; the output
	syncobj signals after the PTEs are written and the translation update has
	completed.  An operation is ``MAP``, ``UNMAP`` or ``REPLACE`` and carries
	an access intent (``READ``/``WRITE``/``EXEC``).

``QUEUE_CREATE`` / ``QUEUE_DESTROY``
	Execution queues, one per engine class: GFX, compatibility COMPUTE, BPIPE
	(2D) and XDMA (copy).

``EXEC``
	Submit indirect buffers to a queue.  Reachability is the mapping, so a
	submission carries no buffer list.  Input and output syncobjs express
	ordering; the driver never reorders work across a queue.

Every argument structure ends in an ``__u64 extensions`` field that must be
zero until an extension is defined, and every other reserved field must be
zero as well; unknown flag bits are rejected.  DRM core zero-extends a caller
structure that is smaller than the kernel one, which is why new fields are
only ever appended.

Driver design
=============

Memory management uses TTM.  Mappings are tracked by ``drm_gpuvm``: the GPUVA
tree is the logical truth, page tables are its hardware representation, and
``drm_exec`` serialises the reservations a bind or a submission needs.  The
driver keeps the following invariants:

* a host VMID can move between page tables once its previous hardware uses
  retire. Dispatch installs the new directory and invalidates translations
  before publishing work. With native compute enabled the host uses slots
  1 through 3, firmware uses 4 through 7, and slot 0 serves the kernel;
* a bind request captures an immutable snapshot of its operations, its objects
  and the fences it depends on before it changes anything;
* a submission captures the objects and indirect buffers it reaches, checks
  that the installed view still covers them, and waits for the bind fences it
  captured rather than for a global "last bind" timestamp.

Submission uses ``drm_sched`` with one scheduler per physical ring.  Jobs are
fenced with dma-fence objects and, when userspace asked for it, a timeline
syncobj.  A reset stops every ring before recovery; the engine reset itself is
device-wide.

The display controller is programmed with atomic KMS and native
``drm_bridge`` operations; the driver does not carry a private display
framework.

Known limitations
=================

* LG200 only.  LG210 and other generations are not supported by this driver.
* CPU and GPU page sizes must both be 16 KiB; other CPU page sizes are
  rejected at probe time.
* Mapping objects are currently kept resident: the driver pins them and does
  not yet implement eviction or rebinding.  Memory pressure therefore ends in
  an allocation failure instead of a migration.
* The compatibility COMPUTE queue runs on the GFX ring.  A native compute
  queue uses the distinct COMPUTE_NATIVE type. Its creation returns
  EOPNOTSUPP while FEATURE_COMPUTE_QUEUE is clear. The device queries
  COMPUTE_MAX_PROCESSES and COMPUTE_MAX_QUEUES_PER_VM report the configured
  native admission limits and return zero while native compute is unavailable.
* Whether a completed fence proves that the engine has stopped accessing
  memory is not established; reset and teardown therefore keep owners alive
  instead of assuming that a fence is a DMA-stop proof.
* The BPIPE and XDMA encoders accept only the linear forms listed in
  ``docs/bpipe-xdma-capability.md``: 4-byte-aligned packed 32-bit surfaces with
  dimensions up to 65535 for BPIPE, 8-byte elements for XDMA copy when the
  addresses and length allow it and 4-byte elements otherwise, and 4-byte
  elements for XDMA fill, both split at 65535 elements per packet.  Rotation,
  tiling, blending, overlapping copies and format conversion are rejected, and
  a copy that is not 4-byte aligned falls back to a CPU copy.

Testing
=======

``tools/run-all-tests.sh --kernel-source <linux>`` runs the host gates: the
contract cases under ``tests/``, the generated-header check, the Mesa UAPI copy
check and the in-tree export.  ``tools/build-native-module.py`` compiles the
module against a prepared kernel tree without installing it.
