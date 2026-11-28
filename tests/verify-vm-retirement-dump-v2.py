#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Run actual host-only retained-VM diagnostics with ownership/locking shims."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--source', type=Path, default=root / 'gpu/loonggpu_vm.c')
args = parser.parse_args()
source = args.source.read_text()

def extract(name):
    match = re.search(r'(?m)^(?:static )?void ' + name + r'\([^;{}]*\)\s*\{', source)
    assert match, name
    brace = source.index('{', match.start())
    end, depth = brace + 1, 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[match.start():end]

code = re.search(r'^#define LOONGGPU_VM_DUMP_LIMIT .*$', source, re.M)[0] + '\n'
code += '\n'.join(extract(n) for n in ('loonggpu_vm_dump_fence',
    'loonggpu_vm_dump_pt_owners', 'loonggpu_vm_dump_retirement'))
with tempfile.TemporaryDirectory(prefix='vm-retirement-dump-v2-') as directory:
    path = Path(directory)
    constants = re.search(r'enum loonggpu_ring_type \{.*?\};',
        (root / 'gpu/loonggpu_ring.h').read_text(), re.S)[0]
    constants += '\n' + re.search(r'^#define LOONGGPU_NUM_VMID.*$',
        (root / 'gpu/loonggpu_ids.h').read_text(), re.M)[0] + '\n'
    (path / 'constants.inc').write_text(constants)
    (path / 'production.inc').write_text(code)
    exe = path / 'test'
    subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu11', '-Wall', '-Wextra',
        '-Werror', '-UNDEBUG', '-fsanitize=undefined', '-fno-sanitize-recover=all',
        '-I' + str(path), str(root / 'tests/vm-retirement-dump-v2.c'),
        '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True, timeout=15)

    # The same diagnostic and real reaper participate in controlled pthread
    # schedules; hardware withdrawal remains a bounded service stub.
    (path / 'production.inc').write_text(code + '\n' + extract('loonggpu_vm_reap_retained'))
    subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu11', '-Wall', '-Wextra',
        '-Werror', '-UNDEBUG', '-pthread', '-fsanitize=undefined',
        '-fno-sanitize-recover=all', '-I' + str(path),
        str(root / 'tests/reaper-collection-v2.c'), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True, timeout=15)
