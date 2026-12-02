#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Independently check saved fixed BPIPE client results, without DRM or an encoder."""
import argparse
from fractions import Fraction
import json
from pathlib import Path

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('case', choices=('copy', 'fill', 'scale2'))
parser.add_argument('artifacts', type=Path)
parser.add_argument('--pattern', type=int, choices=(0, 1), default=0,
                    help='copy source phase for the fixed same-VM rebind case')
args = parser.parse_args()
if args.pattern and args.case != 'copy':
    parser.error('alternate source pattern is only defined for copy')


def read(name, size=32768):
    data = (args.artifacts / name).read_bytes()
    if len(data) != size:
        raise SystemExit(f'{name}: expected {size} bytes, got {len(data)}')
    return data


def check(name, actual, expected):
    mismatches = sum(a != b for a, b in zip(actual, expected))
    if len(actual) != len(expected) or mismatches:
        raise SystemExit(f'{name}: {mismatches} differing bytes; lengths '
                         f'{len(actual)}/{len(expected)}')


source = read('source-before.bin')
input_expected = bytearray([0xa5]) * 32768
width, height, pitch = (4, 4, 8) if args.case == 'scale2' else (64, 16, 80)
for y in range(height):
    for x in range(width):
        for channel in range(4):
            value = (((x * 3 + y * 5 + channel * 7) % 16) * 16
                     if args.case == 'scale2' else
                     (x * 13 + y * 29 + channel * 67 + args.pattern * 41) & 255)
            input_expected[256 + (y * pitch + x) * 4 + channel] = value
check('source input contract', source, input_expected)
destination = read('destination-before.bin')
check('destination input contract', destination, bytes([0x5a]) * 32768)
expected = bytearray(destination)

if args.case == 'scale2':
    for y in range(8):
        for x in range(8):
            sx, sy = Fraction(x, 2), Fraction(y, 2)
            x0, y0 = int(sx), int(sy)
            x1, y1 = min(x0 + 1, 3), min(y0 + 1, 3)
            fx, fy = sx - x0, sy - y0
            for channel in range(4):
                def sample(ix, iy):
                    return source[256 + (iy * 8 + ix) * 4 + channel]

                top = sample(x0, y0) * (1 - fx) + sample(x1, y0) * fx
                bottom = sample(x0, y1) * (1 - fx) + sample(x1, y1) * fx
                value = top * (1 - fy) + bottom * fy
                if value.denominator != 1:
                    raise SystemExit('case requires an unestablished rounding rule')
                expected[512 + (y * 96 + x) * 4 + channel] = int(value)
else:
    for y in range(9):
        for x in range(31):
            start = 256 + ((y + 2) * 80 + x + 3) * 4
            pixel = ((0xddbb7733).to_bytes(4, 'little') if args.case == 'fill'
                     else source[start:start + 4])
            start = 512 + ((y + 3) * 96 + x + 5) * 4
            expected[start:start + 4] = pixel

check('recorded expectation', read('destination-expected.bin'), expected)
check('actual destination', read('destination-actual.bin'), expected)
check('source immutability', read('source-actual.bin'), source)
check('IB immutability', read('ib-actual.bin'),
      read('ib.bin', 672) + bytes([0xc3]) * (32768 - 672))
print(json.dumps(dict(case=args.case, bytes_per_bo=32768,
                     mismatches=dict(source=0, destination=0, IB=0))))
