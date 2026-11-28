#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Exercise the production VM_DESTROY path with controlled task interleavings."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(root / "tools"))
from extract_pure import extract_function

source = (root / "gpu/loonggpu_vm.c").read_text()
with tempfile.TemporaryDirectory(prefix="loonggpu-vm-destroy-") as tmp:
    out = Path(tmp)
    (out / "production.inc").write_text("\n".join(extract_function(source, name) for name in
        ("loonggpu_vm_stop_dispatch", "loonggpu_vm_destroy_ioctl")))
    binary = out / "test"
    subprocess.run([os.environ.get("CC", "cc"), "-std=gnu11", "-Wall", "-Wextra",
                    "-Werror", "-Wno-unused-parameter", "-UNDEBUG", "-pthread",
                    "-fsanitize=undefined", "-fno-sanitize-recover=all", "-I", tmp,
                    root / "tests/vm-destroy-concurrency-v2.c", "-o", binary], check=True)
    subprocess.run([binary], check=True, timeout=15)
