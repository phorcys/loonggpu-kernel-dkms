#!/usr/bin/env python3
"""Exercise production userq mapping leases without firmware or a DRM node.

Extracts loonggpu_gem_vm_open() and the userq lease, pin, unpin and release
helpers out of loonggpu/loonggpu_gem.c and loonggpu/loonggpu_drm_userq.c: a
mapping must be exclusive to this file and not always-valid, and the pin must
retry when the mapping's BO changed under it.
"""
from pathlib import Path
import os
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]

def function(source, signature):
    start = source.index(signature)
    end = source.index('\n}', start) + 2
    return source[start:end]

gem = (root / 'loonggpu/loonggpu_gem.c').read_text()
userq = (root / 'loonggpu/loonggpu_drm_userq.c').read_text()
source = function(gem, 'int loonggpu_gem_vm_open(') + '\n'
for name in ['static void\nlg_userq_va_lease_clear(',
             'static void\nlg_userq_unpin_ring(',
             'static void lg_userq_release(',
             'static bool lg_userq_va_valid(',
             'static int\nlg_userq_pin_ring(']:
    source += function(userq, name) + '\n'
with tempfile.TemporaryDirectory(prefix='loonggpu-userq-') as directory:
    path = Path(directory)
    (path / 'production.inc').write_text(source)
    exe = path / 'userq-test'
    subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu11', '-g', '-O1',
                    '-Wall', '-Wextra', '-Wno-unused-parameter',
                    '-fsanitize=undefined', '-I', str(path),
                    str(root / 'tests/userq-lifetime.c'), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True, timeout=20)
