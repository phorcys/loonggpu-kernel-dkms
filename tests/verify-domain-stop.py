#!/usr/bin/env python3
"""A reset's acknowledgement is not a proof that every domain stopped.

loonggpu_domain.c holds three pure answers - what a reset path is defined to
have stopped, which domain a ring runs in, and what to do with a bundle whose
domain was not covered - and this drives all three from the real source.  The
recovery decision in loonggpu_device.c is pinned textually, because it is a loop
over live rings rather than a value.
"""
from __future__ import annotations

import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DOMAIN_C = "loonggpu/loonggpu_domain.c"
DOMAIN_H = "include/loonggpu_domain.h"
DEVICE = "loonggpu/loonggpu_device.c"
DRV = "loonggpu/loonggpu_drv.c"


def source(path: str) -> str:
    """Read a source file, or say it is missing instead of raising."""
    candidate = ROOT / path
    return candidate.read_text(encoding="utf-8") if candidate.is_file() else ""


def strip_comments(text: str) -> str:
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    return re.sub(r"(?m)//.*$", "", text)


def body_without_includes(text: str) -> str:
    return "\n".join(line for line in text.splitlines()
                     if not line.startswith("#include"))


def check_source() -> list[str]:
    problems = []
    domain = strip_comments(source(DOMAIN_C))
    header = source(DOMAIN_H)
    device = strip_comments(source(DEVICE))

    if not domain:
        problems.append("the domain table module is missing: nothing records what a "
                        "reset path stopped")
    if not header:
        problems.append("include/loonggpu_domain.h is missing")
    if not domain or not header or not device:
        return problems

    if "LOONGGPU_RESET_PATH_SOFT:" not in domain or \
            domain.count("return 0;") < 2:
        problems.append("the coverage table no longer answers 0 for a path that "
                        "stopped nothing provable")
    soft = domain[domain.find("case LOONGGPU_RESET_PATH_SOFT:"):]
    if "return 0;" not in soft[:200]:
        problems.append("a soft reset claims coverage it cannot name")

    # The decision must read the proof, not the reset's return value.
    quiesce = device[device.find("loonggpu_job_resources_quiesce(ring"):]
    window = device[max(0, device.find("loonggpu_job_resources_quiesce(ring") - 3000):
                    device.find("loonggpu_job_resources_quiesce(ring") + 200]
    if "stopped_mask" not in window:
        problems.append("the recovery decision does not read stopped_mask")
    if "loonggpu_ring_domain_bits(" not in window:
        problems.append("the recovery decision does not ask which domain a ring "
                        "runs in")
    if "loonggpu_unproven_action(" not in window:
        problems.append("the recovery decision no longer consults the policy")
    if "LOONGGPU_OFFLINE_UNQUIESCED" not in window:
        problems.append("an unproven domain no longer records the terminal reason")
    if "force_full_reset, true" not in device:
        problems.append("the escalation request is gone")

    drv = strip_comments(source(DRV))
    if not drv:
        problems.append("loonggpu/loonggpu_drv.c is missing")
    if "loonggpu_domain_stop_policy" not in drv:
        problems.append("the policy knob is gone")
    if "module_param_named(domain_stop_policy" not in drv:
        problems.append("the policy knob is not a module parameter")

    for name in ("LOONGGPU_DOMAIN_GPIPE", "LOONGGPU_DOMAIN_XDMA",
                 "LOONGGPU_DOMAIN_BPIPE", "LOONGGPU_DOMAIN_CPIPE",
                 "LOONGGPU_DOMAIN_DC", "LOONGGPU_OFFLINE_UNQUIESCED"):
        if name not in header:
            problems.append(f"{name} is not declared")
    if "LOONGGPU_DOMAIN_DC" in strip_comments(domain)[
            strip_comments(domain).find("case LOONGGPU_RESET_PATH_FULL:"):][:300]:
        problems.append("a GPU reset claims the display controller stopped")
    return problems


def run_shim() -> tuple[int, str]:
    with tempfile.TemporaryDirectory(prefix="lg-domain-stop-shim-") as tmp:
        directory = Path(tmp)
        header = source(DOMAIN_H)
        body = body_without_includes(source(DOMAIN_C))
        if not header or not body:
            return 1, "FAIL: cannot build the shim: the domain table is missing\n"
        production = header + "\n" + body
        (directory / "production.inc").write_text(production)
        exe = directory / "domain-stop"
        built = subprocess.run([os.environ.get("CC", "cc"), "-std=gnu11", "-g", "-O1",
                                "-Wall", "-Wextra", "-Wno-unused-parameter",
                                "-fsanitize=undefined", "-I", str(directory),
                                str(ROOT / "tests" / "domain-stop.c"), "-o", str(exe)],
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
        print("FAIL: domain stop")
    else:
        print("PASS: the coverage table, the ring map and the policy ladder, "
              "and recovery acts on the proof rather than on the reset's return")
    return status


if __name__ == "__main__":
    sys.exit(main())
