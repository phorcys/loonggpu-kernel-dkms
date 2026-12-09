# LG200 memory visibility responsibilities

This is the implementation contract for KMD, common winsys and Vulkan; it is
not a claim of the complete Vulkan memory model. Generation is LG200 unless
stated otherwise. LG210 vendor packet provenance is not LG210 hardware evidence.
GPUVM alone owns page tables, VMID assignment and installation. TLB maintenance,
CPU cache ownership and GPU data-cache visibility are different operations.

## CPU and backing memory

| Backing / access | Current producer and handoff | Consumer / completion boundary | Scope and unresolved responsibility |
|---|---|---|---|
| Native VRAM aperture, WC mapping | `gpu/loonggpu_ttm.c:loonggpu_bo_io_mem_reserve` selects WC for the VRAM aperture; common EXEC issues a CPU barrier before the ioctl | Engine-specific job completion; successful client CPU completion also covers any captured TT maintenance | A CPU barrier orders stores; it does not establish a portable WC-drain theorem or flush texture/render caches. VRAM with no TT has no operation in `loonggpu_bo_dma_sync`. |
| Native TTM storage | `loonggpu_ttm_tt_populate` uses `ttm_pool_alloc`; EXEC synchronizes captured DMA bus pages for device before staging IBs | Successful hardware parent schedules CPU-side DMA sync before `cpu_done` is signaled | Per-page partial sync is permitted. Native BIDIRECTIONAL mapping can use narrower directions; see `bo-dma-sync.md`. Actual DMA/coherency behavior comes from the platform DMA implementation, not a guessed physical address. |
| Foreign dma-buf attachment | PRIME maps original SG BIDIRECTIONAL; KMD synchronizes that original SG table for the submitting device | KMD for-CPU SG sync runs on successful completion; UMD still needs exporter START/END | Importer's DMA mapping sync does not replace exporter's CPU access protocol. Original SG entry count is required; per-page GART addresses are not independent DMA mappings. |
| Vulkan type 1, HOST_VISIBLE/COHERENT | Direct common mapping; application writes precede submission | Application waits for the appropriate successful completion before CPU reads; KMD native handoff remains active | This is a software/API guarantee relying on native mapping and KMD synchronization, not proof of hardware cache coherence. Foreign mappings do not inherit HOST_COHERENT merely because mmap succeeds. Mapping alone is not exclusion or synchronization. |
| Vulkan type 2, HOST_VISIBLE/CACHED | Application maps a host cache; FlushMappedMemoryRanges copies specified atom-valid ranges into backing under a common CPU lease | InvalidateMappedMemoryRanges acquires a read lease and copies backing into the host cache | The cached allocation is a software cache, not a second GPU BO. Unmap does not flush. Current valid-range oracle does not prove device cache visibility. |
| CPU transfer / indirect read | Common leases bracket exporter CPU access; partial writes use READ|WRITE so untouched backing is preserved | END completes before lease/exclusion is released; END failure retains the lease and causes loss | Exporter ioctls may block and have no userspace timeout. External sharing coordination belongs to the caller. Do not remove START/END because a preceding fence signaled. |
| Imported DC shadow | Atomic update follows input-fence wait, then exporter begin/read/end into a private shadow | Source END failure returns an error and blanks the valid target; WC destination writes use wmb/readback/mb before DC programming | Separate DC policy, not a common CPU lease. Preserve the target lifecycle after state swap. Existing display acceptance does not prove GPU texture/cache semantics. |

Native userspace TT mapping must not simply be called WC. The TT is initialized
as `ttm_cached`; `gpu/loonggpu_gem.c:loonggpu_gem_object_mmap` only forces WC when
`client_map_wc` is explicitly enabled (default false). Foreign mmap delegates
cache policy to the exporter. A memory-type flag does not reveal the physical
CPU cache attributes, and neither can replace the submission/completion handoff.

[KERNEL] `gpu/loonggpu_exec.c` captures the BO set under GPUVM reservations,
keeps it immutable, and runs `loonggpu_job_sync_bos` before dispatch and in the
CPU completion worker. The captured set is currently the mapped-VM set, not a
precise per-command access set. `client_dma_sync=false` is a diagnostic bypass;
visibility claims require the normal enabled policy. An error parent sets an
error on CPU completion without claiming read-side coherence or DMA drain.

[HOST] common resource capture records lifetime and access intent; explicit
Vulkan submission does not add implicit whole-BO data hazards. CPU leases still
exclude local conflicting captures and retain backing. A lease is not an
application Vulkan barrier. Native BOs use their existing mapping and KMD
handoff; external BOs additionally use `DMA_BUF_IOCTL_SYNC` START/END.

[HOST/KERNEL] implicit dma-buf handoff snapshots each canonical external BO,
retains each exported fence as an exact binary input and publishes only the
final completion. Managed jobs fold large input vectors. Kernel
`SYNC_IOC_MERGE` can discard signaled errors, so it is not used to combine these
inputs. Neither path can recover error history discarded before export.

## Engine and API boundary

| Producer -> consumer | Current operation | What is established / what is not |
|---|---|---|
| CPU -> XDMA -> CPU | Native/foreign CPU handoff, reviewed linear STSCFG/SBMT copy or fill, native completion, CPU readback | [HW] finite copy/canary cases and foreign START/END pass. Copy encoder requires 8-byte alignment/size, fill 4-byte. This does not implement all legal Vulkan 4-byte copies. |
| CPU -> BPIPE -> CPU | Reviewed linear 32-bit state, DRAW and reference `0x0f05` SYNC mask | [HW] tested copy/fill/magnification shapes; exact per-cache meaning of each SYNC bit remains UNRESOLVED. Do not extrapolate rotation, template fill or overlapping alias safety. |
| BPIPE <-> XDMA | Managed completion dependency, common alias identity and existing KMD DMA maintenance | [HW] bounded two-engine copies exist. They retain KMD CPU-side maintenance at job boundaries; they do not prove a minimal GPU-only cache transition or arbitrary shader/image access. |
| GPIPE / shader writes -> texture, render or CPU consumers | Existing draw/MCS programs and ring completion sequence | Ring DBAR/writeback/interrupt and CPU-visible completion are not a complete texture/render cache contract. Stage/access-specific availability and visibility remain UNRESOLVED. |
| CPIPE -> other engine | Existing compute compatibility dispatch and completion machinery | Does not establish native MQD/PASID/aperture launch or cross-engine compute visibility. R10 owns that launch contract. |
| Vulkan barrier / set/reset/wait event | Recorded scopes, batch split and `loonggpu_queue_wait_cpu`, then event operation | Provides conservative execution ordering. Access-mask lowering, GPU availability/visibility and ownership transfers are incomplete; synchronization2 remains disabled. API version declaration is not CTS evidence. |
| Vulkan transfer -> subsequent work | Native XDMA linear buffer copy/fill uses managed resources and the queue timeline; unsupported shapes use queue/input wait plus CPU leases | [HW] bounded public Vulkan copy/fill, same-engine dependency, mixed CPU/GPU and disjoint BO-alias cases pass on host-visible types 1/2. Four-byte copies remain CPU fallback. No claim of shader/image cache lowering or complete Vulkan transfer coverage. |

The ring emits vendor-shaped WB32/INTR for XDMA, and VMID/WB32/DBAR/INTR
for the other applicable rings. This is the current completion producer, not
a universal memory barrier recipe. Page-table installation and TLB invalidation
remain GPUVM operations; no engine-private PT state should be added to address
a data-cache question.

## Required next implementations and falsifiable acceptance

1. Preserve the above handoffs as Vulkan transfer coverage expands beyond
   the native linear buffer subset. Record native versus CPU-fallback cases,
   including legal 4-byte copies, exact byte ranges, aliases and overflow.
   `real_vulkan_transfer.c` now checks the public Vulkan path, emitted XDMA
   work, pending published output and complete destination/canary snapshots.
   Image transfers, broader cache transitions and noncoherent platform
   acceptance remain separate work.
2. Before narrowing full-VM synchronization, give KMD an authoritative captured
   resource/access set tied to residency and accepted-job lifetime (R04/R05).
   A UMD view list alone cannot justify skipping KMD objects or synchronize an
   unrelated external client. Test unrelated VMs/queues and delayed producers.
3. Establish each engine transition independently: CPU write -> GPU read,
   GPU write -> CPU read, GPU write -> same-engine read, and GPU write -> other
   engine read. Include repeated writes and a new seed so stale cache success
   cannot masquerade as fresh data. No intermediate CPU read/write or
   QueueWaitIdle may substitute for the dependency being tested. Record any
   KMD maintenance inherently performed at each job boundary.
4. Lower Vulkan stage/access and event scopes only to operations with established
   semantics. Use actual compiled programs for shader/texture/render consumers;
   do not treat a copy-only test, opcode name or AMD analogy as that evidence.
   Hardware bits without an established contract stay UNRESOLVED.
5. Keep failure handling separate: failed completion retains required owners,
   never implies cache maintenance completed or DMA stopped. Test partial
   admission, exporter END errors and delayed completion without reclaiming
   failed backing merely because another healthy job succeeds (R02).

Evidence levels remain independent. `tests/verify-bo-dma-sync.py` checks actual
BO/TTM/SG helper code at a modeled DMA API boundary; `verify-job-resources-v2.py`
checks immutable capture and CPU-completion/error lifetimes. Mesa's CPU lease,
mapped-memory and handoff tests cover their own boundaries. Existing native
runner artifacts cover only their named LG200 cases. Current results, versions
and outstanding work are recorded in the workspace `WORKLOG.md` and
`analysis/lg200_v2_review/astra_status.md`, not inferred from this contract.
