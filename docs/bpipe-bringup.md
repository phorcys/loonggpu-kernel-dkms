# LG2xx BPIPE bring-up

The v2 `gpu/` build enables an independent BPIPE ring at hw init on LG200; it
is no longer a module switch. The ring carries the validated fill packet from
the Mesa transfer path (colour clears and whole-level depth clears) and an
EXEC queue is available for client-VM bring-up as described below. The
implementation does not claim that all 2D functionality is complete.

## Hardware contract and generation boundary

The vendor snapshot at `../loonggpu-dkms-vendor` commit
`a632f5b1cde8f107585386ab6e88fbb76ae1ee37` explicitly admits both LG200 and LG210
in `bpipe_draw_cs_copy()` and its fill/GTT/VRAM tests. Both use MMIO byte offsets
0x30/0x34, ICMD MOP 2 with bind/size/unbind SOP 1/2/3, and EOP IH source 0x02.
The native draw state is 648 bytes (162 dwords), including 128 fill-pattern
words; the old comment ending the pattern at 0x25c does not match its C layout.
Copy IBs contain CTXR, CFGW, state, DRAW, SYNC mask 0xf, then padding to eight
words. Ring frames use the separate SCMD32 VMID/IB/WB32/DBAR/INTR protocol.

The explicit dword encoder is compared against the frozen bitfield snapshot in
`tests/reference/bpipe-encoder.inc` (taken at tag `frozen-vendor-refs`).
The tested subset is linear 32bpp storage: nonoverlapping copy/blit uses the
legacy 0x60a source and destination swizzles; solid fill uses the vendor 0x688
destination swizzle and constant blending. Input bounds are checked before writing
any IB word. GPU address space is limited to 40 bits. Those checks do not prove
BO ownership or exclude aliases: the current runner supplies independent owned
BOs; a future user path must use the VM/BO submission contract.

LG200 hardware passed this subset. Shared vendor code is evidence of a shared
software contract, not LG210 hardware validation. The user-supplied 2K3000
manual summary (26.1) additionally lists solid/template fill, overlapping
regions, 90/180/270 degree rotation and magnification. Those remain required
features; magnification now has the limited coverage below. Field names alone do not establish their encoding and sampling rules.

## Reproduce the current stage

Host checks (no GPU):

```
python3 tests/verify-bpipe-v2.py
python3 tests/verify-bpipe-ring-v2.py
```

The first checks 1026 deterministic layouts, field/address/rectangle bounds,
rejected overlap and unchanged output on failure. The second executes the real
ring routing and bind/unbind code with a mocked command port, including failed
readiness and failure of the size command after a successful bind.

The ring is enabled by hw init; the selftest is selected by one module
parameter, on a driver installed under `/lib/modules`:

- `bpipe_test=1`: fence-only control, 1 second timeout.
- `bpipe_test=2`: control, then three owned-BO copies with different
  row pitches and offsets, a corner pixel and a full 64x16 rectangle. Every byte
  of both 32 KiB BOs is checked, including source immutability, padding and guards.
- `bpipe_test=3`: 1288 exact solid fills: eight controls, each of
  four channels at all 256 byte values, and all 256 gray levels. Rectangle shapes
  cycle through offset 31x9, bottom-right 1x1 and full 64x16. The requested packed
  pixel is the independent byte oracle; padding, guards and source immutability
  are checked after each completion.

The selftest runs once after successful device registration; it is not a user
submission interface. The first eight cases log full IB words and addresses; later cases log their
fixed input IDs. Reconstructed packets are labelled separately from runtime dumps. If completion is
uncertain, BOs and a module reference are retained until reboot; an error fence
is not proof that DMA stopped. Do not force unload or PCI-unbind a quarantined
run. This quarantine is bring-up containment, not a completed recovery design.

Hardware evidence is in the workspace `tmp/nvk-n44-bpipe/`: B1 fence control and
GPIPE VM_BIND/EXEC regression; B2 logs, states, addresses and exact IB binaries.
Candidate srcversion is `091A7AF2A795699CFFA8BD4`, on LG200 boot
`81ee68dc-f32e-4419-a802-ae9ed059e315`. All three copies and canaries passed.
No claim is made about LG210, arbitrary formats, cache visibility to another
engine, long-running concurrency, suspend/resume or reset after a BPIPE hang.

## Before exposing a user queue

GPUVM owns page tables, VMID installation epochs and the shared translation-update
completion. VM last-use records now retain a fence for each completion domain;
these are resource-retirement records, not per-engine page-table caches. The
current synchronous `loonggpu_vm_prepare_locked()` publishes a real maintenance
fence before consumers may proceed. Review cross-engine use against that common
contract, including VM_BIND transactions, accepted-job BO reservations, reset
generations and native pipeline retirement; software fixtures alone cannot prove
cross-pipe visibility.

The opt-in BPIPE selftest now uses `loonggpu_vm_prepare_kernel()` for VMID0,
sharing the maintenance implementation and GART update fence with client VM
preparation. It prepares ring/writeback mappings before the fence control, then
prepares the owned source/destination/IB mappings before native work. Reset access
is held across preparation, submission, readback and resource release. It does
not create a dummy client VM or put installation state into a BPIPE ring.

The helper returns an owned reference to the existing or newly submitted shared
update, including an unfinished/error completion. A failed preparation with such
a fence retains the module and BOs, just like uncertain native completion. A
failed completion cannot be hidden by a different kernel or client consumer;
recovery remains with the shared hardware lifecycle. Successful update reuse is
qualified by captured GART and hardware installation epochs. It does not make
another consumer's unrelated mappings immutable: callers must own and pin their
resources until their actual use retires.

Native test submission allocates raw fence storage, stages the IB and completion
packets, and only then arms the fence and kicks. A staging failure rolls back its
own unsubmitted bytes without force-completing older ring jobs. These changes
preserve the known copy/fill packet encoders. `verify-vm-use-v2.py` checks shared
kernel/client completion, failed preparation retention, reset/mutation snapshots,
pre-kick errors, immediate completion, sequence wrap and older-job isolation.
This remains a synchronous kernel test consumer; it is not an async user queue.
Versioned host and hardware results are recorded in the workspace WORKLOG.

The firmware VM_BIND ring type is also a hardware enum, not the new driver's local
ring enum. The encoder now maps GPIPE to vendor value 0 and BPIPE to value 1,
and rejects CPIPE/unknown engines before emission. The vendor enum does not
contain COMPUTE=5: that was added by the old refactor and is not firmware
protocol evidence. CPIPE uses a separate KCD/HIQ process-mapping protocol.
Host tests cover these mappings and inert rejection. BPIPE client VMID installs
have passed the fixed control, copy, fill and 2x magnification cases below.
Default capability enablement and Mesa transfer selection still require mapping
reuse, cross-engine visibility, dependency and pixel-exact integration tests.

## Experimental native EXEC queue

A ready BPIPE ring enables `DRM_LOONGGPU_FEATURE_BPIPE_QUEUE` on LG200; there is
no module parameter. `DRM_LOONGGPU_QUEUE_BPIPE` then routes the existing EXEC
ioctl to BPIPE. Without the capability (not ready or not LG200), queue creation
returns `-EOPNOTSUPP`; unknown queue types still return `-EINVAL`. GFX and COMPUTE continue to select GPIPE. The family gate is
not evidence against LG210: vendor supports both, but this driver currently
binds only LG200 and no LG210 execution has been validated.

BPIPE uses the existing scheduler, submission reservations, immutable job BO
references, input syncobjs, shared GPUVM translation preparation, per-completion
domain use fences and CPU-visible completion. The scheduler currently has one
shared credit, so this does not yet expose parallel GPIPE/BPIPE dispatch. Native
2D IBs always use indirect dispatch even if `ring_inline_ib` is set: that debug
option copies GPIPE packets, whereas BPIPE draw state is a different language.
The client must encode native BPIPE IBs; no GPIPE payload fallback is valid.

`tests/verify-exec-routing-v2.py` executes the production queue-create and
run-job functions with host API shims. It checks the default/family/readiness
gate, queue allocation and publication failures, client/identity VAs, maintenance
before dispatch, pre-kick failures, immediate completion, and the retirement,
fallback and CPU-sync hooks. `verify-job-resources-v2.py` separately exercises
actual BO ownership and CPU-sync completion. These checks do not execute firmware
or prove native client VM association, cross-engine visibility or DMA retirement.

Before enabling this gate in a hardware runner, seal a finite sequence using the
known native copy encoder and owned, explicitly mapped BOs. Start with a BPIPE
fence-only EXEC, then a single copy, verify all source/destination bytes and
canaries after successful output-fence status, and record kernel logs and reset
state. Do not reinterpret a signaled error fence as successful execution. The
current default remains off pending broader integration coverage.

### Fixed client runner

Build with `python3 tools/build-bpipe-smoke.py --output /tmp/bpipe-smoke`.
The runner links the production `gpu/loonggpu_bpipe.c` encoder. Its arguments are
`NODE {probe|control|copy|fill|scale2} ARTIFACT_DIR`; use a fresh directory
and process for each case. `probe` only queries the device. `control` requires
the VM_BIND/BPIPE feature bits, creates a real client VM and submits zero IBs.
`copy` uses the same queue and one 168-dword native copy, with three owned 32 KiB
BOs at VAs 0x20000000, 0x20100000 and 0x20200000. These addresses are outside the
kernel GART window; accidentally dispatching through VMID0 cannot produce the
expected result. Source and destination are 64x16 with pitches 80/96 pixels,
offsets 256/512 bytes, and a 31x9 copy from (3,2) to (5,3).

`fill` writes packed pixel 0xddbb7733 to the same destination rectangle while
retaining and checking the unused source BO. `scale2` changes the source to a
4x4 surface with pitch eight and magnifies it to 8x8 at destination (0,0), using
the first four-channel, multiples-of-16 pattern from the kernel exact-scaling
campaign. The independent oracle clamps to the source surface and all bilinear
results are integral; it does not assume a rule for fractional color rounding.
These cases keep the same owned-BO, VM_BIND and teardown protocol.

Every source byte, destination byte and IB byte, including padding and guards,
is checked after a successful CPU-visible output fence. The runner saves the
exact IB and before/expected/actual buffers. MAP completion is also supplied as
an EXEC dependency. Successful execution is followed by fenced UNMAP and explicit
resource destruction. A failed or pending sync-file status is not success;
`tests/verify-bpipe-smoke-sync.py` checks this distinction with host shims.
Run `python3 tools/verify-bpipe-smoke.py CASE ARTIFACT_DIR` for a second offline
check of the input pattern, every output byte and source/IB immutability. It
does not use the native encoder or trust the C runner's saved expected output;
for scaling it computes exact rational weights with Python `Fraction`.
The runner's ten-second fence poll does not bound an ioctl stuck in the kernel:
the campaign supervisor must record and observe that process separately, capture
kernel logs, and quarantine the exact case without blind retry or forced unload.

The first client control passed on LG200, but the initial copy stopped in VM_BIND before
EXEC: GEM's GPUVA list was uninitialized because the driver omitted
`DRIVER_GEM_GPUVA`. The fix enables that core feature for all GEM creation paths,
including imports and GPUVM reservation objects. Software-only testing against
the running DRM core passes with the fixed production feature expression and
safely rejects the old expression. After a clean boot, the corrected driver
passed control, copy, fill and scale2 with successful MAP/EXEC/UNMAP fences,
whole-BO readback and explicit teardown. All three pixel cases also passed the
offline checker, without new GPU/IRQ errors. This is finite LG200 client-VM
coverage, not concurrent engines, arbitrary magnification, other formats or
LG210 validation. The subsequent remapping/dependency cases are described below. The experimental capability remains default off.
Failure/fix evidence is in `tmp/nvk-n170-bpipe-client/`; the clean-boot retest is
in `tmp/nvk-n171-bpipe-client-fixed/`. Exact versions are in workspace WORKLOG.

Build that core regression with
`python3 tools/build-gpuva-init-test.py --output /tmp/gpuva-init-test.ko`.
Loading the resulting test module calls only the DRM GEM initializer on private
software objects, without registering a device or submitting GPU work; unload
`gpuva_init_test` afterwards. It checks local/external reservations and a disabled
device-feature negative control. `--device-source` accepts a saved production
source for a regression comparison: the pre-fix expression returns `-EINVAL`
without walking the invalid list. This complements the VM lifecycle host tests,
whose API shims cannot verify DRM core object initialization.

## Client VA reuse and delayed EXEC input

Build the finite lifecycle runner with
`python3 tools/build-bpipe-smoke.py --suite lifecycle --output /tmp/bpipe-lifecycle`.
It accepts `NODE rebind ARTIFACT_DIR` or `NODE dependency ARTIFACT_DIR`. Both use
the same previously checked 168-DW nonoverlapping copy encoder, three 32 KiB BOs,
and whole-BO source/destination/IB checks. The external supervisor and quarantine
requirements above still apply; neither case requires a driver reload.

`rebind` retains two distinct BO sets in one VM and queue. After the first copy
and successful UNMAP, it binds the second set at the same three virtual addresses
and copies a different source pattern. The first set remains alive and is checked
again afterwards. This detects stale backing storage and unintended writes to
the retired set without relying on allocator reuse. Check `round-0` with the
normal copy verifier and `round-1` with `--pattern 1`; all three files in
`retired-after-rebind` must exactly match the first round's actual files.

`dependency` imports a real pending software sync-file as an additional EXEC
input. A separate process writes the source only after the parent observes a
prompt EXEC return, 150 ms with both input/output fences pending, and an untouched
destination. The producer then signals the input; the runner waits for successful
completion and checks the entire BOs. A two-second producer timeout releases the
gate but reports forced release, which the parent rejects. This bounds the test
if EXEC mistakenly blocks on its input. The producer fixture covers normal
release, pipe closure, timeout and timeline increment failure without GPU access.
The device test needs access to `/sys/kernel/debug/sync/sw_sync`.

Both cases passed on LG200 with independent saved-output checks, explicit
resource destruction and no new GPU/IRQ errors. Evidence is in
`tmp/nvk-n172-bpipe-lifecycle/`, with exact versions in workspace WORKLOG. This
establishes the tested serial same-VM mapping reuse and delayed EXEC dependency;
VM_BIND itself still waits synchronously. It does not establish simultaneous
remapping, cross-engine data visibility, concurrent engines or LG210 behavior.
GPUVM owns page-table versions and update completion throughout these cases.
The separate fixed BPIPE/XDMA producer-consumer cases are described in
[xdma-bringup.md](xdma-bringup.md#same-vm-reuse-and-cross-engine-dependencies).

## Solid-fill evidence

The vendor's only constant-color example is all ones. An initial eight-case
observation run (`tmp/nvk-n45-bpipe-fill/F0-observations.tsv`) established which
output byte each 16-bit field affects for the reference fill shape. The
internal helper therefore accepts a packed 32-bit pixel, not an arbitrary native
64-bit constant. It repeats each byte into the matching 16-bit field (multiply
by 257); native conversion of other 16-bit values remains UNRESOLVED.

LG200 candidate `D739D5DB1CFB84E533C7297` passed all 1288 exact-pixel cases, with
full source/destination canaries checked at each fence. `F1-cases.tsv` records
inputs and results; `F1-ibs-reconstructed.bin` stores the packets reconstructed
from runtime addresses/cases and the tested encoder. Its first eight packets
were compared byte-for-byte with complete runtime dumps. This does not imply
LG210 hardware validation, other framebuffer formats or general blend support.

## Magnification and sampling boundary

The native blit helper follows vendor `bpipe_draw_cs_copy()` for both LG200 and
LG210: integer texture origins in S1.16.15 and positive Q8.24 increments. It
computes the ratio by checked integer division, replacing the reference decimal
approximation. Only magnification and 1:1 are admitted. Filtering clamps to the
source surface, **not** to the requested source rectangle. Bounds/overlap failures
leave the entire output untouched. This is an internal native helper, not a
Vulkan blit implementation: pixel-center conventions and rounding must be
translated before any such integration.

`bpipe_test=4` is a six-case observation campaign for 4x4 to 8x8. The constant
128 case has an independent oracle; the remaining ramps/edge patterns only
record output plus source/guard checks. LG200 `10184A89590E24201157831` observed
integer-origin sampling at increments of 0.5 and final-edge clamping. For the
alternating 0/255 pattern, rising midpoints were 127 and falling midpoints 128.
General rounding and non-dyadic increment precision remain **UNRESOLVED**.

`bpipe_test=5` checks 96 exact cases: 16 four-channel patterns with values that
are multiples of 16, across six 2x/4x, independent-axis, offset, edge and cropped
source shapes. A rational bilinear oracle independent of native coordinate
encoding computes integral results, avoiding an assumption about fractional
color rounding. LG200 `0EA0422659EAD311892DE2E` passed all cases, with every byte
of both 32 KiB BOs checked at completion. This is not a claim about arbitrary
colors, scale ratios, LG210 hardware or general resampling API compatibility.
Artifacts are in `tmp/nvk-n46-bpipe-scale/`; M0 contains full runtime packets and
pixel observations, M1 contains exact-case outcomes and first-eight packet dumps.

The current vendor and refactor sources declare `rot_xy`, `tex_rot` and pattern
fields but contain no nonzero programming examples. Raster direction comments
also conflict with each other. The manual summary establishes these as required
features, but neither those comments nor neighboring GPU designs establish a
safe native rotation/pattern/overlap sequence. Those paths remain unresolved;
only the sourced nonoverlapping blit/fill sequences are currently admitted.
