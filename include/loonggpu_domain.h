/* SPDX-License-Identifier: MIT */
#ifndef __LOONGGPU_DOMAIN_H__
#define __LOONGGPU_DOMAIN_H__

/*
 * Which execution domains a reset actually stopped.
 *
 * A reset returning 0 is an acknowledgement, not evidence that the DMA of every
 * engine has drained.  The acknowledgement, the set of domains the reset path
 * is defined to have stopped, and the later known-good control test are three
 * separate facts, and a consumer may act only on the third: retiring an access
 * bundle means claiming the engine that reads that memory has stopped.
 *
 * Domains are the units the hardware can be stopped in, not the units the
 * driver happens to have rings for: a display controller keeps scanning out
 * while the GPU is reset, and its completion path does not run through a
 * reservation.
 */
#define LOONGGPU_DOMAIN_GPIPE		BIT(0)	/* gfx ring, graphics pipe */
#define LOONGGPU_DOMAIN_XDMA		BIT(1)	/* copy engine, page-table updates */
#define LOONGGPU_DOMAIN_BPIPE		BIT(2)
#define LOONGGPU_DOMAIN_DPIPE		BIT(3)
#define LOONGGPU_DOMAIN_EPIPE		BIT(4)
#define LOONGGPU_DOMAIN_CPIPE		BIT(5)	/* compute pipe and its firmware */
#define LOONGGPU_DOMAIN_DC		BIT(6)	/* display controller */

#define LOONGGPU_DOMAIN_ENGINES \
	(LOONGGPU_DOMAIN_GPIPE | LOONGGPU_DOMAIN_XDMA | LOONGGPU_DOMAIN_BPIPE | \
	 LOONGGPU_DOMAIN_DPIPE | LOONGGPU_DOMAIN_EPIPE | LOONGGPU_DOMAIN_CPIPE)

/*
 * Which reset ran.  A path is listed only if the driver can say what it
 * touches: a per-IP soft reset does not prove that any engine's queue drained.
 */
enum loonggpu_reset_path {
	LOONGGPU_RESET_PATH_NONE = 0,
	/* loonggpu_asic_reset() with the other rings left bound: the graphics
	 * pipe and the command processor are reset, and nothing re-binds the
	 * other rings afterwards (see loonggpu_device_gpu_recover()).
	 */
	LOONGGPU_RESET_PATH_GPIPE,
	/* The compute pipe alone. */
	LOONGGPU_RESET_PATH_CPIPE,
	/* loonggpu_device_reset(): every IP block suspended, the ASIC reset, then
	 * phase1/phase2 resume re-binds every ring.
	 */
	LOONGGPU_RESET_PATH_FULL,
	/* An IP block's own soft reset.  No engine-wide claim follows from it. */
	LOONGGPU_RESET_PATH_SOFT,
};

/*
 * What to do with a ring that still holds an access bundle in a domain the
 * reset did not prove stopped.
 *
 *   RETIRE   treat the reset as covering every engine: the bundle is retired
 *            and the ring can be admitted again.  Only correct when the reset
 *            really did replace the whole pipe.
 *   ESCALATE ask for a full reset (the one-shot force_full_reset escalation
 *            used for a failed gate) instead of guessing.
 *   LATCH    close admission with LOONGGPU_OFFLINE_UNQUIESCED and leave the
 *            bundles where they are.  Nothing may reuse that memory.
 */
enum loonggpu_unproven_action {
	LOONGGPU_UNPROVEN_RETIRE = 0,
	LOONGGPU_UNPROVEN_ESCALATE,
	LOONGGPU_UNPROVEN_LATCH,
};

/* Why a device instance is terminal.  Recorded, printed, and never inferred. */
enum loonggpu_offline_reason {
	LOONGGPU_OFFLINE_NONE = 0,
	LOONGGPU_OFFLINE_RESET_FAILED,		/* the reset itself reported failure */
	LOONGGPU_OFFLINE_CONTROL_FAILED,	/* reset ok, the known-good test was not */
	LOONGGPU_OFFLINE_UNQUIESCED,		/* a domain's stop could not be proven */
	LOONGGPU_OFFLINE_ADMISSION_FAILED,	/* admission could not be re-opened */
};

unsigned loonggpu_reset_path_mask(enum loonggpu_reset_path path);
unsigned loonggpu_ring_domain_bits(unsigned ring_type);
const char *loonggpu_domain_name(unsigned domain);
enum loonggpu_unproven_action loonggpu_unproven_action(unsigned policy,
						      bool escalated);
const char *loonggpu_offline_reason_name(enum loonggpu_offline_reason reason);

#endif
