/* SPDX-License-Identifier: MIT
 * Deterministic host shim for the queue mapper and for ring admission.
 *
 * Everything that decides "does this engine exist" and "may new work go here"
 * is production code extracted from loonggpu/loonggpu_queue_mgr.c and
 * loonggpu/loonggpu_ring.c into production.inc by
 * tests/verify-ring-readiness.py.  This file supplies only the environment:
 * the field layout those functions read, a counting mutex, logging sinks and
 * the LRU policy the mapper calls into.  No DRM node, no MMIO, no module load,
 * no GPU commands.
 *
 * Run with tests/verify-ring-readiness.py.
 */
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint32_t u32;
typedef uint64_t u64;

#define LOONGGPU_MAX_RINGS 21
#define LOONGGPU_MAX_IP_NUM 16
#define LOONGGPU_MAX_GFX_RINGS 1
#define LOONGGPU_MAX_XDMA_INSTANCES 2

/* Values from include/loonggpu_drm.h; the mapper switches on them. */
#define LOONGGPU_HW_IP_GFX 0
#define LOONGGPU_HW_IP_COMPUTE 1
#define LOONGGPU_HW_IP_DMA 2
#define LOONGGPU_HW_IP_DPIPE 5
#define LOONGGPU_HW_IP_EPIPE 6
#define LOONGGPU_HW_IP_BPIPE 8

enum loonggpu_ring_type {
	LOONGGPU_RING_TYPE_GFX,
	LOONGGPU_RING_TYPE_BPIPE,
	LOONGGPU_RING_TYPE_DPIPE,
	LOONGGPU_RING_TYPE_EPIPE,
	LOONGGPU_RING_TYPE_XDMA,
	LOONGGPU_RING_TYPE_COMPUTE,
};

struct loonggpu_ring_funcs {
	enum loonggpu_ring_type type;
	int (*parse_cs)(void *parser, uint32_t ib_idx);
};

struct loonggpu_device;

struct loonggpu_ring {
	struct loonggpu_device *adev;
	const struct loonggpu_ring_funcs *funcs;
	u32 idx;
	bool ready;
	bool scheduler_stopped;
	char name[16];
};

struct loonggpu_gfx {
	struct loonggpu_ring gfx_ring[LOONGGPU_MAX_GFX_RINGS];
	unsigned num_gfx_rings;
};

struct loonggpu_xdma_instance {
	struct loonggpu_ring ring;
};

struct loonggpu_xdma {
	struct loonggpu_xdma_instance instance[LOONGGPU_MAX_XDMA_INSTANCES];
	int num_instances;
};

struct loonggpu_bpipe {
	struct loonggpu_ring ring;
};

struct loonggpu_dpipe {
	struct loonggpu_ring ring;
};

struct loonggpu_epipe {
	struct loonggpu_ring ring;
};

struct loonggpu_device {
	struct loonggpu_gfx gfx;
	struct loonggpu_xdma xdma;
	struct loonggpu_bpipe bpipe;
	struct loonggpu_dpipe dpipe;
	struct loonggpu_epipe epipe;
	struct loonggpu_ring *rings[LOONGGPU_MAX_RINGS];
	unsigned num_rings;
};

struct mutex {
	int held;
};

struct loonggpu_queue_mapper {
	int hw_ip;
	struct mutex lock;
	/* protected by lock */
	struct loonggpu_ring *queue_map[LOONGGPU_MAX_RINGS];
};

struct loonggpu_queue_mgr {
	struct loonggpu_queue_mapper mapper[LOONGGPU_MAX_IP_NUM];
};

/* --- environment ------------------------------------------------------- */

static int verbose;
static int mutex_errors;
static int warn_count;
static int lru_calls;

static void mutex_init(struct mutex *m)
{
	m->held = 0;
}

static void mutex_lock(struct mutex *m)
{
	if (m->held)
		mutex_errors++;
	m->held++;
}

static void mutex_unlock(struct mutex *m)
{
	if (!m->held)
		mutex_errors++;
	m->held--;
}

/* WARN_ON() is a macro in the kernel and accepts any scalar, including the
 * pointer the mapper uses to detect a double map. */
#define WARN_ON(condition) \
	(__builtin_expect(!!(condition), 0) ? (warn_count++, true) : false)

#define READ_ONCE(x) (*(volatile __typeof__(x) *)&(x))
#define DRM_DEBUG(fmt, ...) \
	do { if (verbose) fprintf(stderr, "[debug] " fmt, ##__VA_ARGS__); } while (0)
#define DRM_ERROR(fmt, ...) \
	do { fprintf(stderr, "[error] " fmt, ##__VA_ARGS__); } while (0)

/* The LRU policy is a different function with its own owner; the mapper only
 * has to consume its answer, so the shim decides what the policy returns. */
static struct loonggpu_ring *lru_result;
static int lru_error;

int loonggpu_ring_lru_get(struct loonggpu_device *adev, int type,
			  int *blacklist, int num_blacklist,
			  bool lru_pipe_order, struct loonggpu_ring **ring)
{
	lru_calls++;
	if (lru_error)
		return lru_error;
	*ring = lru_result;
	return 0;
}

#include "production.inc"

/* --- helpers ----------------------------------------------------------- */

/* The registration step of loonggpu_ring_init() (ring.c): link the ring into
 * adev->rings[] and give it an index.  Everything the code under test reads is
 * produced by this call. */
static void host_ring_register(struct loonggpu_device *adev,
			       struct loonggpu_ring *ring, const char *name)
{
	ring->adev = adev;
	ring->idx = adev->num_rings++;
	adev->rings[ring->idx] = ring;
	snprintf(ring->name, sizeof(ring->name), "%s", name);
}

static const struct loonggpu_ring_funcs host_funcs = {
	.type = LOONGGPU_RING_TYPE_GFX,
	.parse_cs = NULL,
};

static int failures;
static int funcs_derefs;

static void check(bool ok, const char *name, const char *detail)
{
	printf("{\"case\":\"%s\",\"result\":\"%s\",\"detail\":\"%s\"}\n",
	       name, ok ? "pass" : "fail", detail ? detail : "");
	if (!ok)
		failures++;
}

/*
 * Mirrors the order in loonggpu_cs_ib_fill(): resolve the engine, ask whether a
 * new submission may use it, and only then touch ring->funcs.  It exists to
 * count how often a caller reaches the dereference, not to reimplement the CS
 * path; verify-ring-readiness.py pins the same order in the real function.
 */
static int simulated_submit(struct loonggpu_device *adev,
			    struct loonggpu_queue_mgr *mgr,
			    u32 ip, u32 instance, u32 ring_id,
			    struct loonggpu_ring **resolved)
{
	struct loonggpu_ring *ring = NULL;
	int r;

	r = loonggpu_queue_mgr_map(adev, mgr, ip, instance, ring_id, &ring);
	if (resolved)
		*resolved = ring;
	if (r)
		return r;

	r = loonggpu_ring_check_submit(ring);
	if (r)
		return r;

	/* The production dereference: only reachable for an admitted ring. */
	if (ring->funcs->parse_cs)
		funcs_derefs++;
	else
		funcs_derefs++;
	return 0;
}

static void fresh_device(struct loonggpu_device *adev)
{
	memset(adev, 0, sizeof(*adev));
}

/* LG200: common, mmu, zip, ih, dc, gfx, xdma, bpipe.  No DPIPE/EPIPE block. */
static void lg200(struct loonggpu_device *adev, struct loonggpu_queue_mgr *mgr)
{
	fresh_device(adev);
	host_ring_register(adev, &adev->gfx.gfx_ring[0], "gfx");
	host_ring_register(adev, &adev->xdma.instance[0].ring, "xdma0");
	host_ring_register(adev, &adev->bpipe.ring, "bpipe");
	adev->gfx.num_gfx_rings = LOONGGPU_MAX_GFX_RINGS;
	adev->xdma.num_instances = 1;
	adev->gfx.gfx_ring[0].funcs = &host_funcs;
	adev->gfx.gfx_ring[0].ready = true;
	adev->xdma.instance[0].ring.funcs = &host_funcs;
	adev->xdma.instance[0].ring.ready = true;
	adev->bpipe.ring.funcs = &host_funcs;
	adev->bpipe.ring.ready = true;
	/* The IP block publishes the function table before ring_init(). */
	adev->dpipe.ring.funcs = &host_funcs;
	adev->epipe.ring.funcs = &host_funcs;
	loonggpu_queue_mgr_init(adev, mgr);
}

/* LG100: common, mmu, zip, ih, dc, gfx, xdma.  No BPIPE block. */
static void lg100(struct loonggpu_device *adev, struct loonggpu_queue_mgr *mgr)
{
	fresh_device(adev);
	host_ring_register(adev, &adev->gfx.gfx_ring[0], "gfx");
	host_ring_register(adev, &adev->xdma.instance[0].ring, "xdma0");
	adev->gfx.num_gfx_rings = LOONGGPU_MAX_GFX_RINGS;
	adev->xdma.num_instances = 1;
	adev->gfx.gfx_ring[0].funcs = &host_funcs;
	adev->gfx.gfx_ring[0].ready = true;
	adev->xdma.instance[0].ring.funcs = &host_funcs;
	adev->xdma.instance[0].ring.ready = true;
	/* bpipe_early_init() never ran on this part: no funcs, no registration. */
	loonggpu_queue_mgr_init(adev, mgr);
}

int main(int argc, char **argv)
{
	struct loonggpu_device adev;
	struct loonggpu_queue_mgr mgr;
	struct loonggpu_ring *ring = NULL;
	int r;

	verbose = argc > 1 && !strcmp(argv[1], "--verbose");

	/* C1: a registered, ready GFX ring works. */
	lg200(&adev, &mgr);
	r = loonggpu_queue_mgr_map(&adev, &mgr, LOONGGPU_HW_IP_GFX, 0, 0, &ring);
	check(r == 0 && ring == &adev.gfx.gfx_ring[0],
	      "gfx-legal",
	      r == 0 ? "mapped the registered GFX ring" : "registered GFX ring refused");
	{
		int cs = loonggpu_ring_check_submit(ring);
		check(cs == 0, "gfx-ready", "ready ring admits new work");
	}

	/* C2: LG200 has no DPIPE/EPIPE block, so no ring may be handed out for
	 * them: cs_ib_fill() would read funcs->parse_cs from a block that never
	 * published one. */
	r = simulated_submit(&adev, &mgr, LOONGGPU_HW_IP_DPIPE, 0, 0, &ring);
	check(r == -ENODEV && ring == NULL,
	      "dpipe-absent",
	      r == -ENODEV ? "absent DPIPE refused before any funcs dereference"
			   : "absent DPIPE still yielde a ring");
	r = simulated_submit(&adev, &mgr, LOONGGPU_HW_IP_EPIPE, 0, 0, &ring);
	check(r == -ENODEV && ring == NULL, "epipe-absent",
	      r == -ENODEV ? "absent EPIPE refused" : "absent EPIPE not refused");

	/* C4: LG100 has no BPIPE block and no funcs published at all. */
	lg100(&adev, &mgr);
	r = simulated_submit(&adev, &mgr, LOONGGPU_HW_IP_BPIPE, 0, 0, &ring);
	check(r == -ENODEV && ring == NULL, "lg100-bpipe-absent",
	      r == -ENODEV ? "absent BPIPE refused" : "absent BPIPE not refused");

	/* C5: unknown IP, out-of-range IP, instance and ring indexes. */
	lg200(&adev, &mgr);
	r = loonggpu_queue_mgr_map(&adev, &mgr, LOONGGPU_MAX_IP_NUM, 0, 0, &ring);
	check(r == -EINVAL && ring == NULL, "ip-out-of-range",
	      "ip index == LOONGGPU_MAX_IP_NUM rejected");
	r = loonggpu_queue_mgr_map(&adev, &mgr, 11, 0, 0, &ring);
	check(r == -EINVAL, "ip-unknown", "unused ip slot rejected");
	r = loonggpu_queue_mgr_map(&adev, &mgr, LOONGGPU_HW_IP_GFX, 1, 0, &ring);
	check(r == -EINVAL, "instance", "instance != 0 rejected");
	r = loonggpu_queue_mgr_map(&adev, &mgr, LOONGGPU_HW_IP_GFX, 0,
				   LOONGGPU_MAX_RINGS, &ring);
	check(r == -EINVAL, "ring-bound", "ring >= LOONGGPU_MAX_RINGS rejected");
	r = loonggpu_queue_mgr_map(&adev, &mgr, LOONGGPU_HW_IP_GFX, 0, 1, &ring);
	check(r == -EINVAL, "gfx-ring-count", "ring >= num_gfx_rings rejected");
	r = loonggpu_queue_mgr_map(&adev, &mgr, LOONGGPU_HW_IP_COMPUTE, 0, 0, &ring);
	check(r == -ENODEV && ring == NULL, "compute", "compute stays -ENODEV");

	/* C6: a paused ring is still an engine.  History queries (WAIT_CS,
	 * FENCE_STATUS) resolve it, new submissions do not, and the two answers
	 * are distinguishable. */
	lg200(&adev, &mgr);
	r = loonggpu_queue_mgr_map(&adev, &mgr, LOONGGPU_HW_IP_GFX, 0, 0, &ring);
	check(r == 0, "cache-warm", "first map succeeds");
	adev.gfx.gfx_ring[0].ready = false;
	ring = NULL;
	r = loonggpu_queue_mgr_map(&adev, &mgr, LOONGGPU_HW_IP_GFX, 0, 0, &ring);
	check(r == 0 && ring == &adev.gfx.gfx_ring[0],
	      "paused-still-resolves",
	      "paused ring still resolves for history queries");
	{
		int cs = loonggpu_ring_check_submit(ring);
		check(cs == -EAGAIN, "paused-refuses-submit",
		      "paused ring refuses new work with -EAGAIN");
	}
	{
		int cs;
		adev.gfx.gfx_ring[0].ready = true;
		adev.gfx.gfx_ring[0].scheduler_stopped = true;
		cs = loonggpu_ring_check_submit(&adev.gfx.gfx_ring[0]);
		check(cs == -EAGAIN, "scheduler-stopped",
		      "stopped scheduler refuses new work");
		adev.gfx.gfx_ring[0].scheduler_stopped = false;
	}

	/* C7: a cached pointer that stopped naming a live engine is dropped and
	 * re-resolved instead of becoming a permanent -ENODEV. */
	lg200(&adev, &mgr);
	r = loonggpu_queue_mgr_map(&adev, &mgr, LOONGGPU_HW_IP_GFX, 0, 0, &ring);
	check(r == 0, "warm", "cache warm");
	adev.rings[adev.gfx.gfx_ring[0].idx] = NULL;	/* ring_fini() */
	ring = NULL;
	r = loonggpu_queue_mgr_map(&adev, &mgr, LOONGGPU_HW_IP_GFX, 0, 0, &ring);
	check(r == -ENODEV && ring == NULL, "stale-cache",
	      "cached ring that was torn down is refused");
	check(mgr.mapper[LOONGGPU_HW_IP_GFX].queue_map[0] == NULL,
	      "stale-cache-dropped", "stale cache entry cleared");
	adev.rings[adev.gfx.gfx_ring[0].idx] = &adev.gfx.gfx_ring[0];
	ring = NULL;
	r = loonggpu_queue_mgr_map(&adev, &mgr, LOONGGPU_HW_IP_GFX, 0, 0, &ring);
	check(r == 0 && ring == &adev.gfx.gfx_ring[0],
	      "recovers-after-reinit", "re-registered ring maps again");

	/* C8: the DMA path is LRU-mapped; its answer is validated too. */
	lg200(&adev, &mgr);
	lru_result = &adev.xdma.instance[0].ring;
	lru_error = 0;
	ring = NULL;
	r = loonggpu_queue_mgr_map(&adev, &mgr, LOONGGPU_HW_IP_DMA, 0, 0, &ring);
	check(r == 0 && ring == &adev.xdma.instance[0].ring,
	      "dma-legal", "LRU answer for a registered ring accepted");

	lg200(&adev, &mgr);
	lru_result = &adev.dpipe.ring;	/* never registered on this part */
	ring = NULL;
	r = loonggpu_queue_mgr_map(&adev, &mgr, LOONGGPU_HW_IP_DMA, 0, 0, &ring);
	check(r == -ENODEV && ring == NULL, "lru-unregistered",
	      "LRU answer naming an unregistered ring refused");
	check(mgr.mapper[LOONGGPU_HW_IP_DMA].queue_map[0] == NULL,
	      "lru-not-cached", "unregistered LRU answer never cached");
	lru_result = NULL;

	/* C9: NULL ring never reads as registered, and admission answers it with
	 * -ENODEV rather than a dereference. */
	check(!loonggpu_ring_is_registered(NULL), "null-registered",
	      "NULL ring is not registered");
	check(loonggpu_ring_check_submit(NULL) == -ENODEV, "null-submit",
	      "NULL ring is not admissible");

	/* C10: a ring whose funcs are missing (the IP block never published its
	 * table) is not an engine even if something linked it in. */
	lg200(&adev, &mgr);
	{
		struct loonggpu_ring orphan;

		memset(&orphan, 0, sizeof(orphan));
		host_ring_register(&adev, &orphan, "orphan");
		check(!loonggpu_ring_is_registered(&orphan),
		      "orphan-no-funcs",
		      "registration without funcs is not an engine");
		check(loonggpu_ring_check_submit(&orphan) == -ENODEV,
		      "orphan-submit", "orphan ring is not admissible");
	}

	/* Environment accounting: no double lock, no unbalanced unlock, no WARN. */
	check(mutex_errors == 0, "mutex-balanced", "mapper mutex balanced");
	check(warn_count == 0, "no-warn", "no WARN_ON fired on valid input");

	printf("{\"case\":\"ring-readiness\",\"result\":\"%s\",\"failures\":%d,\"funcs_derefs\":%d,"
	       "\"lru_calls\":%d}\n",
	       failures ? "fail" : "pass", failures, funcs_derefs, lru_calls);

	return failures ? 1 : 0;
}
