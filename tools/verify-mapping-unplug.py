#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Independently compare complete pre-unplug patterns and revoked zero mappings."""
import argparse
import json
from pathlib import Path

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('directory', type=Path)
args = parser.parse_args()
sizes = (16384, 32768, 262144) * 2
for index, size in enumerate(sizes):
    before = (args.directory / f'before-{index}.bin').read_bytes()
    revoked = (args.directory / f'revoked-{index}.bin').read_bytes()
    expected = bytes(1 + (7 * i + 3 * (i // 4096) + 17 * index) % 251
                     for i in range(size))
    assert before == expected, f'pre-unplug pattern differs: {index}'
    assert len(revoked) == size and not any(revoked), f'revoked mapping differs: {index}'
print(json.dumps(dict(mappings=len(sizes), bytes_per_phase=sum(sizes),
                      snapshots=2 * len(sizes), mismatches=0)))
