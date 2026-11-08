/* SPDX-License-Identifier: MIT */
/*
 * LG2XX stream command (SCMD32) encoding.
 *
 * One 32-bit word: an 8-bit opcode and 24 bits of configuration.  This is the
 * ABI the firmware consumes; it is shared by every emitter (kernel ring, KCD
 * packet manager, user queue builder), so it lives in one header and every
 * builder asserts the same sizes.
 *
 * Source: spec/hardware/lg200-scmd32.yaml (mirrored from the prototype's
 * include/loonggpu_scmd.h).  Opcode meanings beyond NOP/VM_BIND are [CODE];
 * EXP-09 established that the firmware consumes 0x84 and does not reject
 * unknown opcodes, which is why the driver may not rely on firmware
 * validation for the payload.
 */
#ifndef _LOONGGPU_SCMD_H_
#define _LOONGGPU_SCMD_H_

#include <linux/bits.h>
#include <linux/types.h>

#include "generated/loonggpu_spec.h"

#define LOONGGPU_SCMD32(op, cfg) \
	(((u32)(op) & 0xFFu) | (((u32)(cfg) & 0xFFFFFFu) << 8))

enum loonggpu_scmd32_op {
	LOONGGPU_SCMD32_OP_NOP		= 0x00,
	LOONGGPU_SCMD32_OP_STSCFG	= 0x01,
	LOONGGPU_SCMD32_OP_SBMT		= 0x03,
	LOONGGPU_SCMD32_OP_VMID		= 0x0F,
	LOONGGPU_SCMD32_OP_WB32		= 0x10,
	LOONGGPU_SCMD32_OP_WB64		= 0x11,
	LOONGGPU_SCMD32_OP_ENVT		= 0x12,
	LOONGGPU_SCMD32_OP_INTR		= 0x14,
	LOONGGPU_SCMD32_OP_DBAR		= 0x16,
	LOONGGPU_SCMD32_OP_IB		= 0x80,
	LOONGGPU_SCMD32_OP_WREG		= 0x81,
	LOONGGPU_SCMD32_OP_POLL		= 0x83,
	LOONGGPU_SCMD32_OP_VM_BIND	= 0x84,
	LOONGGPU_SCMD32_OP_MAP_PROCESS	= 0xE0,
	LOONGGPU_SCMD32_OP_MAP_QUEUE	= 0xE2,
	LOONGGPU_SCMD32_OP_UNMAP_QUEUE	= 0xE3,
	LOONGGPU_SCMD32_OP_DOORBELL	= 0xE4,
};

/* Encoding checks: the opcode must never leak into the config bits. */
_Static_assert(LOONGGPU_SCMD32(0x84, 0) == 0x84, "SCMD32 encoding");
_Static_assert(LOONGGPU_SCMD32(0x00, 0xFFFFFF) == 0xFFFFFF00, "SCMD32 cfg");
_Static_assert(LOONGGPU_SCMD32(0x100, 0) == 0x00, "opcode is 8 bits");

/*
 * The enum above and spec/hardware/lg200-scmd32.yaml must not drift.  Both
 * sides are checked here rather than trusting the generator to be run.
 */
_Static_assert(LOONGGPU_SCMD32_OP_NOP == LOONGGPU_SPEC_SCMD32_OP_NOP,
	       "SCMD32 NOP");
_Static_assert(LOONGGPU_SCMD32_OP_STSCFG == LOONGGPU_SPEC_SCMD32_OP_STSCFG,
	       "SCMD32 STSCFG");
_Static_assert(LOONGGPU_SCMD32_OP_SBMT == LOONGGPU_SPEC_SCMD32_OP_SBMT,
	       "SCMD32 SBMT");
_Static_assert(LOONGGPU_SCMD32_OP_VMID == LOONGGPU_SPEC_SCMD32_OP_VMID,
	       "SCMD32 VMID");
_Static_assert(LOONGGPU_SCMD32_OP_WB32 == LOONGGPU_SPEC_SCMD32_OP_WB32,
	       "SCMD32 WB32");
_Static_assert(LOONGGPU_SCMD32_OP_WB64 == LOONGGPU_SPEC_SCMD32_OP_WB64,
	       "SCMD32 WB64");
_Static_assert(LOONGGPU_SCMD32_OP_ENVT == LOONGGPU_SPEC_SCMD32_OP_ENVT,
	       "SCMD32 ENVT");
_Static_assert(LOONGGPU_SCMD32_OP_INTR == LOONGGPU_SPEC_SCMD32_OP_INTR,
	       "SCMD32 INTR");
_Static_assert(LOONGGPU_SCMD32_OP_DBAR == LOONGGPU_SPEC_SCMD32_OP_DBAR,
	       "SCMD32 DBAR");
_Static_assert(LOONGGPU_SCMD32_OP_IB == LOONGGPU_SPEC_SCMD32_OP_IB,
	       "SCMD32 IB");
_Static_assert(LOONGGPU_SCMD32_OP_WREG == LOONGGPU_SPEC_SCMD32_OP_WREG,
	       "SCMD32 WREG");
_Static_assert(LOONGGPU_SCMD32_OP_POLL == LOONGGPU_SPEC_SCMD32_OP_POLL,
	       "SCMD32 POLL");
_Static_assert(LOONGGPU_SCMD32_OP_VM_BIND == LOONGGPU_SPEC_SCMD32_OP_VM_BIND,
	       "SCMD32 VM_BIND");
_Static_assert(LOONGGPU_SCMD32_OP_MAP_PROCESS == LOONGGPU_SPEC_SCMD32_OP_MAP_PROCESS,
	       "SCMD32 MAP_PROCESS");
_Static_assert(LOONGGPU_SCMD32_OP_MAP_QUEUE == LOONGGPU_SPEC_SCMD32_OP_MAP_QUEUE,
	       "SCMD32 MAP_QUEUE");
_Static_assert(LOONGGPU_SCMD32_OP_UNMAP_QUEUE == LOONGGPU_SPEC_SCMD32_OP_UNMAP_QUEUE,
	       "SCMD32 UNMAP_QUEUE");
_Static_assert(LOONGGPU_SCMD32_OP_DOORBELL == LOONGGPU_SPEC_SCMD32_OP_DOORBELL,
	       "SCMD32 DOORBELL");

#endif /* _LOONGGPU_SCMD_H_ */
