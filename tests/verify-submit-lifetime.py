#!/usr/bin/env python3
"""Execute the real generic submit functions against deterministic host shims.

loonggpu_job_submit(), loonggpu_job_submit_direct() and loonggpu_job_run() are
lifted from loonggpu/loonggpu_job.c, so the case cannot drift from a second
implementation.  The shim's scheduler destroys the job inside push() - its
earliest legal free point - so a submission that keeps using the job after
handing it over fails here.  No DRM node and no GPU commands.
"""
from pathlib import Path
import os
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / 'loonggpu/loonggpu_job.c').read_text()

def function(name, prefix='int '):
    start = source.index(prefix + name + '(')
    brace = source.index('{', start)
    depth = 1
    end = brace + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]

with tempfile.TemporaryDirectory(prefix='loonggpu-submit-') as directory:
    path = Path(directory)
    (path / 'production.inc').write_text(function('loonggpu_job_submit') + '\n' +
        function('loonggpu_job_submit_direct') + '\n' +
        function('loonggpu_job_run', 'static struct dma_fence *'))
    exe = path / 'submit-test'
    subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu11', '-g', '-O1',
                    '-fsanitize=undefined', '-fno-omit-frame-pointer',
                    '-I', str(path), str(root / 'tests/submit-lifetime.c'),
                    '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True,
                   env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=1'}, timeout=20)
