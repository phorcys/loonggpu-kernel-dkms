# Shared LG200 host contracts

`spec/hardware/*.yaml` records the source inputs for the shared host command,
firmware and VM geometry constants. Each entry retains its provenance and
unknowns. These are host/ring contracts, not shader ISA. Shader instruction
semantics remain defined by the external u-l-i-g instruction documentation;
the public ioctl layout remains in `include/uapi/drm/loonggpu_drm.h` and is
synchronized separately into Mesa.

The checked-in generated headers are:

- kernel: `include/generated/loonggpu_spec.h`
- Mesa: `src/loonggpu/common/loonggpu_spec.h`

From this component root:

```sh
spec/tools/spec.sh                         # regenerate both checkouts
spec/tools/spec.sh --check                 # read-only comparison of both
spec/tools/spec.sh --check --kernel-only   # standalone kernel checkout
spec/tools/spec.sh --mesa-output /path/to/mesa/src/loonggpu/common/loonggpu_spec.h
```

Regeneration requires Python and PyYAML and uses only the versioned YAML files;
it does not download a manual or require a vendor checkout. Ordinary builds use
the checked-in headers and do not invoke the generator. `--kernel-only` also
supports writing just the kernel header. Unknown arguments fail, rather than
silently switching a mistyped check into a write operation. The header digest
covers all five input files; it is an input identity, not proof of hardware
correctness or complete consumer coverage.

All 17 kernel SCMD32 enum values and the GPUVM page-table geometry/present bit
are checked against the generated constants during compilation. Mesa's MCS
builder checks the five shared NOP/WB32/WB64/DBAR/POLL opcodes. MCS STSCFG and
SBMT have different encodings from their GPIPE namesakes and are deliberately
not unified. `tests/verify-spec-consumers.py` compiles the actual headers and
rejects each single-constant drift; `--mesa-root` also checks the MCS assertions.
This is compile-time consistency, not firmware queue or hardware execution
validation. Command-port registers/status, MMU commands/register geometry, IH register and
vector/ring sizes, and all MQD member offsets are also compile-time checked.
The consumer check mutates one generated constant at a time and requires a
static assertion failure, not merely a compilation error.

`tests/verify-spec-wire.py` executes the actual six FWQ packet encoders, four
ring selectors and IH decoder on the host. It compares generated lengths and
field offsets, exercises every short/exact/spare capacity, checks surrounding
canaries and verifies that rejected calls do not modify the output. Full-width
walking-bit values are **encoding** cases, not claims that those addresses are
admitted or implemented by hardware. `--mutants` checks ten compiled incorrect
implementations at runtime. `tests/verify-spec-generator.py` covers 32-bit field
ranges, integer YAML bits, unknowns and nonliteral expressions.

`source-provenance.json` pins the source files used for the LG2XX ring additions
and vendor packet/MQD comparison. WB32's four-DW shape is explicitly attributed
to the existing v2 encoder, not to a vendor HIQ structure. Register offsets are
bytes; the historical 65536-byte prototype ring configuration is not generated
as a hardware limit or substituted for the current v2 default.

Unconsumed documentary values (for example BOOT/RUN status, unused MMU
registers, ZIP and CPIPE doorbell commands) are not given fake consumers. This
coverage does not validate command-port sequencing, native firmware queues,
MMU isolation, DMA stopping, or an instruction's semantics. The complete generated-value inventory is `consumer-coverage.tsv`. It records
164 constants: 86 kernel compile-time comparisons, 58 additional wire-oracle
uses and 20 documentary values without a direct consumer. Seven constants also
have Mesa comparisons. `verify-spec-consumers.py` checks the inventory against
the generated names/values and actual assertion scopes. For an executable
coverage audit, run:

```sh
python3 tests/verify-spec-wire.py --spec-audit /tmp/loonggpu-spec-audit.json
```

The audit mutates each generated constant separately, compiles and runs the
actual fixture, and checks the inventory's wire/documentary classifications.
For masks it flips a selected bit: adding one may change only ignored low bits.
The packet oracle starts with a nonzero sentinel so a missing/moved reserved
field cannot disappear into a default zero. These checks establish numeric
consumer coverage, not the hardware contracts named above. New hardware facts
or consumers must update this inventory with their appropriate validation.

The VM input records the manual's 40-bit **virtual** address space and eight
process slots, plus the established 16 KiB / three-level software layout.
The old PTE mask `0x000000fffffff000` incorrectly conflated virtual address
width with the physical/routing payload and included bits 13:12. It had no
production consumer and is no longer generated. The hardware's full PTE address
mask is `UNRESOLVED`: the existing encoder preserves bits 63:14 and the current
non-RAM VRAM path uses bit 48, but that does not prove every higher bit is
implemented. This correction does not change the production encoder or invent
new hardware address support. Similarly, the present-bit comparison is not
proof of execute-disable, cache policy or command privilege enforcement.


The manual's eight graphics/compute processes and v2's current eight VMID slots
are recorded separately. The pinned vendor VMID array has four entries; this
alone neither proves a four-slot hardware limit nor validates all eight v2
slots. The static comparison preserves the current v2 software contract;
complete VMID admission, isolation and retirement remain GPUVM validation work.
Likewise, VRAM bus-address validation is not a consumer of the virtual-address
width merely because both currently use the number 40. IH HOST_INT vector
counts become dword indexes by multiplying by four, or byte offsets by sixteen;
the YAML now states the units explicitly.
