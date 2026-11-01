#!/usr/bin/env python3
"""HWSEMA id bounds, ownership and teardown locking, on production code.

Extracts the real ioctl/grab/put/sweep/lifetime functions from
loonggpu/loonggpu_hw_sema.c and drives them through a host shim with two fake
clients and a canary behind the semaphore array.  No DRM node, no MMIO.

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
SEMA = "loonggpu/loonggpu_hw_sema.c"

PRODUCTION = (
    ("loonggpu_sema_reset_locked", "lockdep_assert_held"),
    ("loonggpu_sema_reset", "mutex_lock"),
    ("loonggpu_sema_check_id", "num_ids"),
    ("loonggpu_sema_grab_new", "slot->own = true"),
    ("loonggpu_sema_put", "-EPERM"),
    ("loonggpu_hw_sema_op_ioctl", "loonggpu_sema_put"),
    ("loonggpu_sema_free", "sema_mgr->num_ids"),
    ("loonggpu_hw_sema_mgr_init", "INIT_LIST_HEAD"),
    ("loonggpu_hw_sema_mgr_fini", "mutex_destroy"),
)


def source() -> str:
    return (ROOT / SEMA).read_text(encoding="utf-8")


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


def extract(text: str, name: str) -> str:
    pattern = re.compile(
        r"(?m)^(?:static\s+)?(?:const\s+)?[A-Za-z_][\w \t\*]*?\b"
        + re.escape(name) + r"\s*\(")
    match = pattern.search(text)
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
    for name, marker in PRODUCTION:
        body = extract(text, name)
        if marker not in strip_comments(body):
            raise RuntimeError(
                f"{SEMA}:{name} no longer contains {marker!r}; re-derive the case "
                "before trusting this test")
        parts.append(body)
    return "\n\n".join(parts) + "\n"


def check_source_order() -> list[str]:
    problems = []
    text = source()

    put = strip_comments(extract(text, "loonggpu_sema_put"))
    if "loonggpu_sema_check_id" not in put:
        problems.append("PUT does not validate the id")
    elif put.index("loonggpu_sema_check_id") > put.index("sema_mgr->sema["):
        problems.append("PUT indexes the array before validating the id")
    if "sema->vm != vm" not in put:
        problems.append("PUT no longer compares the owning VM")

    ioctl = strip_comments(extract(text, "loonggpu_hw_sema_op_ioctl"))
    if "loonggpu_sema_put" not in ioctl:
        problems.append("ioctl no longer routes PUT through the owning path")

    fini = strip_comments(extract(text, "loonggpu_hw_sema_mgr_fini"))
    if fini.index("mutex_destroy") < fini.index("loonggpu_sema_reset_locked"):
        problems.append("fini destroys the mutex before clearing the slots")

    free = strip_comments(extract(text, "loonggpu_sema_free"))
    if free.count("mutex_lock") != 1 or free.index("mutex_lock") > free.index("sema->vm") - 1:
        problems.append("close sweep does not match and reset under one lock")
    if "loonggpu_sema_reset(" in free:
        problems.append("close sweep resets outside the held lock")
    return problems


def main() -> int:
    problems = check_source_order()
    for problem in problems:
        print("FAIL:", problem)

    status = 1 if problems else 0
    cases = []
    with tempfile.TemporaryDirectory(prefix="lg-hwsema-") as tmp:
        directory = Path(tmp)
        (directory / "production.inc").write_text(production_text())
        exe = directory / "hw-sema"
        build = subprocess.run(
            [os.environ.get("CC", "cc"), "-std=gnu11", "-g", "-O1", "-Wall", "-Wextra",
             "-Wno-unused-parameter", "-Wno-unused-function", "-Wno-sign-compare",
             "-fsanitize=undefined", "-I", str(directory),
             str(ROOT / "tests" / "hw-sema-ownership.c"), "-o", str(exe)],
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

    if len(cases) < 20:
        print(f"FAIL: only {len(cases)} case results; the shim did not run")
        status = 1
    if status:
        print(f"FAIL: {len(cases)} cases")
        return 1
    print(f"PASS: {len(cases)} cases; HWSEMA id, owner and teardown are "
          "checked before the slot is touched")
    return 0


if __name__ == "__main__":
    sys.exit(main())
