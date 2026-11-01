#!/usr/bin/env python3
"""One description of what the device can do.

Extracts loonggpu_admission_facts() out of loonggpu/loonggpu_device.c into
production.inc and drives it from tests/admission-facts.c with a fake device,
then checks on the source that the four consumers ask it instead of rebuilding
their own predicate: the submit gate, the teardown predicate and both query
ioctls.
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
DEVICE = "loonggpu/loonggpu_device.c"
CTX = "loonggpu/loonggpu_ctx.c"


def source(path: str) -> str:
    return (ROOT / path).read_text(encoding="utf-8")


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
    """The definition of @name: the occurrence whose parameter list is followed by a
    body brace.  A prototype or a call site is followed by a semicolon, a comma or
    an operator, so it is skipped."""
    match = None
    for candidate in re.finditer(r"(?m)^(?:static\s+)?[A-Za-z_][\w \t\*]*?\b"
                                 + re.escape(name) + r"\s*\(", text):
        depth, i = 0, candidate.end() - 1
        while i < len(text):
            if text[i] == "(":
                depth += 1
            elif text[i] == ")":
                depth -= 1
                if depth == 0:
                    break
            i += 1
        rest = text[i + 1:i + 400].lstrip()
        if rest.startswith("{"):
            match = candidate
            break
    if match is None:
        raise RuntimeError(f"definition of {name} not found")

    # The return type may continue on the previous line ("struct X\nname("), so
    # take everything from the start of the declaration.
    line_start = text.rfind(chr(10), 0, match.start()) + 1
    while line_start > 0:
        previous = text.rfind(chr(10), 0, line_start - 1) + 1
        if text[previous:line_start].strip():
            break
        line_start = previous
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


def body(text: str, name: str) -> str:
    try:
        return strip_comments(extract_function(text, name))
    except RuntimeError:
        return ""


def check_source() -> list[str]:
    problems = []
    device = source(DEVICE)
    ctx = strip_comments(source(CTX))

    facts = body(device, "loonggpu_admission_facts")
    if not facts:
        problems.append("loonggpu_admission_facts() is missing")
        return problems
    for needle, why in (
        ("can_submit", "does not compute can_submit"),
        ("can_query", "does not compute can_query"),
        ("terminal", "does not compute terminal"),
        ("ctx_flags", "does not compute the query flag word"),
        ("loonggpu_cpipe_resources_quarantined(", "ignores the CPIPE quarantine"),
        ("device_failed", "ignores the failed-reset latch"),
    ):
        if needle not in facts:
            problems.append(f"loonggpu_admission_facts() {why}")

    gate = body(device, "loonggpu_admission_read_lock")
    if "can_submit" not in gate:
        problems.append("the submit gate does not ask can_submit")
    predicate = body(device, "loonggpu_device_cannot_submit")
    if "can_submit" not in predicate:
        problems.append("loonggpu_device_cannot_submit() does not ask can_submit")

    # The query ioctls must not rebuild the answer.
    for name in ("loonggpu_ctx_query2", "loonggpu_ctx_state3_ioctl"):
        block = body(ctx, name)
        if not block:
            problems.append(f"{name}() is missing: a query consumer disappeared")
            continue
        if "ctx_flags" not in block:
            problems.append(f"{name} does not use the facts' flag word")
        if "admission_state ==" in block or "admission_state !=" in block:
            problems.append(f"{name} still compares the admission state itself")
    if "loonggpu_cpipe_recovery_pending(" in ctx:
        problems.append("loonggpu_ctx.c still consults the recovery predicate "
                        "itself instead of the facts")
    return problems


def main() -> int:
    problems = check_source()
    for problem in problems:
        print("FAIL:", problem)

    status = 1 if problems else 0
    cases = []
    with tempfile.TemporaryDirectory(prefix="lg-admission-") as tmp:
        directory = Path(tmp)
        try:
            facts_source = extract_function(source(DEVICE), "loonggpu_admission_facts")
        except RuntimeError as error:
            print(f"FAIL: cannot build the shim: {error}")
            print("FAIL: 0 cases")
            return 1
        (directory / "production.inc").write_text(facts_source + "\n")
        exe = directory / "admission-facts"
        build = subprocess.run(
            [os.environ.get("CC", "cc"), "-std=gnu11", "-g", "-O1", "-Wall", "-Wextra",
             "-Wno-unused-parameter", "-Wno-unused-function", "-Wno-sign-compare",
             "-fsanitize=undefined", "-I", str(directory),
             str(ROOT / "tests" / "admission-facts.c"), "-o", str(exe)],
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
    print(f"PASS: {len(cases)} cases; one admission description serves the gate, "
          "the teardown predicate and both query ioctls")
    return 0


if __name__ == "__main__":
    sys.exit(main())
