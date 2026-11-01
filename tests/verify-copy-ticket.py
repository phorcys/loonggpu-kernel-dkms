#!/usr/bin/env python3
"""An owned copy keeps its buffers until a trusted terminal answer.

The ticket's five functions are lifted out of loonggpu/loonggpu_bpipe.c and
driven here.  The two display callers are pinned textually, because what matters
about them is a control-flow property - a failed copy must not publish, and
every early return must clear the status the vertical-blank handler gates on.
"""
from __future__ import annotations

import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
BPIPE = "loonggpu/loonggpu_bpipe.c"
CRTC = "loonggpu/loonggpu_dc_crtc.c"
DRV = "loonggpu/loonggpu_dc_drv.c"

FUNCTIONS = (
    "void bpipe_copy_ticket_begin",
    "void bpipe_copy_ticket_note_submit",
    "void bpipe_copy_ticket_note_terminal",
    "bool bpipe_copy_ticket_may_free",
    "void bpipe_copy_ticket_end",
)


def source(path: str) -> str:
    candidate = ROOT / path
    return candidate.read_text(encoding="utf-8") if candidate.is_file() else ""


def strip_comments(text: str) -> str:
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    return re.sub(r"(?m)//.*$", "", text)


def extract(text: str, signature: str) -> str:
    start = text.find(signature)
    if start < 0:
        return ""
    i = text.find("{", start)
    depth = 0
    while i < len(text):
        if text[i] == "{":
            depth += 1
        elif text[i] == "}":
            depth -= 1
            if depth == 0:
                return text[start:i + 1]
        i += 1
    return ""


def extract_struct(text: str, signature: str) -> str:
    """The struct definition, comment-stripped, straight from the header."""
    start = text.find(signature)
    if start < 0:
        return ""
    end = text.find("};", start)
    return text[start:end + 2] if end > 0 else ""


def check_source() -> list[str]:
    problems = []
    bpipe = strip_comments(source(BPIPE))
    crtc = strip_comments(source(CRTC))
    drv = strip_comments(source(DRV))
    if not bpipe or not crtc or not drv:
        return ["one of the BPIPE/display sources is missing"]

    may_free = extract(bpipe, "bool bpipe_copy_ticket_may_free")
    if not may_free:
        problems.append("bpipe_copy_ticket_may_free() is missing")
    else:
        if "!t->submitted" not in may_free:
            problems.append("a ticket that was never submitted is not recognised as "
                            "the caller's own")
        if "t->finished && !t->error" not in may_free:
            problems.append("the authorisation is no longer 'terminal and successful'")

    note = extract(bpipe, "void bpipe_copy_ticket_note_terminal")
    if not note:
        problems.append("bpipe_copy_ticket_note_terminal() is missing")
    else:
        if "wait_ret == 0" not in note:
            problems.append("a timeout is no longer treated as a missing answer")
        else:
            # The timeout arm must return without recording an answer: it is
            # the only arm that can leave the ticket undecided while every
            # other check passes.
            arm = note[note.find("wait_ret == 0"):][:90]
            if "return;" not in arm or "finished" in arm:
                problems.append("a timeout is no longer treated as a missing "
                                "answer")
        if "wait_ret < 0" not in note:
            problems.append("a failed wait is no longer treated as a missing answer")
        if "!signaled" not in note:
            problems.append("waking without a terminal fence is no longer a missing "
                            "answer")

    end = extract(bpipe, "void bpipe_copy_ticket_end")
    if not end:
        problems.append("bpipe_copy_ticket_end() is missing")
    else:
        if "if (!may_free)" not in end:
            problems.append("end() no longer branches on the authorisation")
        # The keep-arm must return before any unref: that is the whole point.
        keep = end[end.find("if (!may_free)"):]
        first_unref = keep.find("loonggpu_bo_unref")
        returned = keep.find("return;")
        if first_unref >= 0 and (returned < 0 or first_unref < returned):
            problems.append("end() releases a buffer it has not been authorised to "
                            "release")
        if "!t->held" not in end:
            problems.append("end() is not exactly-once")

    wrapper = extract(bpipe, "int bpipe_draw_cs_copy(")
    if wrapper and "NULL" not in wrapper:
        problems.append("the unowned entry point no longer says it is unowned")

    # --- the display worker -------------------------------------------------
    if "bpipe_copy_ticket_begin(" not in crtc:
        problems.append("the display worker does not take the copy ticket")
    if "bpipe_copy_ticket_end(" not in crtc:
        problems.append("the display worker never releases the ticket")
    if crtc.count("goto out_clear_status;") < 3:
        problems.append("a display-worker failure path still falls through to "
                        "publishing the plane")
    if "out_clear_status:" not in crtc or \
            crtc[crtc.find("out_clear_status:"):].count("disp_work_status = 0") < 1:
        problems.append("the failure exit does not clear disp_work_status: the "
                        "vertical-blank handler would never queue this work again")
    publish = crtc.find("dc_submit_plane_update(")
    if publish > 0 and crtc.find("goto out_clear_status;") > publish:
        problems.append("a failure path returns after the plane was already published")

    # --- the flip path ------------------------------------------------------
    if "if (!r) {" not in drv or \
            "pflip_copy = LOONGGPU_FLIP_COPY_DONE" not in drv:
        problems.append("the flip path no longer guards COPY_DONE on the copy result")
    else:
        guarded = drv[drv.find("if (!r) {"):]
        if guarded.find("pflip_copy = LOONGGPU_FLIP_COPY_DONE") > \
                guarded.find("}"):
            problems.append("COPY_DONE is set outside the success guard")
    return problems


def run_shim() -> tuple[int, str]:
    text = source(BPIPE)
    bodies = "\n\n".join(extract(strip_comments(text), f" {sig}".strip())
                         or extract(strip_comments(text), sig) for sig in FUNCTIONS)
    if not bodies.strip():
        return 1, "FAIL: cannot build the shim: the ticket functions are missing\n"
    ticket = extract_struct(strip_comments(source("include/loonggpu_bpipe.h")),
                            "struct bpipe_copy_ticket {")
    if not ticket:
        return 1, ("FAIL: cannot build the shim: struct bpipe_copy_ticket is "
                   "missing from the header\n")
    with tempfile.TemporaryDirectory(prefix="lg-copy-ticket-") as tmp:
        directory = Path(tmp)
        (directory / "production.inc").write_text(ticket + "\n\n" + bodies + "\n")
        exe = directory / "bpipe-copy-ticket"
        built = subprocess.run([os.environ.get("CC", "cc"), "-std=gnu11", "-g", "-O1",
                                "-Wall", "-Wextra", "-Wno-unused-parameter",
                                "-I", str(directory),
                                str(ROOT / "tests" / "bpipe-copy-ticket.c"), "-o", str(exe)],
                               text=True, capture_output=True)
        if built.returncode:
            return 1, "FAIL: build\n" + built.stdout + built.stderr
        done = subprocess.run([str(exe)], text=True, capture_output=True, timeout=30)
        return done.returncode, done.stdout + done.stderr


def main() -> int:
    problems = check_source()
    for problem in problems:
        print("FAIL:", problem)
    status = 1 if problems else 0
    rc, output = run_shim()
    sys.stdout.write(output)
    if rc:
        status = 1
    if status:
        print("FAIL: copy ticket")
    else:
        print("PASS: the ticket keeps both buffers unless a terminal successful "
              "answer proved the engine stopped, and both display callers stopped "
              "publishing what a failed copy did not fill")
    return status


if __name__ == "__main__":
    sys.exit(main())
