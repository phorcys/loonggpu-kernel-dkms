# BPIPE vendor cross-review

This note is a source review of `tmp/dkms-source-unused/loonggpu/loonggpu_bpipe.c`.
It is evidence about the shared vendor implementation, not a claim that either
GPU generation has passed a hardware test in this tree.

## Evidence matrix

| Capability | Vendor evidence | v2 status |
| --- | --- | --- |
| Linear copy/blit | `bpipe_draw_cs_copy()` emits `BE_BLIT` for both `CHIP_LG200` and `CHIP_LG210`; the GTT and VRAM self-tests exercise it | Implemented and pixel-checked on LG200 |
| Solid fill | `bpipe_draw_cs_test_solid()` emits `BE_FILL` with a constant blend color | Implemented and pixel-checked on LG200 |
| Source formats | The shared copy path selects 8-bit, RGB565, or 32-bit source formats | v2 currently admits linear RGBA8 only |
| Destination formats | The shared path selects 8-bit, RGB565, or 32-bit destination swizzles | v2 currently admits linear RGBA8 only |
| Tiling | The vendor path selects linear, TILED4, or TILED8 through `mtype`/`tilem` | Not admitted in v2; no independent v2 oracle |
| Filtering | Copy uses clamp-to-edge and linear filtering; the VRAM test uses nearest filtering | v2 has limited checked magnification cases; general sampling remains unresolved |
| Minification | The vendor test contains a `1:0.5` zoom setting | Not admitted by v2 |
| Blending | Constant-color/constant-alpha factors and a four-channel mask are programmed | v2 solid fill uses only the validated constant-color contract |
| Mask/pattern blend | `maskblit`, `bpipe_tex_mask`, and mask blend fields exist in the state record | No non-zero programming example; unresolved |
| Rotation | `rot_xy`, `tex_rot`, and `ras_dir` fields are declared | Every vendor copy/test path writes `ras_dir = 0`; no reliable non-zero sequence exists; unresolved |
| Pattern/template fill | `btex.pattern` and 128 `fillpat_color` words are declared | No path sets `pattern` or fills the pattern table; unresolved |
| Overlapping source/destination | The copy helper does not establish a direction or aliasing contract | v2 rejects overlapping storage; no safe native sequence is admitted |

The source comments describe `ras_dir` values as raster directions, but there is
no accompanying non-zero packet or readback test. The comments therefore cannot
establish the encoding of 90/180/270 degree rotation or overlap ordering.

The vendor family check is the only LG210 evidence in this snapshot. It proves
that the same software path was intended for LG200 and LG210; it does not prove
LG210 execution, format behavior, cache visibility, tiling, rotation, pattern
fill, overlap, or scaling results. LG210 remains a separate hardware campaign.

## v2 admission rule

The v2 encoder continues to admit only the independently checked linear RGBA8
copy/fill and the finite magnification cases. It must reject or leave out
rotation, template/pattern fill, overlap, arbitrary scaling/filtering, tiling,
format conversion, and general blending until a packet source and an isolated
readback campaign provide an oracle. This is deliberate `UNRESOLVED` tracking,
not a claim that the manual features are unsupported.
