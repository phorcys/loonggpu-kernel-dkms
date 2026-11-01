#!/usr/bin/env python3
"""Page-table changes get typed tickets.

Extracts the ticket machinery from loonggpu/loonggpu_vm.c into production.inc
and drives it from tests/pt-tickets.c: publish/complete/fail, the terminal
generation a consumer may act on, the pending operation's kind, and ring-slot
reuse.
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
MMU = "loonggpu/loonggpu_mmu.c"
HEADER = "include/loonggpu_vm.h"

FUNCTIONS = ["loonggpu_pt_op_name", "loonggpu_vm_pt_ticket",
             "loonggpu_vm_pt_window_start",
             "loonggpu_vm_pt_advance_locked", "loonggpu_vm_pt_publish",
             "loonggpu_vm_pt_complete", "loonggpu_vm_pt_fail",
             "loonggpu_vm_pt_finish_locked", "loonggpu_vm_pt_finish",
             "loonggpu_vm_pt_terminal_gen", "loonggpu_vm_pt_pending_op"]


def source(path: str) -> str:
    return (ROOT / path).read_text(encoding="utf-8")


def extract_function(text: str, name: str) -> str:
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
        if text[i + 1:i + 200].lstrip().startswith("{"):
            start = candidate.start()
            depth = 0
            for j in range(i, len(text)):
                if text[j] == "{":
                    depth += 1
                elif text[j] == "}":
                    depth -= 1
                    if depth == 0:
                        return text[start:j + 1]
    raise RuntimeError(f"definition of {name} not found")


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
    header = source(HEADER)
    vm = strip_comments(source(VM))

    for needle, why in (
        ("struct loonggpu_vm_pt_ticket", "the ticket type is not declared"),
        ("LOONGGPU_PT_OP_WRITE", "the operation kinds are not declared"),
        ("LOONGGPU_VM_PT_TICKETS", "the ticket ring size is not named"),
    ):
        if needle not in header:
            problems.append(why)

    for name in FUNCTIONS:
        if name not in vm:
            problems.append(f"{name}() is missing")

    # The single ++ must be gone: publishing is the only way pt_gen moves.
    if re.search(r"WRITE_ONCE\(vm->pt_gen,\s*READ_ONCE\(vm->pt_gen\)\s*\+\s*1\)", vm):
        problems.append("pt_gen is still advanced by a bare ++ instead of a ticket")

    terminal = vm[vm.find("loonggpu_vm_pt_terminal_gen"):]
    if "pt_completed_gen" not in terminal[:1500]:
        problems.append("the terminal generation is not derived from completed tickets")

    # The ring is a window, so every scan of it must be bounded by the window
    # and not by (newest generation - completed generation).  "Nothing ever
    # completes" is a state this machinery is designed to sit in when a flush
    # fails or when no submission ever needs one, and an unbounded walk then
    # costs one iteration per page-table change in the boot - inside flush_lock,
    # from a fault path that runs in interrupt context.
    window = vm[vm.find("loonggpu_vm_pt_window_start"):]
    window = window[:window.find("\n}") if "\n}" in window else len(window)]
    if not window:
        problems.append("there is no bounded ticket-window start")
    elif "LOONGGPU_VM_PT_TICKETS" not in window:
        problems.append("the ticket-window start does not name the ring size")
    elif "pt_ticket_gen" not in window:
        problems.append("the ticket-window start does not clamp to the newest "
                        "generation")
    for name, why in (
        ("loonggpu_vm_pt_finish_locked",
         "the flush finisher still scans from the completed generation, so the walk "
         "grows with the number of page-table changes instead of with the ring"),
        ("loonggpu_vm_pt_pending_op",
         "the pending query still scans from the completed generation"),
    ):
        body = vm[vm.find(" " + name + "("):]
        body = body[:body.find("\n}") if "\n}" in body else len(body)]
        if "loonggpu_vm_pt_window_start(vm)" not in body:
            problems.append(why)

    # A generation nobody reads is a counter, not evidence.  The fault dump is
    # the consumer - it is the one place that has to answer "was the table the
    # walker used actually invalidated?", and the two numbers pt_gen and
    # flushed_gen cannot: flushed_gen only moves when a submission happens to
    # need a flush.
    mmu = strip_comments(source(MMU))
    for needle, why in (
        ("loonggpu_vm_pt_terminal_gen(", "nothing reports the terminal generation, so "
                                         "the typed answer has no consumer"),
        ("loonggpu_vm_pt_pending_op(", "the fault dump does not name the operation "
                                       "that is still waiting for its invalidation"),
    ):
        if needle not in mmu:
            problems.append(why)

    # Publishing without ever completing is a mechanism that can only stall, so
    # the flush path has to record what its own invalidation did - both
    # outcomes, because "the flush failed" and "the flush has not run yet" must
    # not look the same to a consumer.
    flush = vm[vm.find("bool loonggpu_vm_flush_required"):]
    flush = flush[:flush.find("\n}") if "\n}" in flush else len(flush)]
    if "loonggpu_vm_pt_finish_locked(" not in flush:
        problems.append("the flush path never finishes the tickets it covers")
    else:
        if "status > 0" not in flush:
            problems.append("the flush path does not record a successful invalidation")
        if "status < 0" not in flush:
            problems.append("the flush path does not record a failed invalidation")
    # One increment must not stand for several facts.
    #
    # loonggpu_vm_bo_update() is told which fact it is (@clear); the clear path
    # (loonggpu_vm_clear_one_freed) does not go through it at all, so it needs
    # its own ticket - otherwise it changes the page tables and publishes
    # nothing.
    update = vm[vm.find("int loonggpu_vm_bo_update(struct"):]
    if not update:
        problems.append("loonggpu_vm_bo_update() is missing")
    else:
        body_text = update[:update.find("\n}")]
        publish = body_text.find("loonggpu_vm_pt_publish(")
        if publish < 0:
            problems.append("the map/relocate path publishes no ticket")
        else:
            snippet = body_text[publish:publish + 200]
            if "LOONGGPU_PT_OP_CLEAR" not in snippet:
                problems.append("loonggpu_vm_bo_update() reports a clear as a write")
            if "clear" not in snippet:
                problems.append("loonggpu_vm_bo_update() does not use its own @clear "
                                "argument to decide the kind")

    clear_path = vm[vm.find("loonggpu_vm_clear_one_freed"):]
    if not clear_path:
        problems.append("loonggpu_vm_clear_one_freed() is missing")
    else:
        clear_body = clear_path[:clear_path.find("\n}")]
        call = clear_body.find("loonggpu_vm_bo_update_mapping(")
        publish = clear_body.find("loonggpu_vm_pt_publish(")
        if publish < 0:
            problems.append("the clear path publishes no ticket")
        elif call >= 0 and publish < call:
            problems.append("the clear path publishes before the clear happens")
        elif "LOONGGPU_PT_OP_CLEAR" not in clear_body[publish:publish + 120]:
            problems.append("the clear path publishes a kind that is not CLEAR")

    # A page-directory relocation is a page-table change, so it publishes a
    # ticket too - and only after the relocation loop, so an idle submission
    # does not pay for a flush it does not need.
    dirs = vm[vm.find("int loonggpu_vm_update_directories"):]
    if dirs:
        dirs = dirs[:dirs.find("\nerror:")] if "\nerror:" in dirs else dirs
        publish = dirs.find("loonggpu_vm_pt_publish(")
        early = dirs.find("if (list_empty(&vm->relocated))")
        loop = dirs.find("while (!list_empty(&vm->relocated))")
        if publish < 0:
            problems.append("a page-directory relocation publishes no ticket")
        elif early >= 0 and publish < early:
            problems.append("the relocation publishes before knowing it has work")
        elif loop >= 0 and publish < loop:
            problems.append("the relocation publishes before it relocates anything")
        if "LOONGGPU_PT_OP_CPU_UPDATE" not in dirs or "LOONGGPU_PT_OP_RELOCATE" not in dirs:
            problems.append("the relocation ticket does not name which path did the work")
    else:
        problems.append("loonggpu_vm_update_directories() is missing")

    return problems


def main() -> int:
    problems = check_source()
    for problem in problems:
        print("FAIL:", problem)

    status = 1 if problems else 0
    cases = []
    with tempfile.TemporaryDirectory(prefix="lg-pt-tickets-") as tmp:
        directory = Path(tmp)
        parts = []
        try:
            text = source(VM)
            for name in FUNCTIONS:
                parts.append(extract_function(text, name))
        except RuntimeError as error:
            print(f"FAIL: cannot build the shim: {error}")
            print("FAIL: 0 cases")
            return 1
        (directory / "production.inc").write_text("\n\n".join(parts) + "\n")
        exe = directory / "pt-tickets"
        build = subprocess.run(
            [os.environ.get("CC", "cc"), "-std=gnu11", "-g", "-O1", "-Wall", "-Wextra",
             "-Wno-unused-parameter", "-Wno-unused-function", "-Wno-sign-compare",
             "-fsanitize=undefined", "-I", str(directory),
             str(ROOT / "tests" / "pt-tickets.c"), "-o", str(exe)],
            text=True, capture_output=True)
        if build.returncode:
            print("FAIL: build\n" + build.stdout + build.stderr)
            print("FAIL: 0 cases")
            return 1
        # A scan of the ticket ring costs the window, not the generation gap;
        # the shim's own budget is 1 s.  A tree without the clamp would spin
        # there for seconds to hours, so cap the run and turn the timeout into a
        # named failure instead of a traceback.
        try:
            run = subprocess.run([str(exe)], text=True, capture_output=True,
                                 timeout=20)
            output = run.stdout + run.stderr
        except subprocess.TimeoutExpired as expired:
            print("FAIL: scan-is-bounded - the shim did not finish in 20 s: a "
                  "scan of the ticket ring is bounded by the generation gap, not by "
                  "the ring")
            print("FAIL: 0 cases")
            return 1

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

    if len(cases) < 16:
        print(f"FAIL: only {len(cases)} case results; the shim did not run")
        status = 1
    if status:
        print(f"FAIL: {len(cases)} cases")
        return 1
    print(f"PASS: {len(cases)} cases; page-table changes are typed tickets and "
          "the terminal generation only claims what was completed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
