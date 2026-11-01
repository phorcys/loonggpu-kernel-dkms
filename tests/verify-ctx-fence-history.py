#!/usr/bin/env python3
"""The bounded WAIT_CS history keeps naming the right fence.

Extracts loonggpu_ctx_add_fence(), loonggpu_ctx_get_fence() and
loonggpu_ctx_wait_prev_fence() out of loonggpu/loonggpu_ctx.c into
production.inc and drives them from tests/ctx-fence-history.c: 33 and 65
submissions (one and two turns of the default history), a sequence above 2^32,
an evicted sequence with a recorded failure, and the "wait for the previous
fence" slot choice.
"""
from __future__ import annotations

import os
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
CTX = "loonggpu/loonggpu_ctx.c"

EXTRACT = [
    "loonggpu_ctx_add_fence",
    "loonggpu_ctx_get_fence",
    "loonggpu_ctx_wait_prev_fence",
]


def source(path: str) -> str:
    return (ROOT / path).read_text(encoding="utf-8")


def body(text: str, name: str) -> str:
    """Return the function definition whose body starts at the first line that
    both declares @name and opens a brace."""
    marker = f"{name}("
    start = 0
    while True:
        idx = text.find(marker, start)
        if idx < 0:
            return ""
        line_start = text.rfind("\n", 0, idx) + 1
        prefix = text[line_start:idx]
        if ";" not in prefix and ("*" in prefix or " " in prefix.strip() or prefix.strip()):
            brace = text.find("{", idx)
            semi = text.find(";", idx)
            if brace > 0 and (semi < 0 or brace < semi):
                depth = 0
                for pos in range(brace, len(text)):
                    if text[pos] == "{":
                        depth += 1
                    elif text[pos] == "}":
                        depth -= 1
                        if depth == 0:
                            return text[line_start:pos + 1]
        start = idx + len(marker)
    return ""


def main() -> int:
    problems = []
    text = source(CTX)
    parts = []
    for name in EXTRACT:
        piece = body(text, name)
        if not piece:
            problems.append(f"{name}() not found in {CTX}")
        parts.append(piece)
    for problem in problems:
        print("FAIL:", problem)

    with tempfile.TemporaryDirectory(prefix="lg-ctx-history-") as tmp:
        directory = Path(tmp)
        (directory / "production.inc").write_text("\n\n".join(parts) + "\n")
        exe = directory / "ctx-fence-history"
        build = subprocess.run(
            [os.environ.get("CC", "cc"), "-std=gnu11", "-g", "-O1", "-Wall", "-Wextra",
             "-Wno-unused-parameter", "-Wno-unused-function", "-Wno-sign-compare",
             "-fsanitize=undefined", "-I", str(directory),
             str(ROOT / "tests" / "ctx-fence-history.c"), "-o", str(exe)],
            text=True, capture_output=True)
        if build.returncode:
            print("FAIL: build")
            print(build.stderr[-2000:])
            print("FAIL: 0 cases")
            return 1
        run = subprocess.run([str(exe)], text=True, capture_output=True)
        sys.stdout.write(run.stdout)
        sys.stderr.write(run.stderr)
        if run.returncode:
            print(f"FAIL: exit {run.returncode}")
            return 1
    print("PASS: the bounded history keeps naming the right fence "
          "(33/65 submissions, u64 sequences, evicted failures, previous-fence slot)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
