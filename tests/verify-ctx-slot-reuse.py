#!/usr/bin/env python3
"""The per-slot fence history across its wrap boundary.

Extracts loonggpu_ctx_wait_prev_fence() from loonggpu/loonggpu_ctx.c and drives
it with a scripted fence history.  With the shipped sched_jobs of 32, the 33rd
and 65th submissions both consult slot 0; the case pins that the right slot is
waited on, that an empty slot waits for nothing, and that the wait's answer is
propagated (a restart silently, a real failure once).
"""
from __future__ import annotations

import json
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
CTX = "loonggpu/loonggpu_ctx.c"
FUNC = "loonggpu_ctx_wait_prev_fence"
MARKER = "dma_fence_wait"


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


def main() -> int:
    source = (ROOT / CTX).read_text(encoding="utf-8")
    body = extract_function(source, FUNC)
    if MARKER not in body:
        print(json.dumps({"case": "slot-reuse", "name": "ctx-slot-reuse",
                          "result": "fail",
                          "detail": f"{FUNC} no longer waits on a fence"}))
        return 1
    with tempfile.TemporaryDirectory(prefix="lg-ctx-slot-") as tmp:
        root = Path(tmp)
        (root / "production.inc").write_text(body + "\n", encoding="utf-8")
        shim = ROOT / "tests" / "ctx-slot-reuse.c"
        import shutil
        shutil.copy(shim, root / "ctx-slot-reuse.c")
        binary = root / "ctx-slot-reuse"
        build = subprocess.run(["cc", "-O1", "-o", str(binary),
                                str(root / "ctx-slot-reuse.c")],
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
