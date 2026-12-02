#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Independent oracle for fixed foreign-buffer XDMA transfers and GPU mirrors."""
import argparse
import json
from pathlib import Path
import struct

CASES = ('import-copy', 'import-fill', 'close-copy', 'close-fill')
SIZE = 32768


def check(path, expected):
    actual = path.read_bytes()
    count = sum(a != b for a, b in zip(actual, expected))
    if count or len(actual) != len(expected):
        raise SystemExit(f'{path}: {count} differing bytes; length {len(actual)}/{len(expected)}')


def packet(source, destination, size, fill=False):
    words = [0x800001, 0x700 if fill else 0x101, 0x10000 + size // (4 if fill else 8),
             0xa1b2c3d4 if fill else source, 0, destination, 0,
             0 if fill else size, size, 3] + [0] * 6
    return struct.pack('<16I', *words)


def verify(case, directory):
    fill = case.endswith('fill')
    source = bytearray([0xa5]) * SIZE
    source[256:4352] = bytes((i * 13 + (i // 32) * 7 + 29) % 256 for i in range(4096))
    ib = (packet(0x20000100, 0x20100200, 4096, fill)
          + packet(0x20000000, 0x20300000, SIZE)
          + packet(0x20200000, 0x20400000, SIZE)
          + bytes([0xc3]) * (SIZE - 192))
    destination = bytearray([0x5a]) * SIZE
    for name in ('destination', 'source-mirror', 'ib-mirror'):
        check(directory / f'{name}-before.bin', destination)
        check(directory / f'{name}-pending.bin', destination)
    destination[512:4608] = bytes.fromhex('d4c3b2a1') * 1024 if fill else source[256:4352]
    for name, data in [('source-before', source), ('source-actual', source),
                       ('destination-expected', destination), ('destination-actual', destination),
                       ('ib-before', ib), ('ib-actual', ib),
                       ('source-mirror-actual', source), ('ib-mirror-actual', ib)]:
        check(directory / f'{name}.bin', data)
    return dict(case=case, bytes_per_bo=SIZE, buffers=5, mismatches=0,
                subject_observation='GPU mirrors' if case.startswith('close-') else 'direct and GPU mirrors')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('case', choices=CASES)
    parser.add_argument('artifacts', type=Path)
    args = parser.parse_args()
    print(json.dumps(verify(args.case, args.artifacts)))
