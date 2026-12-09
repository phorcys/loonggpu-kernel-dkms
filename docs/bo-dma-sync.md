# BO DMA mapping synchronization

`loonggpu_bo_dma_sync()` maintains CPU visibility for the submitting device's
mapping. EXEC captures its BO set before dispatch, synchronizes before submitting
an IB, and performs read-side synchronization before successful CPU completion.
An error fence does not prove DMA retirement and does not trigger that read-side
operation. GPU shader/render/texture cache dependencies remain a separate
contract; CPU DMA synchronization does not establish Vulkan barriers.

Native TTM pool storage uses the published per-page DMA bus addresses. Linux
permits a partial `dma_sync_single_*()` within a single mapping, so each page is
synchronized separately; physical addresses must not be substituted. Missing
TT storage or bus addresses cannot be synchronized through this path.
The upstream TTM streaming mapper uses `DMA_BIDIRECTIONAL`. This does not mean
that a native partial sync must pass that exact direction: Linux
`kernel/dma/debug.c:check_sync()` explicitly permits narrower directions for a
bidirectional mapping. The current native `DMA_TO_DEVICE` / `DMA_FROM_DEVICE`
arguments are therefore not, by themselves, a DMA API violation. Selecting the
right `for_device` / `for_cpu` operation remains necessary. Do not replace this
distinction with a test that simply requires direction equality.

Imported storage has a different mapping contract. `drm_gem_prime_import_dev()`
maps its attachment with `DMA_BIDIRECTIONAL`. TTM keeps the original SG table,
and its per-page address array is only a translation view used for GPU mappings.
It must not be treated as a set of independent single-buffer DMA mappings.
The external-TT branch uses `dma_sync_sgtable_for_cpu/device()` with that original
table and `DMA_BIDIRECTIONAL`; Linux's wrapper passes `orig_nents`, including
entries coalesced by the DMA mapper. The caller's `DMA_FROM_DEVICE` selects the
CPU handoff, while the other existing callers select the device handoff.

This does not acquire exporter CPU access or exclude external producers.
Userspace's dma-buf START/END and cross-driver synchronization obligations
remain in place. It also does not prove that an arbitrary exporter supports the
full execution/retirement contract.

References in Linux 7.2.2:

- `Documentation/core-api/dma-api.rst`: SG synchronization preserves mapping
  arguments; single synchronization permits a partial range.
- `drivers/gpu/drm/drm_prime.c`: attachment mapping direction.
- `include/linux/dma-mapping.h`: SG-table wrappers use the original entry count.
- `drivers/gpu/drm/ttm/ttm_pool.c`: native pool DMA mapping.
- `kernel/dma/debug.c:check_sync`: native bidirectional direction exception.

Run `python3 tests/run-cases.py --case bo-dma-sync --kernel-source PATH`.
The test compiles the actual BO function, upstream `ttm_pool_map()` and Linux's
SG-table wrappers with a modeled DMA service boundary. It checks both handoffs,
the native mapper's direction, a coalesced SG table with
and without a CPU-page array, native discontiguous bus pages, and absent native
storage. This is host API-contract evidence, not hardware cache validation.

The cross-layer responsibility and remaining validation matrix is in
[dma-visibility-contract.md](dma-visibility-contract.md).
