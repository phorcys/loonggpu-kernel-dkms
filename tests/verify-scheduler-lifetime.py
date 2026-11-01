#!/usr/bin/env python3
"""Exercise production scheduler adapter transitions against a target API shim.

The whole of loonggpu/loonggpu_recovery.c is compiled against host shims and
driven from tests/scheduler-lifetime.c: freezing a ring's scheduler around a
timed-out job, refusing to stop a second time inside the cooldown, and the
paired resume that unparks the thread once per epoch.  Driver-side ownership and
ordering are what is pinned; the kernel scheduler's own behaviour is not.
"""
from pathlib import Path
import os
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / 'loonggpu/loonggpu_recovery.c').read_text()
source = '\n'.join(line for line in source.splitlines()
                   if not line.startswith('#include'))
with tempfile.TemporaryDirectory(prefix='loonggpu-scheduler-') as directory:
    path = Path(directory)
    (path / 'production.inc').write_text(source)
    exe = path / 'scheduler-test'
    subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu11', '-g', '-O1',
                    '-Wall', '-Wextra', '-fsanitize=undefined', '-I', str(path),
                    str(root / 'tests/scheduler-lifetime.c'), '-o', str(exe)],
                   check=True)
    subprocess.run([str(exe)], check=True, timeout=20)
