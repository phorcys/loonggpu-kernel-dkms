#!/bin/sh
# SPDX-License-Identifier: MIT
#
# Regenerate the headers generated from spec/hardware/*.yaml, or verify that
# the checked-in copies are current.
#
#   spec/tools/spec.sh          write both trees
#   spec/tools/spec.sh --check  fail if a checked-in header is stale
set -e
here=$(cd "$(dirname "$0")" && pwd)
python3 "$here/gen_spec.py" "$@"
