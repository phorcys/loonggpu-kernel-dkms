#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Compile a snapshot of this worktree against a prepared native kernel tree.

Never installs or loads a module. Full module builds require Module.symvers;
--compile-only checks all driver objects and their aggregate relocatable link.
The kernel output tree must already be configured and modules_prepare completed.
"""
import argparse
import csv
import hashlib
import json
import os
from pathlib import Path
import platform
import shutil
import subprocess
import sys

root = Path(__file__).resolve().parents[1]
p = argparse.ArgumentParser(description=__doc__)
p.add_argument('--kernel-source', type=Path, required=True)
p.add_argument('--kernel-output', type=Path)
p.add_argument('--output', type=Path, required=True)
p.add_argument('--compile-only', action='store_true')
p.add_argument('--diagnostics', action='store_true',
               help='build with experimental load-time display overrides')
p.add_argument('--jobs', type=int, default=4)
a = p.parse_args()
ksrc = a.kernel_source.resolve()
kout = (a.kernel_output or a.kernel_source).resolve()
out = a.output.resolve()
if a.jobs < 1:
    p.error('--jobs must be positive')
if out == root or root in out.parents:
    p.error('--output must be outside the component source tree')
if out.exists():
    p.error('--output must be a fresh directory')
for file in (ksrc / 'Makefile', kout / 'include/config/auto.conf'):
    if not file.is_file():
        p.error(f'prepared kernel file missing: {file}')
if not a.compile_only and not (kout / 'Module.symvers').is_file():
    p.error('full module validation requires Module.symvers; use --compile-only for object compilation')
# Snapshot tracked and untracked source, excluding ignored build products.
paths = subprocess.check_output(['git', '-C', str(root), 'ls-files', '-z',
                                 '--cached', '--others', '--exclude-standard']).split(b'\0')
out.mkdir(parents=True)
snapshot = out / 'source'
snapshot.mkdir()
rows = []
for relative in sorted(set(os.fsdecode(x) for x in paths if x)):
    src = root / relative
    if not src.is_file() and not src.is_symlink():
        continue  # A tracked deletion is part of the worktree snapshot.
    dst = snapshot / relative
    dst.parent.mkdir(parents=True, exist_ok=True)
    if src.is_symlink():
        dst.symlink_to(os.readlink(src))
        data = os.fsencode(os.readlink(src))
        kind = 'symlink'
    else:
        shutil.copy2(src, dst)
        data = src.read_bytes()
        kind = 'file'
    rows.append((relative, kind, len(data), hashlib.sha256(data).hexdigest()))
with (out / 'source-files.tsv').open('w') as f:
    w = csv.writer(f, delimiter='\t', lineterminator='\n')
    w.writerow(('path', 'kind', 'size', 'sha256'))
    w.writerows(rows)
arch = {'loongarch64': 'loongarch', 'aarch64': 'arm64',
        'x86_64': 'x86', 'ppc64le': 'powerpc'}.get(platform.machine(), platform.machine())
cmd = ['make', '-C', str(ksrc), f'O={kout}', f'M={snapshot}', f'ARCH={arch}',
       'CONFIG_DRM_LOONGGPU_DEBUG=' + ('y' if a.diagnostics else 'n'),
       'LG_KERNEL_MODULES=gpu', f'LG_KERNEL_SOURCES={ksrc}',
       f'LG_KERNEL_OUTPUT={kout}', f'-j{a.jobs}',
       'loonggpu.o' if a.compile_only else 'modules']
env = dict(os.environ, LC_ALL='C')
result = {'command': cmd, 'scope': 'aggregate-object' if a.compile_only else 'module-modpost',
          'display_diagnostics': a.diagnostics,
          'kernel_source': str(ksrc), 'kernel_output': str(kout),
          'source_head': subprocess.check_output(['git', '-C', str(root), 'rev-parse', 'HEAD'], text=True).strip(),
          'source_status': subprocess.check_output(['git', '-C', str(root), 'status', '--porcelain'], text=True),
          'kernel_inputs': {}}
for relative in ('.config', 'include/config/auto.conf', 'include/config/kernel.release', 'Module.symvers'):
    file = kout / relative
    if file.is_file():
        result['kernel_inputs'][relative] = hashlib.sha256(file.read_bytes()).hexdigest()
(out / 'build-result.json').write_text(json.dumps(result, indent=2) + '\n')
print('Building snapshot; log:', out / 'build.log', flush=True)
with (out / 'build.log').open('w') as log:
    status = subprocess.run(cmd, stdout=log, stderr=subprocess.STDOUT, env=env).returncode
artifact = snapshot / ('loonggpu.o' if a.compile_only else 'loonggpu.ko')
result['exit_code'] = status
if status == 0 and artifact.is_file():
    result['artifact'] = {'path': str(artifact), 'size': artifact.stat().st_size,
                          'sha256': hashlib.sha256(artifact.read_bytes()).hexdigest()}
else:
    status = status or 1
    result['exit_code'] = status
(out / 'build-result.json').write_text(json.dumps(result, indent=2) + '\n')
print(('PASS' if status == 0 else 'FAIL') + ': ' + result['scope'], flush=True)
sys.exit(status)
