#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Independent full-BO oracle for the three fixed BPIPE/XDMA lifecycle cases."""
import argparse
import json
from pathlib import Path
import struct


def xdma(source, destination, size):
    words = [0x800001, 0x101, 0x10000 + size // 8,
             source, 0, destination, 0, size, size, 3] + [0] * 6
    return struct.pack('<16I', *words)


def bpipe(source, destination):
    # Frozen vendor copy state for exactly 31x9, pitches 80/96, origins 3,2/5,3.
    words = [0] * 168
    values = {0: 0xa, 1: 0xa200001, 2: 0x60a02,
              4: 0x30005, 5: 0xb0023, 6: 0x18000, 7: 0x10000,
              8: 0x1000000, 9: 0x1000000, 10: source,
              12: 0x100040, 13: 0x500a02, 14: destination,
              16: 0x60a0000, 17: 0x100040, 18: 0x600001,
              22: 0x7c502270, 164: 3, 165: 0xf05}
    for index, value in values.items():
        words[index] = value
    return struct.pack('<168I', *words)


def check(path, expected):
    actual = path.read_bytes()
    count = sum(a != b for a, b in zip(actual, expected))
    if len(actual) != len(expected) or count:
        raise SystemExit(f'{path}: {count} differing bytes, '
                         f'length {len(actual)}/{len(expected)}')


def rectangle(destination, output, source, origin):
    for y in range(9):
        for x in range(31):
            src = origin + ((y + 2) * 80 + x + 3) * 4
            dst = output + ((y + 3) * 96 + x + 5) * 4
            destination[dst:dst + 4] = source[src:src + 4]


def verify(case, artifacts):
    for phase in range(2 if case == 'xdma-rebind' else 1):
        directory = artifacts / f'round-{phase}'
        source = bytearray([0xa5]) * 32768
        for y in range(16):
            for x in range(64):
                for channel in range(4):
                    source[256 + (y * 80 + x) * 4 + channel] = (
                        x * 13 + y * 29 + channel * 67 + phase * 41) % 256
        destination = bytearray([0x5a]) * 32768
        check(directory / 'destination-before.bin', destination)
        if case == 'bpipe-xdma':
            rectangle(destination, 512, source, 256)
            destination[16384:22528] = destination[512:6656]
            packets = [(0, bpipe(0x20000100, 0x20100200)),
                       (16384, xdma(0x20100200, 0x20104000, 6144))]
        else:
            size = 4096 if case == 'xdma-rebind' else 6144
            destination[512:512 + size] = source[256:256 + size]
            packets = [(0, xdma(0x20000100, 0x20100200, size))]
            if case == 'xdma-bpipe':
                rectangle(destination, 16384, destination, 512)
                packets.append((16384, bpipe(0x20100200, 0x20104000)))
        ib = bytearray([0xc3]) * 32768
        for offset, packet in packets:
            ib[offset:offset + len(packet)] = packet
        for name, data in [('source-before', source), ('source-actual', source),
                           ('destination-expected', destination),
                           ('destination-actual', destination),
                           ('ib-before', ib), ('ib-actual', ib)]:
            check(directory / f'{name}.bin', data)
        if case != 'xdma-rebind':
            check(directory / 'source-pending.bin', bytes([0x17]) * 32768)
        elif phase == 0:
            for name, data in [('source', source), ('destination', destination), ('ib', ib)]:
                check(artifacts / 'retired-after-rebind' / f'{name}-actual.bin', data)
    return dict(case=case, bytes_per_bo=32768, mismatches=0)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('case', choices=('xdma-rebind', 'bpipe-xdma', 'xdma-bpipe'))
    parser.add_argument('artifacts', type=Path)
    args = parser.parse_args()
    print(json.dumps(verify(args.case, args.artifacts)))
