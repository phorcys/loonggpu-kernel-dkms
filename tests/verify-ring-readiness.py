#!/usr/bin/env python3
"""Queue mapper existence versus ring admission, against production code.

Builds a host shim around the *real* functions extracted from
loonggpu/loonggpu_queue_mgr.c and loonggpu/loonggpu_ring.c: no DRM node, no
MMIO, no module load.  The shim supplies types, a counting mutex and the LRU
policy the mapper calls into; every branch under test is production code.

The source-order checks pin what a host call graph cannot: that the submission
path asks for admission before it dereferences ring->funcs, and that all three
mapping routes validate the engine before caching it.

An entry point that is missing fails the run.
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

RING = "loonggpu/loonggpu_ring.c"
QUEUE_MGR = "loonggpu/loonggpu_queue_mgr.c"
CS = "loonggpu/loonggpu_cs.c"

# (source, symbol, marker the extracted body must contain)
PRODUCTION = (
    (RING, "loonggpu_ring_is_registered", "ring->adev->rings[ring->idx] == ring"),
    (RING, "loonggpu_ring_check_submit", "READ_ONCE(ring->scheduler_stopped)"),
    (QUEUE_MGR, "loonggpu_get_cached_map", "queue_map[ring]"),
    (QUEUE_MGR, "loonggpu_update_cached_map", "WARN_ON"),
    (QUEUE_MGR, "loonggpu_check_mapped_ring", "loonggpu_ring_is_registered"),
    (QUEUE_MGR, "loonggpu_identity_map", "loonggpu_check_mapped_ring"),
    (QUEUE_MGR, "loonggpu_hw_ip_to_ring_type", "LOONGGPU_RING_TYPE_XDMA"),
    (QUEUE_MGR, "loonggpu_lru_map", "loonggpu_check_mapped_ring"),
    (QUEUE_MGR, "loonggpu_queue_mapper_init", "LOONGGPU_MAX_IP_NUM"),
    (QUEUE_MGR, "loonggpu_queue_mgr_init", "loonggpu_queue_mapper_init"),
    (QUEUE_MGR, "loonggpu_queue_mgr_map", "loonggpu_check_mapped_ring"),
)

cache: dict[str, str] = {}


def source(relative: str) -> str:
    if relative not in cache:
        cache[relative] = (ROOT / relative).read_text(encoding="utf-8")
    return cache[relative]


def _skip(text: str, i: int) -> int:
    """Advance past a comment or literal at i, or return i unchanged."""
    c = text[i]
    if c == "/" and text[i + 1:i + 2] == "/":
        end = text.find("\n", i)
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
        c = text[i]
        if c == "(":
            depth += 1
        elif c == ")":
            depth -= 1
        elif c == "{" and depth == 0:
            break
        i += 1
    else:
        raise RuntimeError(f"no body for {name}")

    body_start = i
    depth = 0
    while i < len(text):
        skipped = _skip(text, i)
        if skipped != i:
            i = skipped
            continue
        c = text[i]
        if c == "{":
            depth += 1
        elif c == "}":
            depth -= 1
            if depth == 0:
                return text[match.start():i + 1]
        i += 1
    raise RuntimeError(f"unbalanced body for {name}")


def production_text() -> str:
    parts = []
    for relative, name, marker in PRODUCTION:
        body = extract(source(relative), name)
        if marker not in body:
            raise RuntimeError(
                f"{relative}:{name} does not contain {marker!r} - the contract "
                "changed, update the case before trusting this test")
        parts.append(body)
    return "\n\n".join(parts) + "\n"


def strip_comments(text: str) -> str:
    """Drop comments so a symbol mentioned in prose cannot satisfy an order check."""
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


def check_source_order() -> list[str]:
    problems = []

    fill = strip_comments(extract(source(CS), "loonggpu_cs_ib_fill"))
    if "loonggpu_ring_check_submit(ring)" not in fill:
        problems.append("cs_ib_fill does not ask for admission before using the ring")
    elif "ring->funcs->parse_cs" not in fill:
        problems.append("cs_ib_fill no longer uses funcs->parse_cs here; re-derive the case")
    elif fill.index("loonggpu_ring_check_submit(ring)") > fill.index("ring->funcs->parse_cs"):
        problems.append("cs_ib_fill dereferences funcs before checking admission")

    mgr = source(QUEUE_MGR)
    for symbol, label in (
            ("loonggpu_identity_map", "identity map"),
            ("loonggpu_lru_map", "LRU map")):
        if "loonggpu_check_mapped_ring(" not in strip_comments(extract(mgr, symbol)):
            problems.append(f"{label} caches a ring without validating it")

    hit = mgr.index("loonggpu_get_cached_map(mapper, ring)")
    if "loonggpu_check_mapped_ring(mapper, ring, out_ring)" not in mgr[hit:hit + 600]:
        problems.append("cache hit hands out a ring without validating it")
    return problems


def run_shim(directory: Path) -> tuple[int, str]:
    include = directory / "production.inc"
    include.write_text(production_text())
    exe = directory / "ring-readiness"
    cc = os.environ.get("CC", "cc")
    flags = ["-std=gnu11", "-g", "-O1", "-Wall", "-Wextra",
             "-Wno-unused-parameter", "-Wno-unused-function",
             "-fsanitize=undefined", "-fno-omit-frame-pointer",
             "-I", str(directory), str(ROOT / "tests" / "ring-readiness.c"),
             "-o", str(exe)]
    build = subprocess.run([cc, *flags], text=True, capture_output=True)
    if build.returncode:
        return 1, "build failed:\n" + build.stdout + build.stderr
    run = subprocess.run([str(exe)], text=True, capture_output=True, timeout=60)
    return (0 if run.returncode == 0 else 1), run.stdout + run.stderr


def main() -> int:
    problems = check_source_order()
    for problem in problems:
        print("FAIL:", problem)

    cases = []
    with tempfile.TemporaryDirectory(prefix="lg-ring-ready-") as tmp:
        status, output = run_shim(Path(tmp))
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
    print(f"PASS: {len(cases)} cases; queue mapper separates engine existence "
          "from submission admission")
    return 0


if __name__ == "__main__":
    sys.exit(main())
