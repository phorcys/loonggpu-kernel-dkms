#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Independent full-BO oracle; close has pre-close snapshots only."""
import argparse
import json
import re
from pathlib import Path
import struct

CASES = ('pending-map', 'ordered-replace', 'queued-unmap-map', 'late-bind-error',
         'close-bind', 'reclaim-pipeline')
NAMES = ('source', 'old-destination', 'ib', 'alternate', 'new-destination')


def images():
    size, page = 65536, 16384
    source = bytes((i * 13 + (i >> 8) * 7 + (i // page) * 19 + 29) % 256 for i in range(size))
    alternate = bytes((i * 3 + (i >> 7) * 11 + (i // page) * 41 + 137) % 256 for i in range(size))
    # Exact known LG200 16DW, one-row 8192-element XDMA copy, not inferred packets.
    words = [0x800001, 0x101, 0x12000, 0x20000000, 0, 0x20100000, 0,
             size, size, 3] + [0] * 6
    ib = struct.pack('<16I', *words) + bytes([0xc3]) * (size - 64)
    return [source, bytes([0x5a]) * size, ib, alternate, bytes([0x6b]) * size]


def expected_stages(case):
    assert case in CASES
    start = images()
    stages = {'before': start, 'pending': start}
    if case in ('ordered-replace', 'queued-unmap-map', 'reclaim-pipeline'):
        first = start.copy()
        first[1] = first[0]
        stages['after-first'] = first
    if case != 'close-bind':
        end = start.copy()
        if case in ('pending-map', 'ordered-replace', 'queued-unmap-map', 'reclaim-pipeline'):
            end[1] = end[0]
        if case in ('ordered-replace', 'queued-unmap-map'):
            end[4] = end[3]
        stages['actual'] = end
        if case == 'reclaim-pipeline':
            stages['recreated'] = end
    return stages


def verify_progress(case, directory):
    if case == 'close-bind':
        log = (directory / 'runner.log').read_text()
        elapsed = re.search(r'DRM close returned in (\d+) ms', log)
        cancelled_exec = re.search(r'cancelled EXEC: status=(-?\d+).* poll=(\d+)', log)
        cancelled_bind = re.search(r'cancelled VM_BIND: status=(-?\d+).* poll=(\d+)', log)
        assert elapsed and int(elapsed[1]) < 1000
        assert cancelled_exec and int(cancelled_exec[1]) in (-3, -125) and cancelled_exec[2] == '1'
        assert cancelled_bind and cancelled_bind[1] == '-125' and cancelled_bind[2] == '1'
        before = re.search(r'closed EXEC before producer release: status=(-?\d+)', log)
        producer = re.search(r'producer pid=\d+ action=g forced=0 error=0', log)
        marker = 'closed input still pending; releasing producer'
        assert before and int(before[1]) in (0, -3, -125) and producer
        assert log.index('cancelled VM_BIND:') < log.index(marker) < producer.start() < log.index('cancelled EXEC:')
        assert 'seven logical VMs created and destroyed after cancellation' in log
        assert 'PASS: close-bind' in log
        return
    if case not in ('ordered-replace', 'queued-unmap-map', 'reclaim-pipeline'):
        return
    log = (directory / 'runner.log').read_text()
    producers = re.findall(r'producer pid=(\d+) action=g forced=0 error=0', log)
    assert len(producers) == 2 and producers[0] != producers[1]
    marker = 'intermediate observation complete; releasing second producer'
    assert log.count(marker) == 1
    assert log.index('producer pid=' + producers[0]) < log.index(marker)
    assert log.index(marker) < log.index('producer pid=' + producers[1])
    assert 'old EXEC: status=1 expected=1 poll=1' in log
    pending = ('new view still gated: 2' if case == 'ordered-replace' else
               'middle EXEC and later view gated: ' + ('3' if case == 'queued-unmap-map' else '2'))
    assert pending + ' fences pending 150 ms' in log
    if case != 'ordered-replace':
        assert 'first mapping update: status=1 expected=1 poll=1' in log
    if case == 'reclaim-pipeline':
        # These observations are gated, not samples of an assumed scheduling window.
        expected = {'pending': (3, 1, 1, 0), 'after-first': (3, 2, 1, 0),
                    'actual': (3, 3, 0, 1), 'recreated': (4, 4, 1, 1)}
        for stage, want in expected.items():
            pt = (directory / f'pt-{stage}.txt').read_text()
            assert len(re.findall(r'^vmid ', pt, re.M)) == 1
            assert 'identity 0 banned 0' in pt
            seq = re.search(r'mapping_seq (\d+) installed_seq (\d+)', pt)
            leaf = re.search(r'pt_leaves (\d+) freed (\d+)', pt)
            assert seq and leaf
            assert tuple(map(int, seq.groups() + leaf.groups())) == want
            assert 'MISMATCH' not in pt and 'CHECK FAILED' not in pt
            if stage == 'recreated':
                ranges = re.findall(r'range 0x([0-9a-f]+)\+0x10000 pages 4 checked 4 mismatches 0  ok', pt)
                assert ranges == ['20000000', '20100000', '20200000']
        assert 'copy through recreated leaf: status=1 expected=1 poll=1' in log


def verify(case, directory):
    verify_progress(case, directory)
    stages = expected_stages(case)
    for stage, expected in stages.items():
        for name, data in zip(NAMES, expected):
            filename = f'{name}-{stage}.bin'
            if (directory / filename).read_bytes() != data:
                raise ValueError(f'{case}/{filename}: independent full-BO mismatch')
    return dict(case=case, full_bos=5, bytes_per_bo=65536,
                stages=list(stages), hardware_readback=case != 'close-bind', mismatches=0)


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('case', choices=CASES)
    p.add_argument('artifacts', type=Path)
    args = p.parse_args()
    print(json.dumps(verify(args.case, args.artifacts)))
