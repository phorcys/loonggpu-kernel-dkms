#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Independent byte/lifetime oracle for fixed shared-file and PRIME VM tests."""
import argparse
import json
from pathlib import Path
import re
import struct

CASES = {'parallel-1': 1, 'parallel-4': 4, 'parallel-16': 16}
CASES.update({'prime-1': 1, 'prime-4': 4, 'prime-16': 16})


def worker_rounds(case, worker):
    return CASES[case] + int(case.startswith('prime-') and worker == 1)


def images():
    a = bytes((13*i + 7*(i//256) + 19*(i//16384) + 29) % 256 for i in range(65536))
    b = bytes((3*i + 11*(i//128) + 41*(i//16384) + 137) % 256 for i in range(65536))
    words = [0x800001, 0x101, 0x12000, 0x20000000, 0, 0x20100000, 0,
             65536, 65536, 3] + [0]*6
    return [a, b, struct.pack('<16I', *words) + bytes([0xc3])*(65536-64)]


def verify_images(case, directory):
    expected = images()
    checked = 0
    for worker in range(2):
        for rnd in range(worker_rounds(case, worker)):
            src = worker ^ (rnd % 2)
            old = 3 + 2*worker
            for slot, data in zip([0, 1, 2, old, old+1], expected + [expected[src], expected[src^1]]):
                path = directory / f'worker{worker}/round-{rnd:02d}-bo{slot}.bin'
                if path.read_bytes() != data:
                    raise ValueError(f'full BO mismatch: {path}')
                checked += 1
    return checked


def verify(case, directory):
    checked = verify_images(case, directory)
    intervals, pids = [], []
    phases = [('bind', 0), ('exec', 0), ('bind', 1), ('exec', 1), ('bind', 2)]
    logs = []
    for worker in range(2):
        log = (directory / f'worker{worker}.log').read_text()
        logs.append(log)
        rounds = worker_rounds(case, worker)
        pid = re.findall(rf'^worker={worker} pid=(\d+)$', log, re.M)
        assert len(pid) == 1
        pids.append(int(pid[0]))
        assert log.count('PASS: worker completed all rounds and explicit teardown') == 1
        assert 'FAIL:' not in log
        events = re.findall(r'^(begin|end) (bind|exec) worker=(\d+) round=(\d+) stage=(\d+) ns=(\d+)$', log, re.M)
        expect = [(edge, kind, str(worker), str(rnd), str(stage))
                  for rnd in range(rounds) for kind, stage in phases for edge in ('begin', 'end')]
        assert [e[:5] for e in events] == expect
        times = [int(e[5]) for e in events]
        assert all(a <= b for a, b in zip(times, times[1:]))
        intervals.append(list(zip(times[::2], times[1::2])))
        fences = re.findall(r'^fence worker=(\d+) round=(\d+) phase=(\d+) success$', log, re.M)
        assert fences == [(str(worker), str(rnd), str(phase))
                          for rnd in range(rounds) for phase in range(5)]
        assert log.count('fence parallel phase status=1 revents=0x1') == rounds*5
        complete = re.findall(r'^round=(\d+) complete ns=\d+$', log, re.M)
        assert complete == list(map(str, range(rounds)))
    assert pids[0] != pids[1]
    parent = (directory / 'runner.log').read_text()
    for worker, pid in enumerate(pids):
        assert f'child worker={worker} pid={pid}\n' in parent
    assert 'PASS: two processes, independent VMs, shared inputs, all seven VMIDs reclaimed' in parent
    independent = case.startswith('prime-')
    if independent:
        assert parent.count('exporter sync namespace control=success\n') == 1
        def one_time(pattern, log):
            matches = re.findall(pattern, log, re.M)
            assert len(matches) == 1, pattern
            return int(matches[0])

        released = one_time(r'^exporter released mappings=7 handles=7 dma_buf_fds=7 ns=(\d+)$', parent)
        for worker, log in enumerate(logs):
            assert log.count(f'namespace worker={worker} original_sync_rejected=EINVAL\n') == 1
            imported = one_time(rf'^imported worker={worker} buffers=5 dma_buf_fds_closed=7 ns=(\d+)$', log)
            assert imported <= released <= intervals[worker][0][0]
        mapped = one_time(rf'^survivor mapped worker=1 round={CASES[case]} ns=(\d+)$', logs[1])
        teardown = one_time(r'^peer teardown worker=0 ns=(\d+)$', logs[0])
        exited = one_time(r'^peer exited worker=0 ns=(\d+)$', parent)
        assert logs[1].count('fence survivor map status=1 revents=0x1') == 1
        last = intervals[1][CASES[case]*5:]
        assert last[0][1] <= mapped <= teardown <= exited <= last[1][0]
    overlaps = sum(max(a, c) < min(b, d) for a, b in intervals[0] for c, d in intervals[1])
    return dict(case=case, full_bo_snapshots=checked, bytes_per_bo=65536, mismatches=0,
                worker_pids=pids, overlapping_ioctl_intervals=overlaps,
                independent_drm_files=independent,
                survivor_round_after_peer_exit=independent,
                scope=('same-device PRIME; exporter and peer exit; ' if independent else 'shared DRM file; ') +
                      'independent processes and VMs; overlap does not prove ww retry')


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('case', choices=CASES)
    p.add_argument('directory', type=Path)
    args = p.parse_args()
    print(json.dumps(verify(args.case, args.directory)))
