# Source baseline and delivery boundary

The active driver is `gpu/`, with its public header in
`include/uapi/drm/loonggpu_drm.h` and generated host facts in
`include/generated/loonggpu_spec.h`. Its sole module is `loonggpu.ko`.
The current public compute queue uses the GPIPE compatibility path; the FWQ
encoder is not a completed native CPIPE queue implementation.

Earlier revisions also carried the vendor prototypes (`loonggpu/`, `lgkcd/`,
`loonggpu-bridge/`), the old root `loonggpu.c`, the conftest machinery and a
second set of private headers under `include/`. **Those are no longer part of
this tree.** They are preserved verbatim at the annotated tag
`frozen-vendor-refs` and the branch `legacy/frozen-vendor` (both at
`6708b03`), so the provenance, copyright and license text remain reachable
with `git show frozen-vendor-refs:<path>`. Nothing in the active tree builds,
includes or extracts them.

The host fixtures under `tests/` read `gpu/` only. Two differential cases
(`verify-bpipe-v2`, `verify-xdma-v2`) compare against the encoder snapshots in
`tests/reference/*.inc`, which are inert copies taken from the same tag and
are never compiled into the driver. Their presence is a test reference, not
evidence that the vendor behaviour was validated on hardware.

`tools/export-in-tree.py` produces a Linux 7.2 review overlay of the active
implementation, without frozen references and without DKMS compatibility. Its
manifest records source HEAD, dirty state, input/output hashes and the explicit
atomic-name transformation. See [native build instructions](docs/native-build.md).
The overlay is not an upstream patch submission, a license reclassification, a
new hardware claim, or a substitute for the remaining review work.
