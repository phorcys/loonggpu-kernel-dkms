#!/usr/bin/env python3
"""Clear before map, and one page-table write per VA operation.

Extracts loonggpu_gem_va_update_vm() from loonggpu/loonggpu_gem.c and drives it
with stubs; the ordering itself (deferred clears before the switch, the map
inside the switch) is checked on the source, because it lives in the ioctl where
a host shim would need ttm and drm.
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
GEM = "loonggpu/loonggpu_gem.c"


def source() -> str:
    return (ROOT / GEM).read_text(encoding="utf-8")


def _skip(text: str, i: int) -> int:
    c = text[i]
    if c == "/" and text[i + 1:i + 2] == "/":
        end = text.find(chr(10), i)
        return len(text) if end < 0 else end
    if c == "/" and text[i + 1:i + 2] == "*":
        end = text.find("*/", i)
        if end < 0:
            raise RuntimeError("unterminated comment")
        return end + 2
    if c in "\"'":
        j = i + 1
        while text[j] != c:
            j += 2 if text[j] == "\\" else 1
        return j + 1
    return i


def extract_function(text: str, name: str) -> str:
    match = re.search(r"(?m)^(?:static\s+)?[A-Za-z_][\w \t\*]*?\b"
                      + re.escape(name) + r"\s*\(", text)
    if not match:
        raise RuntimeError(f"definition of {name} not found")
    i, depth = match.start(), 0
    while i < len(text):
        skipped = _skip(text, i)
        if skipped != i:
            i = skipped
            continue
        if text[i] == "(":
            depth += 1
        elif text[i] == ")":
            depth -= 1
        elif text[i] == "{" and depth == 0:
            break
        i += 1
    start, depth = i, 0
    while i < len(text):
        skipped = _skip(text, i)
        if skipped != i:
            i = skipped
            continue
        if text[i] == "{":
            depth += 1
        elif text[i] == "}":
            depth -= 1
            if depth == 0:
                return text[match.start():i + 1]
        i += 1
    raise RuntimeError(f"unbalanced body for {name}")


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


def check_source_order() -> list[str]:
    problems = []
    text = source()
    update_vm = strip_comments(extract_function(text, "loonggpu_gem_va_update_vm"))
    if "loonggpu_vm_bo_update(" in update_vm:
        problems.append("va_update_vm writes page tables again (MAP/REPLACE update twice)")
    if "loonggpu_vm_clear_freed(" in update_vm:
        problems.append("va_update_vm still clears deferred ranges after the map")

    ioctl = strip_comments(extract_function(text, "loonggpu_gem_va_ioctl"))
    clear_at = ioctl.find("loonggpu_vm_clear_freed(")
    # The operation switch is the *last* one: an earlier switch validates the
    # per-operation arguments before anything is reserved.
    switch_at = ioctl.rfind("switch (args->operation)")
    map_at = ioctl.find("loonggpu_vm_bo_update(adev, bo_va, false)")
    if clear_at < 0:
        problems.append("the ioctl no longer flushes deferred clears")
    elif switch_at < 0:
        problems.append("the operation switch is gone")
    elif clear_at > switch_at:
        problems.append("deferred clears run after the operation that may reuse them")
    if map_at < 0:
        problems.append("the ioctl no longer writes page tables for MAP")
    elif clear_at > map_at:
        problems.append("the MAP page-table write happens before the deferred clear")
    return problems


def main() -> int:
    problems = check_source_order()
    for problem in problems:
        print("FAIL:", problem)

    status = 1 if problems else 0
    cases = []
    with tempfile.TemporaryDirectory(prefix="lg-va-update-") as tmp:
        directory = Path(tmp)
        (directory / "production.inc").write_text(
            extract_function(source(), "loonggpu_gem_va_update_vm") + "\n")
        exe = directory / "va-update"
        build = subprocess.run(
            [os.environ.get("CC", "cc"), "-std=gnu11", "-g", "-O1", "-Wall", "-Wextra",
             "-Wno-unused-parameter", "-Wno-unused-function", "-Wno-sign-compare",
             "-fsanitize=undefined", "-I", str(directory),
             str(ROOT / "tests" / "va-update-order.c"), "-o", str(exe)],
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

    if len(cases) < 6:
        print(f"FAIL: only {len(cases)} case results; the shim did not run")
        status = 1
    if status:
        print(f"FAIL: {len(cases)} cases")
        return 1
    print(f"PASS: {len(cases)} cases; deferred clears run before the map and each "
          "VA operation writes the page tables once")
    return 0


if __name__ == "__main__":
    sys.exit(main())
