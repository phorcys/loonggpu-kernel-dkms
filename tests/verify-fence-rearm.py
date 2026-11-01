#!/usr/bin/env python3
"""The fallback timer keeps observing after a stale writeback word.

Extracts loonggpu_fence_process(), its seq-validity rule and the read/rearm
helpers from loonggpu/loonggpu_fence.c and drives them with a scripted
writeback word and a counting mod_timer.  No DRM node, no device, no MMIO.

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
FENCE = "loonggpu/loonggpu_fence.c"

FUNCS = (
    ("loonggpu_fence_read", "cpu_addr"),
    ("loonggpu_fence_seq_valid", "observed - last"),
    ("loonggpu_fence_schedule_fallback", "mod_timer"),
    ("loonggpu_fence_rearm_if_pending", "initialized"),
    ("loonggpu_fence_process", "loonggpu_fence_rearm_if_pending"),
)


def source() -> str:
    return (ROOT / FENCE).read_text(encoding="utf-8")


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
            raise RuntimeError(f"{FENCE}:{name} no longer contains {marker!r}")
        parts.append(body)
    return "\n\n".join(parts) + "\n"


def check_source_order() -> list[str]:
    problems = []
    process = strip_comments(extract_function(source(), "loonggpu_fence_process"))
    if "loonggpu_fence_rearm_if_pending(ring)" not in process:
        problems.append("process() no longer rearms; a stale word stops the timer")
    if "loonggpu_fence_schedule_fallback(ring)" in process:
        problems.append("process() arms the timer directly again instead of going "
                        "through the pending check")

    rearm = strip_comments(extract_function(source(), "loonggpu_fence_rearm_if_pending"))
    for marker in ("drv->initialized", "drv->sync_seq", "drv->last_seq",
                   "loonggpu_fence_schedule_fallback(ring)"):
        if marker not in rearm:
            problems.append(f"the rearm guard on {marker!r} is gone")
    return problems


def main() -> int:
    problems = check_source_order()
    for problem in problems:
        print("FAIL:", problem)

    status = 1 if problems else 0
    cases = []
    with tempfile.TemporaryDirectory(prefix="lg-fence-rearm-") as tmp:
        directory = Path(tmp)
        (directory / "production.inc").write_text(production_text())
        exe = directory / "fence-rearm"
        build = subprocess.run(
            [os.environ.get("CC", "cc"), "-std=gnu11", "-g", "-O1", "-Wall", "-Wextra",
             "-Wno-unused-parameter", "-Wno-unused-function", "-Wno-sign-compare",
             "-fsanitize=undefined", "-I", str(directory),
             str(ROOT / "tests" / "fence-rearm.c"), "-o", str(exe)],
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
    print(f"PASS: {len(cases)} cases; a stale or future writeback word keeps "
          "the fallback observation alive and never completes a fence")
    return 0


if __name__ == "__main__":
    sys.exit(main())
