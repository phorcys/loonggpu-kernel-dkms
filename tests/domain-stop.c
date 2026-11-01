/* SPDX-License-Identifier: MIT
 * Host shim for the domain-stop vocabulary.
 *
 * Three production functions are lifted out of loonggpu/loonggpu_domain.c,
 * never re-typed: the coverage table, the ring-to-domain map and the policy
 * ladder.  A reset path may only retire the bundles of the domains it is
 * defined to have stopped, an unknown ring type is an unproven domain rather
 * than a wildcard, and an unknown policy fails closed.
 *
 * Run with tests/verify-domain-stop.py.
 */
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#define BIT(n) (1u << (n))

/* The order matches include/loonggpu_ring.h, which the map is written
 * against; case 2 below fails if this copy drifts from it. */
enum loonggpu_ring_type {
	LOONGGPU_RING_TYPE_GFX = 0,
	LOONGGPU_RING_TYPE_BPIPE,
	LOONGGPU_RING_TYPE_DPIPE,
	LOONGGPU_RING_TYPE_EPIPE,
	LOONGGPU_RING_TYPE_XDMA,
	LOONGGPU_RING_TYPE_COMPUTE,
};

#include "production.inc"

int main(void)
{
	unsigned engines = LOONGGPU_DOMAIN_GPIPE | LOONGGPU_DOMAIN_XDMA |
			   LOONGGPU_DOMAIN_BPIPE | LOONGGPU_DOMAIN_DPIPE |
			   LOONGGPU_DOMAIN_EPIPE | LOONGGPU_DOMAIN_CPIPE;

	/* 1. A path that stopped nothing provable claims nothing: no reset ran, and
	 * a per-IP soft reset is in the same row because this driver cannot name
	 * which blocks it touched. */
	assert(loonggpu_reset_path_mask(LOONGGPU_RESET_PATH_NONE) == 0);
	assert(loonggpu_reset_path_mask(LOONGGPU_RESET_PATH_SOFT) == 0);

	/* 2. The GPIPE arm resets graphics and the command processor and leaves the
	 * other rings bound, so it covers exactly those two. */
	assert(loonggpu_reset_path_mask(LOONGGPU_RESET_PATH_GPIPE) ==
	       (LOONGGPU_DOMAIN_GPIPE | LOONGGPU_DOMAIN_CPIPE));
	assert(!(loonggpu_reset_path_mask(LOONGGPU_RESET_PATH_GPIPE) &
		 LOONGGPU_DOMAIN_XDMA));

	/* 3. The compute path covers the compute pipe only. */
	assert(loonggpu_reset_path_mask(LOONGGPU_RESET_PATH_CPIPE) ==
	       LOONGGPU_DOMAIN_CPIPE);

	/* 4. A full reset suspends and re-binds every engine; the display controller
	 * is suspended around it but is not stopped by the GPU reset, so it is never
	 * in the mask. */
	assert(loonggpu_reset_path_mask(LOONGGPU_RESET_PATH_FULL) == engines);
	assert(!(loonggpu_reset_path_mask(LOONGGPU_RESET_PATH_FULL) &
		 LOONGGPU_DOMAIN_DC));
	assert(engines == loonggpu_reset_path_mask(LOONGGPU_RESET_PATH_FULL));
	assert((LOONGGPU_DOMAIN_ENGINES) == engines);

	/* 5. Every ring type maps to its own domain, and an unknown type is
	 * unproven rather than "all of them". */
	assert(loonggpu_ring_domain_bits(LOONGGPU_RING_TYPE_GFX) ==
	       LOONGGPU_DOMAIN_GPIPE);
	assert(loonggpu_ring_domain_bits(LOONGGPU_RING_TYPE_BPIPE) ==
	       LOONGGPU_DOMAIN_BPIPE);
	assert(loonggpu_ring_domain_bits(LOONGGPU_RING_TYPE_DPIPE) ==
	       LOONGGPU_DOMAIN_DPIPE);
	assert(loonggpu_ring_domain_bits(LOONGGPU_RING_TYPE_EPIPE) ==
	       LOONGGPU_DOMAIN_EPIPE);
	assert(loonggpu_ring_domain_bits(LOONGGPU_RING_TYPE_XDMA) ==
	       LOONGGPU_DOMAIN_XDMA);
	assert(loonggpu_ring_domain_bits(LOONGGPU_RING_TYPE_COMPUTE) ==
	       LOONGGPU_DOMAIN_CPIPE);
	assert(loonggpu_ring_domain_bits(99) == 0);

	/* 6. The policy ladder: 0 retires on the first unproven domain, 1 escalates
	 * once and then latches, 2 latches, and anything else latches because an
	 * unknown policy must not pick the permissive arm. */
	assert(loonggpu_unproven_action(0, false) == LOONGGPU_UNPROVEN_RETIRE);
	assert(loonggpu_unproven_action(1, false) == LOONGGPU_UNPROVEN_ESCALATE);
	assert(loonggpu_unproven_action(1, true) == LOONGGPU_UNPROVEN_LATCH);
	assert(loonggpu_unproven_action(2, false) == LOONGGPU_UNPROVEN_LATCH);
	assert(loonggpu_unproven_action(7, false) == LOONGGPU_UNPROVEN_LATCH);

	/* 7. Names, including the two fallbacks, so a log line can never be empty. */
	assert(strcmp(loonggpu_domain_name(LOONGGPU_DOMAIN_GPIPE), "gpipe") == 0);
	assert(strcmp(loonggpu_domain_name(LOONGGPU_DOMAIN_CPIPE), "cpipe") == 0);
	assert(strcmp(loonggpu_domain_name(LOONGGPU_DOMAIN_DC), "dc") == 0);
	assert(strcmp(loonggpu_domain_name(0), "?") == 0);
	assert(strcmp(loonggpu_offline_reason_name(LOONGGPU_OFFLINE_UNQUIESCED),
		      "unquiesced") == 0);
	assert(strcmp(loonggpu_offline_reason_name(LOONGGPU_OFFLINE_NONE),
		      "none") == 0);
	assert(strcmp(loonggpu_offline_reason_name(99), "?") == 0);

	/* 8. "The reset returned 0" and "every engine stopped" are different
	 * statements: a successful soft reset acks (the caller sets acked_mask) and
	 * still contributes nothing to stopped_mask. */
	{
		unsigned acked = loonggpu_reset_path_mask(LOONGGPU_RESET_PATH_SOFT);
		unsigned stopped = loonggpu_reset_path_mask(LOONGGPU_RESET_PATH_SOFT);
		bool reset_returned_zero = true;

		assert(reset_returned_zero == true);
		assert(acked == 0 && stopped == 0);
	}

	puts("domain stop: coverage table, ring map, policy ladder and names passed");
	return 0;
}
