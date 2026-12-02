#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Independent full-BO and packet check for the sealed 4KiB XDMA cases."""
import argparse
import json
from pathlib import Path
import struct

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('case', choices=('copy', 'fill'))
parser.add_argument('artifacts', type=Path)
args = parser.parse_args()


def check(name, expected):
    actual = (args.artifacts / name).read_bytes()
    mismatches = sum(a != b for a, b in zip(actual, expected))
    if len(actual) != len(expected) or mismatches:
        raise SystemExit(f'{name}: {mismatches} differing bytes, '
                         f'length {len(actual)}/{len(expected)}')


source = bytearray([0xa5]) * 32768
source[256:4352] = bytes((i * 13 + (i >> 5) * 7 + 29) % 256 for i in range(4096))
check('source-before.bin', source)
check('source-actual.bin', source)
destination = bytearray([0x5a]) * 32768
check('destination-before.bin', destination)
fill = args.case == 'fill'
destination[512:4608] = (bytes.fromhex('d4c3b2a1') * 1024 if fill else source[256:4352])
check('destination-expected.bin', destination)
check('destination-actual.bin', destination)
# Exact vendor LG2xx one-row state, independent of the C encoder.
words = [0x800001, 0x700 if fill else 0x101, 0x10400 if fill else 0x10200,
         0xa1b2c3d4 if fill else 0x20000100, 0, 0x20100200, 0,
         0 if fill else 4096, 4096, 3] + [0] * 6
packet = struct.pack('<16I', *words)
check('ib.bin', packet)
check('ib-actual.bin', packet + bytes([0xc3]) * (32768 - 64))
print(json.dumps(dict(case=args.case, bytes_per_bo=32768, mismatches=0)))
