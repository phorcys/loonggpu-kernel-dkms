#!/usr/bin/env python3
"""Execute the retirement decision the driver actually ships.

Three pure functions are extracted verbatim from loonggpu/loonggpu_ctx.c so the
case cannot drift from the driver: loonggpu_fence_evidence() (did the pipe
report the fence, or only the fallback timer?), loonggpu_fence_retired() (may
the memory be handed on, now that a later completion on the same ring proves
draining?) and loonggpu_retirement_evicted() for a sequence that aged out of the
bounded history.  The LOONGGPU_FENCE_* values come from the UAPI header.
"""
from pathlib import Path
import os
import re
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
ctx_source = (root / 'loonggpu/loonggpu_ctx.c').read_text()

# One contiguous block: the evidence enum, the two decisions, and the aged-out
# retelling of them.
start = ctx_source.index('enum loonggpu_fence_evidence {')
end = ctx_source.index('static void loonggpu_retirement_evicted(')
end = ctx_source.index('\n}', end) + 2

header = (root / 'include/loonggpu_drm.h').read_text()
flags = dict(re.findall(r'#define\s+LOONGGPU_FENCE_([A-Z_]+)\s+\(1u << (\d+)\)',
                        header))
required = {'RETIRED', 'ERROR', 'EPOCH_STALE', 'VRAM_LOST', 'HISTORY_EVICTED',
            'DEVICE_LOST'}
missing = required - set(flags)
if missing:
    raise SystemExit('UAPI is missing fence status flags: %s' % sorted(missing))

defines = ''.join('#define LOONGGPU_FENCE_%s (1u << %s)\n' % (name, bit)
                  for name, bit in sorted(flags.items()))
source = defines + '\n' + ctx_source[start:end] + '\n'

# The query must route through the tested logic; an inline copy would leave the
# tested and shipped decisions free to diverge.
for call in ('loonggpu_fence_evidence(', 'loonggpu_fence_retired(',
             'loonggpu_retirement_evicted(seq,'):
    if call not in ctx_source[start:]:
        raise SystemExit('retirement query does not call %s' % call)

with tempfile.TemporaryDirectory(prefix='loonggpu-retirement-') as directory:
    path = Path(directory)
    (path / 'production.inc').write_text(source)
    exe = path / 'retirement-test'
    subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu11', '-g', '-O1',
                    '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
                    '-fsanitize=undefined', '-I', str(path),
                    str(root / 'tests/retirement.c'), '-o', str(exe)],
                   check=True)
    subprocess.run([str(exe)], check=True, timeout=20)
