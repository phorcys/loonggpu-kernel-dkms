# Foreign dma-buf CPU mapping test

`loonggpu-prime-import.c` allocates four CPU pages from `/dev/dma_heap/system`
and imports them into LoongGPU. The independent heap exporter exercises the
SG import and exporter-owned VMA path. The older `loonggpu-prime.c` exports and
imports on the same DRM device: PRIME core can return the original GEM object,
so that test does not establish foreign SG import support.

Build from the kernel repository root:

```sh
cc -O2 -Wall -Wextra -Werror -Iinclude/uapi -I/usr/include/libdrm \
  tools/loonggpu-prime-import.c -ldrm -o /tmp/loonggpu-prime-import
/tmp/loonggpu-prime-import --self-test
```

The self-test checks only the CPU pattern oracle and corruption detection. It
opens no DRM or heap device and provides no kernel integration evidence.

On a candidate permitting DRM opens, capture the running module's srcversion,
boot ID and kernel log before and after a single execution:

```sh
timeout 25s /tmp/loonggpu-prime-import /dev/dri/renderD128 /dev/dma_heap/system
```

Do not run against the console-only sleep diagnostic module: it intentionally
rejects user opens. This test needs the foreign mmap and lifetime fixes through
commit b092405. A successful build alone does not establish that the running
module contains them. Do not reload the sleep candidate to run this test while
a lid experiment is pending.

Each CPU read/write is bracketed by DMA_BUF_IOCTL_SYNC START/END with the
corresponding direction. Every word is checked, including both buffer edges.
The test reads and writes through exporter, importer and re-exported mappings.
It creates a second importer VMA without accessing it, closes the imported GEM
handle, DRM file and original dma-buf FD, then first accesses that VMA. The
re-exported FD remains available for CPU synchronization; surviving VMAs must
share the same content. No GPU commands, VM_BIND or modesets are issued.

Success establishes this exporter/size/mapping sequence only. It does not prove
GPU execution, scanout of SG storage, DMA retirement, kernel vmap, eviction,
attachment error unwinding, cache behavior for other exporters, or complete
PRIME support. The untouched VMA tests deferred first access, but an exporter
may populate pages during mmap; do not claim it necessarily invoked a fault
handler. An alarm bounds ordinary userspace execution; it cannot recover a
kernel deadlock or an uninterruptible ioctl. On a failure preserve the stage,
errno/mismatch and kernel log, and investigate before retrying.
