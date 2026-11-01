#!/usr/bin/env python3
"""Diagnostics must not claim more than they know.

Extracts three production functions - the per-VM cleared-range window, its hit
test and the frame-owner snapshot - into production.inc and drives them from
tests/diagnostic-snapshots.c, then checks on the source that the consumers use
them: the fault gate asks the exact ranges, and the stuck-frame watchdog reads
the published owner instead of following a task_struct pointer.
"""
from __future__ import annotations

import json
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
VM = "loonggpu/loonggpu_vm.c"
MMU = "loonggpu/loonggpu_mmu.c"
RING = "loonggpu/loonggpu_ring.c"
JOB = "loonggpu/loonggpu_job.c"
HEADER = "include/loonggpu_vm.h"

EXTRACT = [
    (VM, "loonggpu_vm_note_cleared"),
    (MMU, "loonggpu_vm_clear_window_hit"),
    (RING, "loonggpu_ring_publish_owner"),
    (RING, "loonggpu_ring_owner_snapshot"),
]


def source(path: str) -> str:
    return (ROOT / path).read_text(encoding="utf-8")


def _skip(text: str, i: int) -> int:
    c = text[i]
    if c == "/" and text[i + 1:i + 2] == "/":
        end = text.find(chr(10), i)
        return len(text) if end < 0 else end
    if c == "/" and text[i + 1:i + 2] == "*":
        return text.find("*/", i) + 2
    if c in "\"'":
        j = i + 1
        while text[j] != c:
            j += 2 if text[j] == "\\" else 1
        return j + 1
    return i


def extract_function(text: str, name: str) -> str:
    """The definition of @name (prototypes and calls are skipped)."""
    for candidate in re.finditer(r"(?m)^(?:static\s+)?[A-Za-z_][\w \t\*]*?\b"
                                 + re.escape(name) + r"\s*\(", text):
        depth, i = 0, candidate.end() - 1
        while i < len(text):
            if text[i] == "(":
                depth += 1
            elif text[i] == ")":
                depth -= 1
                if depth == 0:
                    break
            i += 1
        if text[i + 1:i + 200].lstrip().startswith("{"):
            start = candidate.start()
            depth = 0
            for j in range(i, len(text)):
                if text[j] == "{":
                    depth += 1
                elif text[j] == "}":
                    depth -= 1
                    if depth == 0:
                        return text[start:j + 1]
    raise RuntimeError(f"definition of {name} not found")


def strip_comments(text: str) -> str:
    out, i = [], 0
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


def check_source() -> list[str]:
    problems = []
    header = source(HEADER)
    mmu = strip_comments(source(MMU))
    job = strip_comments(source(JOB))
    vm = strip_comments(source(VM))

    if "clear_win_lo[LOONGGPU_VM_CLEAR_WIN_RANGES]" not in header:
        problems.append("the VM keeps a bounding box instead of exact ranges")
    if "LOONGGPU_VM_CLEAR_WIN_RANGES" not in header:
        problems.append("the range array size is not named")

    hit = mmu[mmu.find("loonggpu_vm_clear_window_hit"):]
    if "clear_win_count" not in hit[:2500]:
        problems.append("the hit test does not walk the stored ranges")
    if re.search(r"addr\s*>=\s*READ_ONCE\(vm->clear_win_lo\)\b", hit):
        problems.append("the hit test still compares against a bounding box")

    note = vm[vm.find("loonggpu_vm_note_cleared"):]
    if "clear_win_dropped" not in note[:3000]:
        problems.append("a full range list is not counted when it drops one")

    if "loonggpu_ring_owner_snapshot(" not in job:
        problems.append("the stuck-frame watchdog does not read the owner snapshot")
    if re.search(r"ring->frame_owner->", job):
        problems.append("the watchdog still dereferences ring->frame_owner")
    if "loonggpu_task_state_by_pid(" not in job:
        problems.append("the task state is not read by pid under RCU")
    return problems


def main() -> int:
    problems = check_source()
    for problem in problems:
        print("FAIL:", problem)

    status = 1 if problems else 0
    cases = []
    with tempfile.TemporaryDirectory(prefix="lg-diagnostics-") as tmp:
        directory = Path(tmp)
        parts = []
        try:
            for path, name in EXTRACT:
                parts.append(extract_function(source(path), name))
        except RuntimeError as error:
            print(f"FAIL: cannot build the shim: {error}")
            print("FAIL: 0 cases")
            return 1
        (directory / "production.inc").write_text("\n\n".join(parts) + "\n")
        exe = directory / "diagnostic-snapshots"
        build = subprocess.run(
            [os.environ.get("CC", "cc"), "-std=gnu11", "-g", "-O1", "-Wall", "-Wextra",
             "-Wno-unused-parameter", "-Wno-unused-function", "-Wno-sign-compare",
             "-fsanitize=undefined", "-I", str(directory),
             str(ROOT / "tests" / "diagnostic-snapshots.c"), "-o", str(exe)],
            text=True, capture_output=True)
        if build.returncode:
            print("FAIL: build\n" + build.stdout + build.stderr)
            print("FAIL: 0 cases")
            return 1
        run = subprocess.run([str(exe)], text=True, capture_output=True, timeout=60)
        output = run.stdout + run.stderr

    for line in output.splitlines():
        line = line.strip()
        if not line.startswith("{"):
            print(line)
            continue
        record = json.loads(line)
        if record.get("result") == "fail":
            print("FAIL:", record["case"], record.get("detail", ""))
            status = 1
        cases.append(record)

    if len(cases) < 16:
        print(f"FAIL: only {len(cases)} case results; the shim did not run")
        status = 1
    if status:
        print(f"FAIL: {len(cases)} cases")
        return 1
    print(f"PASS: {len(cases)} cases; cleared ranges are exact and the frame "
          "owner is a published snapshot")
    return 0


if __name__ == "__main__":
    sys.exit(main())
