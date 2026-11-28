#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Build and run the fence ownership fixture against this driver checkout."""
import os
from pathlib import Path
import re
import subprocess
import tempfile


root = Path(__file__).resolve().parents[1]
gpu = root / "gpu"
bind = (gpu / "loonggpu_vm_bind.c").read_text()
internal = (gpu / "loonggpu_vm_bind_internal.h").read_text()
execute = (gpu / "loonggpu_exec.c").read_text()


def definition(source, name):
    return re.search(r"^struct " + name + r" \{.*?^\};", source, re.M | re.S)[0]


def section(source, start, end):
    return source[source.rindex(start):source.index(end, source.rindex(start))]


production = "\n".join([
    re.sub(r"^#include .*\n", "", (gpu / "loonggpu_fence.c").read_text(), flags=re.M),
    section(bind, "void loonggpu_vm_bind_fence_return(", "static void loonggpu_vm_bind_chains_return"),
    definition(internal, "loonggpu_vm_bind_fence"),
    section(bind, "static const char *loonggpu_vm_bind_fence_driver(", "int loonggpu_vm_bind_init"),
    definition(execute, "loonggpu_cpu_fence"),
    section(execute, "static const char *loonggpu_cpu_fence_driver_name(", "static int loonggpu_job_alloc_cpu_done"),
])
with tempfile.TemporaryDirectory(prefix="loonggpu-fence-") as directory:
    path = Path(directory)
    header = (gpu / "loonggpu_fence.h").read_text()
    (path / "fence-header.inc").write_text(re.sub(r"^#include .*\n", "", header, flags=re.M))
    (path / "production.inc").write_text(production)
    binary = path / "test"
    subprocess.run([os.environ.get("CC", "cc"), "-std=gnu11", "-Wall", "-Wextra",
                    "-Werror", "-Wno-unused-parameter", "-UNDEBUG", "-fsanitize=undefined",
                    "-fno-sanitize-recover=all", "-I", directory,
                    root / "tests/fence-lifetime-v2.c", "-o", binary], check=True)
    subprocess.run([binary], check=True, timeout=15)
