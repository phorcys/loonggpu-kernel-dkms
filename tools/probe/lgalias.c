// SPDX-License-Identifier: MIT
/*
 * lgalias - E1/E1b poton: can two processes map the SAME VA to different BOs?
 *
 * This slice is deliberately dry-run: it submits NO GPU work (no user queue, no
 * ring writes, no doorbell).  It validates the preconditions of cases/E1.md:
 *
 *   1. Does the driver honour a user-requested VA?
 *      (loonggpu_va_range_alloc() with va_base_required != 0)
 *   2. Can the same numeric VA be mapped to a different BO per process?
 *      (run one instance per process, same --va-base)
 *   3. Is CPU read-back of the canary reliable?
 *      (the observation channel the GPU experiment would use)
 *
 * The GPU-side verdict of E1 ("does a canary written through the GPU in A show
 * up in B's BO?") needs a GPU write.  cases/E1.md plans a shader/kernel; the
 * shader-free alternative is a WB64
 * packet (LG2XX_SCMD32_OP_WB64, see lgkcd/kcd_packet_manager_lg2xx.c
 * pm_query_status()) in a user compute queue, which needs the KCD ACQUIRE_VM
 * path first.  Both are out of scope for this dry-run slice and are documented
 * in tools/probe/README.md; --submit is rejected on purpose so a typo cannot
 * start GPU work without the ticket the case requires.
 */

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <libdrm/loonggpu.h>
#include <libdrm/loonggpu_drm.h>

#define LG_PAGE_SIZE 65536u

static void usage(const char *argv0)
{
	fprintf(stderr,
		"usage: %s [--device PATH] [--role a|b] [--va-base HEX]\n"
		"          [--size BYTES] [--canary HEX] [--hold-ms N] [--verbose]\n"
		"\n"
		"dry-run only: maps one BO at --va-base and reads the canary back.\n"
		"Run it once per process with the same --va-base to check E1's precondition.\n",
		argv0);
}

static uint64_t parse_u64(const char *s, const char *what)
{
	char *end = NULL;
	unsigned long long v;

	errno = 0;
	v = strtoull(s, &end, 0);
	if (errno || !end || *end != '\0') {
		fprintf(stderr, "lgalias: bad %s: %s\n", what, s);
		exit(2);
	}
	return (uint64_t)v;
}

int main(int argc, char **argv)
{
	const char *device = "/dev/dri/renderD128";
	const char *role = "a";
	uint64_t va_base = 0x200000000ull;
	uint64_t size = LG_PAGE_SIZE;
	uint64_t canary = 0xA5A5A5A5A5A5A5A5ull;
	unsigned int hold_ms = 0;
	bool verbose = false;
	loonggpu_device_handle dev = NULL;
	loonggpu_bo_handle bo = NULL;
	loonggpu_va_handle va_handle = NULL;
	struct loonggpu_bo_alloc_request req = { 0 };
	uint64_t range_start = 0, range_end = 0;
	uint64_t va_got = 0;
	uint32_t major = 0, minor = 0;
	void *cpu = NULL;
	int fd, r, ret = 1;

	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--device") && i + 1 < argc)
			device = argv[++i];
		else if (!strcmp(argv[i], "--role") && i + 1 < argc)
			role = argv[++i];
		else if (!strcmp(argv[i], "--va-base") && i + 1 < argc)
			va_base = parse_u64(argv[++i], "va-base");
		else if (!strcmp(argv[i], "--size") && i + 1 < argc)
			size = parse_u64(argv[++i], "size");
		else if (!strcmp(argv[i], "--canary") && i + 1 < argc)
			canary = parse_u64(argv[++i], "canary");
		else if (!strcmp(argv[i], "--hold-ms") && i + 1 < argc)
			hold_ms = (unsigned int)parse_u64(argv[++i], "hold-ms");
		else if (!strcmp(argv[i], "--verbose"))
			verbose = true;
		else if (!strcmp(argv[i], "--submit")) {
			fprintf(stderr,
				"lgalias: --submit is not implemented in the dry-run slice.\n"
				"lgalias: E1 needs a GPU write (shader/kernel or a WB64 user queue);\n"
				"lgalias: see tools/probe/README.md and cases/E1.md, and run it\n"
				"lgalias: only with the case ticket.\n");
			return 2;
		} else if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) {
			usage(argv[0]);
			return 0;
		} else {
			usage(argv[0]);
			return 2;
		}
	}

	if (size == 0 || (size & (LG_PAGE_SIZE - 1)) || (va_base & (LG_PAGE_SIZE - 1))) {
		fprintf(stderr, "lgalias: size/va-base must be 64K aligned\n");
		return 2;
	}

	fd = open(device, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		fprintf(stderr, "lgalias: open %s: %s\n", device, strerror(errno));
		return 1;
	}

	r = loonggpu_device_initialize(fd, &major, &minor, &dev);
	if (r) {
		fprintf(stderr, "lgalias: loonggpu_device_initialize: %d (%s)\n",
			r, strerror(-r));
		goto out_fd;
	}

	if (verbose)
		fprintf(stderr, "lgalias: libdrm_loonggpu %u.%u on %s\n",
			major, minor, device);

	r = loonggpu_va_range_query(dev, loonggpu_gpu_va_range_general,
				    &range_start, &range_end);
	if (r) {
		fprintf(stderr, "lgalias: va_range_query: %d (%s)\n", r, strerror(-r));
		goto out_dev;
	}
	printf("role=%s va_range=[0x%" PRIx64 ",0x%" PRIx64 ") va_requested=0x%" PRIx64 "\n",
	       role, range_start, range_end, va_base);

	if (va_base < range_start || va_base + size > range_end) {
		fprintf(stderr, "lgalias: va-base 0x%" PRIx64 " outside the device VA range\n",
			va_base);
		goto out_dev;
	}

	req.alloc_size = size;
	req.phys_alignment = LG_PAGE_SIZE;
	req.preferred_heap = LOONGGPU_GEM_DOMAIN_GTT;
	r = loonggpu_bo_alloc(dev, &req, &bo);
	if (r) {
		fprintf(stderr, "lgalias: bo_alloc: %d (%s)\n", r, strerror(-r));
		goto out_dev;
	}

	/* Write the canary before the mapping exists: if the GPU write in the
	 * real experiment lands in this BO, the CPU read-back sees it here. */
	r = loonggpu_bo_cpu_map(bo, &cpu);
	if (r) {
		fprintf(stderr, "lgalias: bo_cpu_map: %d (%s)\n", r, strerror(-r));
		goto out_bo;
	}
	*(volatile uint64_t *)cpu = canary;
	*(volatile uint64_t *)((char *)cpu + 8) = 0;
	asm volatile("" ::: "memory");

	r = loonggpu_va_range_alloc(dev, loonggpu_gpu_va_range_general, size,
				    size, va_base, &va_got, &va_handle, 0);
	if (r) {
		fprintf(stderr, "lgalias: va_range_alloc(0x%" PRIx64 "): %d (%s)\n",
			va_base, r, strerror(-r));
		goto out_cpu;
	}
	printf("role=%s va_honoured=%s va_got=0x%" PRIx64 "\n",
	       role, va_got == va_base ? "yes" : "NO", va_got);

	r = loonggpu_bo_va_op(bo, 0, size, va_got,
			      LOONGGPU_VM_PAGE_READABLE | LOONGGPU_VM_PAGE_WRITEABLE,
			      LOONGGPU_VA_OP_MAP);
	if (r) {
		fprintf(stderr, "lgalias: bo_va_op(MAP 0x%" PRIx64 "): %d (%s)\n",
			va_got, r, strerror(-r));
		goto out_va;
	}

	asm volatile("" ::: "memory");
	printf("role=%s mapped_va=0x%" PRIx64 " bo_qword0=0x%016" PRIx64 " bo_qword1=0x%016" PRIx64 "\n",
	       role, va_got,
	       *(volatile uint64_t *)cpu,
	       *(volatile uint64_t *)((char *)cpu + 8));

	if (hold_ms)
		usleep(hold_ms * 1000u);

	printf("role=%s dry_run=ok gpu_work=none\n", role);
	ret = (va_got == va_base) ? 0 : 2;

	r = loonggpu_bo_va_op(bo, 0, size, va_got, 0, LOONGGPU_VA_OP_UNMAP);
	if (r && verbose)
		fprintf(stderr, "lgalias: bo_va_op(UNMAP): %d\n", r);

out_va:
	if (va_handle)
		loonggpu_va_range_free(va_handle);
out_cpu:
	if (bo)
		loonggpu_bo_cpu_unmap(bo);
out_bo:
	if (bo)
		loonggpu_bo_free(bo);
out_dev:
	loonggpu_device_deinitialize(dev);
out_fd:
	close(fd);
	return ret;
}
