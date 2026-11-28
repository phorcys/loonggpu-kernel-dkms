#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Check Mesa's current MCS/KD producer against KMD's native EXEC preparation."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parents[1]
mesa = Path(sys.argv[1]).resolve() / "src/loonggpu"
sys.path.insert(0, str(root / "tools"))
from extract_pure import extract_define, extract_function

source = (root / "gpu/loonggpu_exec.c").read_text()
uapi = (root / "include/uapi/drm/loonggpu_drm.h").read_text()
scmd = (root / "gpu/loonggpu_scmd.h").read_text()
types = [extract_define(uapi, "DRM_LOONGGPU_VM_BIND_" + flag, None)
         for flag in ("READ", "WRITE", "EXEC")]
types.extend([extract_define(scmd, "LOONGGPU_SCMD32", None),
              extract_define(source, "LG200_MCS_CFG", None)])
for name in ("loonggpu_mq_mapping", "lg200_kernel_descriptor", "lg200_mcs_launch"):
    start = source.index("struct " + name + " {")
    types.append(source[start:source.index("\n};", start) + 3])
functions = ["loonggpu_mq_mapping_cmp", "loonggpu_mq_range", "loonggpu_mcs_address",
             "loonggpu_mcs_launch_valid", "loonggpu_kd_valid", "loonggpu_job_prepare_mcs"]
with tempfile.TemporaryDirectory(prefix="loonggpu-mq-") as tmp:
    out = Path(tmp)
    (out / "types.inc").write_text("\n".join(types))
    # Skip the worker's forward declaration.
    body = source[source.index("static int loonggpu_mq_mapping_cmp("):]
    (out / "production.inc").write_text("\n".join(extract_function(body, f) for f in functions))
    binary = out / "test"
    common = mesa / "common"
    genxml = mesa / "genxml"
    with (out / "lg200_cmd_pack.h").open("w") as header:
        subprocess.run([sys.executable, genxml / "gen_lg200_cmd.py", genxml / "lg200.xml",
                        genxml / "lg200_pack_header.h"], stdout=header, check=True)
    subprocess.run([os.environ.get("CC", "cc"), "-std=gnu11", "-Wall", "-Wextra",
                    "-Werror", "-Wno-unused-function", "-DHAVE_ENDIAN_H", "-UNDEBUG", "-fsanitize=undefined", "-fno-sanitize-recover=all",
                    "-I", tmp, "-I", mesa.parent, "-I", mesa.parent.parent / "include", "-I", common, "-I", mesa / "compiler",
                    root / "tests/mq-descriptor.c", common / "loonggpu_kd.c",
                    common / "loonggpu_mcs.c", common / "loonggpu_cs_limits.c",
                    "-o", binary], check=True)
    subprocess.run([binary], check=True, timeout=15)

    cpipe = (root / "gpu/loonggpu_cpipe.c").read_text()
    pub = []
    for name in ("lg200_kernel_descriptor", "lg200_mcs_launch", "lg200_dispatch_signal",
                 "loonggpu_mq_submission"):
        start = source.index("struct " + name + " {")
        pub.append(source[start:source.index("\n};", start) + 3])
    ring = (root / "gpu/loonggpu_ring.c").read_text()
    ih = (root / "gpu/loonggpu_ih.c").read_text()
    ids = (root / "gpu/loonggpu_ids.h").read_text()
    reset = (root / "gpu/loonggpu_reset.h").read_text()
    pub.append(extract_define(reset, "LOONGGPU_RESET_DRAIN_MS", None))
    pub.extend(extract_define(ids, name, None) for name in ("LOONGGPU_NUM_VMID", "LOONGGPU_KERNEL_VMID"))
    pub.extend(extract_define(ih, "LOONGGPU_SRCID_" + name, None)
               for name in ("MMU_PAGE_FAULT", "MMU_PORT_FAULT", "CPIPE"))
    pub.append(extract_define((root / "gpu/loonggpu_ih.h").read_text(),
                              "LOONGGPU_CPIPE_EVENT_RECEIVED", None))
    pub.extend([extract_function(ih, "loonggpu_ih_decode"), extract_function(ih, "loonggpu_ih_dispatch"),
                extract_function(source, "loonggpu_job_wait_mq"),
                extract_function(ring, "loonggpu_ring_kick_checked"),
                extract_function(source, "loonggpu_job_issue_mq"),
                extract_function(cpipe, "loonggpu_cpipe_publish")])
    (out / "publication.inc").write_text("\n".join(pub))
    subprocess.run([os.environ.get("CC", "cc"), "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                    "-UNDEBUG", "-fsanitize=undefined", "-fno-sanitize-recover=all",
                    "-I", tmp, "-I", root, root / "tests/mq-publication.c", "-o", binary],
                   check=True)
    subprocess.run([binary], check=True, timeout=15)

    slot = ["loonggpu_cpipe_unmap", "loonggpu_cpipe_open", "loonggpu_cpipe_restore",
            "loonggpu_cpipe_withdraw_locked", "loonggpu_cpipe_retire",
            "loonggpu_cpipe_switch_vm", "loonggpu_cpipe_close"]
    (out / "mq-slot.inc").write_text("\n".join(extract_function(cpipe, name) for name in slot))
    subprocess.run([os.environ.get("CC", "cc"), "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                    "-UNDEBUG", "-fsanitize=undefined", "-fno-sanitize-recover=all",
                    "-I", tmp, "-I", root, root / "tests/mq-slot.c", "-o", binary], check=True)
    subprocess.run([binary], check=True, timeout=15)
