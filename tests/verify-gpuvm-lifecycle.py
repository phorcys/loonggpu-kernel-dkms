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
run("gart-lifetime-v2.c", extract_function((gpu / "loonggpu_ttm.c").read_text(),
                                            "loonggpu_bo_unpin") + "\n" +
    gart[gart.index("static int loonggpu_gart_pin"):],
    {"gart-type.inc": header[header.index("#define LOONGGPU_GART_INDEX_BITS"):
                             header.index("int loonggpu_gart_init")]})
