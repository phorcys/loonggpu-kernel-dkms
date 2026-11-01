#!/usr/bin/env python3
"""A failed freed-mapping clear keeps its record; GEM_VA ranges are checked.

Extracts the real bodies out of loonggpu/loonggpu_vm.c (the per-mapping clear,
the drain loop, the published wrapper and the two range validators) into
production.inc and drives them from tests/va-clear-retry.c with a scripted page
table.  The ordering that matters - "remove the record only after the clear was
published" - is asserted on the source too, because it is a property of where
list_del sits relative to the clear, which the shim cannot observe from the
outside.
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
GEM = "loonggpu/loonggpu_gem.c"
CS = "loonggpu/loonggpu_cs.c"
USERQ = "loonggpu/loonggpu_drm_userq.c"

EXTRACT = [
    "loonggpu_vm_clear_one_freed",
    "loonggpu_vm_clear_freed_published",
    "loonggpu_vm_clear_freed",
    "loonggpu_vm_verify_parameters",
    "loonggpu_vm_verify_unmap_address",
]


def source(path: str) -> str:
    # LOONGGPU_VM_SOURCE points the verifier at a modified copy of the driver.
    override = os.environ.get("LOONGGPU_VM_SOURCE") if path == VM else None
    if override:
        return Path(override).read_text(encoding="utf-8")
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


def _body(text: str, name: str) -> str:
    """Body of @name with comments stripped, or empty when it is not there."""
    try:
        return strip_comments(extract_function(text, name))
    except RuntimeError:
        return ""


def check_source() -> list[str]:
    problems = []
    vm = source(VM)

    required = ("loonggpu_vm_clear_one_freed",
                "loonggpu_vm_clear_freed_published",
                "loonggpu_vm_clear_freed",
                "loonggpu_vm_verify_parameters",
                "loonggpu_vm_verify_unmap_address")
    for name in required:
        if not _body(vm, name):
            problems.append(f"{name}() is missing: a failed clear cannot keep its record")

    one = _body(vm, "loonggpu_vm_clear_one_freed")
    if one:
        clear_at = one.find("loonggpu_vm_bo_update_mapping(")
        del_at = one.find("list_del(&mapping->list)")
        free_at = one.find("loonggpu_vm_free_mapping(")
        if clear_at < 0:
            problems.append("the per-mapping helper no longer clears the page table")
        if del_at < 0:
            problems.append("the per-mapping helper no longer removes the record")
        if free_at < 0:
            problems.append("the per-mapping helper no longer frees the record")
        if 0 <= del_at < clear_at:
            problems.append("the record is removed before its clear is published")
        if 0 <= free_at < clear_at:
            problems.append("the record is freed before its clear is published")

    drain = _body(vm, "loonggpu_vm_clear_freed")
    if drain and "loonggpu_vm_clear_one_freed(" not in drain:
        problems.append("the drain loop does not use the per-mapping helper")
    # A clear must carry the submissions that were in flight when the mapping
    # was unmapped, and those references must be dropped exactly once.
    capture = _body(vm, "loonggpu_vm_gate_capture")
    if not capture:
        problems.append("loonggpu_vm_gate_capture() is gone: a clear has nothing "
                        "to be ordered after")
    elif "lg_dma_resv_get_fences_rcu" not in capture and "dma_resv_get_fences" not in capture:
        problems.append("the gate does not read the freed BO's reservation")
    one = _body(vm, "loonggpu_vm_clear_one_freed")
    if one and "gate_fences" not in one:
        problems.append("the clear does not hand its captured fences to the "
                        "page-table update")
    upd = _body(vm, "loonggpu_vm_bo_update_mapping")
    if upd:
        if "gate_count" not in upd:
            problems.append("the page-table update ignores the gate it is given")
        elif "loonggpu_sync_fence(ldev, &job->sync, gate[i], false)" not in upd:
            problems.append("the gate fences never reach the job's dependencies")
        if "dma_fence_wait(gate[i]" not in upd:
            problems.append("the CPU-update path does not wait for the gate")
    freed = _body(vm, "loonggpu_vm_free_mapping")
    if freed and "dma_fence_put(mapping->gate_fences[i])" not in freed:
        problems.append("the captured fences are never released")
    for name in ("loonggpu_vm_bo_rmv", "loonggpu_vm_bo_rmv_mapping"):
        body = _body(vm, name)
        if not body:
            continue
        for add_at in [m.start() for m in re.finditer(r"list_add\(&mapping->list, &vm->freed\)", body)]:
            if "loonggpu_vm_gate_capture(" not in body[max(0, add_at - 300):add_at]:
                problems.append(f"{name}() queues a mapping without capturing what "
                                f"was in flight")
                break
    if drain:
        for at in [m.start() for m in re.finditer(r"list_del\(&mapping->list\)", drain)]:
            if "loonggpu_vm_skip_clear_freed" not in drain[max(0, at - 400):at]:
                problems.append("the drain loop removes a record outside the debug knob")
                break

    published = _body(vm, "loonggpu_vm_clear_freed_published")
    if published:
        if "list_empty(&vm->freed)" not in published:
            problems.append("the published wrapper no longer reports a postponed queue")
        if "-EAGAIN" not in published:
            problems.append("the published wrapper no longer returns a typed pending")

    clear_mappings = _body(vm, "loonggpu_vm_bo_clear_mappings")
    if clear_mappings:
        verify_at = clear_mappings.find("loonggpu_vm_verify_parameters(")
        eaddr_at = clear_mappings.find("eaddr = saddr + size - 1")
        if verify_at < 0:
            problems.append("CLEAR no longer validates its range")
        elif 0 <= eaddr_at < verify_at:
            problems.append("CLEAR builds the inclusive end before validating the range")

    unmap = _body(vm, "loonggpu_vm_bo_unmap")
    if unmap:
        verify_u = unmap.find("loonggpu_vm_verify_unmap_address(")
        div_at = unmap.find("saddr /= LOONGGPU_GPU_PAGE_SIZE")
        if verify_u < 0:
            problems.append("UNMAP no longer validates its address")
        elif 0 <= div_at < verify_u:
            problems.append("UNMAP converts the address to pages before validating it")

    ioctl = _body(source(GEM), "loonggpu_gem_va_ioctl")
    if ioctl:
        if "!args->map_size" not in ioctl:
            problems.append("the VA ioctl accepts a zero-size range")
        if "LOONGGPU_GPU_PAGE_MASK" not in ioctl:
            problems.append("the VA ioctl does not check page alignment")

    if "loonggpu_vm_clear_freed_published(" not in source(CS):
        problems.append("the submission path still treats a postponed clear as published")
    if "loonggpu_vm_clear_freed_published(" not in source(USERQ):
        problems.append("the doorbell path still treats a postponed clear as published")
    return problems


def main() -> int:
    problems = check_source()
    for problem in problems:
        print("FAIL:", problem)

    status = 1 if problems else 0
    cases = []
    with tempfile.TemporaryDirectory(prefix="lg-va-clear-") as tmp:
        directory = Path(tmp)
        parts = [_body(source(VM), name) for name in EXTRACT]
        if not all(parts):
            missing = [name for name, body in zip(EXTRACT, parts) if not body]
            print("FAIL: cannot build the shim, missing production code: "
                  + ", ".join(missing))
            print("FAIL: 0 cases")
            return 1
        (directory / "production.inc").write_text("\n\n".join(parts) + "\n")
        exe = directory / "va-clear-retry"
        build = subprocess.run(
            [os.environ.get("CC", "cc"), "-std=gnu11", "-g", "-O1", "-Wall", "-Wextra",
             "-Wno-unused-parameter", "-Wno-unused-function", "-Wno-sign-compare",
             "-fsanitize=undefined", "-I", str(directory),
             str(ROOT / "tests" / "va-clear-retry.c"), "-o", str(exe)],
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
    print(f"PASS: {len(cases)} cases; a failed clear keeps its record and GEM_VA "
          "ranges are validated per operation")
    return 0


if __name__ == "__main__":
    sys.exit(main())
