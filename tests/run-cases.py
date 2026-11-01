#!/usr/bin/env python3
"""Run the host-side contract cases for the driver.

Every case is a small program that links against the real driver sources: the
script named verify-<case>.py extracts the functions under test out of the
kernel tree, builds them against tests/<case>.c with a few shims, and drives
them.  Nothing here needs a GPU, a DRM node or a loaded module.

  python3 tests/run-cases.py --list
  python3 tests/run-cases.py --case pt-tickets
  python3 tests/run-cases.py --all
"""
from __future__ import annotations

import argparse
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent


def cases() -> dict[str, Path]:
    found = {}
    for script in sorted(HERE.glob("verify-*.py")):
        found[script.name[len("verify-"):-len(".py")]] = script
    return found


def run(name: str, script: Path) -> bool:
    proc = subprocess.run([sys.executable, str(script)], cwd=ROOT,
                          capture_output=True, text=True)
    output = (proc.stdout + proc.stderr).strip()
    print(f"{'PASS' if proc.returncode == 0 else 'FAIL'}: {name}")
    if output and (proc.returncode != 0 or "-v" in sys.argv):
        for line in output.splitlines():
            print(f"    {line}")
    return proc.returncode == 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--list", action="store_true", help="list the cases")
    parser.add_argument("--case", metavar="NAME", help="run one case")
    parser.add_argument("--all", action="store_true", help="run every case")
    parser.add_argument("-v", "--verbose", action="store_true",
                        help="show the output of passing cases too")
    args = parser.parse_args()

    known = cases()
    if args.list:
        for name in known:
            print(name)
        return 0

    if args.case:
        if args.case not in known:
            print(f"unknown case {args.case!r}; known cases are: "
                  + " ".join(known), file=sys.stderr)
            return 2
        return 0 if run(args.case, known[args.case]) else 1

    if not args.all:
        parser.print_help()
        return 2

    failed = [name for name, script in known.items() if not run(name, script)]
    print(f"\n{len(known) - len(failed)}/{len(known)} cases passed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
