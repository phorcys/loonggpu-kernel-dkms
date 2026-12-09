# Native kernel compilation

The current driver requires **16 KiB CPU pages**, matching its 16 KiB GPU
pages. GART population consumes one TTM DMA-array entry per GPU PTE, and GPUVM
address lookup does not assemble smaller CPU pages or offset within a larger
CPU page. Neither 4 KiB nor 64 KiB CPU-page configurations are supported.
Kconfig excludes them; the active PCI probe also returns `-ENODEV` before
acquiring resources for DKMS builds, which bypass the in-tree Kconfig menu.
The vendor prototypes that used to sit next to this driver are kept in the
`frozen-vendor-refs` tag, not in the working tree, so they cannot act as an
admission check for this driver.

In-tree integration must source `gpu/Kconfig`. It selects the DRM display/DP
helpers, client selection and backlight class required by AUX, console setup
and eDP backlight registration, as well as TTM/GPUVM/scheduler helpers.
Client selection respects the kernel's fbdev/log client configuration; it does
not force a console on a kernel built without one. External module builds
cannot select these options: configure the target kernel accordingly. A
successful module build on a full development configuration is not proof that
minimal Kconfig dependencies are correct. LG200 is the supported target; an
ARM64 compile does not establish another board's hardware support.

Host source fixtures do not compile the complete module. Use
`tools/build-native-module.py` to check integration against a prepared native
kernel tree without changing the driver worktree or installing/loading a module.
The tool copies tracked and nonignored untracked files into a fresh directory
outside this component. It records source hashes, HEAD and dirty status, kernel
configuration/symbol hashes, the build command, log and artifact digest.

With matching installed headers and `Module.symvers`, from the component root:

```sh
python3 tools/build-native-module.py \
  --kernel-source /lib/modules/7.1.7-aosc-main-16k/build \
  --output /tmp/loonggpu-native-7.1.7
```

For a separate kernel source tree, first configure an isolated output directory
and run `modules_prepare` there. On LoongArch, for example:

```sh
make -C /home/lin/work/src/linux-7.2.2 \
  O=/tmp/loonggpu-linux-7.2.2 ARCH=loongarch loongson64_defconfig
make -C /home/lin/work/src/linux-7.2.2 \
  O=/tmp/loonggpu-linux-7.2.2 ARCH=loongarch -j4 modules_prepare
python3 tools/build-native-module.py \
  --kernel-source /home/lin/work/src/linux-7.2.2 \
  --kernel-output /tmp/loonggpu-linux-7.2.2 \
  --output /tmp/loonggpu-native-7.2.2 --compile-only
```

`modules_prepare` does not produce `Module.symvers`. `--compile-only` builds all
driver objects and links the aggregate `loonggpu.o`; it does not validate MODPOST
or produce a loadable module. Full mode requires the symbol versions from a
matching kernel build. Compilation alone does not prove module load, hardware
behavior, lock concurrency, ABI compatibility with another kernel, or CTS.

Linux 7.2 names the global atomic transaction `drm_atomic_commit`; earlier
supported headers use `drm_atomic_state`. `gpu/loonggpu_drm_compat.h` selects the
driver-local type and get/put helpers without redefining global DRM names.
VM_BIND uses the public `drm_exec_init()` lifecycle, including for prepaid
tracking arrays; see [VM_BIND transactions](vm-bind-transaction.md).

The snapshot builder explicitly selects the normal display configuration
(`CONFIG_DRM_LOONGGPU_DEBUG=n`). `--diagnostics` selects `y` and exposes the
experimental display parameters, all read-only after module load. This choice
is recorded as `display_diagnostics` in `build-result.json`. It does not change
engine queue admission. See [display diagnostics](display-diagnostics.md) for
the default and override contracts; normal builds do not accept those display
parameter names as a supported configuration.

## Active build and Linux 7.2 review overlay

The external-module `Kbuild` includes only `gpu/gpu.Kbuild`. The conftest
probes, the vendor/KCD include paths and the frozen module trees are no longer
in this repository, so the build cannot fall back to them.
`LG_KERNEL_MODULES` defaults to `gpu`; anything else is an explicit error. The existing DKMS wrapper and the small atomic-name compatibility header
remain in the development tree to support the installed 7.1.7 kernel. This does
not change the installed DKMS copy or automatically load a newly built module.

To prepare a **review overlay**, without modifying a kernel checkout:

```sh
python3 tools/export-in-tree.py --output /tmp/loonggpu-linux-7.2-overlay
```

The output has `drivers/gpu/drm/loonggpu/{Makefile,Kconfig,*.c,*.h,generated/}`
and `include/uapi/drm/loonggpu_drm.h`. The exporter derives the object list from
the active Kbuild, checks it against the C inventory and checks quoted header
closure. All copied bytes and their source/target SHA256 values are recorded
in `provenance.json`, together with Git HEAD and dirty status. It requires a
fresh output directory and validates inputs before creating it. The display
file uses Linux 7.2's native `struct drm_atomic_commit` and get/put identifiers;
the old-kernel adapter is omitted. Other production C/header bytes are copied
unchanged. Copyright and license statements are preserved.

This overlay contains only the active driver: the frozen vendor trees, the
bridge prototypes, the old root entry points, the conftest machinery and the
legacy private headers were removed from this repository and are available at
the `frozen-vendor-refs` tag instead. DKMS metadata stays in the development
tree and is not exported.
No author identities, Signed-off-by lines or MAINTAINERS entries are invented.
`BASELINE.md` explains the distinction between reference history and delivery.

After placing the overlay in a **separate** Linux 7.2 worktree, source the driver
Kconfig from `drivers/gpu/drm/Kconfig` and add
`obj-$(CONFIG_DRM_LOONGGPU) += loonggpu/` to its Makefile. Kernel configuration
then selects the dependencies; the generated Makefile supports `m` and `y`.
Alternatively, validate the aggregate object against a prepared output tree,
without placing anything in the kernel source:

```sh
make -C /path/to/linux-7.2 O=/path/to/prepared-output \
  M=/tmp/loonggpu-linux-7.2-overlay/drivers/gpu/drm/loonggpu \
  ARCH=loongarch CONFIG_DRM_LOONGGPU=m CONFIG_DRM_LOONGGPU_DEBUG=n \
  KCFLAGS=-I/tmp/loonggpu-linux-7.2-overlay/include/uapi loonggpu.o
```

The extra UAPI path is only needed for this standalone overlay check. Linux 7.2
uses `KCFLAGS`, not the retired `EXTRA_CFLAGS` interface. An aggregate object is
not a MODPOST test; a native DKMS module build covers MODPOST separately against
the installed kernel. The exporter test runs with the host contract gate.
A successful build does not resolve command isolation, residency, failed DMA,
CPIPE or other open review items, and is not an upstream acceptance claim.
COMPILE_TEST is not advertised for unsupported page/architecture combinations;
the existing 16 KiB gate still applies.

The fbdev surface implementation and `drm_driver.fbdev_probe` initializer are
compiled only with `CONFIG_DRM_FBDEV_EMULATION`. Client setup itself stays
outside that guard, so the core can select its log client or no-op stub when
fbdev is disabled. Kconfig selection checks alone missed this distinction;
minimal no-fbdev object builds now exercise the actual source on LoongArch and
ARM64, in addition to the regular console-enabled native module build.
