#!/usr/bin/env python3
"""Exercise production VM flush tickets without a device or command emission.

Extracts loonggpu_vm_flush_required(), loonggpu_vm_flush_abort() and
loonggpu_vm_flush_commit() from loonggpu/loonggpu_vm.c and drives them from
tests/vm-flush.c with scripted generations: whether a flush is still required,
and the ticket range that a settled flush finishes.
"""
from pathlib import Path
import os
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / 'loonggpu/loonggpu_vm.c').read_text()

def function(signature):
    start = source.index(signature)
    brace = source.index('{', start)
    depth, end = 1, brace + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]

functions = ['bool loonggpu_vm_flush_required(',
             'void loonggpu_vm_flush_abort(',
             'void loonggpu_vm_flush_commit(']
with tempfile.TemporaryDirectory(prefix='loonggpu-vm-flush-') as directory:
    path = Path(directory)
    (path / 'production.inc').write_text('\n'.join(map(function, functions)))
    exe = path / 'vm-flush-test'
    subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu11', '-g', '-O1',
                    '-Wall', '-Wextra', '-fsanitize=undefined', '-I', str(path),
                    str(root / 'tests/vm-flush.c'), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True, timeout=20)
