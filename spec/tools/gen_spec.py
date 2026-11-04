#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""
Generate C headers from spec/hardware/*.yaml.

The YAML files record shared host command/firmware and VM geometry inputs.
The public ioctl layout is defined separately by the UAPI header. Shader ISA
semantics are outside this generator's scope.

This generator turns the mechanical parts of those contracts into macros so
code on both sides can assert against them instead of restating numbers.  It
deliberately emits nothing for fields the YAML marks as UNRESOLVED or for
expressions: a generated #define for a guessed value is worse than no define.

Usage:
  gen_spec.py                 write both headers
  gen_spec.py --check         verify the checked-in headers are current
  gen_spec.py --check --kernel-only   check an isolated kernel checkout
"""
import argparse
import hashlib
import os
import re
import sys

import yaml

HERE = os.path.dirname(os.path.abspath(__file__))
SPEC_DIR = os.path.dirname(HERE)
DKMS_ROOT = os.path.dirname(SPEC_DIR)
MESA_ROOT = os.path.join(os.path.dirname(DKMS_ROOT), "mesa-v2")

KERNEL_OUT = os.path.join(DKMS_ROOT, "include", "generated", "loonggpu_spec.h")
MESA_OUT = os.path.join(MESA_ROOT, "src", "loonggpu", "common", "loonggpu_spec.h")

SPEC_FILES = [
    "lg200-vm.yaml",
    "lg200-cmd-port.yaml",
    "lg200-scmd32.yaml",
    "lg200-ih.yaml",
    "lg200-mmu.yaml",
]


def cname(text):
    return re.sub(r"[^A-Za-z0-9]+", "_", "NULL" if text is None else str(text)).strip("_").upper()


def num(value):
    """Return a decimal int for a plain int/hex literal, else None."""
    if isinstance(value, bool):
        return None
    if isinstance(value, int):
        return value
    if isinstance(value, str):
        text = value.strip()
        if re.fullmatch(r"0[xX][0-9a-fA-F]+", text):
            return int(text, 16)
        if re.fullmatch(r"[0-9]+", text):
            return int(text, 10)
    return None


def fmt(value):
    return "0x%xU" % value


def emit_ints(out, prefix, mapping, comment=None):
    for key in sorted(mapping, key=lambda k: str(k)):
        value = num(mapping[key])
        if value is None:
            continue
        out.append("#define %s_%s %s" % (prefix, cname(key), fmt(value)))


def emit_bitfield(out, prefix, key, spec):
    """Emit SHIFT/MASK for "hi:lo" or a single bit position."""
    if isinstance(spec, bool) or not isinstance(spec, (int, str)):
        return
    tokens = str(spec).strip().split()
    if not tokens:
        return
    # An optional prose description is not a C expression. Never truncate
    # "1 << 3" to bit 1 or emit a field explicitly marked unresolved.
    if 'UNRESOLVED' in tokens or (len(tokens) > 1 and
                                not re.match(r'[A-Za-z]', tokens[1])):
        return
    text = tokens[0]
    if re.fullmatch(r"-?[0-9]+:-?[0-9]+", text):
        hi, lo = (int(x) for x in text.split(":"))
    elif re.fullmatch(r"-?[0-9]+", text):
        hi = lo = int(text)
    else:
        return
    if not 0 <= lo <= hi < 32:
        raise ValueError(f"invalid 32-bit bitfield {prefix}_{key}: {spec}")
    width = hi - lo + 1
    mask = ((1 << width) - 1) << lo
    out.append("#define %s_%s_SHIFT %dU" % (prefix, cname(key), lo))
    out.append("#define %s_%s_MASK %s" % (prefix, cname(key), fmt(mask)))


def spec_digest():
    digest = hashlib.sha256()
    for name in SPEC_FILES:
        path = os.path.join(SPEC_DIR, "hardware", name)
        with open(path, "rb") as handle:
            digest.update(handle.read())
    return digest.hexdigest()


def generate():
    out = []
    out.append("/* SPDX-License-Identifier: MIT */")
    out.append("/*")
    out.append(" * GENERATED from the YAML files in spec/hardware/ - do not edit.")
    out.append(" *")
    out.append(" * Every macro here is mechanical.  Fields the YAML marks")
    out.append(" * UNRESOLVED, and expressions that restate a register write")
    out.append(" * sequence, are intentionally absent.")
    out.append(" *")
    out.append(" * spec digest: %s" % spec_digest())
    out.append(" */")
    out.append("#ifndef _LOONGGPU_SPEC_H_")
    out.append("#define _LOONGGPU_SPEC_H_")
    out.append("")

    vm = yaml.safe_load(open(os.path.join(SPEC_DIR, "hardware", "lg200-vm.yaml")))
    out.append("/* lg200-vm.yaml: GPU virtual memory geometry */")
    for key in ("va_bits", "processes", "gpu_page_shift", "gpu_page_size",
                "pte_size_bytes", "pte_index_bits", "levels"):
        out.append("#define LOONGGPU_SPEC_VM_%s %s" %
                   (cname(key), fmt(num(vm[key]))))
    for index, level in enumerate(vm["level"]):
        out.append("#define LOONGGPU_SPEC_VM_LEVEL%d_SHIFT %s" %
                   (index, fmt(num(level["shift"]))))
        out.append("#define LOONGGPU_SPEC_VM_LEVEL%d_BITS %s" %
                   (index, fmt(num(level["bits"]))))
    pte = vm["pte"]
    # VA width does not establish physical/routing bits in a PTE. Unknown
    # hardware masks must stay absent, rather than becoming guessed constants.
    address_mask = num(pte["address_mask"])
    if address_mask is not None:
        out.append("#define LOONGGPU_SPEC_PTE_ADDRESS_MASK %s" % fmt(address_mask))
    out.append("#define LOONGGPU_SPEC_PTE_VALID_BIT %s" %
               fmt(num(pte["valid_bit"])))
    out.append("")

    port = yaml.safe_load(open(os.path.join(SPEC_DIR, "hardware", "lg200-cmd-port.yaml")))
    out.append("/* lg200-cmd-port.yaml: command port and ring control */")
    emit_ints(out, "LOONGGPU_SPEC_CMD_PORT", port["cmd_port"]["registers"])
    emit_ints(out, "LOONGGPU_SPEC_CMD_PORT_STATUS", port["cmd_port"]["status"])
    icmd = port["icmd32"]
    emit_ints(out, "LOONGGPU_SPEC_ICMD32_MOP", icmd["mops"])
    for mop in sorted(icmd["sops"]):
        emit_ints(out, "LOONGGPU_SPEC_ICMD32_%s_SOP" % cname(mop),
                  icmd["sops"][mop])
    for ring in sorted(port["rings"]):
        ring_spec = port["rings"][ring]
        if not isinstance(ring_spec, dict):
            continue
        emit_ints(out, "LOONGGPU_SPEC_RING_%s" % cname(ring), ring_spec)
    out.append("")

    scmd = yaml.safe_load(open(os.path.join(SPEC_DIR, "hardware", "lg200-scmd32.yaml")))
    out.append("/* lg200-scmd32.yaml: SCMD32 opcodes and fixed packet shapes */")
    emit_ints(out, "LOONGGPU_SPEC_SCMD32_OP", scmd["opcodes"])
    for name in sorted(scmd["packets"]):
        packet = scmd["packets"][name]
        out.append("#define LOONGGPU_SPEC_PACKET_%s_DWORDS %s" %
                   (cname(name), fmt(num(packet["dwords"]))))
        for index, field in enumerate(packet.get("fields", [])):
            field_name = field
            if isinstance(field, dict):
                field_name = field.get("name")
            if field_name:
                out.append("#define LOONGGPU_SPEC_PACKET_%s_%s %dU" %
                           (cname(name), cname(field_name), index))
    mqd = scmd["mqd"]
    out.append("#define LOONGGPU_SPEC_MQD_DWORDS %s" % fmt(num(mqd["dwords"])))
    for index, field in enumerate(mqd["fields"]):
        name = field.get("name") if isinstance(field, dict) else field
        out.append("#define LOONGGPU_SPEC_MQD_%s %dU" % (cname(name), index))
    out.append("")

    ih = yaml.safe_load(open(os.path.join(SPEC_DIR, "hardware", "lg200-ih.yaml")))
    out.append("/* lg200-ih.yaml: host interrupt pointer and interrupt ring */")
    out.append("#define LOONGGPU_SPEC_HOST_INT %s" %
               fmt(num(ih["host_int"]["register"])))
    for name, spec in sorted(ih["host_int"]["bits"].items()):
        emit_bitfield(out, "LOONGGPU_SPEC_HOST_INT", name, spec)
    out.append("#define LOONGGPU_SPEC_IH_RING_SIZE_BYTES %s" %
               fmt(num(ih["ih"]["ring_size_bytes"])))
    out.append("#define LOONGGPU_SPEC_IH_IV_BYTES %s" %
               fmt(num(ih["ih"]["iv_bytes"])))
    out.append("#define LOONGGPU_SPEC_IH_IV_DWORDS %s" %
               fmt(num(ih["ih"]["iv_dwords"])))
    for name, spec in sorted(ih["ih"]["iv_header"].items()):
        emit_bitfield(out, "LOONGGPU_SPEC_IH_IV", name, spec)
    out.append("")

    mmu = yaml.safe_load(open(os.path.join(SPEC_DIR, "hardware", "lg200-mmu.yaml")))
    out.append("/* lg200-mmu.yaml: MMU register block */")
    emit_ints(out, "LOONGGPU_SPEC_MMU", mmu["registers"])
    out.append("#define LOONGGPU_SPEC_MMU_VMID_STRIDE %s" %
               fmt(num(mmu["vmid_pgd"]["stride"])))
    out.append("#define LOONGGPU_SPEC_MMU_VMIDS %s" %
               fmt(num(mmu["vmid_pgd"]["vmids"])))
    out.append("#define LOONGGPU_SPEC_MMU_KERNEL_VMID %s" %
               fmt(num(mmu["vmid_pgd"]["kernel_vmid"])))
    out.append("")

    out.append("#endif /* _LOONGGPU_SPEC_H_ */")
    out.append("")
    return "\n".join(out)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check", action="store_true")
    parser.add_argument("--kernel-only", action="store_true",
                        help="operate only on this checkout; do not access a sibling Mesa tree")
    parser.add_argument("--mesa-output", default=MESA_OUT,
                        help="explicit Mesa generated-header destination")
    args = parser.parse_args()
    text = generate()
    outputs = (KERNEL_OUT,) if args.kernel_only else (KERNEL_OUT, os.path.abspath(args.mesa_output))

    if args.check:
        ok = True
        for path in outputs:
            if not os.path.exists(path):
                print("missing generated header: %s" % path)
                ok = False
                continue
            if open(path).read() != text:
                print("stale generated header: %s" % path)
                ok = False
        return 0 if ok else 1

    for path in outputs:
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "w") as handle:
            handle.write(text)
        print("wrote %s" % path)
    return 0


if __name__ == "__main__":
    sys.exit(main())
