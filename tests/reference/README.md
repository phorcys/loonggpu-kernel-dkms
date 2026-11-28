# Frozen vendor snapshots for differential host tests

These files are *snapshots* of the frozen vendor reference implementation
(`loonggpu/loonggpu_bpipe.c`, `loonggpu/loonggpu_xdma.c`) taken at kernel commit
`6708b03` (tag `frozen-vendor-refs`, branch `legacy/frozen-vendor`).

They exist only so the host differential tests keep an independent reference
after the frozen trees were removed from the active source tree. They are not
build inputs, are never compiled into the driver, and carry no hardware claim.
If the active encoder changes intentionally, update the expected values in
`tests/*-v2.c` instead of editing these snapshots.
