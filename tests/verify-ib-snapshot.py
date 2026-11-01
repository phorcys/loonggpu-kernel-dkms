#!/usr/bin/env python3
"""The submit ledger reads a snapshot, never a live userspace mapping.

Extracts loonggpu_ib_snapshot() from loonggpu/loonggpu_ib.c and drives it with a
scripted mapping and a kmap that can fail.  The consumer side is checked on the
source: the fill path must not keep a mapping and the ledger must prefer the
snapshot.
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
IB = "loonggpu/loonggpu_ib.c"
CS = "loonggpu/loonggpu_cs.c"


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
    match = re.search(r"(?m)^(?:static\s+)?(?:void|int|bool)[\w \t\*]*?\b"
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


def check_source() -> list[str]:
    problems = []
    ib = strip_comments((ROOT / IB).read_text())
    cs = strip_comments((ROOT / CS).read_text())

    if "loonggpu_ib_map_user" in ib or "loonggpu_ib_map_user" in cs:
        problems.append("the lock-free mapping helper is still present")
    if "loonggpu_ib_snapshot(" not in cs:
        problems.append("the fill path no longer captures a snapshot")
    if "ib0->snapshot_valid" not in ib:
        problems.append("the submit ledger no longer prefers the snapshot")
    body = strip_comments(extract_function(ib, "loonggpu_ib_snapshot"))
    for marker in ("snapshot_valid = false", "loonggpu_bo_kmap", "memcpy",
                   "snapshot_valid = true"):
        if marker not in body:
            problems.append(f"snapshot() lost {marker!r}")
    if "ib->ptr =" in body:
        problems.append("snapshot() publishes a live mapping again")
    return problems


def main() -> int:
    problems = check_source()
    for problem in problems:
        print("FAIL:", problem)

    status = 1 if problems else 0
    cases = []
    with tempfile.TemporaryDirectory(prefix="lg-ib-snapshot-") as tmp:
        directory = Path(tmp)
        (directory / "production.inc").write_text(
            extract_function((ROOT / IB).read_text(), "loonggpu_ib_snapshot") + "\n")
        exe = directory / "ib-snapshot"
        build = subprocess.run(
            [os.environ.get("CC", "cc"), "-std=gnu11", "-g", "-O1", "-Wall", "-Wextra",
             "-Wno-unused-parameter", "-Wno-unused-function", "-Wno-sign-compare",
             "-fsanitize=undefined", "-I", str(directory),
             str(ROOT / "tests" / "ib-snapshot.c"), "-o", str(exe)],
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

    if len(cases) < 8:
        print(f"FAIL: only {len(cases)} case results; the shim did not run")
        status = 1
    if status:
        print(f"FAIL: {len(cases)} cases")
        return 1
    print(f"PASS: {len(cases)} cases; the ledger consumes a bounded immutable "
          "snapshot and an unusable mapping is reported, not dereferenced")
    return 0


if __name__ == "__main__":
    sys.exit(main())
