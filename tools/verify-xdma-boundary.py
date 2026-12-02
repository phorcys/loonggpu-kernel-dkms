#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Independent oracle for the sealed LG200 XDMA page/row boundary suite."""
import argparse
import json
from pathlib import Path
import struct

BO_SIZE = 1048576
CASES = {}
for operation, unit in (('copy', 8), ('fill', 4)):
    for shape, count, source, destination in (
        ('unit', 1, 256, 512),
        ('page-end', 1, 16384 - unit, 32768 - unit),
        ('page-cross', 3, 16384 - unit, 32768 - unit),
        ('page', 16384 // unit, 256, 512),
        ('row-minus1', 65534, 256, 512),
        ('row', 65535, 256, 512),
        ('row-plus1', 65536, 256, 512),
        ('row-plus2', 65537, 256, 512),
    ):
        value = 0 if shape == 'unit' else 0xffffffff if shape == 'page-end' else 0xa1b2c3d4
        CASES[f'{operation}-{shape}'] = (operation == 'fill', count * unit,
                                        source, destination, value)
CASES['fill-two-rows-plus1'] = (True, 131071 * 4, 256, 512, 0xa1b2c3d4)


def check(path, expected):
    actual = path.read_bytes()
    count = sum(a != b for a, b in zip(actual, expected))
    if count or len(actual) != len(expected):
        raise SystemExit(f'{path}: {count} differing bytes; '
                         f'length {len(actual)}/{len(expected)}')


def verify(case, artifacts):
    fill, size, src_offset, dst_offset, value = CASES[case]
    source = bytearray([0xa5]) * BO_SIZE
    source[src_offset:src_offset + size] = bytes(
        (i * 13 + (i // 32) * 7 + (i // 16384) * 31 + 29) % 256
        for i in range(size))
    destination = bytearray([0x5a]) * BO_SIZE
    check(artifacts / 'destination-before.bin', destination)
    destination[dst_offset:dst_offset + size] = (
        struct.pack('<I', value) * (size // 4) if fill else source[src_offset:src_offset + size])
    unit = 4 if fill else 8
    packet = bytearray()
    for offset in range(0, size, 65535 * unit):
        length = min(size - offset, 65535 * unit)
        words = [0x800001, 0x700 if fill else 0x101, 0x10000 + length // unit,
                 value if fill else 0x20000000 + src_offset + offset, 0,
                 0x20100000 + dst_offset + offset, 0, 0 if fill else length,
                 length, 3] + [0] * 6
        packet.extend(struct.pack('<16I', *words))
    for name, data in [('source-before', source), ('source-actual', source),
                       ('destination-expected', destination), ('destination-actual', destination),
                       ('ib', packet), ('ib-actual', packet + bytes([0xc3]) * (BO_SIZE - len(packet)))]:
        check(artifacts / f'{name}.bin', data)
    return dict(case=case, transfer_bytes=size, packets=len(packet) // 64,
                bytes_per_bo=BO_SIZE, mismatches=0)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('case', choices=CASES)
    parser.add_argument('artifacts', type=Path)
    args = parser.parse_args()
    print(json.dumps(verify(args.case, args.artifacts)))
