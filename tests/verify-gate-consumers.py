#!/usr/bin/env python3
"""Who waits on which side of a reservation, and what the boundary must enforce.

Two things are checked.  The tree must refuse to build without
dma_resv_add_fence(), because without it the access gate becomes a shared fence
that usage-filtered, wait_all=false consumers ignore.  And the consumers that
cross the boundary must put an access fence on the exclusive side, wait with the
usage they document, and never leave a half-installed gate behind a failed
reservation.  Each is either driven from production code or pinned on source.
"""
from __future__ import annotations

import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
OBJECT = "loonggpu/loonggpu_object.c"
JOB = "loonggpu/loonggpu_job.c"
HELPER = "include/loonggpu_dma_resv_helper.h"
PRIME = "loonggpu/loonggpu_prime.c"

GUARD_MESSAGE = "needs dma_resv_add_fence()"


def source(path: str) -> str:
    return (ROOT / path).read_text(encoding="utf-8")


def strip_comments(text: str) -> str:
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    return re.sub(r"(?m)//.*$", "", text)


def extract(text: str, signature: str) -> str:
    start = text.find(signature)
    if start < 0:
        raise RuntimeError(signature.split("(")[0].split()[-1] + " not found")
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
    raise RuntimeError("unterminated body")


def check_guard() -> list[str]:
    """The tree must refuse to build when dma_resv_add_fence() is unavailable."""
    problems = []
    header = ROOT / HELPER
    with tempfile.TemporaryDirectory(prefix="lg-gate-guard-") as tmp:
        directory = Path(tmp)
        # A conftest that describes an old kernel: no LG_DMA_RESV_ADD_FENCE.
        (directory / "conftest.h").write_text("/* old kernel: no add_fence */\n")
        (directory / "probe.c").write_text('#include "loonggpu_dma_resv_helper.h"\n'
                                           "int main(void) { return 0; }\n")
        run = subprocess.run([os.environ.get("CC", "cc"), "-std=gnu11", "-fsyntax-only",
                              "-I", str(directory), "-I", str(ROOT / "include"),
                              str(directory / "probe.c")],
                             text=True, capture_output=True)
        text = run.stdout + run.stderr
        # Any failure is acceptable here as long as it is a failure: what must
        # not happen is a tree that builds and quietly installs the gate as a
        # shared fence.  The wording of the guard is pinned separately, in
        # check_source().
        if run.returncode == 0:
            problems.append("loonggpu_dma_resv_helper.h compiles without "
                            "dma_resv_add_fence(): the access gate would silently "
                            "become a shared fence that usage-filtered waits ignore")
    return problems


def check_source() -> list[str]:
    problems = []
    header = source(HELPER)
    if "#if !defined(LG_DMA_RESV_ADD_FENCE)" not in header:
        problems.append("the compatibility header no longer refuses to build without "
                        "dma_resv_add_fence()")
    elif GUARD_MESSAGE not in header:
        problems.append("the refusal does not name what is missing")
    object_text = strip_comments(source(OBJECT))
    job = strip_comments(source(JOB))

    try:
        fence = extract(object_text, "void loonggpu_bo_fence(struct loonggpu_bo *bo")
    except RuntimeError as error:
        problems.append(str(error))
        fence = ""
    if fence:
        if "LG_DMA_RESV_ADD_FENCE" not in fence:
            problems.append("loonggpu_bo_fence() applies the access-fence rule "
                            "without checking that the usage API exists")
        if "loonggpu_is_access_fence(fence)" not in fence or "shared = false" not in fence:
            problems.append("loonggpu_bo_fence() no longer forces an access fence onto "
                            "the exclusive side")
        if fence.find("shared = false") > fence.find("lg_dma_resv_add_shared_fence"):
            problems.append("the access-fence rule is applied after the fence was "
                            "already added")

    try:
        kmap = extract(object_text, "int loonggpu_bo_kmap(struct loonggpu_bo *bo")
    except RuntimeError as error:
        problems.append(str(error))
        kmap = ""
    if kmap:
        if "LG_DMA_RESV_USAGE_WRITE" not in kmap or "LG_DMA_RESV_USAGE_KERNEL" not in kmap:
            problems.append("loonggpu_bo_kmap() no longer chooses between kernel and "
                            "write usage")
        elif "loonggpu_bo_kmap_wait_usage" not in kmap:
            problems.append("loonggpu_bo_kmap() hard-codes its usage instead of using "
                            "the documented knob")
        else:
            # The knob selects the strict arm; the default is the knob's value,
            # which the next check pins to zero.
            pattern = re.search(r"loonggpu_bo_kmap_wait_usage\s*\n?\s*\?\s*"
                                r"LG_DMA_RESV_USAGE_WRITE\s*:\s*"
                                r"LG_DMA_RESV_USAGE_KERNEL", kmap)
            if not pattern:
                problems.append("loonggpu_bo_kmap() no longer selects WRITE only when "
                                "the strict knob is set: the upstream arm (kernel "
                                "fences only) is the one that keeps a page flip from "
                                "stalling behind a client submission")
        if "lg_dma_resv_wait_timeout_rcu(resv, usage, false" not in kmap:
            problems.append("loonggpu_bo_kmap() no longer passes wait_all=false; the "
                            "usage choice it documents would stop meaning anything")
    if "int loonggpu_bo_kmap_wait_usage;" not in object_text:
        problems.append("loonggpu_bo_kmap_wait_usage lost its zero default")

    try:
        wait = extract(object_text, "long loonggpu_bo_wait_gpu_done(struct loonggpu_bo *bo")
    except RuntimeError as error:
        problems.append(str(error))
        wait = ""
    if wait:
        if "dma_resv_wait_timeout(resv, DMA_RESV_USAGE_BOOKKEEP" not in wait:
            problems.append("loonggpu_bo_wait_gpu_done() no longer waits for every "
                            "fence: a VA unmap or a free would stop covering the "
                            "access gate")
        if "dma_resv_test_signaled(resv, DMA_RESV_USAGE_BOOKKEEP)" not in wait:
            problems.append("loonggpu_bo_wait_gpu_done() lost its fast path consistency "
                            "with the wait it performs")

    try:
        add = extract(job, "int loonggpu_job_resources_add_reserved_bo")
    except RuntimeError as error:
        problems.append(str(error))
        add = ""
    if add:
        reserve = add.find("lg_dma_resv_reserve_shared(")
        addbo = add.find("loonggpu_job_resources_add_bo(")
        if reserve < 0 or addbo < 0:
            problems.append("add_reserved_bo() no longer reserves a slot before adding "
                            "the BO")
        elif reserve > addbo:
            problems.append("add_reserved_bo() adds the BO before reserving its slot: "
                            "dma_resv_add_fence() cannot fail, so the slot has to be "
                            "there first")
        if "if (r)" not in add[:addbo]:
            problems.append("add_reserved_bo() does not stop when the reservation "
                            "fails: a failed reservation would leave a gate the "
                            "reservation has no slot for")

    # The dma-buf export conversion is a pre-usage-model step.  On the supported
    # model it stays a no-op (nothing to convert, and a WRITE append without a
    # reserved slot would be a slot-budget bug), and if it ever runs it must
    # reserve first: a new exclusive fence must not cover the gate.
    prime = strip_comments(source(PRIME))
    try:
        make = extract(prime, "static int\n__lg_dma_resv_make_exclusive")
    except RuntimeError:
        make = ""
    if not make:
        problems.append("__lg_dma_resv_make_exclusive() is missing")
    else:
        guard = make.find("lg_dma_resv_get_list(obj)")
        append = make.find("lg_dma_resv_add_excl_fence(obj,")
        if guard < 0:
            problems.append("the dma-buf export conversion no longer checks whether "
                            "there is a shared list to convert")
        elif append >= 0 and guard > append:
            problems.append("the conversion appends an exclusive fence before checking "
                            "for work")
        if append >= 0 and "lg_dma_resv_reserve_shared" not in make:
            problems.append("the conversion appends a fence without reserving a slot")

    try:
        submit = extract(job, "int loonggpu_job_submit(struct loonggpu_job *job")
    except RuntimeError as error:
        problems.append(str(error))
        submit = ""
    if submit:
        if "lg_dma_resv_reserve_shared(resv, 2)" not in submit:
            problems.append("loonggpu_job_submit() no longer reserves the whole "
                            "publication budget (reserve_fences() is not cumulative)")
        reserve = submit.find("lg_dma_resv_reserve_shared(resv, 2)")
        install = submit.find("loonggpu_job_resources_install(job)")
        if reserve > install >= 0:
            problems.append("loonggpu_job_submit() installs the gate before reserving "
                            "its slots")
    return problems


def run_shim() -> tuple[int, str]:
    with tempfile.TemporaryDirectory(prefix="lg-gate-shim-") as tmp:
        directory = Path(tmp)
        object_text = strip_comments(source(OBJECT))
        (directory / "production.inc").write_text(
            extract(object_text, "void loonggpu_bo_fence(struct loonggpu_bo *bo") + "\n")
        exe = directory / "gate-consumers"
        built = subprocess.run([os.environ.get("CC", "cc"), "-std=gnu11", "-g", "-O1",
                                "-Wall", "-Wextra", "-Wno-unused-parameter",
                                "-fsanitize=undefined", "-I", str(directory),
                                str(ROOT / "tests" / "gate-consumers.c"), "-o", str(exe)],
                               text=True, capture_output=True)
        if built.returncode:
            return 1, "FAIL: build\n" + built.stdout + built.stderr
        done = subprocess.run([str(exe)], text=True, capture_output=True, timeout=30)
        return done.returncode, done.stdout + done.stderr


def main() -> int:
    problems = check_guard() + check_source()
    for problem in problems:
        print("FAIL:", problem)
    status = 1 if problems else 0
    rc, output = run_shim()
    sys.stdout.write(output)
    if rc:
        status = 1
    if status:
        print("FAIL: access-gate consumers")
    else:
        print("PASS: the gate lands on the exclusive side, the consumers' "
              "usages are as documented, and the tree refuses to build without "
              "dma_resv_add_fence()")
    return status


if __name__ == "__main__":
    sys.exit(main())
