/* SPDX-License-Identifier: MIT
 * Host shim for the vmid handover record.
 *
 * The fault dump can only answer "did the handover wait?" if the handover path
 * records it, so the recorder is tested on its own: the fields, the ring
 * wrapping, and the two flags that carry the answer.
 *
 * Run with tests/verify-vmid-handover.py.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t u8;
typedef uint32_t u32;
typedef uint64_t u64;

#define BIT(n) (1u << (n))
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, v) ((x) = (v))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define lower_32_bits(x) ((u32)(x))

static u64 fake_now = 1000000000ull;
static inline u64 ktime_get_ns(void) { return fake_now; }

struct loonggpu_device {
	struct {
		u64	ts_ns;
		u32	vmid;
		u32	prev_owner;
		u32	new_owner;
		u32	prev_pasid;
		u32	new_pasid;
		bool	waited;
		bool	all_rings;
	} vmid_handover[8];
	unsigned int vmid_handover_pos;
};

#include "production.inc"

static int failures;

static void check(bool ok, const char *name, const char *detail)
{
	printf("{\"case\":\"%s\",\"result\":\"%s\"}\n", name, ok ? "pass" : "fail");
	if (!ok) {
		printf("  %s\n", detail ? detail : "");
		failures++;
	}
}

int main(void)
{
	struct loonggpu_device adev;

	memset(&adev, 0, sizeof(adev));

	loonggpu_vmid_note_handover(&adev, 3, 0x11, 0x22, 100, 200, true, true);
	check(adev.vmid_handover_pos == 1 && adev.vmid_handover[0].vmid == 3 &&
	      adev.vmid_handover[0].prev_owner == 0x11 &&
	      adev.vmid_handover[0].new_owner == 0x22 &&
	      adev.vmid_handover[0].prev_pasid == 100 &&
	      adev.vmid_handover[0].new_pasid == 200 &&
	      adev.vmid_handover[0].waited && adev.vmid_handover[0].all_rings,
	      "recorded", "the first handover is stored with its answer");

	/* A waited handover and a not-waited one must be distinguishable: that is
	 * the whole point of the field. */
	loonggpu_vmid_note_handover(&adev, 4, 0x33, 0x44, 300, 400, false, false);
	check(adev.vmid_handover[1].waited == false && adev.vmid_handover[1].all_rings == false,
	      "answers-differ", "a handover that found nothing to wait for says so");

	/* Wrapping: ten records into eight slots keeps the newest eight. */
	for (unsigned i = 0; i < 10; i++)
		loonggpu_vmid_note_handover(&adev, 10 + i, 0, 0, 0, 0, true, true);
	check(adev.vmid_handover_pos == 12,
	      "position-counts", "the position keeps counting past the ring");
	{
		unsigned pos = adev.vmid_handover_pos % 8;
		unsigned newest = (pos + 8 - 1) % 8;

		check(adev.vmid_handover[newest].vmid == 19,
		      "wraps", "the newest record overwrote the oldest slot");
	}

	fake_now += 5000000ull;
	loonggpu_vmid_note_handover(&adev, 5, 0, 0, 0, 0, true, false);
	{
		unsigned pos = adev.vmid_handover_pos % 8;
		unsigned newest = (pos + 8 - 1) % 8;

		check(adev.vmid_handover[newest].ts_ns == fake_now,
		      "timestamped", "the record carries the time it was taken");
	}

	/* A NULL device must not fault: the recorder is called from a path that
	 * already dereferences the device, but it is not this function's job to
	 * assume that. */
	loonggpu_vmid_note_handover(NULL, 1, 0, 0, 0, 0, true, true);
	check(true, "null-device", "a missing device is ignored, not dereferenced");

	printf("{\"case\":\"vmid-handover\",\"result\":\"%s\",\"failures\":%d}\n",
	       failures ? "fail" : "pass", failures);
	return failures ? 1 : 0;
}
