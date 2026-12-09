# BPIPE and XDMA capability contract

What the two media/2D encoders in `gpu/` actually accept, what they reject, and
which evidence each row rests on.  The table is machine-checked by
`tests/verify-caps-doc-v2.py`: every value below is compared against the
constant or bound in the source it names, so the document cannot drift away
from the code.

The encoders are pure wire-format builders.  They do not submit, and nothing in
the module calls the XDMA encoder yet; BPIPE is used only by the bring-up
selftest (`gpu/loonggpu_bpipe_test.c`).  A row here is a statement about what
the packet builder accepts, not about what has been executed on hardware.

## Limits

| Key | Value | Evidence |
|---|---|---|
| `xdma.copy.element_bytes_max` | 8 | `gpu/loonggpu_xdma.c`: 8-byte-aligned source, destination and length |
| `xdma.copy.element_bytes_min` | 4 | `gpu/loonggpu_xdma.c`: 4-byte-aligned fallback |
| `xdma.fill.element_bytes` | 4 | `gpu/loonggpu_xdma.c`: fill is always 4-byte aligned |
| `xdma.row_elements` | 65535 | `gpu/loonggpu_xdma.c`: #define XDMA_ROW_ELEMENTS 65535u |
| `xdma.packet_dw` | 16 | `gpu/loonggpu_xdma.h`: #define LOONGGPU_XDMA_PACKET_DW 16 |
| `xdma.va_bits` | 40 | `gpu/loonggpu_xdma.c`: XDMA_VA_LIMIT is 1 << LOONGGPU_SPEC_VM_VA_BITS |
| `bpipe.pixel_bytes` | 4 | `gpu/loonggpu_bpipe.c`: surface byte size multiplies by 4 |
| `bpipe.dimension_max` | 65535 | `gpu/loonggpu_bpipe.c`: width/height/pitch above 65535 are rejected |
| `bpipe.align_bytes` | 4 | `gpu/loonggpu_bpipe.c`: address & 3 rejects unaligned surfaces |
| `bpipe.packet_dw` | 168 | `gpu/loonggpu_bpipe.h`: #define LOONGGPU_BPIPE_COPY_DW 168 |

## Operations

| Encoder | Operation | Format | Alignment | Alias rule |
|---|---|---|---|---|
| `loonggpu_xdma_encode_copy` | linear copy, split at `xdma.row_elements` | 8-byte elements (L2L/RGBA16) when aligned, else 4-byte elements (L2L/RGBA8) | src, dst and bytes multiples of the chosen element: 8 preferred, 4 fallback | numeric VA ranges of source and destination must not intersect |
| `loonggpu_xdma_encode_fill` | linear fill with a 32-bit value | 4-byte elements (memset/RGBA8 state word) | dst and bytes multiples of 4 | n/a |
| `loonggpu_bpipe_encode_blit` | 32-bit linear blit, integer origin, 1:1 or scaled (source window may not exceed the destination window) | packed 32-bit pixels, no format conversion | surface addr multiple of 4, pitch >= width | numeric VA ranges of source and destination must not intersect |
| `loonggpu_bpipe_encode_fill` | solid 32-bit fill | exact packed 32-bit value | surface addr multiple of 4 | n/a |
| `loonggpu_bpipe_encode_copy` | 32-bit linear copy | packed 32-bit pixels | surface addr multiple of 4 | numeric VA ranges of source and destination must not intersect |

"Must not intersect" is a numeric VA rule only.  Two different VAs may alias the
same backing object, so the resource owner still has to exclude aliasing BOs;
the encoders cannot see BO identity.

## Not supported

* rotation, tiling, swizzled layouts, pattern/ROP fills, general blending;
* overlapping copy (the numeric overlap check rejects it rather than
  implementing a direction-dependent sequence);
* copies that are not 4-byte aligned at all: neither element size fits, so the
  ICD falls back to a CPU copy that waits for the queue.  Admitting the
  4-byte-aligned subset in the encoder is what keeps ordinary small copies off
  that path (MR-039);
* format conversion of any kind: BPIPE writes the exact 32-bit value it is
  given, XDMA copies bytes.

## Generation

The packets come from the frozen vendor LG2xx sources.  BPIPE state block
(0x288 bytes) and the XDMA STSCFG/SBMT frames are the LG200/LG210 shape; there
is no per-generation branch in either encoder.  LG210 hardware behaviour is
UNRESOLVED: the packet provenance does not establish that LG210 executes these
frames identically, and no LG210-specific validation exists in the tree.

## Error contract

Both encoders leave the output buffer untouched on any error and return:

* -EINVAL for an unaligned, out-of-range, zero-length, overlapping or
  out-of-surface request;
* -ENOSPC when the caller's IB capacity is smaller than the packet the request
  needs.

Callers must treat the returned dword count as the only valid IB length.
