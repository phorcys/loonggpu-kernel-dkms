#!/usr/bin/env python3
"""Run the ring ownership, staging and credit functions with pthread + UBSan.

Only host memory is touched. This does not test kernel lockdep, the real
scheduler worker, MMIO ordering, or hardware memory visibility.
"""
from pathlib import Path
import os
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / 'loonggpu/loonggpu_ring.c').read_text()
header = (root / 'include/loonggpu_ring.h').read_text()

def function(text, prefix, name):
    start = text.index(prefix + name + '(')
    return text[start:text.index('\n}', start) + 2]

functions = []
for prefix, name in [
    ('int ', 'loonggpu_ring_direct_enter'),
    ('void ', 'loonggpu_ring_direct_exit'),
    ('int ', 'loonggpu_ring_test_begin'),
    ('void ', 'loonggpu_ring_test_end'),
    ('struct dma_fence *', 'loonggpu_ring_credit_fence'),
    ('int ', 'loonggpu_ring_alloc'),
    ('void ', 'loonggpu_ring_insert_nop'),
    ('int ', 'loonggpu_ring_commit'),
    ('void ', 'loonggpu_ring_undo'),
]:
    functions.append(function(source, prefix, name))
inline = '\n'.join(function(header, 'static inline void ', name) for name in
                   ['loonggpu_ring_write', 'loonggpu_ring_write_multiple'])
with tempfile.TemporaryDirectory(prefix='loonggpu-ring-') as directory:
    path = Path(directory)
    (path / 'production.inc').write_text(inline + '\n' + '\n'.join(functions))
    exe = path / 'ring-test'
    subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu11', '-g', '-O1',
                    '-Wall', '-Wextra', '-Werror', '-pthread',
                    '-fsanitize=undefined', '-fno-omit-frame-pointer',
                    '-I', str(path), str(root / 'tests/ring-transaction.c'),
                    '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True, timeout=20)
