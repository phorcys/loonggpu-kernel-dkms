#!/usr/bin/env python3
"""Compare the tracked working tree against HEAD, token by token.

Mechanical patch batches (whitespace, braces, type idioms) are applied by hand and
their whole claim is "same tokens, different layout".  That claim needs a check run
on the machine doing the applying, not a report from the machine that produced the
patch, and not something in /tmp: this box's /tmp is a tmpfs and a reboot erases it,
which is exactly how a deleted macro argument once got past review.

Usage:
    tools/token-compare.py              # exact token equality
    tools/token-compare.py --nobraces   # ignore { and } (de-brace batches)

Exit code 0 when every changed C file matches, 1 otherwise, so it can gate a commit.
"""

import argparse
import subprocess
import sys


def strip_comments(text):
    out = []
    i = 0
    n = len(text)
    while i < n:
        c = text[i]
        if c == "/" and i + 1 < n and text[i + 1] == "*":
            j = text.find("*/", i + 2)
            i = n if j < 0 else j + 2
            out.append(" ")
            continue
        if c == "/" and i + 1 < n and text[i + 1] == "/":
            j = text.find(chr(10), i + 2)
            i = n if j < 0 else j + 1
            continue
        out.append(c)
        i += 1
    return "".join(out)


def tokens(text, drop_braces):
    text = strip_comments(text)
    text = text.replace(chr(92) + chr(10), " ")
    toks = text.split()
    if drop_braces:
        toks = [t for t in toks if t not in ("{", "}")]
    return toks


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--nobraces", action="store_true")
    args = ap.parse_args()

    changed = subprocess.run(["git", "diff", "--name-only", "HEAD"],
                             capture_output=True, text=True).stdout.split()
    files = [f for f in changed if f.endswith((".c", ".h"))]
    bad = []
    for f in files:
        old = subprocess.run(["git", "show", "HEAD:" + f],
                             capture_output=True, text=True)
        if old.returncode != 0:
            continue
        with open(f, encoding="utf-8") as fh:
            new = fh.read()
        if tokens(old.stdout, args.nobraces) != tokens(new, args.nobraces):
            bad.append(f)

    print("files compared: %d" % len(files))
    if bad:
        print("TOKEN MISMATCH in %d file(s):" % len(bad))
        for f in bad:
            print("  " + f)
        return 1
    print("token sequences identical")
    return 0


if __name__ == "__main__":
    sys.exit(main())
