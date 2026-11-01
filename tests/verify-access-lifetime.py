#!/usr/bin/env python3
"""Run the production access-fence/bundle state machine without a GPU.

Two source files are lifted, never re-typed:
loonggpu/loonggpu_job_resources.c (the access fence, the bundle,
publish/abort/cancel/quiesce) and loonggpu_job_free_resources() from
loonggpu/loonggpu_job.c, which decides *which* fence a submission's IB storage
follows.  The cases drive them with scripted fences; the source pins say what
the wiring has to be, because a state machine whose four owners are each correct
but not connected looks like a working one until the first failed submission
frees storage that DMA is still reading.

The four owners and what each pin below protects:

  scheduler result      job->base.s_fence->finished: the only fence userspace
                        waits on, exported by the CS ioctl alone
  bundle BO/VM refs     res->bos[] / vm_root / fpriv: released through
                        release_work, i.e. from a sleepable context
  resv migration gate   res->access_fence in the root and in every distinct BO
                        reservation, installed before the scheduler can run
  SA sub-range ticket   ib->sa_bo: released against the *access* fence, so an
                        errored result cannot free command storage early
"""
from __future__ import annotations

import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
RESOURCES = "loonggpu/loonggpu_job_resources.c"
JOB = "loonggpu/loonggpu_job.c"
FENCE = "loonggpu/loonggpu_fence.c"


def source(path: str) -> str:
    return (ROOT / path).read_text(encoding="utf-8")


def strip_comments(text: str) -> str:
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    return re.sub(r"(?m)//.*$", "", text)


def extract(text: str, signature: str) -> str:
    """The body of the function whose definition starts with @signature."""
    start = text.find(signature)
    if start < 0:
        raise RuntimeError(signature.split("(")[0].split()[-1] + " not found")
    brace = text.find("{", start)
    depth = 0
    i = brace
    while i < len(text):
        if text[i] == "{":
            depth += 1
        elif text[i] == "}":
            depth -= 1
            if depth == 0:
                return text[start:i + 1]
        i += 1
    raise RuntimeError("unterminated body")


def check_source() -> list[str]:
    problems = []
    resources = strip_comments(source(RESOURCES))
    job = strip_comments(source(JOB))

    # Owner 4: IB storage follows the access fence, never the result fence.  A
    # failed submission's hardware fence retires (with an error) while the
    # pipe may still be reading the commands it describes; freeing the
    # sub-range on that fence hands the memory to the next allocation under
    # live DMA.
    try:
        free = extract(job, "void loonggpu_job_free_resources(struct loonggpu_job *job)")
    except RuntimeError as error:
        problems.append(str(error))
        free = ""
    if free:
        pick = free.find("access_fence")
        hw = free.find("job->fence")
        if pick < 0:
            problems.append("loonggpu_job_free_resources() does not name the access "
                            "fence, so IB storage follows the result fence")
        if hw >= 0 and pick >= 0 and hw < pick:
            problems.append("loonggpu_job_free_resources() prefers the hardware fence")
        call = free.find("loonggpu_ib_free(")
        if call < 0:
            problems.append("loonggpu_job_free_resources() frees no IB storage")
        elif free.find(", f)", call) < 0:
            problems.append("loonggpu_job_free_resources() does not hand its chosen "
                            "fence to loonggpu_ib_free()")
        if "if (!ring)" not in free:
            problems.append("loonggpu_job_free_resources() frees IB storage without a "
                            "ring: an aborted submit can leave base.sched cleared")

    # Owner 3: the migration gate is installed for the root and for every BO
    # that has a different reservation, before the first push, and exactly once.
    try:
        install = extract(job, "void loonggpu_job_resources_install(struct loonggpu_job *job)")
    except RuntimeError as error:
        problems.append(str(error))
        install = ""
    if install:
        if "res->vm_root" not in install or "access_fence" not in install:
            problems.append("the root page directory gets no access gate")
        if "res->bos[i]" not in install:
            problems.append("bundle BOs get no access gate")
        if ("to_dma_resv(res->bos[i]) == to_dma_resv(res->vm_root)"
                not in install):
            problems.append("the gate installer does not compare a BO's reservation "
                            "with the root's")
        if ("to_dma_resv(res->bos[i]) == to_dma_resv(res->bos[j])"
                not in install):
            problems.append("the gate installer does not compare a BO's reservation "
                            "with an earlier BO's")
        if "gates_installed" not in install:
            problems.append("the gate installer has no once-only guard")
        if "if (!res || res->gates_installed)" not in install:
            problems.append("the gate installer does not return early when there is "
                            "nothing to install")

    # Owner 1: internal callers get the access fence as their storage handle,
    # and the storage is handed to it before ownership passes to the scheduler.
    try:
        submit = extract(job, "int loonggpu_job_submit(struct loonggpu_job *job")
    except RuntimeError as error:
        problems.append(str(error))
        submit = ""
    if submit:
        export = submit.find("dma_fence_get(job->resources->access_fence)")
        push = submit.find("lg_drm_sched_entity_push_job")
        freec = submit.find("loonggpu_job_free_resources(job)")
        if export < 0:
            problems.append("loonggpu_job_submit() does not hand internal callers the "
                            "access fence")
        if freec < 0:
            problems.append("loonggpu_job_submit() does not route the IB storage "
                            "through the access fence")
        elif push >= 0 and freec > push:
            problems.append("loonggpu_job_submit() frees IB storage after ownership "
                            "passed to the scheduler")

    # Owner 2 + the retention policy: only a clean completion may release the
    # bundle; a failed one still has to signal, or every waiter in that buffer's
    # reservation sleeps until the next boot.
    try:
        done = extract(resources, "static void loonggpu_job_access_done")
    except RuntimeError as error:
        problems.append(str(error))
        done = ""
    if done:
        if "f->error >= 0" not in done:
            problems.append("the access callback detaches the bundle on a failed "
                            "completion")
        if "loonggpu_job_access_signal(" not in done:
            problems.append("the access callback can leave the access fence "
                            "unsignalled")
        if done.count("loonggpu_job_resources_put(res)") != 2:
            problems.append("the access callback must drop exactly two references: "
                            "the published-list one (only on a clean completion) and "
                            "its own")
    try:
        abort = extract(resources, "void loonggpu_job_resources_abort")
    except RuntimeError as error:
        problems.append(str(error))
        abort = ""
    if abort:
        if "dma_fence_remove_callback" not in abort:
            problems.append("abort detaches without retracting the callback")
        if "ever_published = false" not in abort:
            problems.append("abort leaves the bundle marked published")
    return problems


def build_production() -> str:
    source_text = source(RESOURCES)
    source_text = "\n".join(line for line in source_text.splitlines()
                            if not line.startswith("#include"))
    fence_source = source(FENCE)
    fence = extract(fence_source,
                    "static bool loonggpu_fence_seq_valid(")
    job_text = strip_comments(source(JOB))
    job_free = extract(job_text,
                       "void loonggpu_job_free_resources(struct loonggpu_job *job)")
    install = extract(job_text,
                      "void loonggpu_job_resources_install(struct loonggpu_job *job)")
    return fence + "\n" + job_free + "\n" + install + "\n" + source_text


def main() -> int:
    problems = check_source()
    for problem in problems:
        print("FAIL:", problem)
    status = 1 if problems else 0

    with tempfile.TemporaryDirectory(prefix="loonggpu-access-") as directory:
        path = Path(directory)
        (path / "production.inc").write_text(build_production())
        exe = path / "access-test"
        built = subprocess.run([os.environ.get("CC", "cc"), "-std=gnu11", "-g", "-O1",
                                "-Wall", "-Wextra", "-Wno-unused-parameter",
                                "-fsanitize=undefined", "-I", str(path),
                                str(ROOT / "tests/access-lifetime.c"), "-o", str(exe)],
                               text=True, capture_output=True)
        if built.returncode:
            print("FAIL: build\n" + built.stdout + built.stderr)
            return 1
        run = subprocess.run([str(exe)], text=True, capture_output=True, timeout=30)
        sys.stdout.write(run.stdout)
        sys.stdout.write(run.stderr)
        if run.returncode:
            status = 1
    if status:
        print("FAIL: access lifetime")
    return status


if __name__ == "__main__":
    sys.exit(main())
