#!/usr/bin/env python3
"""Production SA admission never waits while callers hold reservations.

Extracts loonggpu_sa_bo_new() from loonggpu/loonggpu_sa.c and drives it with
scripted allocations: argument checks, the failure path, an exhausted pool that
reports -ENOSPC instead of waiting, and the hole retry that frees settled BOs
before trying again.
"""
from pathlib import Path
import os
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / 'loonggpu/loonggpu_sa.c').read_text()
start = source.index('int loonggpu_sa_bo_new(')
end = source.index('\n}', start) + 2
with tempfile.TemporaryDirectory(prefix='loonggpu-sa-') as directory:
    path = Path(directory)
    (path / 'production.inc').write_text(source[start:end])
    exe = path / 'sa-test'
    subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu11', '-g', '-O1',
                    '-Wall', '-Wextra', '-fsanitize=undefined', '-I', str(path),
                    str(root / 'tests/sa-budget.c'), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True, timeout=20)
