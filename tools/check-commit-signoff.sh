#!/bin/sh
# SPDX-License-Identifier: MIT
#
# Report commits in a range whose body lacks a Signed-off-by trailer that
# matches the author.  History written before the v2 review is out of scope,
# so the count defaults to the recent commits this work touched.
#
#   tools/check-commit-signoff.sh [repo] [count]
set -eu

repo=$1
[ -n "$repo" ] || repo=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
count=$2
[ -n "$count" ] || count=50

tmp=$(mktemp)
trap "rm -f \"$tmp\"" EXIT
sep=$(printf "\037")

git -C "$repo" log --format="%H${sep}%an${sep}%ae${sep}%s" -"$count" > "$tmp"

total=0
missing=0
while IFS="$sep" read -r hash author email subject; do
	total=$((total + 1))
	expected="$author <$email>"
	found=0
	while IFS= read -r line; do
		case $line in
		"Signed-off-by: $expected") found=1 ;;
		esac
	done <<EOF
$(git -C "$repo" log -1 --format=%B "$hash")
EOF
	if [ "$found" -eq 0 ]; then
		missing=$((missing + 1))
		printf "missing sign-off: %s %s\n" "$hash" "$subject"
	fi
done < "$tmp"

printf "%s: %d/%d commits carry the author's sign-off\n" "$repo" "$((total - missing))" "$total"
[ "$missing" -eq 0 ]
