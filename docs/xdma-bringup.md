# Native XDMA queues

The production `gpu/` backend uses the LG200 command-port and stream protocol
from the original vendor and frozen reference XDMA drivers. LG210 follows the
same vendor encoding branches, but is not admitted by this experimental backend.
Exact builds, hardware results and unresolved items are recorded in workspace
`WORKLOG.md` and the referenced campaign artifacts.

The XDMA ring is enabled at hw init on LG200; there is no module parameter.
The device query publishes `DRM_LOONGGPU_FEATURE_XDMA_QUEUE` for the ready
LG200 path, and queue creation admits `DRM_LOONGGPU_QUEUE_XDMA`. This uses
the existing EXEC ABI, scheduler, input syncobjs, immutable BO references,
reservation fences and CPU-visible completion. The scheduler still has one
shared credit; multiple ring objects do not imply concurrent engines.

GPUVM owns all page tables, installation versions and update completion. XDMA
only consumes that contract and records its use fence in the VM's fourth
completion domain. It participates in IH writeback processing, suspend drain,
resume liveness checks and error cleanup. Queue unbind, error fences and a
successful controller rebuild do not establish retirement of arbitrary native
DMA. Uncertain BOs, page tables and VMIDs remain quarantined.

## Packet contract

The ring binds through ICMD MOP 4 and uses WPTR/RPTR at 0x20/0x24. Firmware
VM_BIND uses engine ID 4, which differs from the local ring enum index. Unlike
GPIPE, the vendor XDMA IB has no standalone VMID prefix: the VMID is carried in
the IB length word. Its fence is WB32 followed by INTR, without GPIPE's VMID0
or DBAR packets. The generic GPIPE framing consumed the ring without updating
the fence word in the first control experiment; it must not be reused on XDMA.
The corrected full vendor sequence passed the control. That comparison does
not isolate which extra packet caused the original failure.

Copy and fill use STSCFG with eight state words, then SBMT. Copy is L2L/RGBA16
(configuration 0x101); fill is memset/RGBA8 (0x700), not a second copy direction.
`loonggpu_xdma_encode_copy` accepts 8-byte-aligned addresses and lengths, while
fill accepts 4-byte units. Both accept translated 40-bit VAs, without inferring
UMAP/physical access from an address. The caller owns the mapped resource ranges
and must exclude physical aliases; overlapping virtual intervals are rejected.

The encoders split linear transfers into complete one-row packets of at most
65535 elements. This preserves the tail that repeated halving of an odd vendor
width could lose. Each packet is padded to 16 dwords, satisfying the vendor's
eight-dword IB alignment. All arguments and capacity are checked before output
changes. Arbitrary byte alignment, 2D/tiling, format conversion and GPU page-table
writes are separate work; this native helper is not a complete Vulkan transfer
implementation.

## Verification

`tests/verify-xdma-v2.py` compiles the production encoder and extracts the snapshot
vendor functions for byte comparisons. Pass `--reference` to compare against
the original vendor file too. The tests separately decode chunk coverage,
address advancement and canaries, including the largest aligned u32 lengths,
row boundaries, capacity errors, alignment, overlap and the 40-bit VA limit.
The queue/ring, GPUVM use, IH lifecycle and reset fixtures cover the shared
ownership contract and all four completion domains. These are host checks,
not hardware evidence for LG210 or large transfers.

Build the fixed client runner with:

```
python3 tools/build-xdma-smoke.py --output /tmp/xdma-smoke
```

It accepts `NODE {probe|control|copy|fill} ARTIFACT_DIR`. `control` submits no IB;
copy/fill each operate on a single 4 KiB interval inside three guarded 32 KiB
BOs. The runner waits for successful MAP/EXEC/UNMAP fences, compares every source,
destination and IB byte, and explicitly destroys all resources. Run
`python3 tools/verify-xdma-smoke.py CASE ARTIFACT_DIR` for an independent check of
the saved input contract, native packet and full actual BOs. This checker does
not trust the runner's saved expected output.

An external supervisor must record the exact version, bytes, case ID, PID and
kernel logs and bound observation of each process. A fence poll timeout does
not bound a stuck ioctl; preserve its live PID and inspect recovery instead of
blindly retrying, killing it or forcing module unload. Admit control before
copy, and copy before fill. The lifecycle cases below extend the fixed-shape
smoke tests; larger transfers and winsys integration require separate evidence.

## Same-VM reuse and cross-engine dependencies

Build `tools/build-transfer-lifecycle.py --output /tmp/transfer-lifecycle` with
Python. The runner accepts `NODE CASE ARTIFACT_DIR`, with these fixed cases:

- `xdma-rebind`: retain two generations of three 32 KiB BOs, map them in turn
  at the same VAs in one VM, and copy 4 KiB with XDMA. The second source pattern
  differs; after its completion, all three retired BOs are checked again.
- `bpipe-xdma`: BPIPE copies a 31x9 rectangle into a scratch region, then XDMA
  copies the entire 6144-byte region to a disjoint interval in the same BO.
- `xdma-bpipe`: XDMA copies 6144 bytes into scratch, then BPIPE copies a 31x9
  rectangle from scratch into the final region using a different pitch.

Both cross-engine jobs are submitted before any CPU completion wait. The first
depends on a software input fence; the second depends on the first output.
The independent producer writes the source and releases the input only after
the parent observes both outputs pending for 150 ms and the destination still
unchanged. Forced producer release fails the case. The two IBs occupy separate
16 KiB-aligned pages, satisfying EXEC admission even though packet padding is
much smaller. The shared scheduler still serializes hardware dispatch, so these
cases establish the tested dependency/data-visibility path, not concurrency.
Reservation dependencies cover kernel operations; user output fences are
recorded as BOOKKEEP and do not create implicit user-job dependencies.

`tools/verify-transfer-lifecycle.py CASE ARTIFACT_DIR` independently constructs
the input pattern, expected final bytes, exact packets and guards. It checks
all BO bytes and the saved expected output, including retired BOs for rebind.
`tests/verify-transfer-lifecycle.py` checks host-side layout/oracle agreement,
IB page alignment and rejection of corrupted output/source/IB fixtures without
GPU access. The shared producer's timeout/error fixture is
`tests/verify-bpipe-producer.py`.

The three cases passed on LG200 with successful completion and explicit resource
destruction. Exact versions, the rejected unaligned-IB runner and corrected
results are recorded in workspace WORKLOG and
`tmp/nvk-n174-transfer-page-aligned/`. VM_BIND is still synchronous; these cases
do not establish concurrent remapping, LG210 behavior or large-transfer tails.

## Fixed page and packet boundaries

Build the separate boundary binary with:

```
python3 tools/build-xdma-smoke.py --suite boundary --output /tmp/xdma-boundary
```

It accepts `NODE CASE ARTIFACT_DIR`. Each case uses three 1 MiB BOs in a new
client VM and one XDMA queue. The only permitted transfer names are `copy-` or
`fill-` followed by `unit`, `page-end`, `page-cross`, `page`, `row-minus1`, `row`,
`row-plus1` or `row-plus2`, plus `fill-two-rows-plus1`. Sizes and offsets are
compiled into the binary; it cannot accept an arbitrary packet or byte count.

`unit` checks one 8-byte copy or 4-byte fill. The page cases exercise a transfer
ending at a 16 KiB page boundary, one straddling it, and a full page at different
source/destination offsets. Row cases use 65534, 65535, 65536 and 65537 elements,
so the last two require a second packet with a one- or two-element tail. The
additional fill case requires three packets for 131071 elements. These sizes
specifically expose the old vendor loop's odd-width truncation. Fill values
include zero, all ones and four distinct byte channels.

The runner preserves complete source/destination/IB snapshots and guards.
`tools/verify-xdma-boundary.py CASE ARTIFACT_DIR` reconstructs the exact packet
sequence and expected full BOs independently, including the final tail and
untouched bytes. `tests/verify-xdma-boundary.py` checks preparation against that
oracle without GPU access, preserves the original 4 KiB smoke contract, and
requires corrupted tail, source, packet, guard and truncated-output fixtures to
fail. Synthetic host outputs are not hardware evidence. Exact device results
and scope remain in workspace WORKLOG and the referenced artifacts.

## Foreign-buffer ownership

Build `tools/build-xdma-smoke.py --suite import --output /tmp/xdma-import` with
Python. The binary accepts `NODE CASE ARTIFACT_DIR`, where CASE is `import-copy`,
`import-fill`, `close-copy` or `close-fill`. Each uses five independent 32 KiB
allocations from `/dev/dma_heap/system`, imported through PRIME: source,
destination, IB, source observation and IB observation. One IB performs the
fixed 4 KiB operation, then copies the complete source and IB into the two
observation buffers. GPUVM owns the five mappings and their page-table state.

The close cases remove the source/IB exporter FDs and CPU mappings before
forking the input-fence producer. This prevents that child from retaining
unintended references. After EXEC returns, all GEM handles are closed while
the job remains behind the software input fence. The parent verifies 150 ms
of pending input/output fences and unchanged destination/observation buffers,
then asks the independent child to release the gate. The child performs no
source writes in these cases. Its forced timeout release fails the test.

The source and IB then have no userspace handles, exporter FDs or VMAs. VM
mappings and submitted-job references must keep them alive. After completion,
their full contents and guards are checked through the GPU observation copies.
The destination and observation BOs deliberately retain exporter FDs/VMAs for
readback; the test does not claim to remove every reference to all five BOs.
Every exporter CPU access is bracketed by DMA_BUF_IOCTL_SYNC, and pending-read
access ends before the input fence is released. UNMAP and explicit queue/VM
destruction occur only after successful output completion.

`tools/verify-xdma-import.py CASE ARTIFACT_DIR` independently reconstructs all
five BOs and all three native packets. `tests/verify-xdma-import.py` checks the
preparation oracle, three/five-BO bind permissions and corruption rejection on
the host. The producer and job-resource fixtures cover timeout and cleanup
contracts separately. Successful handle closure is not evidence for retiring
DMA after a hardware fault, concurrent unmapping or asynchronous VM_BIND.
