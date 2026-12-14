#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Compile the production GPUVM paths with the host lifecycle fixtures."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parents[1]
gpu = root / "gpu"
sys.path.insert(0, str(root / "tools"))
from extract_pure import extract_function


def run(fixture, production, includes):
    with tempfile.TemporaryDirectory(prefix="loonggpu-vm-") as tmp:
        path = Path(tmp)
        for name, text in includes.items():
            (path / name).write_text(text)
        (path / "production.inc").write_text(production)
        binary = path / "test"
        subprocess.run([os.environ.get("CC", "cc"), "-std=gnu11", "-pthread",
                        "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
                        "-UNDEBUG", "-fsanitize=undefined", "-fno-sanitize-recover=all",
                        "-I", tmp, root / "tests" / fixture, "-o", binary], check=True)
        subprocess.run([binary], check=True, timeout=25)


header = (gpu / "loonggpu_gart.h").read_text()
gart = (gpu / "loonggpu_gart.c").read_text()
dma = extract_function((gpu / "loonggpu_pte.h").read_text(), "loonggpu_tt_dma_valid") + "\n"
run("gart-lifetime-v2.c", dma + extract_function((gpu / "loonggpu_ttm.c").read_text(),
                                            "loonggpu_bo_unpin") + "\n" +
    gart[gart.index("static int loonggpu_gart_pin"):],
    {"gart-type.inc": header[header.index("#define LOONGGPU_GART_INDEX_BITS"):
                             header.index("int loonggpu_gart_init")]})

drv = (gpu / "loonggpu_drv.h").read_text()
ih = (gpu / "loonggpu_ih.h").read_text()
mmu = (gpu / "loonggpu_mmu.c").read_text()
run("mmu-lifecycle-v2.c",
    mmu[mmu.index("#define LOONGGPU_MMU_RETRY_BUDGET"):mmu.index("/* Shared host facts")],
    {"fault-type.inc": ih[ih.index("struct loonggpu_iv {"):ih.index("/* Software storage")] +
     drv[drv.index("#define LOONGGPU_FAULT_HISTORY"):drv.index("/* Faults a single")]})

main = (gpu / "loonggpu_main.c").read_text()
run("chip-v2.c", extract_function(main, "loonggpu_check_hwinf") + "\n" +
    "\n".join(line for line in mmu.splitlines() if line.startswith(
        ("#define LOONGGPU_MMU_ENABLE", "#define LOONGGPU_MMU_EN_FAULT"))) + "\n" +
    extract_function(mmu, "loonggpu_mmuen_value"), {})

vm = (gpu / "loonggpu_vm.c").read_text()
run("tt-address-v2.c", dma + extract_function(vm[vm.index("#define LOONGGPU_VRAM_WINDOW"):],
                                      "loonggpu_vm_pte_address"), {})

ids = (gpu / "loonggpu_ids.c").read_text()
idh = (gpu / "loonggpu_ids.h").read_text()
hw = (gpu / "loonggpu_hw.c").read_text()
run("vmid-allocation-v2.c",
    "\n".join(line for line in idh.splitlines() if line.startswith(
        ("#define LOONGGPU_NUM_VMID", "#define LOONGGPU_KERNEL_VMID",
         "#define LOONGGPU_LG200_FIRST_COMPUTE_VMID"))) + "\n" +
    idh[idh.index("struct loonggpu_vmid_mgr {"):idh.index("void loonggpu_vmid_mgr_init")] +
    ids[ids.index("void loonggpu_vmid_mgr_init"):] + "\n" +
    extract_function(hw, "loonggpu_native_compute_configured"), {})

ring_h = (gpu / "loonggpu_ring.h").read_text()
ring_c = (gpu / "loonggpu_ring.c").read_text()
run("ring-profile-v2.c",
    ring_c[ring_c.index("const struct loonggpu_ring_desc lg200_rings"):
           ring_c.index("const char *loonggpu_ring_name")] +
    extract_function(ring_c, "loonggpu_ring_vm_bind_type") + "\n" +
    extract_function(ring_c, "loonggpu_ring_pad"),
    {"profile.inc": ring_h[ring_h.index("enum loonggpu_ring_type {"):
                           ring_h.index("extern const struct loonggpu_ring_desc")]})

debugfs = (gpu / "loonggpu_debugfs.c").read_text()
run("fault-progress-v2.c",
    drv[drv.index("struct loonggpu_fault_fence {"):drv.index("/* One reported MMU fault")] +
    extract_function(mmu, "loonggpu_fault_snapshot_fences") + "\n" +
    extract_function(debugfs, "loonggpu_fault_progress"), {})
