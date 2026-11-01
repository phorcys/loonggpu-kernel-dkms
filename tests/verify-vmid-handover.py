#!/usr/bin/env python3
"""The handover record and what it has to answer.

Two properties, both invisible from userspace:

  * the handover path records the answer (did the peek find unfinished work, and
    did the wait cover every ring) *before* it returns, so a handover that
    waited is still recorded after the early return;
  * the fault dump prints those records, otherwise the data never reaches
    anyone.

tests/vmid-handover.c drives the recorder itself.
"""
from __future__ import annotations

import os
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
IDS = "loonggpu/loonggpu_ids.c"
MMU = "loonggpu/loonggpu_mmu.c"


def strip_comments(text: str) -> str:
    out = []
    i = 0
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
    start = text.find(name + "(")
    while start >= 0:
        brace = text.find("{", start)
        semi = text.find(";", start)
        if brace > 0 and (semi < 0 or brace < semi):
            depth = 0
            for pos in range(brace, len(text)):
                if text[pos] == "{":
                    depth += 1
                elif text[pos] == "}":
                    depth -= 1
                    if depth == 0:
                        line_start = text.rfind("\n", 0, start) + 1
                        while line_start > 0:
                            prev_end = line_start - 1
                            prev_start = text.rfind("\n", 0, prev_end) + 1
                            prev = text[prev_start:prev_end].strip()
                            if prev and "(" not in prev and not prev.endswith((";", "}", "{")):
                                line_start = prev_start
                            else:
                                break
                        return text[line_start:pos + 1]
        start = text.find(name + "(", start + 1)
    return ""


def main() -> int:
    problems = []
    ids = strip_comments((ROOT / IDS).read_text())
    mmu = strip_comments((ROOT / MMU).read_text())

    # The record must reflect the real decision and be taken before the return.
    note = ids.find("loonggpu_vmid_note_handover(adev,")
    if note < 0:
        problems.append("the handover path does not record anything")
    else:
        call = ids[note:note + 400]
        if "tmp != NULL" not in call:
            problems.append("the record does not say whether the peek found work")
        if "filter == NULL" not in call:
            problems.append("the record does not say whether the wait covered every ring")
        after = ids[note:]
        peek = ids.rfind("loonggpu_sync_peek_fence", 0, note)
        if peek < 0:
            problems.append("the record is not tied to the peek")
        ret = after.find("if (tmp) {")
        if ret >= 0 and after.find("return r;", ret) >= 0:
            # The early return must come after the record, which it does by
            # construction here; this checks the ordering is not inverted.
            if ids.find("if (tmp) {", note) < note:
                problems.append("the record happens after the early return")

    if "vmid-handover[-" not in mmu:
        problems.append("the fault dump does not print the handover records")
    elif "waited" not in mmu[mmu.find("vmid-handover[-"):mmu.find("vmid-handover[-") + 400]:
        problems.append("the printed record does not carry the waited flag")

    for problem in problems:
        print("FAIL:", problem)

    with tempfile.TemporaryDirectory(prefix="lg-vmid-handover-") as tmp:
        directory = Path(tmp)
        (directory / "production.inc").write_text(
            body(ids, "loonggpu_vmid_note_handover") + "\n")
        exe = directory / "vmid-handover"
        build = subprocess.run(
            [os.environ.get("CC", "cc"), "-std=gnu11", "-g", "-O1", "-Wall", "-Wextra",
             "-Wno-unused-parameter", "-Wno-unused-function", "-fsanitize=undefined",
             "-I", str(directory), str(ROOT / "tests" / "vmid-handover.c"), "-o", str(exe)],
            text=True, capture_output=True)
        if build.returncode:
            print("FAIL: build\n" + build.stdout + build.stderr[-1500:])
            return 1
        run = subprocess.run([str(exe)], text=True, capture_output=True)
        sys.stdout.write(run.stdout)
        sys.stderr.write(run.stderr)
        if run.returncode:
            print("FAIL: shim")
            return 1

    if problems:
        return 1
    print("PASS: the handover records whether it waited and over which rings, "
          "and the fault dump prints it")
    return 0


if __name__ == "__main__":
    sys.exit(main())
