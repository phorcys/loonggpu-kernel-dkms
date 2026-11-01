#!/usr/bin/env python3
"""The userq doorbell joins every page-table dependency it has.

Two properties are pinned against the production source, because neither is
visible from userspace:

  * the clear's fence is *kept*: it is submitted on
    adev->gfx.maintenance_entity while moved/directory updates are submitted on
    vm->entity, so replacing it with vm->last_update drops a dependency the
    newer fence does not cover;
  * every dependency is waited for and its status read afterwards, so a
    timeout, a cancellation or an errored fence stops the doorbell.

tests/userq-join.c drives lg_userq_wait_fence() with scripted fences.
"""
from __future__ import annotations

import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SOURCE = "loonggpu/loonggpu_drm_userq.c"

# Two shims: the wait helper alone, and the whole decision path the doorbell
# takes.
SHIMS = [
    ("userq-join", ["lg_userq_wait_fence"]),
    ("userq-update-vm", ["lg_userq_wait_fence", "lg_userq_update_vm"]),
]


def strip_comments(text: str) -> str:
    out = []
    i = 0
    while i < len(text):
        if text.startswith("/*", i):
            i = text.index("*/", i) + 2
        elif text.startswith("//", i):
            end = text.find(chr(10), i)
            i = len(text) if end < 0 else end
        else:
            out.append(text[i])
            i += 1
    return "".join(out)


def body(text: str, name: str) -> str:
    marker = f"{name}("
    start = text.find(marker)
    while start >= 0:
        brace = text.find("{", start)
        semi = text.find(";", start)
        if brace > 0 and (semi < 0 or brace < semi):
            depth = 0
            for pos in range(brace, len(text)):
                if text[pos] == "{":
                    depth += 1
                elif text[pos] == "}":
                    depth -= 1
                    if depth == 0:
                        line_start = text.rfind("\n", 0, start) + 1
                        # The return type may sit on the line above the name.
                        while line_start > 0:
                            prev_end = line_start - 1
                            prev_start = text.rfind("\n", 0, prev_end) + 1
                            prev = text[prev_start:prev_end].strip()
                            if prev and "(" not in prev and not prev.endswith((";", "}", "{")):
                                line_start = prev_start
                            else:
                                break
                        return text[line_start:pos + 1]
        start = text.find(marker, start + 1)
    return ""


def main() -> int:
    text = (ROOT / SOURCE).read_text(encoding="utf-8")
    clean = strip_comments(text)
    problems = []

    update = body(clean, "lg_userq_update_vm")
    if not update:
        problems.append("lg_userq_update_vm() not found")

    # The clear's fence must not be replaced by vm->last_update.
    if re.search(r"dma_fence_put\(\s*fence\s*\)\s*;\s*\n\s*fence\s*=\s*dma_fence_get\(\s*vm->last_update\s*\)", update):
        problems.append("the clear's fence is still replaced by vm->last_update")
    if "moved_fence = dma_fence_get(vm->last_update)" not in update:
        problems.append("vm->last_update is no longer joined as its own dependency")

    # Both dependencies must be waited for, and the clear's fence must be the
    # one clear_freed_published() produced (not a later one standing in for it).
    if "lg_userq_wait_fence(clear_fence)" not in update:
        problems.append("the clear's fence is never waited for")
    if "lg_userq_wait_fence(moved_fence)" not in update:
        problems.append("the moved-update fence is never waited for")
    if "loonggpu_vm_clear_freed_published(adev, vm, &clear_fence)" not in update:
        problems.append("the clear no longer reports its fence")

    # The clear's fence may be initialised once and put once; anything else
    # drops the dependency early.
    standalone = [line for line in update.splitlines()
                  if line.strip().startswith("clear_fence") and "=" in line]
    if standalone:
        problems.append("the clear's fence is reassigned instead of kept")
    if len(re.findall(r"dma_fence_put\(\s*clear_fence\s*\)", update)) != 1:
        problems.append("the clear's fence is put more than once")

    # Status must be read after the wait, inside the helper.
    helper = body(clean, "lg_userq_wait_fence")
    if not helper:
        problems.append("lg_userq_wait_fence() not found")
    elif helper.find("dma_fence_wait_timeout") > helper.find("dma_fence_get_status"):
        problems.append("the status is read before the wait")

    for problem in problems:
        print("FAIL:", problem)

    for shim, functions in SHIMS:
        with tempfile.TemporaryDirectory(prefix=f"lg-{shim}-") as tmp:
            directory = Path(tmp)
            (directory / "production.inc").write_text(
                "\n\n".join(body(clean, name) for name in functions) + "\n")
            exe = directory / shim
            build = subprocess.run(
                [os.environ.get("CC", "cc"), "-std=gnu11", "-g", "-O1", "-Wall", "-Wextra",
                 "-Wno-unused-parameter", "-Wno-unused-function", "-fsanitize=undefined",
                 "-I", str(directory), str(ROOT / "tests" / f"{shim}.c"), "-o", str(exe)],
                text=True, capture_output=True)
            if build.returncode:
                print(f"FAIL: build {shim}\n" + build.stdout + build.stderr[-2500:])
                return 1
            run = subprocess.run([str(exe)], text=True, capture_output=True)
            sys.stdout.write(run.stdout)
            sys.stderr.write(run.stderr)
            if run.returncode:
                print(f"FAIL: {shim}")
                return 1

    if problems:
        return 1
    print("PASS: the doorbell joins the clear fence and the moved-update fence, "
          "and a timeout/cancel/error stops it")
    return 0


if __name__ == "__main__":
    sys.exit(main())
