#!/usr/bin/env python3
"""Bound the register-query count, offset and instance selector.

Extracts loonggpu_kms_read_mmr_regs() from loonggpu/loonggpu_kms.c and drives it
against a counting allocator, a failing copy_to_user and a register reader that
records how often it was asked.  No DRM node, no device, no MMIO.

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
KMS = "loonggpu/loonggpu_kms.c"
UAPI = "include/loonggpu_drm.h"

FUNC = "loonggpu_kms_read_mmr_regs"
MARKERS = ("LOONGGPU_INFO_MMR_MAX_READS", "dword_offset > UINT_MAX",
           "kmalloc_array", "copy_to_user")


def source(relative: str) -> str:
    return (ROOT / relative).read_text(encoding="utf-8")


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
    match = re.search(r"(?m)^[A-Za-z_][\w \t\*]*?\b" + re.escape(name) + r"\s*\(", text)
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


def extract_define(text: str, name: str) -> str:
    match = re.search(r"(?m)^#define[ \t]+" + re.escape(name) + r"[ \t]", text)
    if not match:
        raise RuntimeError(f"#define {name} not found")
    end = text.find(chr(10), match.end())
    return text[match.start():len(text) if end < 0 else end]


def production_text() -> str:
    define = extract_define(source(KMS), "LOONGGPU_INFO_MMR_MAX_READS")
    body = extract_function(source(KMS), FUNC)
    stripped = strip_comments(body)
    for marker in MARKERS:
        if marker not in stripped:
            raise RuntimeError(f"{KMS}:{FUNC} no longer contains {marker!r}")
    return define + "\n\n" + body + "\n"


def check_source_order() -> list[str]:
    problems = []
    body = strip_comments(extract_function(source(KMS), FUNC))

    for marker in ("count > LOONGGPU_INFO_MMR_MAX_READS",
                   "dword_offset > UINT_MAX",
                   "instance & ~selector",
                   "instance != selector",
                   "read_mmr_reg.flags"):
        if marker not in body:
            problems.append(f"the bound check for {marker!r} is gone")
    if "kmalloc_array" not in body:
        problems.append("the read path no longer allocates a buffer")
    elif body.index("LOONGGPU_INFO_MMR_MAX_READS") > body.index("kmalloc_array"):
        problems.append("the count bound is checked after the allocation")
    if body.index("dword_offset > UINT_MAX") > body.index("kmalloc_array"):
        problems.append("the offset wrap check is checked after the allocation")
    if "unsigned n, alloc_size;" in body or "alloc_size;" in body.replace(
            "size_t alloc_size, copy_size;", ""):
        problems.append("a truncating unsigned alloc_size is back")

    ioctl = strip_comments(extract_function(source(KMS), "loonggpu_info_ioctl"))
    if "LOONGGPU_INFO_READ_MMR_REG" not in ioctl:
        problems.append("the ioctl no longer handles the register query")
    elif f"{FUNC}(adev, info, out, size)" not in ioctl:
        problems.append("the ioctl does not delegate to the bounded helper")
    return problems


def check_uapi_model() -> list[str]:
    """The shim restates four UAPI constants; keep them in step."""
    problems = []
    header = source(UAPI)
    for needle in ("#define LOONGGPU_INFO_MMR_SE_INDEX_SHIFT\t0",
                   "#define LOONGGPU_INFO_MMR_SE_INDEX_MASK\t0xff",
                   "#define LOONGGPU_INFO_MMR_SH_INDEX_SHIFT\t8",
                   "#define LOONGGPU_INFO_MMR_SH_INDEX_MASK\t0xff"):
        if needle not in header:
            problems.append(f"UAPI no longer declares {needle!r}; update the shim")
    return problems


def main() -> int:
    problems = check_source_order() + check_uapi_model()
    for problem in problems:
        print("FAIL:", problem)

    status = 1 if problems else 0
    cases = []
    with tempfile.TemporaryDirectory(prefix="lg-mmr-query-") as tmp:
        directory = Path(tmp)
        (directory / "production.inc").write_text(production_text())
        exe = directory / "mmr-query"
        build = subprocess.run(
            [os.environ.get("CC", "cc"), "-std=gnu11", "-g", "-O1", "-Wall", "-Wextra",
             "-Wno-unused-parameter", "-Wno-unused-function", "-Wno-sign-compare",
             "-fsanitize=undefined", "-I", str(directory),
             str(ROOT / "tests" / "mmr-query-bounds.c"), "-o", str(exe)],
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

    if len(cases) < 15:
        print(f"FAIL: only {len(cases)} case results; the shim did not run")
        status = 1
    if status:
        print(f"FAIL: {len(cases)} cases")
        return 1
    print(f"PASS: {len(cases)} cases; the register query is bounded and "
          "rejected before anything is allocated or read")
    return 0


if __name__ == "__main__":
    sys.exit(main())
