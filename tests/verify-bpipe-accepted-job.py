#!/usr/bin/env python3
"""An accepted BPIPE job belongs to the scheduler.

Extracts bpipe_draw_cs_copy(), its wait helper and the drawcall types/macros
from loonggpu/loonggpu_bpipe.c and runs them against a mock scheduler that can
free the job before submit returns.  No DRM node, no MMIO, no GPU commands.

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
BPIPE = "loonggpu/loonggpu_bpipe.c"

STRUCTS = ("cbuf", "btex", "bpipe_drawcall")
FUNCS = (
    ("div_to_q8_24", "scale_24"),
    ("bpipe_copy_wait", "dma_fence_put"),
    # bpipe_draw_cs_copy() is the unowned wrapper; the function that actually
    # submits is the ticketed one.  The shim drives the wrapper, so both are
    # lifted and the ticket's bookkeeping is stubbed - the accepted-job
    # ownership is what this case is about, and it belongs to the submit.
    ("bpipe_draw_cs_copy_ticket", "loonggpu_job_submit"),
    ("bpipe_draw_cs_copy", "bpipe_draw_cs_copy_ticket"),
)
# The ticket only records what the wait said; this case has no ticket.
TICKET_STUBS = """
struct bpipe_copy_ticket;
static void bpipe_copy_ticket_note_submit(struct bpipe_copy_ticket *t) { (void)t; }
static void bpipe_copy_ticket_note_terminal(struct bpipe_copy_ticket *t, long w,
                                            bool s, int e)
{
    (void)t; (void)w; (void)s; (void)e;
}
"""
DEFINES = (
    "BPIPE_CMD", "PIPE_CMD_CTXR", "PIPE_CMD_CFGW", "PIPE_CMD_DRAW", "PIPE_CMD_SYNC",
    "COLOR_8", "COLOR_5_6_5", "COLOR_8_8_8_8",
    "SQ_SEL_X", "SQ_SEL_Y", "SQ_SEL_Z", "SQ_SEL_W", "SQ_SEL_0", "SQ_SEL_1",
    "BLEND_CONSTANT_COLOR", "BLEND_CONSTANT_ALPHA", "BLEND_ZERO",
    "BPIPE_BE_BLIT", "FMT_8", "FMT_8_8_8_8", "FMT_5_6_5",
    "BPIPE_WRAP_CLAMP_TO_EDGE", "BPIPE_FILTER_LINEAR",
)


def source() -> str:
    return (ROOT / BPIPE).read_text(encoding="utf-8")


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


def _brace(text: str, open_index: int) -> int:
    i, depth = open_index, 0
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
                return i + 1
        i += 1
    raise RuntimeError("unbalanced braces")


def extract_function(text: str, name: str) -> str:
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
    return text[match.start():_brace(text, i)]


def extract_struct(text: str, name: str) -> str:
    match = re.search(r"(?m)^struct " + re.escape(name) + r"\s*\{", text)
    if not match:
        raise RuntimeError(f"struct {name} not found")
    end = _brace(text, match.end() - 1)
    if end < len(text) and text[end] == ";":
        end += 1
    return text[match.start():end]


def extract_define(text: str, name: str) -> str:
    match = re.search(r"(?m)^#define\s+" + re.escape(name) + r"\b", text)
    if not match:
        raise RuntimeError(f"#define {name} not found")
    end = match.end()
    while text[end - 1] == chr(92):
        end = text.find(chr(10), end) + 1
    else:
        end = text.find(chr(10), end)
    return text[match.start():end]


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
    parts = [extract_struct(text, name) for name in STRUCTS]
    parts += [extract_define(text, name) for name in DEFINES]
    for name, marker in FUNCS:
        body = extract_function(text, name)
        if marker not in strip_comments(body):
            raise RuntimeError(
                f"{BPIPE}:{name} no longer contains {marker!r}; re-derive the "
                "case before trusting this test")
        parts.append(body)
    # The stubs come first: production.inc is one translation unit and the calls
    # appear before the definitions would.
    return TICKET_STUBS + "\n" + "\n\n".join(parts) + "\n"


def check_source_order() -> list[str]:
    problems = []
    # The ticketed entry point holds the submission; the wrapper that does not
    # submit must still hand over to it.
    text = strip_comments(extract_function(source(), "bpipe_draw_cs_copy_ticket"))
    wrapper = strip_comments(extract_function(source(), "bpipe_draw_cs_copy"))

    if "loonggpu_job_submit(" not in text:
        problems.append("bpipe_draw_cs_copy_ticket no longer submits a job")
    if "bpipe_draw_cs_copy_ticket(" not in wrapper:
        problems.append("the unowned entry point no longer hands over to the "
                        "ticketed one")
    if "bpipe_copy_wait(" not in text:
        problems.append("bpipe_draw_cs_copy_ticket does not settle the accepted job")
    if "dma_fence_put(" in text and "bpipe_copy_wait(" in text:
        # bpipe_copy_wait() is where the put belongs; a second one here would
        # settle the fence inside the submit function.  Count the puts inside
        # the submit function only.
        if text.count("dma_fence_put(") > text.count("dma_fence_put(f)"):
            problems.append("the fence is settled inside the submit function again; "
                            "the put no longer follows the accepted-job boundary")

    submit = text.index("loonggpu_job_submit(")
    after = text[submit:]
    if "loonggpu_job_free(job)" not in after:
        problems.append("the refusal path no longer frees the caller's job")
    elif after.index("loonggpu_job_free(job)") > after.index("return"):
        problems.append("loonggpu_job_free() is reached before the refusal returns")
    if "job_free:" in after or "fence_free:" in text:
        problems.append("the shared error labels are back; ownership is ambiguous again")
    return problems


def main() -> int:
    problems = check_source_order()
    for problem in problems:
        print("FAIL:", problem)

    status = 1 if problems else 0
    cases = []
    with tempfile.TemporaryDirectory(prefix="lg-bpipe-job-") as tmp:
        directory = Path(tmp)
        (directory / "production.inc").write_text(production_text())
        exe = directory / "bpipe-job"
        build = subprocess.run(
            [os.environ.get("CC", "cc"), "-std=gnu11", "-g", "-O1", "-Wall", "-Wextra",
             "-Wno-unused-parameter", "-Wno-unused-function", "-Wno-sign-compare",
             "-fsanitize=undefined", "-I", str(directory),
             str(ROOT / "tests" / "bpipe-accepted-job.c"), "-o", str(exe)],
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

    if len(cases) < 15:
        print(f"FAIL: only {len(cases)} case results; the shim did not run")
        status = 1
    if status:
        print(f"FAIL: {len(cases)} cases")
        return 1
    print(f"PASS: {len(cases)} cases; an accepted BPIPE job stays with the "
          "scheduler and a failed wait is not reported as a copied frame")
    return 0


if __name__ == "__main__":
    sys.exit(main())
