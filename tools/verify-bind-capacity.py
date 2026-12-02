#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Full BO and VMID ownership oracle for the fixed eight-client case."""
import argparse
from functools import lru_cache
import json
from pathlib import Path
import re
import runpy

base = runpy.run_path(str(Path(__file__).with_name('verify-bind-async.py')))
NAMES = base['NAMES']


@lru_cache(maxsize=1)
def expected_snapshots():
    result = {}
    for slot in range(8):
        initial = base['images']()
        initial[0] = bytes(b ^ (slot * 17) for b in initial[0])
        result[(slot, 'before')] = initial
        done = initial.copy()
        done[1] = done[0]
        if slot:
            result[(slot, 'first')] = done
        if slot in range(1, 7):
            result[(slot, 'after-reuse')] = done
        if not slot:
            result[(slot, 'held')] = initial
            result[(slot, 'after-reuse')] = initial
            result[(slot, 'actual')] = done
        if slot == 7:
            reused = base['images']()
            reused[0] = bytes(b ^ (15 * 17) for b in reused[0])
            reused[1] = reused[0]
            result[(slot, 'reused')] = reused
    return result


def verify_images(directory):
    for (slot, stage), images in expected_snapshots().items():
        for name, expected in zip(NAMES, images):
            path = directory / f'{name}-client{slot}-{stage}.bin'
            if path.read_bytes() != expected:
                raise ValueError(f'wrong BO contents: {path.name}')


def read_pt(path, count):
    text = path.read_text()
    blocks = re.split(r'(?m)^vmid ', text)[1:]
    assert len(blocks) == count
    owners = {}
    resident = set()
    for block in blocks:
        identity = re.match(r'(\d+) vm (\d+) pd (0x[0-9a-f]+)', block)
        assert identity and 'identity 0 banned 0' in block
        vmid = int(identity[1])
        assert 0 <= vmid <= 7
        if vmid:
            assert vmid not in resident
            resident.add(vmid)
        assert 'pins 3 pt_leaves 1 freed 0' in block
        assert 'mapping_seq 1 installed_seq 1' in block
        assert 'MISMATCH' not in block and 'CHECK FAILED' not in block
        ranges = re.findall(r'range (0x[0-9a-f]+)\+0x10000 pages 4 checked 4 mismatches 0  ok', block)
        assert ranges == ['0x20000000', '0x20100000', '0x20200000']
        assert identity[3] not in owners
        owners[identity[3]] = vmid
    return owners


def verify(directory):
    verify_images(directory)
    log = (directory / 'runner.log').read_text()
    release = log.index('independent clients and reuse complete before producer release')
    producer = re.findall(r'producer pid=\d+ action=g forced=0 error=0', log)
    assert len(producer) == 1 and log.index(producer[0]) > release
    for slot in range(8):
        assert log.count(f'client slot={slot} epoch=0 mapped') == 1
    assert log.count('client slot=7 epoch=1 mapped') == 1
    for slot in range(1, 8):
        assert log.index(f'client slot={slot} stage=first completed') < release
    retired = log.index('client slot=7 retired while slot=0 pending')
    recreated = log.index('client slot=7 epoch=1 mapped')
    copied = log.index('client slot=7 stage=reused completed')
    assert retired < recreated < copied < release
    for slot in range(1, 7):
        assert recreated < log.index(f'client slot={slot} stage=after-reuse completed') < release
    for stage in ('before peers', 'after peers', 'after reuse'):
        assert log.index(f'held client {stage}: 1 fences pending 150 ms') < release
    assert log.index('held client final copy: status=1 expected=1 poll=1') > release
    assert 'seven logical VMs created and destroyed' in log
    assert 'PASS: eight mapped VMs; independent progress and live VMID reuse' in log
    full = read_pt(directory / 'pt-full.txt', 8)
    survivors = read_pt(directory / 'pt-survivors.txt', 7)
    reused = read_pt(directory / 'pt-reused.txt', 8)
    assert all(slot == 0 for slot in full.values())
    assert set(survivors) < set(full) and set(survivors) < set(reused)
    assert any(survivors.values())
    assert 'vmid ' not in (directory / 'pt-empty.txt').read_text()
    return dict(full_bo_snapshots=len(expected_snapshots()) * len(NAMES),
                bytes_per_bo=65536, mismatches=0, live_clients=8)


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('case', choices=['live-capacity'])
    p.add_argument('directory', type=Path)
    a = p.parse_args()
    print(json.dumps(verify(a.directory)))
