#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Export the active driver for review against Linux 7.2, without installing it.

The output is a kernel-shaped overlay plus a provenance manifest. It excludes
frozen sources, DKMS/conftest machinery and the old-kernel atomic compatibility
adapter. It is not an assertion of upstream readiness or hardware acceptance.
"""
import argparse
import hashlib
import json
from pathlib import Path
import re
import subprocess


def digest(data):
    return hashlib.sha256(data).hexdigest()


def export(root, output):
    root, output = root.resolve(), output.resolve()
    if output == root or root in output.parents:
        raise ValueError('output must be outside the component')
    if output.exists():
        raise ValueError('output must not exist')
    kbuild = (root / 'gpu/gpu.Kbuild').read_text()
    match = re.search(r'^loonggpu-y := (.*?)(?=\n\n)', kbuild, re.M | re.S)
    if not match:
        raise ValueError('missing active object list')
    objects = match[1].replace('\\\n', ' ').split()
    if (len(objects) != len(set(objects)) or
            any(not re.fullmatch(r'gpu/loonggpu_[a-z0-9_]+\.o', o) for o in objects)):
        raise ValueError('unsupported or duplicate active object')
    if {str(p.relative_to(root)) for p in (root / 'gpu').glob('*.c')} != {
            o[:-2] + '.c' for o in objects}:
        raise ValueError('active C inventory and Kbuild disagree')

    prefix = Path('drivers/gpu/drm/loonggpu')
    files, rows = {}, []
    inputs = [Path(o[:-2] + '.c') for o in objects]
    inputs += [
        p.relative_to(root) for p in sorted((root / 'gpu').glob('*.h'))]
    inputs += [Path('gpu/Kconfig'), Path('include/generated/loonggpu_spec.h'),
               Path('include/uapi/drm/loonggpu_drm.h'),
               Path('Documentation/gpu/loonggpu.rst')]
    for source in inputs:
        data = (root / source).read_bytes()
        target = prefix / source.name
        action = 'copy'
        if source.name == 'loonggpu_drm_compat.h':
            rows.append(dict(source=str(source), source_sha256=digest(data),
                             action='omit-old-kernel-adapter'))
            continue
        if source.name == 'loonggpu_display.c':
            text = data.decode()
            include = '#include "loonggpu_drm_compat.h"\n'
            if text.count(include) != 1:
                raise ValueError('atomic adapter include changed')
            text = text.replace(include, '')
            # Replace only whole identifiers; get/put functions retain their
            # native names without introducing a driver typedef or aliases.
            text = re.sub(r'\bloonggpu_atomic_commit_get\b', 'drm_atomic_commit_get', text)
            text = re.sub(r'\bloonggpu_atomic_commit_put\b', 'drm_atomic_commit_put', text)
            text = re.sub(r'\bloonggpu_atomic_commit\b', 'struct drm_atomic_commit', text)
            data, action = text.encode(), 'native-linux-7.2-atomic-names'
        if source.name == 'loonggpu_spec.h':
            target = prefix / 'generated' / source.name
        elif source.name == 'loonggpu_drm.h':
            target = source
        elif source.suffix == '.rst':
            target = source
        files[target] = data
        rows.append(dict(source=str(source), source_sha256=digest((root/source).read_bytes()),
                         target=str(target), target_sha256=digest(data), action=action))
    # No inherited vendor include directories or global compiler overrides.
    makefile = ('# SPDX-License-Identifier: MIT\n\nloonggpu-y := \\\n' +
                ' \\\n'.join('\t' + Path(o).name for o in objects) +
                '\n\nobj-$(CONFIG_DRM_LOONGGPU) += loonggpu.o\n' +
                'ccflags-y += -I$(src)\n' +
                'ccflags-$(CONFIG_DRM_LOONGGPU_DEBUG) += -DLOONGGPU_DIAGNOSTICS\n')
    files[prefix / 'Makefile'] = makefile.encode()
    # Check every quoted include against the exported closure before writing.
    for path, data in files.items():
        if path.suffix not in ('.c', '.h'):
            continue
        for include in re.findall(r'^#include "([^"]+)"', data.decode(), re.M):
            if path.parent / include not in files and prefix / include not in files:
                raise ValueError(f'{path}: missing local header {include}')
    manifest = dict(
        format=1, target_kernel='7.2',
        head=subprocess.check_output(['git','-C',str(root),'rev-parse','HEAD'], text=True).strip(),
        status=subprocess.check_output(['git','-C',str(root),'status','--porcelain'], text=True),
        active_kbuild_sha256=digest(kbuild.encode()), objects=objects, files=rows,
        generated_makefile_sha256=digest(makefile.encode()),
        scope='Review/build overlay; no installation, firmware, DCO or hardware claim')
    output.mkdir(parents=True)
    for path, data in files.items():
        destination = output / path
        destination.parent.mkdir(parents=True, exist_ok=True)
        destination.write_bytes(data)
    (output / 'provenance.json').write_text(json.dumps(manifest, indent=2) + '\n')
    print(f'Exported {len(objects)} objects and {len(files)} files to {output}')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    try:
        export(Path(__file__).resolve().parents[1], args.output)
    except (ValueError, OSError) as error:
        parser.error(str(error))


if __name__ == '__main__':
    main()
