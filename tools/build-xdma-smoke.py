#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Build the sealed XDMA client runner with the production encoder."""
import argparse
from pathlib import Path
import runpy

root = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--output', type=Path, required=True)
parser.add_argument('--suite', choices=('smoke', 'boundary', 'import'), default='smoke')
args = parser.parse_args()
build = runpy.run_path(str(root / 'tools/build-bpipe-smoke.py'))['build']
build(args.output, root / f'tools/loonggpu-xdma-{args.suite}.c',
      root / 'gpu/loonggpu_xdma.c')
