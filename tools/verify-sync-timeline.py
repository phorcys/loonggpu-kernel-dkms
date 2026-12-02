#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Full byte oracle and native timeline protocol checks; no visual comparison."""
import argparse
import json
from pathlib import Path
import runpy
import re

CASES=('timeline-admission','timeline-copy','timeline-late-error','timeline-exec-error','timeline-sync-copy')
root=Path(__file__).resolve().parent
base=runpy.run_path(str(root/'verify-bind-async.py'))


def verify(case,directory):
    expected=base['images']()
    stages=['before','actual'] if case in ('timeline-admission','timeline-sync-copy') else ['before','pending','actual']
    if case=='timeline-copy': stages.insert(2,'after-first')
    for tag in stages:
        images=expected.copy()
        if case in ('timeline-copy','timeline-sync-copy') and tag=='actual': images[1]=images[0]
        for name,data in zip(base['NAMES'],images):
            if (directory/f'{name}-{tag}.bin').read_bytes()!=data:
                raise ValueError(f'{case}: {name}-{tag} full BO mismatch')
    log=(directory/'runner.log').read_text()
    assert f'PASS: {case} native points, full BO oracle and retirement' in log
    assert 'all seven client VMIDs available' in log
    if case=='timeline-admission':
        rows=re.findall(r'admission engine=(\d) scenario=(\d+) ret=(-?\d+) errno=(\d+) expected=(\d+)',log)
        assert [(int(a),int(b)) for a,b,*_ in rows]==[(e,s) for e in range(2) for s in range(10)]
        assert all(c=='-1' and d==e for _,_,c,d,e in rows)
        assert log.count('query submitted=1 point=4294967303 expected=4294967303')==20
    elif case=='timeline-sync-copy':
        assert 'synchronous native MAP: status=1 expected=1 poll=1' in log
        assert 'synchronous-path native EXEC: status=1 expected=1 poll=1' in log
        assert 'synchronous native UNMAP: status=1 expected=1 poll=1' in log
        assert 'timeline completion after VM destroy: status=1 expected=1 poll=1' in log
        assert 'query submitted=0 point=4294967306 expected=4294967306' in log
    else:
        assert 'fences pending 150 ms' in log
        if case != 'timeline-exec-error':
            pending = 'native MAP and dependent EXEC: 4 fences pending 150 ms'
            assert pending in log
            # Both ioctls must have returned while the producer was pending;
            # old artifacts which released it before MAP are not acceptance.
            assert log.index('native bind unmap=0 returned') < log.index(pending)
            assert log.index('native exec copy=1 returned') < log.index(pending)
            assert log.index(pending) < log.index('producer pid=')
        producers=re.findall(r'producer pid=\d+ action=([ge]) forced=(\d) error=(\d+)',log)
        assert producers==([('g','0','0'),('g','0','0')] if case=='timeline-copy' else [('e','0','0')])
        expected_status=1 if case=='timeline-copy' else -2
        if case != 'timeline-exec-error':
            assert f'native mapping binary output: status={expected_status} expected={expected_status} poll=1' in log
        assert f'binary EXEC output: status={expected_status} expected={expected_status} poll=1' in log
        assert f'completion after VM destroy: status={expected_status} expected={expected_status} poll=1' in log
        if case=='timeline-copy':
            assert 'independent earlier-point consumer: status=1 expected=1 poll=1' in log
            assert 'query submitted=0 point=4294967306 expected=4294967306' in log
    assert 'vmid ' not in (directory/'pt-after-close.txt').read_text()
    for tag in ('before','actual'):
        assert 'MISMATCH' not in (directory/f'pt-{tag}.txt').read_text()
    return dict(case=case,full_bo_snapshots=5*len(stages),bytes_per_bo=65536,mismatches=0)


if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__);p.add_argument('case',choices=CASES);p.add_argument('directory',type=Path)
    args=p.parse_args();print(json.dumps(verify(args.case,args.directory)))
