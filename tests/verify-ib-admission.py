#!/usr/bin/env python3
"""Every indirect buffer is admitted before it can be emitted.

Extracts loonggpu_ib_validate() and its residency helper from
loonggpu/loonggpu_ib.c and drives them with a scripted mapping and BO set.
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
FUNCS = (
    ("loonggpu_ib_bo_is_validated", "validated"),
    ("loonggpu_ib_validate", "LOONGGPU_IB_MAX_DW"),
)


def source() -> str:
    return (ROOT / IB).read_text(encoding="utf-8")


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


def check_source() -> list[str]:
    problems = []
    text = strip_comments(source())
    if "0x00ffffffu" not in text:
        problems.append("the 24-bit encoder bound is gone from loonggpu_ib.c")
    for needle in ("-E2BIG", "-ERANGE", "-EACCES", "-ENOENT"):
        if needle not in text:
            problems.append(f"loonggpu_ib_validate no longer returns {needle}")
    cs = strip_comments((ROOT / "loonggpu/loonggpu_cs.c").read_text())
    # The guarantee is "nothing is emitted before it is admitted", not
    # "admission happens during fill": the residency set is built by
    # parser_bos(), which runs after ib_fill().  Checking inside ib_fill would
    # compare against an empty set and refuse every client buffer, so pin the
    # ordering rather than the function's position.
    if "loonggpu_ib_admit(" not in cs:
        problems.append("the submission no longer admits client buffers")
    else:
        admit = cs.find("loonggpu_ib_admit(")
        bos = cs.find("loonggpu_cs_parser_bos(&parser")
        arm = cs.find("loonggpu_ring_write", admit)
        if bos < 0 or admit < bos:
            problems.append("admission runs before the residency set exists")
        if arm >= 0 and arm < admit:
            problems.append("the buffer is emitted before it is admitted")
    fill = cs.find("static int loonggpu_cs_ib_fill")
    if fill >= 0 and 0 <= cs.find("loonggpu_ib_validate(", fill) < cs.find(
            "static int", fill + 10):
        problems.append("ib_fill still admits client buffers against an empty set")
    if "ib->client_owned = !ring->funcs->parse_cs" not in cs:
        problems.append("ib_fill no longer records which buffers are client owned")
    # The residency set must exist before the walk that reads it.  ib_fill()
    # (and therefore loonggpu_ib_validate()) runs before parser_bos(), so
    # initialising the list in parser_bos() alone would leave a zeroed head for
    # that walk.
    init = cs.find("static int loonggpu_cs_parser_init")
    init_head = cs.find("INIT_LIST_HEAD(&p->validated)", init)
    bos = cs.find("static int loonggpu_cs_parser_bos")
    if init < 0 or init_head < 0 or (0 <= bos < init_head):
        problems.append("the residency set is not initialised in "
                        "loonggpu_cs_parser_init()")
    return problems


def main() -> int:
    problems = check_source()
    for problem in problems:
        print("FAIL:", problem)

    status = 1 if problems else 0
    cases = []
    with tempfile.TemporaryDirectory(prefix="lg-ib-admission-") as tmp:
        directory = Path(tmp)
        text = source()
        parts = []
        for name, marker in FUNCS:
            body = extract_function(text, name)
            if marker not in strip_comments(body):
                print(f"FAIL: {IB}:{name} no longer contains {marker!r}")
                status = 1
            parts.append(body)
        (directory / "production.inc").write_text("\n\n".join(parts) + "\n")
        exe = directory / "ib-admission"
        build = subprocess.run(
            [os.environ.get("CC", "cc"), "-std=gnu11", "-g", "-O1", "-Wall", "-Wextra",
             "-Wno-unused-parameter", "-Wno-unused-function", "-Wno-sign-compare",
             "-fsanitize=undefined", "-I", str(directory),
             str(ROOT / "tests" / "ib-admission.c"), "-o", str(exe)],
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

    if len(cases) < 12:
        print(f"FAIL: only {len(cases)} case results; the shim did not run")
        status = 1
    if status:
        print(f"FAIL: {len(cases)} cases")
        return 1
    print(f"PASS: {len(cases)} cases; an IB is admitted only when its length, "
          "range, backing BO and flags are all inside what the emitters can express")
    return 0


if __name__ == "__main__":
    sys.exit(main())
