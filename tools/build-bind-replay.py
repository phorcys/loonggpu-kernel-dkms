#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Build fixed single/parallel GPUVA cases with the production XDMA encoder."""
import argparse
from pathlib import Path
import runpy

root = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--output', type=Path, required=True)
parser.add_argument('--suite', choices=('replay', 'parallel', 'async', 'capacity'), default='replay')
args = parser.parse_args()
build = runpy.run_path(str(root / 'tools/build-bpipe-smoke.py'))['build']
build(args.output, root / ('tools/loonggpu-bind-' + args.suite + '.c'),
      encoder=root / 'gpu/loonggpu_xdma.c')
