#!/usr/bin/env python3
"""The moved-BO unwind releases exactly what it took.

Extracts loonggpu_vm_handle_moved() and loonggpu_vm_wait_pd() from
loonggpu/loonggpu_vm.c and drives them with counting reservation locks, a
scripted update result and a scripted dependency-collection error.  No DRM node,
no device, no MMIO.

An entry point that is missing or has changed shape fails the run.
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

FUNCS = (
    ("loonggpu_vm_handle_moved", "reserved_here"),
    ("loonggpu_vm_wait_pd", "loonggpu_sync_resv"),
)


def source() -> str:
    return (ROOT / VM).read_text(encoding="utf-8")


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
    else:
        raise RuntimeError(f"no body for {name}")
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


def production_text() -> str:
    text = source()
    parts = []
    for name, marker in FUNCS:
        body = extract_function(text, name)
        if marker not in strip_comments(body):
            raise RuntimeError(f"{VM}:{name} no longer contains {marker!r}")
        parts.append(body)
    return "\n\n".join(parts) + "\n"


def check_source_order() -> list[str]:
    problems = []
    text = source()

    moved = strip_comments(extract_function(text, "loonggpu_vm_handle_moved"))
    if "reserved_here" not in moved:
        problems.append("handle_moved no longer records whether it took the lock")
    else:
        unlock = moved.find("if (reserved_here)")
        fail = moved.find("if (r) {")
        if unlock < 0 or fail < 0:
            problems.append("handle_moved no longer has the unlock/error pair")
        elif unlock > fail:
            problems.append("handle_moved releases the lock after the error return")
    if "if (!clear && resv != root_resv)" in moved:
        problems.append("handle_moved still infers the unlock from 'clear'")

    wait_pd = strip_comments(extract_function(text, "loonggpu_vm_wait_pd"))
    if "loonggpu_sync_resv" not in wait_pd:
        problems.append("wait_pd no longer collects the dependency")
    elif wait_pd.find("loonggpu_sync_wait") < wait_pd.find("loonggpu_sync_resv"):
        problems.append("wait_pd waits before collecting the dependency")
    elif "return r;" not in wait_pd.split("loonggpu_sync_wait")[0]:
        problems.append("wait_pd ignores the dependency-collection error")

    dirs = strip_comments(extract_function(text, "loonggpu_vm_update_directories"))
    resv_at = dirs.find("loonggpu_sync_resv")
    submit_at = dirs.find("loonggpu_job_submit")
    if resv_at < 0:
        problems.append("update_directories no longer collects the PDE dependency")
    elif submit_at >= 0 and resv_at > submit_at:
        problems.append("update_directories submits before collecting the dependency")
    elif "if (r)\n" not in dirs[resv_at:resv_at + 200]:
        problems.append("update_directories ignores the dependency-collection error")
    return problems


def main() -> int:
    problems = check_source_order()
    for problem in problems:
        print("FAIL:", problem)

    status = 1 if problems else 0
    cases = []
    with tempfile.TemporaryDirectory(prefix="lg-vm-moved-") as tmp:
        directory = Path(tmp)
        (directory / "production.inc").write_text(production_text())
        exe = directory / "vm-moved"
        build = subprocess.run(
            [os.environ.get("CC", "cc"), "-std=gnu11", "-g", "-O1", "-Wall", "-Wextra",
             "-Wno-unused-parameter", "-Wno-unused-function", "-Wno-sign-compare",
             "-fsanitize=undefined", "-I", str(directory),
             str(ROOT / "tests" / "vm-moved-locks.c"), "-o", str(exe)],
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

    if len(cases) < 10:
        print(f"FAIL: only {len(cases)} case results; the shim did not run")
        status = 1
    if status:
        print(f"FAIL: {len(cases)} cases")
        return 1
    print(f"PASS: {len(cases)} cases; the moved-BO unwind gives back exactly "
          "what it took and a dependency error stops the update")
    return 0


if __name__ == "__main__":
    sys.exit(main())
