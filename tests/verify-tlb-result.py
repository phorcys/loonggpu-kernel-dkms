#!/usr/bin/env python3
"""No TLB result is a success unless the invalidation was observed.

Extracts loonggpu_tlb_fence_work() and loonggpu_vm_tlb_flush() from
loonggpu/loonggpu_vm.c and drives them with a fence that carries an error, a
scripted MMU flush and an allocator that can fail.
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
    ("loonggpu_tlb_fence_work", "dma_fence_set_error"),
    ("loonggpu_vm_tlb_flush", "loonggpu_mmu_flush_all_tlb"),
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


def check_source() -> list[str]:
    problems = []
    text = source()
    flush = strip_comments(extract_function(text, "loonggpu_vm_tlb_flush"))
    oom = flush.find("if (!f) {")
    if oom < 0:
        problems.append("the allocation-failure path is gone")
    else:
        tail = flush[oom:]
        if "loonggpu_mmu_flush_all_tlb(ldev);" in tail.replace("r = loonggpu_mmu_flush_all_tlb(ldev);", ""):
            problems.append("the inline flush result is ignored again (stub success)")
        if "return 0;" not in tail.split("dma_fence_get_stub")[0]:
            problems.append("a failed inline flush no longer refuses a generation")
    work = strip_comments(extract_function(text, "loonggpu_tlb_fence_work"))
    if "->error" not in work.split("dma_fence_wait")[1][:400]:
        problems.append("the worker no longer reads the dependency's terminal status")
    return problems


def main() -> int:
    problems = check_source()
    for problem in problems:
        print("FAIL:", problem)

    status = 1 if problems else 0
    cases = []
    with tempfile.TemporaryDirectory(prefix="lg-tlb-result-") as tmp:
        directory = Path(tmp)
        (directory / "production.inc").write_text(production_text())
        exe = directory / "tlb-result"
        build = subprocess.run(
            [os.environ.get("CC", "cc"), "-std=gnu11", "-g", "-O1", "-Wall", "-Wextra",
             "-Wno-unused-parameter", "-Wno-unused-function", "-Wno-sign-compare",
             "-fsanitize=undefined", "-I", str(directory),
             str(ROOT / "tests" / "tlb-result.c"), "-o", str(exe)],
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
    print(f"PASS: {len(cases)} cases; a failed page-table update or flush never "
          "reports a successful invalidation")
    return 0


if __name__ == "__main__":
    sys.exit(main())
