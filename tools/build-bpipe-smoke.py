#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Build the sealed BPIPE runner with the actual gpu/ encoder, without a GPU."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
def build(output, source=None, encoder=None, extra_sources=()):
    source = source or root / 'tools/loonggpu-bpipe-smoke.c'
    encoder = encoder or root / 'gpu/loonggpu_bpipe.c'
    with tempfile.TemporaryDirectory(prefix='bpipe-smoke-build-') as directory:
        shim = Path(directory)
        (shim / 'linux').mkdir()
        (shim / 'linux/types.h').write_text('''#include_next <linux/types.h>
#include <stdint.h>
#include <stdbool.h>
typedef uint32_t u32;
typedef uint64_t u64;
''')
        (shim / 'linux/string.h').write_text('#include <string.h>\n')
        (shim / 'linux/math64.h').write_text('''#include <stdint.h>
static inline uint64_t div_u64(uint64_t a, uint32_t b) { return a / b; }
''')
        subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu11', '-O2', '-g',
                    '-Wall', '-Wextra', '-Werror', '-I' + str(shim),
                    '-I' + str(root / 'gpu'), '-I' + str(root / 'include'),
                    '-I' + str(root / 'include/uapi'),
                    '-I/usr/include/libdrm', str(source),
                    str(encoder), *(str(p) for p in extra_sources), '-o', str(output)],
                   check=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--suite', choices=('smoke', 'lifecycle'), default='smoke')
    args = parser.parse_args()
    build(args.output, root / ('tools/loonggpu-bpipe-' + args.suite + '.c'))
