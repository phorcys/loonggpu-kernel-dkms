#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Build a software-only kernel test using the production DRM feature expression.

This only builds; it never loads a module or accesses a GPU. The resulting
module exercises the running DRM core initializer with local/external
reservations and a device-feature mask negative control.
"""
import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--output', type=Path, required=True)
parser.add_argument('--kernel-build', type=Path,
                    default=Path('/lib/modules') / os.uname().release / 'build')
parser.add_argument('--device-source', type=Path, default=root / 'gpu/loonggpu_device.c')
args = parser.parse_args()
source = args.device_source.read_text()
declaration = source[source.index('const struct drm_driver loonggpu_drm_driver = {'):]
match = re.search(r'\.driver_features\s*=\s*([^,]+),', declaration)
if not match:
    parser.error('production driver feature expression not found')
features = ' '.join(match[1].split())
with tempfile.TemporaryDirectory(prefix='loonggpu-gpuva-init-') as directory:
    build = Path(directory)
    (build / 'production-features.h').write_text('#define PRODUCTION_FEATURES (' + features + ')\n')
    shutil.copyfile(root / 'tests/gpuva-init-kmod.c', build / 'gpuva_init_test.c')
    (build / 'Makefile').write_text('obj-m := gpuva_init_test.o\n')
    subprocess.run(['make', '-s', '-C', str(args.kernel_build), 'M=' + str(build),
                    'W=1', 'modules'], check=True)
    shutil.copyfile(build / 'gpuva_init_test.ko', args.output)
print('built', args.output, 'with', features)
