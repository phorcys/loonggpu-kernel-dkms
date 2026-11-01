#!/usr/bin/env python3
"""Run the production job-resource bundle under UBSan, on host memory only.

Extracts the bundle's reserve, add_bo, install and add_reserved_bo functions
from loonggpu/loonggpu_job.c into production.inc: the capture takes a reference
and a reservation slot per BO before the submission can fail, the unwind gives
both back, and the gates are installed once per distinct reservation.
"""
from pathlib import Path
import os
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / 'loonggpu/loonggpu_job.c').read_text()
functions = []
for prefix, name in [('int ', 'loonggpu_job_resources_reserve'),
                     ('int ', 'loonggpu_job_resources_add_bo'),
                     ('void ', 'loonggpu_job_resources_install'),
                     ('int ', 'loonggpu_job_resources_add_reserved_bo')]:
    start = source.index(prefix + name + '(')
    functions.append(source[start:source.index('\n}', start) + 2])
with tempfile.TemporaryDirectory(prefix='loonggpu-bundle-') as directory:
    path = Path(directory)
    (path / 'production.inc').write_text('\n'.join(functions))
    exe = path / 'bundle-test'
    subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu11', '-g', '-O1',
                    '-Wall', '-Wextra', '-fsanitize=undefined', '-I', str(path),
                    str(root / 'tests/resource-bundle.c'), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True, timeout=20)
