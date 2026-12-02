#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Build fixed BPIPE/XDMA lifecycle cases using both production encoders."""
import argparse
from pathlib import Path
import runpy

root = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--output', type=Path, required=True)
args = parser.parse_args()
build = runpy.run_path(str(root / 'tools/build-bpipe-smoke.py'))['build']
build(args.output, root / 'tools/loonggpu-transfer-lifecycle.c',
      extra_sources=(root / 'gpu/loonggpu_xdma.c',))
