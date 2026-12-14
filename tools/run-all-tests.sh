#!/bin/sh
# SPDX-License-Identifier: MIT
#
# The one command for the host-side gate of the active driver.
#
#   tools/run-all-tests.sh
#   tools/run-all-tests.sh --mesa-root /path/to/mesa
#   tools/run-all-tests.sh -v
#
# A non-zero status from any enabled gate fails the run.
#   spec    spec/tools/spec.sh --check (generated headers are current)
#   uapi    Mesa's copy of include/uapi/drm/loonggpu_drm.h matches (optional)
#   xdma    Mesa's cross-check compares this tree's XDMA encoder against the
#           UMD encoder dword for dword (optional, needs --mesa-root)
#   kd      Mesa MCS/KD producer and KMD stable descriptor (needs --mesa-root)
#   fence   current ring, bind and CPU fence ownership and writeback drain
#   destroy concurrent VM destruction and native queue lifetime
#   stop    hardware stop and init unwind ownership (host fixture)
#   export  tools/export-in-tree.py (the in-tree overlay still builds from the
#           active tree only)
#
# Run the v3 contract model and kernel build separately using the v3
# implementation plan in the integration workspace.
set -eu

usage() {
	echo "usage: $0 [-v] [--kernel-source PATH] [--mesa-root PATH]" >&2
	echo "  --kernel-source PATH  accepted for compatibility" >&2
	echo "  --mesa-root PATH      Mesa tree whose UAPI copy is compared (optional)" >&2
	echo "  -v                    keep the per-gate output" >&2
	exit 2
}

verbose=0
mesa_root=
while [ "$#" -gt 0 ]; do
	case "$1" in
	-v|--verbose) verbose=1; shift ;;
	--kernel-source)
		[ "$#" -ge 2 ] && [ -n "$2" ] || usage
		shift 2
		;;
	--mesa-root)
		[ "$#" -ge 2 ] && [ -n "$2" ] || usage
		mesa_root=$2
		shift 2
		;;
	*) usage ;;
	esac
done
if [ -n "$mesa_root" ]; then
	mesa_root=$(CDPATH= cd -- "$mesa_root" && pwd)
	[ -f "$mesa_root/src/loonggpu/common/sync-uapi.py" ] || {
		echo "$0: --mesa-root has no src/loonggpu/common/sync-uapi.py" >&2
		exit 2
	}
fi

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cd "$root"

for need in spec/tools/spec.sh tools/export-in-tree.py \
	include/uapi/drm/loonggpu_drm.h; do
	[ -f "$need" ] || { echo "$0: $root is not the driver tree" >&2; exit 2; }
done

lock=/tmp/lg200-gates.lock
if command -v flock >/dev/null 2>&1; then
	exec 9>"$lock"
	if ! flock -n 9; then
		echo "$0: another gate run holds $lock; refusing to run twice concurrently" >&2
		exit 4
	fi
else
	echo "$0: flock not found; concurrent runs are not excluded" >&2
fi

logdir=$(mktemp -d "${TMPDIR:-/tmp}/lg200-gate.XXXXXX")
keep_logs=0
trap 'if [ "$keep_logs" -eq 0 ]; then rm -rf "$logdir"; else echo "logs kept in $logdir"; fi' EXIT

fmt_dur() {
	if [ "$1" -lt 60 ]; then
		printf '%ss' "$1"
	else
		printf '%dm%02ds' $(($1 / 60)) $(($1 % 60))
	fi
}

# run_gate NAME LOGFILE COMMAND...
# Prints PASS/FAIL with the wall time, keeps the output in LOGFILE, and returns
# the gate's own exit status.
run_gate() {
	run_name=$1
	run_log=$2
	shift 2

	echo ""
	echo "=== $run_name ==="
	run_start=$(date +%s)
	run_status=0
	"$@" >"$run_log" 2>&1 || run_status=$?
	run_end=$(date +%s)
	run_elapsed=$((run_end - run_start))

	if [ "$verbose" = 1 ]; then
		cat "$run_log"
	fi

	if [ "$run_status" = 0 ]; then
		echo "PASS: $run_name ($(fmt_dur "$run_elapsed"))"
	else
		echo "FAIL: $run_name ($(fmt_dur "$run_elapsed"), exit $run_status)"
		echo "--- last 20 lines ---"
		tail -n 20 "$run_log"
		echo "--- end ---"
		keep_logs=1
	fi
	return "$run_status"
}

status_destroy=0 status_kd=0 status_stop=0 status_fence=0 status_spec=0 status_uapi=0 status_xdma=0 status_export=0
kd_secs=0 spec_secs=0 uapi_secs=0 xdma_secs=0 export_secs=0
failed=0
total_start=$(date +%s)

run_gate "spec check" "$logdir/spec.log" sh spec/tools/spec.sh --check || status_spec=$?
spec_secs=$run_elapsed
if [ -n "$mesa_root" ]; then
	run_gate "uapi copy" "$logdir/uapi.log" \
		python3 "$mesa_root/src/loonggpu/common/sync-uapi.py" \
		--kernel-header include/uapi/drm/loonggpu_drm.h --check || status_uapi=$?
	uapi_secs=$run_elapsed
	if [ -f "$mesa_root/src/loonggpu/common/tests/verify_xdma_linear.py" ]; then
		run_gate "xdma cross-check" "$logdir/xdma.log" \
			python3 "$mesa_root/src/loonggpu/common/tests/verify_xdma_linear.py" \
			"$root" "$logdir/xdma" || status_xdma=$?
		xdma_secs=$run_elapsed
	fi
fi
if [ -n "$mesa_root" ]; then
	run_gate "native compute descriptor" "$logdir/kd.log" \
		python3 tests/verify-mq-descriptor.py "$mesa_root" || status_kd=$?
	kd_secs=$run_elapsed
fi
run_gate "fence lifetime" "$logdir/fence.log" python3 tests/verify-fence-lifetime.py || status_fence=$?
fence_secs=$run_elapsed
run_gate "GPUVM lifecycle" "$logdir/gpuvm.log" python3 tests/verify-gpuvm-lifecycle.py || failed=$((failed + 1))
run_gate "VM destruction" "$logdir/destroy.log" python3 tests/verify-vm-destroy.py || status_destroy=$?
destroy_secs=$run_elapsed
run_gate "hardware stop lifecycle" "$logdir/stop.log" python3 tests/verify-ih-lifecycle.py || status_stop=$?
stop_secs=$run_elapsed
run_gate "in-tree export" "$logdir/export.log" \
	python3 tools/export-in-tree.py --output "$logdir/export" || status_export=$?
export_secs=$run_elapsed

total_end=$(date +%s)
echo ""
[ "$status_kd" = 0 ] || { failed=$((failed + 1)); echo "kd FAILED (exit $status_kd)"; }
[ "$status_fence" = 0 ] || { failed=$((failed + 1)); echo "fence FAILED (exit $status_fence)"; }
[ "$status_destroy" = 0 ] || { failed=$((failed + 1)); echo "destroy FAILED (exit $status_destroy)"; }
[ "$status_stop" = 0 ] || { failed=$((failed + 1)); echo "stop FAILED (exit $status_stop)"; }
[ "$status_spec" = 0 ] || { failed=$((failed + 1)); echo "spec FAILED (exit $status_spec)"; }
[ "$status_uapi" = 0 ] || { failed=$((failed + 1)); echo "uapi FAILED (exit $status_uapi)"; }
[ "$status_xdma" = 0 ] || { failed=$((failed + 1)); echo "xdma FAILED (exit $status_xdma)"; }
[ "$status_export" = 0 ] || { failed=$((failed + 1)); echo "export FAILED (exit $status_export)"; }

printf '# spec %s | uapi %s | xdma %s | kd %s | fence %s | destroy %s | stop %s | export %s | total %s%s\n' \
	"$(fmt_dur "$spec_secs")" \
	"$([ -n "$mesa_root" ] && fmt_dur "$uapi_secs" || echo skipped)" \
	"$([ -n "$mesa_root" ] && fmt_dur "$xdma_secs" || echo skipped)" \
	"$([ -n "$mesa_root" ] && fmt_dur "$kd_secs" || echo skipped)" \
	"$(fmt_dur "$fence_secs")" \
	"$(fmt_dur "$destroy_secs")" \
	"$(fmt_dur "$stop_secs")" \
	"$(fmt_dur "$export_secs")" \
	"$(fmt_dur $((total_end - total_start)))" \
	"$([ "$failed" = 0 ] && echo "" || echo " | FAILED")"

if [ "$failed" -ne 0 ]; then
	exit 1
fi
