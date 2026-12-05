# DEFECT: a refused IB submission leaks its TTM reservation

Found by the E11 guard-page work (tools/probe, task-66) on 2026-11-08, module a868f6a.

## Reproducer

Any submission whose IB is refused by loonggpu_ib_admit(): a 0-byte IB is the smallest
one (tools/probe/lgprobe guard empty).

    lgprobe: cs_submit -> -EINVAL
    dmesg: IB admission refused (-22): 1 chunks
    dmesg: Failed to process the buffer list -22!
    then: the process blocks forever in ttm_eu_reserve_buffers (D state)

## Code path

- loonggpu_cs_ioctl calls loonggpu_cs_parser_bos() (loonggpu/loonggpu_cs.c:1584), which
  reserves the BOs through lg_ttm_eu_reserve_buffers() (:710).
- It then calls loonggpu_ib_admit() (:1590); on refusal it jumps to out.
- reserved_buffers = true is set only at :1603, after the admit check.
- out calls loonggpu_cs_parser_fini(&parser, r, false) (:1621); fini backs the
  reservation off only when backoff is true (:870-872).
- Net effect: the reservation is leaked, the BOs stay dma_resv-locked.

## Impact

1. The submitting client wedges on its next operation on those BOs
   (wchan = ttm_eu_reserve_buffers, state D, unkillable).
2. New DRM clients wedge in drm_open while the leak exists (observed: two probe
   processes in D with wchan = drm_open). Already-open clients keep working.
3. Recovery requires a reboot or module reload.

## Fix direction (driver owner, not applied here)

Set reserved_buffers = true immediately after loonggpu_cs_parser_bos() succeeds, i.e.
before loonggpu_ib_admit(), so the refusal path backs the reservation off. Alternatively
have parser_fini consult parser.ticket state instead of a caller-supplied flag.
