#!/usr/bin/env python3
"""The doorbell is rung only under the admission read side and a live ticket.

The decision itself is a pure function (lg_userq_publish_stale), lifted out of
the ioctl and driven here.  The ordering around it - admission taken *after*
the waits and held across the doorbell only - is pinned textually, because it
is the shape of a large switch arm rather than a value.
"""
from __future__ import annotations

import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
USERQ = "loonggpu/loonggpu_drm_userq.c"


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


def check_source() -> list[str]:
    problems = []
    text = strip_comments(source(USERQ))
    if not text:
        problems.append("loonggpu/loonggpu_drm_userq.c is missing")
        return problems

    helper = extract(text, "static bool lg_userq_publish_stale")
    if not helper:
        problems.append("lg_userq_publish_stale() is missing")
    else:
        for needle, why in (
            ("publish_epoch != prepare_epoch",
             "the epoch across the preparation is not compared"),
            ("in_gpu_reset", "the running-reset flag is not read"),
            ("loonggpu_cpipe_drm_ready", "the pipe's readiness is not read"),
            ("loonggpu_cpipe_resources_quarantined",
             "the quarantine is not consulted"),
            ("q->retained", "a queue in retraction is not excluded"),
            ("vm->closing", "a closing VM is not excluded"),
            ("vm->pt_gen) != flush_gen", "a page-table change after the flush is "
                                         "not detected"),
        ):
            if needle not in helper:
                problems.append(why)

    # The whole switch arm: the first unlock after the case label belongs to the
    # "queue not found" early return, not to the publish.
    start = text.find("case LOONGGPU_USERQ_OP_DOORBELL")
    end = text.find("default:", start) if start >= 0 else -1
    doorbell = text[start:end] if start >= 0 and end > start else ""
    update = doorbell.find("lg_userq_update_vm(")
    lock = doorbell.find("loonggpu_admission_read_lock(")
    ring = doorbell.find("loonggpu_lgkcd_userq_doorbell(")
    if ring < 0:
        problems.append("the doorbell call is missing")
    if lock < 0:
        problems.append("the doorbell is published without the admission read side")
    else:
        if update >= 0 and lock < update:
            problems.append("admission is taken before the VM refresh: a writer would "
                            "queue behind a GPU wait only it can end")
        if ring >= 0 and lock > ring:
            problems.append("the admission read side is taken after the doorbell")
        tail = doorbell[ring:]
        if "loonggpu_admission_read_unlock(" not in tail:
            problems.append("the admission read side is not released after the "
                            "doorbell")
        stale_branch = doorbell[doorbell.find("lg_userq_publish_stale("):]
        if "r = -EAGAIN;" not in stale_branch[:600]:
            problems.append("a stale ticket is not reported as a retry: the answer "
                            "has to be a retry, never success")
    if "lg_userq_publish_stale(" not in doorbell:
        problems.append("the publish does not consult the ticket")
    if "prepare_epoch = atomic64_read(&adev->admission_epoch)" not in doorbell:
        problems.append("the ticket's epoch is not sampled at the start of the "
                        "preparation")

    # The doorbell's own argument checks are still part of the contract.
    if "IS_ALIGNED(args->in.wptr, 64)" not in doorbell:
        problems.append("the write pointer is no longer required to be 64-aligned")
    if "args->in.wptr >= q->queue_size" not in doorbell:
        problems.append("the write pointer is no longer bounded by the queue size")
    return problems


def run_shim() -> tuple[int, str]:
    text = strip_comments(source(USERQ))
    body = extract(text, "static bool lg_userq_publish_stale")
    if not body:
        return 1, "FAIL: cannot build the shim: lg_userq_publish_stale is missing\n"
    with tempfile.TemporaryDirectory(prefix="lg-userq-publish-") as tmp:
        directory = Path(tmp)
        (directory / "production.inc").write_text(body + "\n")
        exe = directory / "userq-publish"
        built = subprocess.run([os.environ.get("CC", "cc"), "-std=gnu11", "-g", "-O1",
                                "-Wall", "-Wextra", "-Wno-unused-parameter",
                                "-fsanitize=undefined", "-I", str(directory),
                                str(ROOT / "tests" / "userq-publish.c"), "-o", str(exe)],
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
        print("FAIL: userq publication")
    else:
        print("PASS: the doorbell is published under the admission read side, "
              "and only when the epoch, the queue, the file and the flush ticket all "
              "still hold")
    return status


if __name__ == "__main__":
    sys.exit(main())
