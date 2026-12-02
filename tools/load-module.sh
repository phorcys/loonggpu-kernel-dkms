#!/bin/sh
# SPDX-License-Identifier: MIT
#
# Build, load, unload and inspect the v2 driver module.
#
#   tools/load-module.sh status
#   tools/load-module.sh build
#   tools/load-module.sh unload
#   tools/load-module.sh load
#   tools/load-module.sh reload
#
# The vendor DKMS module has no working unload (rmmod crashes inside
# sys_delete_module and leaves a negative refcount), so this script never uses
# it: unload refuses to touch a module whose srcversion is not the one built
# from this tree.
set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
kernel_source=${KERNEL_SOURCE:-}
[ -n "$kernel_source" ] || kernel_source=/usr/src/linux-headers-$(uname -r)
build_dir=${BUILD_DIR:-}
[ -n "$build_dir" ] || build_dir=/home/lin/work/loonggpu-v2-module
module_copy=${MODULE_COPY:-}
[ -n "$module_copy" ] || module_copy=/home/lin/work/loonggpu-v2-fixed.ko
deps="gpu_sched drm_ttm_helper drm_gpuvm drm_exec drm_buddy ttm drm_display_helper cec i2c_algo_bit"

usage() {
	echo "usage: $0 {status|build|load|unload|reload}" >&2
	exit 2
}

loaded_srcversion() {
	[ -r /sys/module/loonggpu/srcversion ] && cat /sys/module/loonggpu/srcversion
}

built_srcversion() {
	modinfo -F srcversion "$module_copy" 2>/dev/null || true
}

require_our_module() {
	loaded=$(loaded_srcversion)
	[ -n "$loaded" ] || return 0
	built=$(built_srcversion)
	if [ -z "$built" ] || [ "$loaded" != "$built" ]; then
		echo "$0: loaded loonggpu (srcversion $loaded) is not the module built from this tree ($built); refusing to unload it" >&2
		exit 3
	fi
}

case $# in
1) ;;
*) usage ;;
esac

case $1 in
status)
	echo "loaded: $(loaded_srcversion || true)"
	echo "built:  $(built_srcversion || true)"
	lsmod | grep "^loonggpu" || echo "loonggpu is not loaded"
	ls -l /dev/dri/ 2>/dev/null || echo "no /dev/dri"
	;;
build)
	[ -f "$kernel_source/include/config/auto.conf" ] || {
		echo "$0: $kernel_source is not a prepared kernel tree" >&2
		exit 2
	}
	rm -rf "$build_dir"
	python3 "$root/tools/build-native-module.py" --kernel-source "$kernel_source" --output "$build_dir"
	cp "$build_dir/source/loonggpu.ko" "$module_copy"
	echo "copied $module_copy"
	;;
load)
	[ -f "$module_copy" ] || { echo "$0: build first" >&2; exit 2; }
	sudo modprobe -a $deps
	sudo sh -c "for f in /sys/class/vtconsole/vtcon*/bind; do echo 0 > \$f 2>/dev/null; done"
	sudo insmod "$module_copy"
	sleep 2
	"$0" status
	;;
unload)
	require_our_module
	# fbcon holds a reference through the console bind; without this rmmod only
	# fails with "Module loonggpu is in use".
	sudo sh -c "for f in /sys/class/vtconsole/vtcon*/bind; do echo 0 > \$f 2>/dev/null; done"
	sudo rmmod loonggpu
	;;
reload)
	"$0" unload
	"$0" load
	;;
*)
	usage
	;;
esac
