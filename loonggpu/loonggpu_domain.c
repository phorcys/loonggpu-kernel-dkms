// SPDX-License-Identifier: GPL-2.0
#include "loonggpu.h"   /* enum loonggpu_ring_type */

#include "loonggpu_domain.h"

/*
 * The coverage table: one row per reset path the driver can take, with the
 * reason the set is what it is.  A reset returning 0 does not by itself mean
 * that every ring may be retired.
 */
unsigned loonggpu_reset_path_mask(enum loonggpu_reset_path path)
{
	switch (path) {
	case LOONGGPU_RESET_PATH_GPIPE:
		/*
		 * The ASIC reset drops the graphics pipe and the command
		 * processor; the other rings stay bound and no phase2 re-binds
		 * them afterwards, so a CP firmware reload here stops their
		 * fetch for good.  Hence graphics and compute only.
		 */
		return LOONGGPU_DOMAIN_GPIPE | LOONGGPU_DOMAIN_CPIPE;
	case LOONGGPU_RESET_PATH_CPIPE:
		return LOONGGPU_DOMAIN_CPIPE;
	case LOONGGPU_RESET_PATH_FULL:
		/*
		 * loonggpu_device_reset() suspends every IP block, resets the
		 * ASIC and resumes: every engine was suspended and is re-bound,
		 * which is the strongest evidence this driver can produce.  DC is
		 * deliberately absent - the display controller is suspended and
		 * resumed around the reset, but its scanout is not stopped by the
		 * GPU reset, and its completions do not travel through a
		 * reservation.
		 */
		return LOONGGPU_DOMAIN_ENGINES;
	case LOONGGPU_RESET_PATH_SOFT:
		/*
		 * A per-IP soft reset.  It may well stop the engine whose block
		 * ran, but the driver cannot name which blocks did, and an
		 * unproven domain stays 0.
		 */
		return 0;
	case LOONGGPU_RESET_PATH_NONE:
	default:
		return 0;
	}
}

unsigned loonggpu_ring_domain_bits(unsigned ring_type)
{
	switch (ring_type) {
	case LOONGGPU_RING_TYPE_GFX:
		return LOONGGPU_DOMAIN_GPIPE;
	case LOONGGPU_RING_TYPE_BPIPE:
		return LOONGGPU_DOMAIN_BPIPE;
	case LOONGGPU_RING_TYPE_DPIPE:
		return LOONGGPU_DOMAIN_DPIPE;
	case LOONGGPU_RING_TYPE_EPIPE:
		return LOONGGPU_DOMAIN_EPIPE;
	case LOONGGPU_RING_TYPE_XDMA:
		return LOONGGPU_DOMAIN_XDMA;
	case LOONGGPU_RING_TYPE_COMPUTE:
		return LOONGGPU_DOMAIN_CPIPE;
	default:
		/* An unknown ring type is an unproven domain, never a wildcard. */
		return 0;
	}
}

const char *loonggpu_domain_name(unsigned domain)
{
	switch (domain) {
	case LOONGGPU_DOMAIN_GPIPE:
		return "gpipe";
	case LOONGGPU_DOMAIN_XDMA:
		return "xdma";
	case LOONGGPU_DOMAIN_BPIPE:
		return "bpipe";
	case LOONGGPU_DOMAIN_DPIPE:
		return "dpipe";
	case LOONGGPU_DOMAIN_EPIPE:
		return "epipe";
	case LOONGGPU_DOMAIN_CPIPE:
		return "cpipe";
	case LOONGGPU_DOMAIN_DC:
		return "dc";
	default:
		return "?";
	}
}

/*
 * Map the unproven-domain policy to an action:
 *
 *   0  retire, correct only when the reset really replaced every engine
 *   1  escalate once to a full reset, then latch
 *   2  latch immediately
 *   other  latch, so an unknown policy fails closed instead of picking the
 *          permissive arm by accident
 */
enum loonggpu_unproven_action loonggpu_unproven_action(unsigned policy,
						      bool escalated)
{
	switch (policy) {
	case 0:
		return LOONGGPU_UNPROVEN_RETIRE;
	case 1:
		return escalated ? LOONGGPU_UNPROVEN_LATCH
				 : LOONGGPU_UNPROVEN_ESCALATE;
	case 2:
		return LOONGGPU_UNPROVEN_LATCH;
	default:
		return LOONGGPU_UNPROVEN_LATCH;
	}
}

const char *loonggpu_offline_reason_name(enum loonggpu_offline_reason reason)
{
	switch (reason) {
	case LOONGGPU_OFFLINE_NONE:
		return "none";
	case LOONGGPU_OFFLINE_RESET_FAILED:
		return "reset-failed";
	case LOONGGPU_OFFLINE_CONTROL_FAILED:
		return "control-failed";
	case LOONGGPU_OFFLINE_UNQUIESCED:
		return "unquiesced";
	case LOONGGPU_OFFLINE_ADMISSION_FAILED:
		return "admission-failed";
	default:
		return "?";
	}
}
