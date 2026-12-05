#!/usr/bin/env bash
#
# run_case.sh - wrapper for the P0-02 controlled experiments (see README.md).
#
# This script performs no hardware operation of its own: it runs the command
# given with --cmd under a wall-clock timeout, takes dmesg snapshots before and
# after, records the exit status and writes everything into a per-run result
# directory.  Any command that loads/unloads the module or touches /dev/*,
# debugfs or the driver's test tools is refused unless --authorized is given
# (per-case approval by the Lead/user is required for P0-02).
#
# Result layout: tools/probe/results/<CASE>-<UTC timestamp>/
#   cmd stdout stderr dmesg-before dmesg-after dmesg.diff exit-code meta.txt
#   verdict.md (placeholder, filled by the operator after reading the evidence)
#
# Usage:
#   run_case.sh --case E1 --timeout 120 --cmd '<shell command>' [--authorized <ticket>]
#
# Exit status: the wrapped command's status (124/137 for a timeout), or
# 2 = usage error, 3 = hardware command without authorisation, 4 = busy/duplicate.
#
set -u
set -o pipefail

PROBE_DIR="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")" && pwd)"
: "${PROBE_DIR:?PROBE_DIR could not be resolved}"
RESULTS_DIR="${PROBE_DIR}/results"
LOCK_FILE="${PROBE_DIR}/.runner.lock"
CASES_DIR="${PROBE_DIR}/cases"

usage()
{
    cat >&2 <<'USAGE'
usage: run_case.sh --case <id> --timeout <seconds> --cmd '<shell command>' [--authorized <ticket>]

  --case <id>        unique case id (letters, digits, '-' and '_'), e.g. E1
  --timeout <s>      wall clock limit in seconds (>=1, default 60)
  --cmd '<cmd>'      command to run; it is executed with: timeout bash -c '<cmd>'
  --authorized <t>   per-case authorisation ticket; mandatory for commands
                     that load modules or touch /dev, debugfs or probe tools
  -h, --help         this text

The wrapper itself never loads a module and never opens a device.
USAGE
}

die()
{
    local code="$1"
    shift
    printf 'run_case: %s\n' "$*" >&2
    exit "$code"
}

CASE_ID=""
TIMEOUT_S=""
CMD=""
AUTHORIZED=""

while [ "$#" -gt 0 ]; do
    case "$1" in
        --case)
            [ "$#" -ge 2 ] || die 2 "--case requires a value"
            CASE_ID="$2"
            shift 2
            ;;
        --timeout)
            [ "$#" -ge 2 ] || die 2 "--timeout requires a value"
            TIMEOUT_S="$2"
            shift 2
            ;;
        --cmd)
            [ "$#" -ge 2 ] || die 2 "--cmd requires a value"
            CMD="$2"
            shift 2
            ;;
        --authorized)
            [ "$#" -ge 2 ] || die 2 "--authorized requires a ticket"
            AUTHORIZED="$2"
            shift 2
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            usage
            die 2 "unknown argument: $1"
            ;;
    esac
done

[ -n "$CASE_ID" ] || { usage; die 2 "--case is required"; }
[ -n "$CMD" ] || { usage; die 2 "--cmd is required"; }
if [ -z "$TIMEOUT_S" ]; then
    TIMEOUT_S=60
fi

case "$CASE_ID" in
    *[!A-Za-z0-9_-]*) die 2 "case id may only contain letters, digits, '-' and '_': $CASE_ID" ;;
esac
case "$TIMEOUT_S" in
    *[!0-9]*) die 2 "timeout must be a positive integer: $TIMEOUT_S" ;;
esac
[ "$TIMEOUT_S" -ge 1 ] || die 2 "timeout must be >= 1: $TIMEOUT_S"
case "$CMD" in
    *[![:space:]]*) : ;;
    *) die 2 "--cmd must not be empty" ;;
esac

command -v timeout >/dev/null 2>&1 || die 5 "timeout(1) is required"
command -v flock >/dev/null 2>&1 || die 5 "flock(1) is required"
command -v dmesg >/dev/null 2>&1 || die 5 "dmesg(1) is required"

# Any command that can reach the device needs a per-case authorisation.  This
# is a gate for accidental runs, not a sandbox: the real guarantee is that the
# operator only runs authorised cases (README.md, "authorisation").
HW_RE='(^|[^[:alnum:]_])(insmod|modprobe|rmmod|dracut|reboot|poweroff|shutdown)([^[:alnum:]_]|$)|/dev/[[:alnum:]_./-]+|/sys/(kernel/debug|bus|class|module|devices)|/proc/driver|lgprobe|loonggpu_probe|kcd_probe'
if printf '%s' "$CMD" | grep -Eq "$HW_RE"; then
    if [ -z "$AUTHORIZED" ]; then
        die 3 "command touches the device, but no --authorized <ticket> was given"
    fi
    if [ "$(id -u)" -ne 0 ]; then
        die 3 "device-touching commands must run as root"
    fi
fi

mkdir -p "$RESULTS_DIR"
: "${RESULTS_DIR:?}"
: "${LOCK_FILE:?}"

# One experiment at a time: serialise on a lock file and refuse a duplicate
# case id that is still running.
exec 9>"${LOCK_FILE}"
flock -n 9 || die 4 "another probe run holds $LOCK_FILE"

for stale in "$RESULTS_DIR/$CASE_ID"-*/; do
    [ -d "$stale" ] || continue
    if [ -e "$stale/.running" ]; then
        die 4 "case $CASE_ID is already running in $stale"
    fi
done

TS="$(date -u +%Y%m%dT%H%M%SZ)"
RUN_DIR="$RESULTS_DIR/$CASE_ID-$TS"
if [ -e "$RUN_DIR" ]; then
    RUN_DIR="$RUN_DIR-$$"
fi
mkdir -p "${RUN_DIR:?}" || die 5 "cannot create $RUN_DIR"
touch "$RUN_DIR/.running"
trap 'rm -f "${RUN_DIR:?}/.running"' EXIT INT TERM

printf '%s\n' "$CMD" > "$RUN_DIR/cmd"

# Strip the leading timestamp so that two snapshots of the same ring buffer
# diff cleanly: dmesg --time-format iso prints an absolute timestamp, and the
# same message printed in two snapshots can differ in the last microsecond.
dmesg_strip_time()
{
    local in="$1" out="$2"
    sed -E 's/^[0-9]{4}-[0-9]{2}-[0-9]{2}T[^ ]+ //' "$in" >"$out" 2>/dev/null || cp "$in" "$out"
}

snapshot_dmesg()
{
    local out="$1"
    if dmesg --time-format iso >"$out" 2>/dev/null; then
        dmesg_strip_time "$out" "$out.notime"
        return 0
    fi
    if dmesg >"$out" 2>/dev/null; then
        cp "$out" "$out.notime"
        return 0
    fi
    : >"$out"
    printf '%s\n' "(dmesg unavailable: not permitted, or dmesg is missing)" >>"$out"
    cp "$out" "$out.notime"
}

KERNEL="$(uname -r 2>/dev/null || printf 'unknown')"
GIT_HEAD="$(git -C "$PROBE_DIR" rev-parse --short HEAD 2>/dev/null || printf 'unknown')"
STARTED="$(date -u +%Y-%m-%dT%H:%M:%SZ)"

snapshot_dmesg "$RUN_DIR/dmesg-before"

{
    printf 'case=%s\n' "$CASE_ID"
    printf 'timestamp_utc=%s\n' "$STARTED"
    printf 'kernel=%s\n' "$KERNEL"
    printf 'git_head=%s\n' "$GIT_HEAD"
    printf 'timeout_s=%s\n' "$TIMEOUT_S"
    printf 'authorized=%s\n' "$AUTHORIZED"
    printf 'uid=%s\n' "$(id -u)"
    printf 'cmd=%s\n' "$CMD"
} >> "$RUN_DIR/meta.txt"

START_EPOCH="$(date +%s)"
timeout --kill-after=5 "$TIMEOUT_S" bash -c "$CMD" >"$RUN_DIR/stdout" 2>"$RUN_DIR/stderr"
RC=$?
END_EPOCH="$(date +%s)"
printf '%s\n' "$RC" > "$RUN_DIR/exit-code"

case "$RC" in
    124|137)
        printf 'timed_out=yes\n' >> "$RUN_DIR/meta.txt"
        ;;
    *)
        printf 'timed_out=no\n' >> "$RUN_DIR/meta.txt"
        ;;
esac
printf 'duration_s=%s\n' "$((END_EPOCH - START_EPOCH))" >> "$RUN_DIR/meta.txt"

snapshot_dmesg "$RUN_DIR/dmesg-after"
if diff -u "$RUN_DIR/dmesg-before.notime" "$RUN_DIR/dmesg-after.notime" > "$RUN_DIR/dmesg.diff" 2>/dev/null; then
    printf 'dmesg_changed=no\n' >> "$RUN_DIR/meta.txt"
else
    printf 'dmesg_changed=yes\n' >> "$RUN_DIR/meta.txt"
fi
DMESG_ADDED="$(grep -c '^+[^+]' "$RUN_DIR/dmesg.diff" 2>/dev/null || true)"
printf 'dmesg_added_lines=%s\n' "${DMESG_ADDED:-0}" >> "$RUN_DIR/meta.txt"

if [ "$RC" -eq 124 ] || [ "$RC" -eq 137 ]; then
    DEFAULT_STATUS="INCONCLUSIVE (timeout: rule out a hung command before retrying)"
elif [ "$RC" -eq 0 ]; then
    DEFAULT_STATUS="UNRESOLVED (command returned 0; fill the criteria from cases/$CASE_ID.md)"
else
    DEFAULT_STATUS="UNRESOLVED (command returned $RC)"
fi

cat > "$RUN_DIR/verdict.md" <<VERDICT
# Case $CASE_ID - $TS

Status: $DEFAULT_STATUS

## Fill after reading the evidence
- Expected criterion (from tools/probe/cases/$CASE_ID.md):
- Observed (stdout/stderr/canary/observability):
- dmesg delta: see dmesg.diff ($DMESG_ADDED added lines)
- Kernel state healthy afterwards? (yes/no, recovery if no):
- Next action: keep result | quarantine (append to ../quarantine.tsv) | never retry
VERDICT

printf 'result_dir=%s\n' "${RUN_DIR:?}"
printf 'exit_code=%s timeout_s=%s\n' "$RC" "$TIMEOUT_S"
printf 'files: cmd stdout stderr dmesg-before dmesg-after dmesg.diff exit-code meta.txt verdict.md\n'

exit "$RC"
