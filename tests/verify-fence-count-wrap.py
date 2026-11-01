#!/usr/bin/env python3
"""The 32-bit hardware sequence wraps and the count must survive it.

Extracts loonggpu_fence_count_emitted() from loonggpu/loonggpu_fence.c and
drives it across the 32-bit wrap.  The function does its arithmetic in 64 bits
and truncates at the end; the naive 32-bit subtraction gives the same answer
everywhere except across the wrap, where it reports zero credit for a ring that
has work in flight.

The second property is that this 32-bit quantity is not the 64-bit context
sequence: the context sequence is u64 in struct loonggpu_ctx_ring and never
meets this arithmetic, so the two must not be merged into one type.
"""
from __future__ import annotations

import json
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
FENCE = "loonggpu/loonggpu_fence.c"
CTX_H = "include/loonggpu.h"
FUNC = "loonggpu_fence_count_emitted"
MARKER = "0x100000000ull"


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
        if text[i] == "{":
            depth += 1
        elif text[i] == "}":
            depth -= 1
            if depth == 0:
                return text[match.start():i + 1]
        i += 1
    raise RuntimeError(f"unterminated body of {name}")


def structural_problems() -> list[str]:
    problems = []
    header = (ROOT / CTX_H).read_text(encoding="utf-8")
    # the context sequence stays 64-bit
    if not re.search(r"struct loonggpu_ctx_ring \{[^}]*?uint64_t\s+sequence;",
                     header, re.S):
        problems.append("the context sequence is no longer 64-bit: the hardware "
                        "sequence's wrap arithmetic must not be borrowed for it")
    return problems


def main() -> int:
    source = (ROOT / FENCE).read_text(encoding="utf-8")
    body = extract_function(source, FUNC)
    problems = structural_problems()
    if problems:
        for problem in problems:
            print("FAIL:", problem)
        return 1
    with tempfile.TemporaryDirectory(prefix="lg-fence-wrap-") as tmp:
        root = Path(tmp)
        (root / "production.inc").write_text(body + "\n", encoding="utf-8")
        import shutil
        shutil.copy(ROOT / "tests" / "fence-count-wrap.c", root / "fence-count-wrap.c")
        binary = root / "fence-count-wrap"
        build = subprocess.run(["cc", "-O1", "-o", str(binary),
                                str(root / "fence-count-wrap.c")],
                               text=True, capture_output=True, cwd=root)
        if build.returncode != 0:
            print(build.stdout[-2000:])
            print(build.stderr[-2000:])
            return 1
        run = subprocess.run([str(binary)], text=True, capture_output=True)
    print(run.stdout.strip())
    if run.returncode != 0:
        print(run.stderr[-2000:])
    return run.returncode


if __name__ == "__main__":
    sys.exit(main())