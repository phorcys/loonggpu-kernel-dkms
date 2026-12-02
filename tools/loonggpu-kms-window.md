# Primary source-window visual comparison

`loonggpu-kms-flip` can represent the same pixels as either a framebuffer with
a byte offset or a larger framebuffer with nonzero source coordinates. Both
framebuffers reference one dumb BO with identical format and pitch. The `a`/`s`
commands update the primary plane through standard KMS; they do not change
the mode. This tests the driver's atomic path through the SETPLANE helper.

Build:

```sh
cc -O2 -Wall -Wextra -Werror tools/loonggpu-kms-flip.c \
  $(pkg-config --cflags --libs libdrm) -o loonggpu-kms-flip
python3 tests/verify-kms-window.py
```

The host test mocks BO allocation, mapping, FB creation and plane updates;
it never opens a DRM device. It checks pixel locations, offset/full-FB bounds,
2/4-byte formats, the two requests, cursor/default dimensions, partial creation
cleanup and invalid CLI coordinates. Passing it is not a display result.

For a real run, select the actual card and connected output ID, use a known
working mode and stop other clients changing the mode. Example parameters for
the previously tested HDMI 1920×1080@60 mode, with placeholders to replace:

```text
./loonggpu-kms-flip CARD 1920 2008 2052 2200 1080 1084 1089 1125 148500 pp CONNECTOR_ID xrgb8888 65,17
```

The canvas is 1985×1097; the white-bordered four-color window begins at (65,17)
and ends at the canvas's right/bottom edges. Gray surrounds the window, making
an incorrect origin visible. The initial display uses the offset FB alias.
Expected quadrants are blue, magenta, cyan, yellow, with all four white borders.

1. Confirm the initial alias image visually and record the active bank address,
   stride and origin from the existing driver diagnostics.
2. Enter `s` to display the same BO through the larger FB and SRC_X/Y. Obtain
   visual feedback before continuing. The image and physical address should be
   unchanged; an address readback alone is not visual proof.
3. Enter `a` to reverse the comparison. Confirm the same full image again.
4. Enter `q` to exit normally, then confirm console restoration separately.

Run separate cases for (0,0), (1,0), (0,1), (65,17), and for `rgb565`. Record each
case's exact command, module srcversion, output/BO/FB IDs, logs, hardware address
and visual response. Do not batch switches ahead of the user's observation.
Any display mismatch, timeout or kernel error ends the current case; do not
retry it blindly. The tool retains both BOs during the alias/source comparison.
Existing `0`/`1` flips and `r` retirement also honor the selected representation,
but they are subsequent tests after the single-BO equivalence control passes.

The tool waits up to 300 seconds for each command, and up to two seconds for a
page-flip event; allow an outer process deadline when running it. A blocking
SETPLANE return is logged separately and is not called a page-flip event. If the
tool expires or exits, a later visual answer cannot be attributed to its old
pattern; check the process and current state before asking again.

This test does not establish nonzero hardware fborigin semantics, native DMA
drain, arbitrary desktop sizes, or LG210 behavior. No raw packet, shader or GPU
virtual address is used. At introduction it has only been compiled/host-tested;
the current sleep-test display must remain untouched until that test is done.
