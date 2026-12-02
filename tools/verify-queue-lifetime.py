#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Independent complete BO and queued-job retirement oracle."""
import argparse
import json
from pathlib import Path
import re
import runpy

CASES = ('queue-close', 'queue-close-error', 'queue-destroy', 'queue-destroy-close')
base = runpy.run_path(str(Path(__file__).with_name('verify-bind-async.py')))


def verify_images(case, directory):
    for tag in ('before', 'pending', 'actual'):
        images = base['images']()
        if case == 'queue-destroy' and tag == 'actual':
            images[1] = images[0]
        for name, expected in zip(base['NAMES'], images):
            if (directory / f'{name}-{tag}.bin').read_bytes() != expected:
                raise ValueError(f'{case}: {name}-{tag} full BO mismatch')


def verify(case, directory):
    verify_images(case, directory)
    log = (directory / 'runner.log').read_text()
    assert f'PASS: {case} queue lifetime and full BO observation' in log
    for label in ('before teardown', 'after teardown before producer'):
        assert f'{label}: 1 fences pending 150 ms' in log
    expected = 1 if case == 'queue-destroy' else -19 if case == 'queue-destroy-close' else -3
    assert f'queued EXEC after producer: status={expected} expected={expected} poll=1' in log
    producers = re.findall(r'producer pid=\d+ action=([ge]) forced=(\d) error=(\d+)', log)
    assert producers == [('e' if case == 'queue-close-error' else 'g', '0', '0')]
    if case != 'queue-destroy':
        assert 'vmid ' not in (directory / 'pt-after-teardown.txt').read_text()
        assert re.search(r'file close returned in \d+ ms', log)
    if case.startswith('queue-destroy'):
        assert re.search(r'queue destroy returned in \d+ ms', log)
    assert 'vmid ' not in (directory / 'pt-after-close.txt').read_text()
    assert 'all seven client VMIDs available' in log
    return dict(case=case, full_bo_snapshots=15, bytes_per_bo=65536, mismatches=0)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('case', choices=CASES)
    parser.add_argument('directory', type=Path)
    args = parser.parse_args()
    print(json.dumps(verify(args.case, args.directory)))
