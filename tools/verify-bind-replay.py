#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Independent full-buffer oracle for the fixed logical batch / XDMA cases."""
import argparse
import json
from pathlib import Path
import struct


def verify(case, directory):
    assert case in ('split', 'conflict', 'remap', 'directories', 'ib-offset', 'ib-pages', 'pending-replace',
                    'pending-conflict', 'pending-noop', 'pending-error')
    size, page = 65536, 16384
    source = bytes((i * 13 + (i >> 8) * 7 + (i // page) * 19 + 29) % 256
                   for i in range(size))
    alternate = bytes((i * 3 + (i >> 7) * 11 + (i // page) * 41 + 137) % 256
                      for i in range(size))
    # LG2xx STSCFG/SBMT one-row 8192-element copy; no new packet form.
    src, dst = 0x20000000, 0x20100000
    if case == 'directories':
        src, dst = (5 << 36) + (13 << 25) - page, 6 << 36
    words = [0x800001, 0x101, 0x12000, src & 0xffffffff, src >> 32,
             dst & 0xffffffff, dst >> 32,
             size, size, 3] + [0] * 6
    packet = struct.pack('<16I', *words)
    ib = bytearray([0xc3]) * size
    if case == 'ib-offset':
        ib[page:page + 64] = packet
    elif case == 'ib-pages':
        def half_copy(offset):
            return struct.pack('<16I', 0x800001, 0x101, 0x11000,
                               src + offset, 0, dst + offset, 0,
                               size // 2, size // 2, 3, *([0] * 6))
        ib[page:page + 64] = half_copy(0)
        alternate = alternate[:2 * page] + half_copy(size // 2) + alternate[2 * page + 64:]
    else:
        ib[:64] = packet
    ib = bytes(ib)
    expected = source
    if case in ('split', 'directories'):
        expected = source[:page] + alternate[:2 * page] + source[3 * page:]
    if case == 'remap':
        expected = alternate[:page] + source[page:3 * page] + alternate[3 * page:]
    if case in ('pending-replace', 'pending-error'):
        expected = bytes([0x5a]) * size
    values = dict(source=source, alternate=alternate, ib=ib)
    files = {'destination-before.bin': bytes([0x5a]) * size,
             'destination-expected.bin': expected, 'destination-actual.bin': expected}
    for name, value in values.items():
        for suffix in ('before', 'actual'):
            files[f'{name}-{suffix}.bin'] = value
    if case.startswith('pending-'):
        files['destination-pending.bin'] = bytes([0x5a]) * size
        for name, value in values.items():
            files[f'{name}-pending.bin'] = value
    for name, expected in files.items():
        actual = (directory / name).read_bytes()
        if actual != expected:
            raise ValueError(f'{name}: does not match independent {case} oracle')
    return dict(case=case, bytes_per_bo=size, full_bos=4, mismatches=0)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('case', choices=('split', 'conflict', 'remap', 'directories', 'ib-offset', 'ib-pages', 'pending-replace',
                    'pending-conflict', 'pending-noop', 'pending-error'))
    parser.add_argument('artifacts', type=Path)
    args = parser.parse_args()
    print(json.dumps(verify(args.case, args.artifacts)))
