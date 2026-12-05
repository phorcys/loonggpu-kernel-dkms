// SPDX-License-Identifier: MIT
/*
 * lgprobe - minimal userspace probe for the loonggpu driver.
 *
 * Each subcommand is a single-shot experiment, run one at a time (see
 * tools/probe/README.md for the safety rules):
 *
 *   lgprobe info    read-only: device, GPU info, heaps, sensors, firmware
 *   lgprobe bo      allocate VRAM/GTT BOs, cpu-map, write and verify a canary
 *   lgprobe cs      submit one minimal IB (a WB32 packet) and wait for its fence
 *   lgprobe fault   submit the same IB with an unmapped target address
 *   lgprobe e3-a    create COMPUTE queues until CREATE fails (E3-a)
 *   lgprobe e3-b    the same in a second process while the first holds its queues
 *   lgprobe e2c     create SDMA queues until CREATE fails, compare with H16
 *   lgprobe e3-alloc   ALLOC+MAP+VA echo+BO readback (no queue; construction check)
 *   lgprobe e3-active  active COMPUTE queues driven by WB32 canaries
 *   lgprobe e3-cross   two PASIDs with the same queue ids, interleaved canaries
 *   lgprobe e5-flush-scope  four invalidation modes after one mapping change
 *                           (KCD PASID-keyed and DRM userq VMID-keyed); the
 *                           E5 apparatus, dry-run only until authorized
 *   lgprobe <cmd> --dry-run   print the plan; opens no device
 *
 * The IB encoding comes from the kernel's own ring test
 * (loonggpu/loonggpu_pipe.c: loonggpu_pipe_ring_test_ibs): one WB32 command is
 * the four dwords
 *
 *   0x10 (LG2XX_SCMD32(OP_WB32, 0)), address low, address high, value
 *
 * Exit status: 0 the command succeeded, 1 the command failed, 2 usage error.
 * A failure prints the errno name and number, which is the evidence: -EACCES or
 * -ENOENT from cs means admission refused the buffer, while a fence timeout
 * means the engine did not retire it.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <inttypes.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <libdrm/loonggpu.h>
#include <libdrm/loonggpu_drm.h>

/* The /dev/kcd queue ioctls (E3-a/E3-b/E2c probes).  The header lives in the
 * driver tree; the Makefile adds that include/ directory to the search path,
 * and it is the canonical UAPI, not a copy. */
#include <kcd_ioctl.h>

#define DEFAULT_DEVICE "/dev/dri/renderD128"
#define TIMEOUT_NS (2ULL * 1000000000ULL)	/* 2 s, per the safety rules */
#define CANARY_A 0xA5A5A5A5u
#define CANARY_B 0x5A5A5A5Au
/*
 * Allocation and mapping granularity.  It is the device's GART/page size, read
 * from the GPU info at open time: the kernel refuses a VA mapping whose address
 * or size is not aligned to it (loonggpu/loonggpu_gem.c, the MAP/REPLACE/CLEAR
 * branch), and on this part it is 16 KiB, not 4 KiB.
 */
static uint64_t g_page_size = 4096;

#define BO_SIZE ((uint32_t)g_page_size)

/* LG2XX_SCMD32(OP_WB32, 0) from include/loonggpu.h: op in the low byte. */
#define LG2XX_SCMD32_OP_WB32 0x10u
#define LG2XX_SCMD32(op, cfg) (((op) & 0xFFu) | (((cfg) & 0xFFFFFFu) << 8))

struct lg {
	const char *path;
	int fd;
	loonggpu_device_handle dev;
};

static const char *errname(int err)
{
	switch (err) {
	case 0: return "OK";
	case -EPERM: return "-EPERM";
	case -ENOENT: return "-ENOENT";
	case -EIO: return "-EIO";
	case -EAGAIN: return "-EAGAIN";
	case -ENOMEM: return "-ENOMEM";
	case -EACCES: return "-EACCES";
	case -EINVAL: return "-EINVAL";
	case -ENOSYS: return "-ENOSYS";
	case -ENODEV: return "-ENODEV";
	case -EOPNOTSUPP: return "-EOPNOTSUPP";
	case -ETIMEDOUT: return "-ETIMEDOUT";
	case -ENOTTY: return "-ENOTTY";
	case -ERANGE: return "-ERANGE";
	case -EBUSY: return "-EBUSY";
	case -ENOSPC: return "-ENOSPC";
	case -EFAULT: return "-EFAULT";
	case -EPIPE: return "-EPIPE";
	default: return "(other)";
	}
}

static void report(const char *what, int r)
{
	if (r)
		printf("  %-34s FAIL %s (%d)\n", what, errname(r), r);
	else
		printf("  %-34s ok\n", what);
}

static int open_dev(struct lg *lg, const char *path)
{
	uint32_t major = 0, minor = 0;
	int r;

	lg->path = path;
	lg->fd = open(path, O_RDWR | O_CLOEXEC);
	if (lg->fd < 0) {
		fprintf(stderr, "lgprobe: open %s: %s\n", path, strerror(errno));
		return -errno;
	}

	r = loonggpu_device_initialize(lg->fd, &major, &minor, &lg->dev);
	if (r) {
		fprintf(stderr, "lgprobe: device_initialize: %s (%d)\n",
			errname(r), r);
		close(lg->fd);
		return r;
	}
	printf("device %s: loonggpu ABI %u.%u\n", path, major, minor);

	{
		struct loonggpu_gpu_info gi;

		memset(&gi, 0, sizeof(gi));
		if (!loonggpu_query_gpu_info(lg->dev, &gi) && gi.gart_page_size)
			g_page_size = gi.gart_page_size;
		printf("page size: %llu bytes\n", (unsigned long long)g_page_size);
	}	return 0;
}

static void close_dev(struct lg *lg)
{
	if (lg->dev)
		loonggpu_device_deinitialize(lg->dev);
	if (lg->fd >= 0)
		close(lg->fd);
	lg->dev = NULL;
	lg->fd = -1;
}

/* ---------------------------------------------------------------- info --- */

static int cmd_info(const char *path)
{
	struct lg lg = { .path = NULL, .fd = -1, .dev = NULL };
	struct loonggpu_gpu_info gi;
	struct loonggpu_heap_info heap;
	uint32_t u32 = 0;
	uint32_t ver = 0, feat = 0;
	int r, ret = 0;

	printf("== info ==\n");
	r = open_dev(&lg, path);
	if (r)
		return 1;

	memset(&gi, 0, sizeof(gi));
	r = loonggpu_query_gpu_info(lg.dev, &gi);
	report("query_gpu_info", r);
	if (!r) {
		printf("  asic_id=0x%x chip_rev=0x%x family_id=%u\n",
		       gi.asic_id, gi.chip_rev, gi.family_id);
		printf("  max_engine_clk=%" PRIu64 " kHz max_memory_clk=%" PRIu64 " kHz\n",
		       (uint64_t)gi.max_engine_clk, (uint64_t)gi.max_memory_clk);
		printf("  num_se=%u num_sh_per_se=%u num_cu_per_sh=%u cu_active=%u\n",
		       gi.num_shader_engines, gi.num_shader_arrays_per_engine,
		       gi.num_cu_per_sh, gi.cu_active_number);
		printf("  wave_front_size=%u vram_type=%u vram_bit_width=%u\n",
		       gi.wave_front_size, gi.vram_type, gi.vram_bit_width);
		printf("  va_offset=0x%" PRIx64 " va_max=0x%" PRIx64
		       " high_va_offset=0x%" PRIx64 " high_va_max=0x%" PRIx64 "\n",
		       (uint64_t)gi.virtual_address_offset, (uint64_t)gi.virtual_address_max,
		       (uint64_t)gi.high_va_offset, (uint64_t)gi.high_va_max);
		printf("  pte_fragment_size=%u gart_page_size=%u\n",
		       gi.pte_fragment_size, gi.gart_page_size);
	} else {
		ret = 1;
	}

	memset(&heap, 0, sizeof(heap));
	r = loonggpu_query_heap_info(lg.dev, LOONGGPU_GEM_DOMAIN_VRAM, 0, &heap);
	report("query_heap_info(VRAM)", r);
	if (!r)
		printf("  total=%" PRIu64 " usable=%" PRIu64 " usage=%" PRIu64
		       " max_alloc=%" PRIu64 "\n",
		       (uint64_t)heap.total_heap_size, (uint64_t)heap.usable_heap_size,
		       (uint64_t)heap.heap_usage, (uint64_t)heap.max_allocation);
	else
		ret = 1;

	memset(&heap, 0, sizeof(heap));
	r = loonggpu_query_heap_info(lg.dev, LOONGGPU_GEM_DOMAIN_GTT, 0, &heap);
	report("query_heap_info(GTT)", r);
	if (!r)
		printf("  total=%" PRIu64 " usable=%" PRIu64 " usage=%" PRIu64
		       " max_alloc=%" PRIu64 "\n",
		       (uint64_t)heap.total_heap_size, (uint64_t)heap.usable_heap_size,
		       (uint64_t)heap.heap_usage, (uint64_t)heap.max_allocation);

	r = loonggpu_query_sw_info(lg.dev, loonggpu_sw_info_address32_hi, &u32);
	report("query_sw_info(address32_hi)", r);
	if (!r)
		printf("  address32_hi=0x%x\n", u32);

	r = loonggpu_query_sensor_info(lg.dev, LOONGGPU_INFO_SENSOR_GPU_TEMP,
				       sizeof(u32), &u32);
	report("query_sensor_info(GPU_TEMP)", r);
	if (!r)
		printf("  gpu_temp=%u\n", u32);

	r = loonggpu_query_firmware_version(lg.dev, LOONGGPU_INFO_FW_GFX_ME,
					    0, 0, &ver, &feat);
	report("query_firmware_version(GFX_ME)", r);
	if (!r)
		printf("  version=0x%x feature=0x%x\n", ver, feat);

	r = loonggpu_query_firmware_version(lg.dev, LOONGGPU_INFO_FW_GFX_PFP,
					    0, 0, &ver, &feat);
	report("query_firmware_version(GFX_PFP)", r);
	if (!r)
		printf("  version=0x%x feature=0x%x\n", ver, feat);

	r = loonggpu_query_firmware_version(lg.dev, LOONGGPU_INFO_FW_XDMA,
					    0, 0, &ver, &feat);
	report("query_firmware_version(XDMA)", r);
	if (!r)
		printf("  version=0x%x feature=0x%x\n", ver, feat);

	close_dev(&lg);
	printf("info: %s\n", ret ? "FAILED" : "OK");
	return ret;
}


/* ------------------------------------------------------------------ bo --- */

static int alloc_bo(struct lg *lg, uint32_t heap, uint64_t size,
		    loonggpu_bo_handle *bo, const char *what)
{
	struct loonggpu_bo_alloc_request req;
	int r;

	memset(&req, 0, sizeof(req));
	req.alloc_size = size;
	req.phys_alignment = 4096;
	req.preferred_heap = heap;
	req.flags = LOONGGPU_GEM_CREATE_CPU_ACCESS_REQUIRED;

	r = loonggpu_bo_alloc(lg->dev, &req, bo);
	report(what, r);
	return r;
}

static int fill_and_check(loonggpu_bo_handle bo, uint32_t canary,
			  const char *what)
{
	void *cpu = NULL;
	uint32_t *p;
	unsigned i;
	int r;

	r = loonggpu_bo_cpu_map(bo, &cpu);
	report("bo_cpu_map", r);
	if (r)
		return r;

	p = cpu;
	for (i = 0; i < BO_SIZE / 4; i++)
		p[i] = canary;

	/* Read back through the same mapping after a compiler barrier: this is a
	 * CPU-side check of the mapping, not a GPU check. */
	__sync_synchronize();
	for (i = 0; i < BO_SIZE / 4; i++) {
		if (p[i] != canary) {
			printf("  canary mismatch at dword %u: 0x%08x != 0x%08x\n",
			       i, p[i], canary);
			loonggpu_bo_cpu_unmap(bo);
			return -EIO;
		}
	}
	printf("  canary 0x%08x verified over %u bytes (%s)\n",
	       canary, BO_SIZE, what);

	loonggpu_bo_cpu_unmap(bo);
	return 0;
}

static int cmd_bo(const char *path)
{
	struct lg lg = { .path = NULL, .fd = -1, .dev = NULL };
	loonggpu_bo_handle vram = NULL, gtt = NULL;
	struct loonggpu_bo_info info;
	int r, ret = 0;

	printf("== bo ==\n");
	r = open_dev(&lg, path);
	if (r)
		return 1;

	r = alloc_bo(&lg, LOONGGPU_GEM_DOMAIN_VRAM, BO_SIZE, &vram, "bo_alloc(VRAM)");
	if (r) {
		ret = 1;
	} else {
		memset(&info, 0, sizeof(info));
		r = loonggpu_bo_query_info(vram, &info);
		report("bo_query_info(VRAM)", r);
		if (!r)
			printf("  alloc_size=%" PRIu64 " heap=%u flags=0x%" PRIx64 "\n",
			       (uint64_t)info.alloc_size, info.current_heap, (uint64_t)info.alloc_flags);
		if (fill_and_check(vram, CANARY_A, "VRAM"))
			ret = 1;
		loonggpu_bo_free(vram);
	}

	r = alloc_bo(&lg, LOONGGPU_GEM_DOMAIN_GTT, BO_SIZE, &gtt, "bo_alloc(GTT)");
	if (r) {
		ret = 1;
	} else {
		if (fill_and_check(gtt, CANARY_B, "GTT"))
			ret = 1;
		loonggpu_bo_free(gtt);
	}

	close_dev(&lg);
	printf("bo: %s\n", ret ? "FAILED" : "OK");
	return ret;
}

/* ------------------------------------------------------- cs and fault --- */

struct cs_ctx {
	loonggpu_context_handle ctx;
	loonggpu_bo_handle ib_bo;
	loonggpu_bo_handle target_bo;
	loonggpu_bo_list_handle list;
	loonggpu_va_handle ib_va;
	loonggpu_va_handle target_va;
	uint64_t ib_va_base;
	uint64_t target_va_base;
	void *ib_cpu;
	void *target_cpu;
};

static int cs_setup(struct lg *lg, struct cs_ctx *c)
{
	loonggpu_bo_handle resources[2];
	int r;

	memset(c, 0, sizeof(*c));

	r = loonggpu_cs_ctx_create(lg->dev, &c->ctx);
	report("cs_ctx_create", r);
	if (r)
		return r;

	r = alloc_bo(lg, LOONGGPU_GEM_DOMAIN_GTT, BO_SIZE, &c->ib_bo, "bo_alloc(IB)");
	if (r)
		return r;

	r = alloc_bo(lg, LOONGGPU_GEM_DOMAIN_GTT, BO_SIZE, &c->target_bo,
		     "bo_alloc(target)");
	if (r)
		return r;

	r = loonggpu_va_range_alloc(lg->dev, loonggpu_gpu_va_range_general,
				    BO_SIZE, BO_SIZE, 0, &c->ib_va_base, &c->ib_va, 0);
	report("va_range_alloc(IB)", r);
	if (r)
		return r;

	r = loonggpu_va_range_alloc(lg->dev, loonggpu_gpu_va_range_general,
				    BO_SIZE, BO_SIZE, 0, &c->target_va_base,
				    &c->target_va, 0);
	report("va_range_alloc(target)", r);
	if (r)
		return r;

	r = loonggpu_bo_va_op(c->ib_bo, 0, BO_SIZE, c->ib_va_base,
			      LOONGGPU_VM_PAGE_READABLE | LOONGGPU_VM_PAGE_EXECUTABLE,
			      LOONGGPU_VA_OP_MAP);
	report("bo_va_op(MAP IB)", r);
	if (r)
		return r;

	r = loonggpu_bo_va_op(c->target_bo, 0, BO_SIZE, c->target_va_base,
			      LOONGGPU_VM_PAGE_READABLE | LOONGGPU_VM_PAGE_WRITEABLE,
			      LOONGGPU_VA_OP_MAP);
	report("bo_va_op(MAP target)", r);
	if (r)
		return r;

	printf("  IB va=0x%" PRIx64 " target va=0x%" PRIx64 "\n",
	       (uint64_t)c->ib_va_base, (uint64_t)c->target_va_base);

	resources[0] = c->ib_bo;
	resources[1] = c->target_bo;
	r = loonggpu_bo_list_create(lg->dev, 2, resources, NULL, &c->list);
	report("bo_list_create", r);
	if (r)
		return r;

	r = loonggpu_bo_cpu_map(c->ib_bo, &c->ib_cpu);
	report("bo_cpu_map(IB)", r);
	if (r)
		return r;

	return 0;
}

static void cs_fill_ib(struct cs_ctx *c, uint64_t dst, uint32_t value)
{
	uint32_t *p = c->ib_cpu;

	p[0] = LG2XX_SCMD32(LG2XX_SCMD32_OP_WB32, 0);
	p[1] = (uint32_t)(dst & 0xFFFFFFFFu);
	p[2] = (uint32_t)(dst >> 32);
	p[3] = value;
	__sync_synchronize();
}

/*
 * Submit the IB written at @ib_cpu and wait for its fence.  Returns 0 when the
 * fence retired, a negative errno otherwise; the submission's own status is
 * printed either way.
 */
static int cs_submit_wait(struct lg *lg, struct cs_ctx *c)
{
	struct loonggpu_cs_ib_info ib;
	struct loonggpu_cs_request req;
	struct loonggpu_cs_fence fence;
	struct drm_loonggpu_ctx_state3 st3;
	uint32_t expired = 0;
	int r;

	memset(&ib, 0, sizeof(ib));
	ib.ib_mc_address = c->ib_va_base;
	ib.size = 4 * 4;		/* one WB32 command */
	ib.flags = 0;

	memset(&req, 0, sizeof(req));
	req.flags = 0;
	req.context = c->ctx;
	req.ip_type = LOONGGPU_HW_IP_GFX;
	req.ip_instance = 0;
	req.ring = 0;
	req.resources = c->list;
	req.number_of_ibs = 1;
	req.ibs = &ib;

	r = loonggpu_cs_submit(lg->dev, 0, &req, 1);
	report("cs_submit(1 IB, GFX ring 0)", r);
	if (r)
		return r;

	printf("  seq_no=%llu\n", (unsigned long long)req.seq_no);

	memset(&fence, 0, sizeof(fence));
	fence.context = c->ctx;
	fence.ip_type = LOONGGPU_HW_IP_GFX;
	fence.ip_instance = 0;
	fence.ring = 0;
	fence.fence = req.seq_no;

	r = loonggpu_cs_query_fence_status(&fence, TIMEOUT_NS, 0, &expired);
	report("cs_query_fence_status(2s)", r);
	if (r)
		return r;
	printf("  expired=%u\n", expired);
	if (!expired)
		return -ETIMEDOUT;

	memset(&st3, 0, sizeof(st3));
	r = loonggpu_cs_query_state3(c->ctx, &st3);
	report("cs_query_state3", r);
	if (!r) {
		printf("  ctx flags=0x%x hangs=%u reset_epoch=%" PRIu64
		       " admission_epoch=%" PRIu64 " admission_state=%u\n",
		       st3.flags, st3.hangs, (uint64_t)st3.reset_epoch,
		       (uint64_t)st3.admission_epoch, st3.admission_state);
	}
	return 0;
}

static void cs_teardown(struct lg *lg, struct cs_ctx *c)
{
	/* Nothing here talks to the engine: unmap, free, drop the context. */
	if (c->ib_cpu) {
		loonggpu_bo_cpu_unmap(c->ib_bo);
		c->ib_cpu = NULL;
	}
	if (c->list)
		loonggpu_bo_list_destroy(c->list);
	if (c->ib_va) {
		loonggpu_bo_va_op(c->ib_bo, 0, BO_SIZE, c->ib_va_base, 0,
				  LOONGGPU_VA_OP_UNMAP);
		loonggpu_va_range_free(c->ib_va);
	}
	if (c->target_va) {
		loonggpu_bo_va_op(c->target_bo, 0, BO_SIZE, c->target_va_base, 0,
				  LOONGGPU_VA_OP_UNMAP);
		loonggpu_va_range_free(c->target_va);
	}
	if (c->ib_bo)
		loonggpu_bo_free(c->ib_bo);
	if (c->target_bo)
		loonggpu_bo_free(c->target_bo);
	if (c->ctx)
		loonggpu_cs_ctx_free(c->ctx);
}

static int cmd_cs(const char *path)
{
	struct lg lg = { .path = NULL, .fd = -1, .dev = NULL };
	struct cs_ctx c;
	void *cpu = NULL;
	uint32_t *p, value = CANARY_B;
	int r, ret = 0;

	printf("== cs ==\n");
	r = open_dev(&lg, path);
	if (r)
		return 1;

	if (cs_setup(&lg, &c)) {
		cs_teardown(&lg, &c);
		close_dev(&lg);
		printf("cs: FAILED (setup)\n");
		return 1;
	}

	r = loonggpu_bo_cpu_map(c.target_bo, &cpu);
	report("bo_cpu_map(target)", r);
	if (r) {
		cs_teardown(&lg, &c);
		close_dev(&lg);
		return 1;
	}
	p = cpu;
	p[0] = CANARY_A;
	__sync_synchronize();

	cs_fill_ib(&c, c.target_va_base, value);
	if (cs_submit_wait(&lg, &c))
		ret = 1;

	__sync_synchronize();
	printf("  target[0] after submit: 0x%08x (expected 0x%08x)%s\n",
	       p[0], value, p[0] == value ? " MATCH" : " MISMATCH");
	if (p[0] != value)
		ret = 1;

	loonggpu_bo_cpu_unmap(c.target_bo);
	cs_teardown(&lg, &c);
	close_dev(&lg);
	printf("cs: %s\n", ret ? "FAILED" : "OK");
	return ret;
}

/*
 * Two ways to reach an unmapped address:
 *
 *   hole   reserve a VA range and never map anything into it (no PTE at all)
 *   unmap  map a BO, unmap it again, then write to the address (PTE cleared,
 *          page-table page still present)
 *
 * They are not equivalent in the hardware's fault logic, which is why both
 * exist: the first run showed a WB32 to a never-mapped VA retiring silently.
 */
static int cmd_fault(const char *path, const char *mode)
{
	struct lg lg = { .path = NULL, .fd = -1, .dev = NULL };
	struct cs_ctx c;
	uint64_t unmapped;
	int r, ret = 0;

	printf("== fault (%s) ==\n", mode);
	if (!strcmp(mode, "unmap"))
		printf("  target: the target BO VA after unmapping it\n");
	else
		printf("  target: a VA range that is reserved but has no BO mapped into it\n");
	r = open_dev(&lg, path);
	if (r)
		return 1;

	if (cs_setup(&lg, &c)) {
		cs_teardown(&lg, &c);
		close_dev(&lg);
		printf("fault: FAILED (setup)\n");
		return 1;
	}

	if (!strcmp(mode, "unmap")) {
		/* Drop the target mapping but keep the page tables. */
		unmapped = c.target_va_base;
		r = loonggpu_bo_va_op(c.target_bo, 0, BO_SIZE, c.target_va_base, 0,
				      LOONGGPU_VA_OP_UNMAP);
		report("bo_va_op(UNMAP target)", r);
		if (r) {
			cs_teardown(&lg, &c);
			close_dev(&lg);
			return 1;
		}
		printf("  fault address=0x%llx (mapping removed)\n",
		       (unsigned long long)unmapped);
	} else {
		/* Reserve a VA range and deliberately never map a BO into it: the
		 * page tables have no valid PTE there. */
		loonggpu_va_handle hole_va = NULL;

		r = loonggpu_va_range_alloc(lg.dev, loonggpu_gpu_va_range_general,
					    BO_SIZE, BO_SIZE, 0, &unmapped,
					    &hole_va, 0);
		report("va_range_alloc(unmapped hole)", r);
		if (r) {
			cs_teardown(&lg, &c);
			close_dev(&lg);
			return 1;
		}
		printf("  fault address=0x%llx (no mapping)\n",
		       (unsigned long long)unmapped);
	}

	cs_fill_ib(&c, unmapped, CANARY_B);
	r = cs_submit_wait(&lg, &c);
	/* A fault is the expected outcome; a clean retire would mean the write
	 * to unmapped memory was silently dropped, which is also evidence. */
	printf("  submit/fence result: %s (%d)\n", errname(r), r);
	if (!r)
		printf("  NOTE: the submission retired; the write to an unmapped VA "
		       "did not fault (or was dropped)\n");

	cs_teardown(&lg, &c);
	close_dev(&lg);
	printf("fault: %s\n", ret ? "FAILED" : "completed (see dmesg)");
	return ret;
}


/* -------------------------------------------------------- fence probe --- */

static uint64_t now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

/*
 * Submit one WB32 IB, then watch, every 10 ms, what happens first: the fence
 * signalling or the write landing in the target BO.  This is the experiment
 * that decides whether the GFX fence is ordered after the IB's write:
 *
 *   canary changes before the fence  -> the fence is a correct completion signal
 *   canary changes after the fence   -> the fence is premature (defect)
 *   the fence never signals          -> the fence writeback/IRQ path is broken
 *
 * The IB and the fence packets are emitted by the kernel ring code
 * (gfx_ring_emit_ib_gfx then gfx_ring_emit_fence_gfx: WB32 to the fence wb
 * slot, DBAR, INTR), so this also exercises the documented "DBAR orders the
 * command-processor writes but does not drain the graphics pipe" case.
 */
static int cmd_fence_probe(const char *path)
{
	struct lg lg = { .path = NULL, .fd = -1, .dev = NULL };
	struct cs_ctx c;
	struct loonggpu_cs_ib_info ib;
	struct loonggpu_cs_request req;
	struct loonggpu_cs_fence fence;
	struct loonggpu_cs_fence_result res;
	void *cpu = NULL;
	uint32_t *p;
	const uint32_t written = 0xDEADBEEFu;
	uint64_t t0, t_fence = 0, t_canary = 0;
	int r, i, ret = 0, seen_fence = 0, seen_canary = 0, round;

	printf("== fence-probe ==\n");
	r = open_dev(&lg, path);
	if (r)
		return 1;
	if (cs_setup(&lg, &c)) {
		cs_teardown(&lg, &c);
		close_dev(&lg);
		return 1;
	}

	r = loonggpu_bo_cpu_map(c.target_bo, &cpu);
	report("bo_cpu_map(target)", r);
	if (r) {
		cs_teardown(&lg, &c);
		close_dev(&lg);
		return 1;
	}
	p = cpu;
	p[0] = CANARY_A;
	__sync_synchronize();

	memset(&ib, 0, sizeof(ib));
	ib.ib_mc_address = c.ib_va_base;
	ib.size = 4 * 4;
	memset(&req, 0, sizeof(req));
	req.context = c.ctx;
	req.ip_type = LOONGGPU_HW_IP_GFX;
	req.resources = c.list;
	req.number_of_ibs = 1;
	req.ibs = &ib;
	cs_fill_ib(&c, c.target_va_base, written);

	for (round = 0; round < 3; round++) {
	uint32_t written_r = written + round;

	seen_fence = 0;
	seen_canary = 0;
	t_fence = 0;
	t_canary = 0;

	p[0] = CANARY_A;
	__sync_synchronize();
	cs_fill_ib(&c, c.target_va_base, written_r);
	t0 = now_ms();
	r = loonggpu_cs_submit(lg.dev, 0, &req, 1);
	report("cs_submit", r);
	if (r) {
		loonggpu_bo_cpu_unmap(c.target_bo);
		cs_teardown(&lg, &c);
		close_dev(&lg);
		return 1;
	}
	printf("  round %d: seq_no=%llu, t0 recorded\n", round,
	       (unsigned long long)req.seq_no);

	memset(&fence, 0, sizeof(fence));
	fence.context = c.ctx;
	fence.ip_type = LOONGGPU_HW_IP_GFX;
	fence.ring = 0;
	fence.fence = req.seq_no;

	/* 10 ms for the first 2 s, then 100 ms up to 10 s. */
	for (i = 0; i < 280; i++) {
		uint64_t t;
		uint32_t expired = 0;
		uint32_t val;

		usleep(i < 200 ? 10000 : 100000);
		t = now_ms() - t0;
		r = loonggpu_cs_query_fence_status(&fence, 0, 0, &expired);
		val = *(volatile uint32_t *)p;
		if (!seen_fence && expired) {
			seen_fence = 1;
			t_fence = t;
			printf("  t=%llums: fence SIGNALLED (expired=1, r=%d)\n",
			       (unsigned long long)t, r);
		}
		if (!seen_canary && val == written_r) {
			seen_canary = 1;
			t_canary = t;
			printf("  t=%llums: canary written by GPU (0x%08x)\n",
			       (unsigned long long)t, val);
		}
		if (seen_fence && seen_canary)
			break;
	}
	__sync_synchronize();
	printf("  final canary: 0x%08x (expected 0x%08x)\n", p[0], written);

	memset(&res, 0, sizeof(res));
	r = loonggpu_cs_query_fence_result(&fence, &res);
	report("cs_query_fence_result", r);
	if (!r) {
		printf("  flags=0x%x (RETIRED=%u ERROR=%u) error=%d confirmed=%llu\n",
		       res.flags,
		       !!(res.flags & LOONGGPU_FENCE_RETIRED),
		       !!(res.flags & LOONGGPU_FENCE_ERROR),
		       res.error, (unsigned long long)res.confirmed);
		printf("  seq_epoch=%llu current_epoch=%llu\n",
		       (unsigned long long)res.seq_epoch,
		       (unsigned long long)res.current_epoch);
	}

	if (!seen_fence) {
		printf("  VERDICT: the fence NEVER signalled within 10 s\n");
		ret = 1;
	} else if (!seen_canary) {
		printf("  VERDICT: fence signalled but the write never landed\n");
		ret = 1;
	} else if (t_canary <= t_fence) {
		printf("  VERDICT: write landed (%llums) at or before the fence (%llums)"
		       " - the fence is a correct completion signal\n",
		       (unsigned long long)t_canary, (unsigned long long)t_fence);
	} else {
		printf("  VERDICT: fence signalled at %llums but the write landed at"
		       " %llums - the fence is PREMATURE (defect)\n",
		       (unsigned long long)t_fence, (unsigned long long)t_canary);
		ret = 1;
	}

	} /* round */

	loonggpu_bo_cpu_unmap(c.target_bo);
	cs_teardown(&lg, &c);
	close_dev(&lg);
	return ret;
}

/* -------------------------------------------------------- alias write --- */

#define ALIAS_VA 0x200000ull	/* 2 MiB: above the VA floor, page aligned */

struct alias_side {
	struct lg lg;
	struct cs_ctx c;
	void *cpu;
};

static int alias_side_setup(struct alias_side *s, const char *path,
			    uint64_t alias_va, uint32_t canary)
{
	uint64_t got = 0;
	uint32_t *p;
	int r;

	memset(s, 0, sizeof(*s));
	s->lg.fd = -1;

	r = open_dev(&s->lg, path);
	if (r)
		return r;

	r = loonggpu_cs_ctx_create(s->lg.dev, &s->c.ctx);
	report("cs_ctx_create", r);
	if (r)
		return r;

	r = alloc_bo(&s->lg, LOONGGPU_GEM_DOMAIN_GTT, BO_SIZE, &s->c.target_bo,
		     "bo_alloc(alias target)");
	if (r)
		return r;

	r = loonggpu_va_range_alloc(s->lg.dev, loonggpu_gpu_va_range_general,
				    BO_SIZE, BO_SIZE, alias_va, &got,
				    &s->c.target_va, 0);
	report("va_range_alloc(requested alias VA)", r);
	if (r)
		return r;
	if (got != alias_va) {
		printf("  requested VA 0x%llx, got 0x%llx: cannot run the alias test\n",
		       (unsigned long long)alias_va, (unsigned long long)got);
		return -EADDRNOTAVAIL;
	}
	s->c.target_va_base = got;

	r = loonggpu_bo_va_op(s->c.target_bo, 0, BO_SIZE, got,
			      LOONGGPU_VM_PAGE_READABLE | LOONGGPU_VM_PAGE_WRITEABLE,
			      LOONGGPU_VA_OP_MAP);
	report("bo_va_op(MAP at alias VA)", r);
	if (r)
		return r;

	r = loonggpu_bo_cpu_map(s->c.target_bo, &s->cpu);
	report("bo_cpu_map", r);
	if (r)
		return r;
	p = s->cpu;
	p[0] = canary;
	__sync_synchronize();
	return 0;
}

/*
 * One WB32 from @s against the shared alias VA.  Returns the signalled fence
 * (or a negative errno), and the value is left in @s's own BO if the
 * translation is per VM.
 */
static int alias_side_write(struct alias_side *s, uint64_t alias_va,
			    uint32_t value)
{
	struct cs_ctx *c = &s->c;
	struct loonggpu_cs_ib_info ib;
	struct loonggpu_cs_request req;
	struct loonggpu_cs_fence fence;
	uint64_t ib_va = 0;
	loonggpu_va_handle ib_va_h = NULL;
	loonggpu_bo_handle ib_bo = NULL;
	loonggpu_bo_list_handle list = NULL;
	loonggpu_bo_handle resources[2];
	void *ib_cpu = NULL;
	uint32_t expired = 0;
	int r;

	r = alloc_bo(&s->lg, LOONGGPU_GEM_DOMAIN_GTT, BO_SIZE, &ib_bo, "bo_alloc(IB)");
	if (r)
		return r;
	r = loonggpu_va_range_alloc(s->lg.dev, loonggpu_gpu_va_range_general,
				    BO_SIZE, BO_SIZE, 0, &ib_va, &ib_va_h, 0);
	report("va_range_alloc(IB)", r);
	if (r)
		return r;
	r = loonggpu_bo_va_op(ib_bo, 0, BO_SIZE, ib_va,
			      LOONGGPU_VM_PAGE_READABLE | LOONGGPU_VM_PAGE_EXECUTABLE,
			      LOONGGPU_VA_OP_MAP);
	report("bo_va_op(MAP IB)", r);
	if (r)
		return r;
	r = loonggpu_bo_cpu_map(ib_bo, &ib_cpu);
	report("bo_cpu_map(IB)", r);
	if (r)
		return r;

	{
		uint32_t *q = ib_cpu;

		q[0] = LG2XX_SCMD32(LG2XX_SCMD32_OP_WB32, 0);
		q[1] = (uint32_t)(alias_va & 0xFFFFFFFFu);
		q[2] = (uint32_t)(alias_va >> 32);
		q[3] = value;
		__sync_synchronize();
	}

	resources[0] = ib_bo;
	resources[1] = c->target_bo;
	r = loonggpu_bo_list_create(s->lg.dev, 2, resources, NULL, &list);
	report("bo_list_create", r);
	if (r)
		return r;

	memset(&ib, 0, sizeof(ib));
	ib.ib_mc_address = ib_va;
	ib.size = 4 * 4;
	memset(&req, 0, sizeof(req));
	req.context = c->ctx;
	req.ip_type = LOONGGPU_HW_IP_GFX;
	req.resources = list;
	req.number_of_ibs = 1;
	req.ibs = &ib;

	r = loonggpu_cs_submit(s->lg.dev, 0, &req, 1);
	report("cs_submit(alias write)", r);
	if (r)
		goto out;

	printf("  seq_no=%llu\n", (unsigned long long)req.seq_no);
	memset(&fence, 0, sizeof(fence));
	fence.context = c->ctx;
	fence.ip_type = LOONGGPU_HW_IP_GFX;
	fence.ring = 0;
	fence.fence = req.seq_no;
	r = loonggpu_cs_query_fence_status(&fence, TIMEOUT_NS, 0, &expired);
	report("cs_query_fence_status(2s)", r);
	if (!r && !expired)
		r = -ETIMEDOUT;
	else if (!r)
		printf("  expired=1\n");

out:
	loonggpu_bo_cpu_unmap(ib_bo);
	if (list)
		loonggpu_bo_list_destroy(list);
	loonggpu_bo_va_op(ib_bo, 0, BO_SIZE, ib_va, 0, LOONGGPU_VA_OP_UNMAP);
	loonggpu_va_range_free(ib_va_h);
	loonggpu_bo_free(ib_bo);
	return r;
}

static int cmd_alias_write(const char *path)
{
	struct alias_side a, b;
	uint32_t *pa, *pb;
	uint32_t val_a = 0x11112222u, val_b = 0x33334444u;
	int r, ret = 0;

	printf("== alias-write (E1 write direction) ==\n");
	printf("  two render fds, both map VA 0x%llx to their own GTT BO\n",
	       (unsigned long long)ALIAS_VA);

	if (alias_side_setup(&a, path, ALIAS_VA, CANARY_A)) {
		printf("alias-write: FAILED (side A setup)\n");
		return 1;
	}
	printf("  side A ready (own canary 0x%08x)\n", CANARY_A);
	if (alias_side_setup(&b, path, ALIAS_VA, CANARY_B)) {
		printf("alias-write: FAILED (side B setup)\n");
		return 1;
	}
	printf("  side B ready (own canary 0x%08x)\n", CANARY_B);

	pa = a.cpu;
	pb = b.cpu;

	r = alias_side_write(&a, ALIAS_VA, val_a);
	printf("  A wrote 0x%08x to VA 0x%llx: %s\n", val_a,
	       (unsigned long long)ALIAS_VA, r ? errname(r) : "fence ok");
	if (r)
		ret = 1;
	__sync_synchronize();
	printf("  BO_A[0]=0x%08x BO_B[0]=0x%08x\n", pa[0], pb[0]);

	r = alias_side_write(&b, ALIAS_VA, val_b);
	printf("  B wrote 0x%08x to VA 0x%llx: %s\n", val_b,
	       (unsigned long long)ALIAS_VA, r ? errname(r) : "fence ok");
	if (r)
		ret = 1;
	__sync_synchronize();
	printf("  BO_A[0]=0x%08x BO_B[0]=0x%08x\n", pa[0], pb[0]);

	/* Verdict.  The writes went through each side's own IB, at the same VA,
	 * into a BO mapped only in that side's VM. */
	if (pa[0] == val_a && pb[0] == val_b) {
		printf("  VERDICT: each VM's write landed in its own BO - the "
		       "translation is per VM (alias/共用翻译 refuted for two VMs)\n");
	} else if (pa[0] == val_b || pb[0] == val_a) {
		printf("  VERDICT: a write crossed to the other VM's BO - the two "
		       "VMs share translation at the same VA (H1/H2 worst case)\n");
		ret = 1;
	} else {
		printf("  VERDICT: unexpected canary state (A=0x%08x B=0x%08x)\n",
		       pa[0], pb[0]);
		ret = 1;
	}

	loonggpu_bo_cpu_unmap(a.c.target_bo);
	loonggpu_bo_cpu_unmap(b.c.target_bo);
	loonggpu_bo_va_op(a.c.target_bo, 0, BO_SIZE, ALIAS_VA, 0, LOONGGPU_VA_OP_UNMAP);
	loonggpu_bo_va_op(b.c.target_bo, 0, BO_SIZE, ALIAS_VA, 0, LOONGGPU_VA_OP_UNMAP);
	loonggpu_va_range_free(a.c.target_va);
	loonggpu_va_range_free(b.c.target_va);
	loonggpu_bo_free(a.c.target_bo);
	loonggpu_bo_free(b.c.target_bo);
	loonggpu_cs_ctx_free(a.c.ctx);
	loonggpu_cs_ctx_free(b.c.ctx);
	close_dev(&a.lg);
	close_dev(&b.lg);

	printf("alias-write: %s\n", ret ? "FAILED/ALIAS" : "OK (isolated)");
	return ret;
}


/* ----------------------------------------------------- guard page (E11) --- */

/*
 * Place one IB so that it ends exactly on a page boundary and leave the next
 * page unmapped: if the command processor fetches past the declared length (a
 * cache-line prefetch), the fetch lands in the unmapped page and faults.
 *
 *   mid    IB at page offset 16, one page mapped (control: the IB itself works)
 *   end    IB ends at the page boundary, next page ALSO mapped (control: the
 *          position alone changes nothing)
 *   guard  IB ends at the page boundary, next page NOT mapped (E11)
 *   nop    a single 4-byte NOP ends at the page boundary, next page unmapped
 *          (the smallest legal IB: any prefetch at all would cross)
 *   empty  0-byte IB: admission must refuse it, so a refusal here is expected
 *          and is the control that "invalid IB" is not mistaken for "prefetch"
 *
 * No driver change and no VM/hardware assumption is made here: the verdict is
 * whatever dmesg says after the submission.
 */
static void probe_out(const char *fmt, ...);

/* E11: the existing guard command is the apparatus; add its dry-run plan. */
static void probe_plan_guard(const char *mode_name)
{
	probe_out("PLAN guard(%s): IB at a page boundary, next page unmapped\n",
		  mode_name);
	probe_out("  mid/end are controls; guard/nop put the IB end or a NOP on"
		  " the boundary and leave the next page unmapped\n");
	probe_out("  expected on guard/nop: GPU fault near the IB tail => the CP"
		  " fetched past the declared IB length\n");
	probe_out("  empty is the admission control: a 0-byte IB must be refused,"
		  " not treated as a prefetch fault\n");
	probe_out("  dry-run: no device opened, no ioctl executed\n");
}

static int cmd_guard(const char *path, const char *mode_name)
{
	struct lg lg = { .path = NULL, .fd = -1, .dev = NULL };
	loonggpu_context_handle ctx = NULL;
	loonggpu_bo_handle target = NULL, ib_bo = NULL, next_bo = NULL;
	loonggpu_bo_list_handle list = NULL;
	loonggpu_va_handle target_va_h = NULL, ib_va_h = NULL;
	loonggpu_bo_handle resources[3];
	uint64_t target_va = 0, va_base = 0;
	void *target_cpu = NULL, *ib_cpu = NULL;
	struct loonggpu_cs_ib_info ib;
	struct loonggpu_cs_request req;
	struct loonggpu_cs_fence fence;
	uint32_t expired = 0, *t, *q;
	uint32_t canary = CANARY_A, value = 0xCAFEBABEu;
	int mode, size, off, next_mapped, r, ret = 0;

	off = -1;
	if (!strcmp(mode_name, "mid")) {
		mode = 0; size = 16; next_mapped = 0;
	} else if (!strcmp(mode_name, "end")) {
		mode = 1; size = 16; next_mapped = 1;
	} else if (!strcmp(mode_name, "guard")) {
		mode = 2; size = 16; next_mapped = 0;
	} else if (!strcmp(mode_name, "nop")) {
		mode = 3; size = 4; next_mapped = 0;
	} else if (!strcmp(mode_name, "empty")) {
		mode = 4; size = 0; next_mapped = 0;
	} else {
		fprintf(stderr, "guard: unknown mode %s\n", mode_name);
		return 2;
	}

	printf("== guard (%s) ==\n", mode_name);
	r = open_dev(&lg, path);
	if (r)
		return 1;

	/* g_page_size is only known after open_dev(), so the offset is computed
	 * here and not in the argument parsing above. */
	if (mode == 0)
		off = 16;
	else if (mode == 3)
		off = (int)g_page_size - 4;
	else if (mode != 4)
		off = (int)g_page_size - 16;

	r = loonggpu_cs_ctx_create(lg.dev, &ctx);
	report("cs_ctx_create", r);
	if (r)
		goto out;

	/* Target BO: where the WB32 writes, in its own VA. */
	r = alloc_bo(&lg, LOONGGPU_GEM_DOMAIN_GTT, BO_SIZE, &target, "bo_alloc(target)");
	if (r)
		goto out;
	r = loonggpu_va_range_alloc(lg.dev, loonggpu_gpu_va_range_general,
				    BO_SIZE, BO_SIZE, 0, &target_va, &target_va_h, 0);
	report("va_range_alloc(target)", r);
	if (r)
		goto out;
	r = loonggpu_bo_va_op(target, 0, BO_SIZE, target_va,
			      LOONGGPU_VM_PAGE_READABLE | LOONGGPU_VM_PAGE_WRITEABLE,
			      LOONGGPU_VA_OP_MAP);
	report("bo_va_op(MAP target)", r);
	if (r)
		goto out;
	r = loonggpu_bo_cpu_map(target, &target_cpu);
	report("bo_cpu_map(target)", r);
	if (r)
		goto out;
	t = target_cpu;
	t[0] = canary;
	__sync_synchronize();

	/* IB page: a two-page VA range, of which page 1 may stay unmapped. */
	r = loonggpu_va_range_alloc(lg.dev, loonggpu_gpu_va_range_general,
				    2 * BO_SIZE, BO_SIZE, 0, &va_base, &ib_va_h, 0);
	report("va_range_alloc(IB, 2 pages)", r);
	if (r)
		goto out;
	r = alloc_bo(&lg, LOONGGPU_GEM_DOMAIN_GTT, BO_SIZE, &ib_bo, "bo_alloc(IB page 0)");
	if (r)
		goto out;
	r = loonggpu_bo_va_op(ib_bo, 0, BO_SIZE, va_base,
			      LOONGGPU_VM_PAGE_READABLE | LOONGGPU_VM_PAGE_EXECUTABLE,
			      LOONGGPU_VA_OP_MAP);
	report("bo_va_op(MAP IB page 0)", r);
	if (r)
		goto out;
	if (next_mapped) {
		r = alloc_bo(&lg, LOONGGPU_GEM_DOMAIN_GTT, BO_SIZE, &next_bo,
			     "bo_alloc(IB page 1)");
		if (r)
			goto out;
		r = loonggpu_bo_va_op(next_bo, 0, BO_SIZE, va_base + BO_SIZE,
				      LOONGGPU_VM_PAGE_READABLE | LOONGGPU_VM_PAGE_EXECUTABLE,
				      LOONGGPU_VA_OP_MAP);
		report("bo_va_op(MAP IB page 1)", r);
		if (r)
			goto out;
	}

	r = loonggpu_bo_cpu_map(ib_bo, &ib_cpu);
	report("bo_cpu_map(IB page 0)", r);
	if (r)
		goto out;
	q = ib_cpu;
	if (mode == 3) {
		q[off / 4] = 0;			/* LG2XX_SCMD32(OP_NOP, 0) */
	} else if (mode != 4) {
		q[off / 4 + 0] = LG2XX_SCMD32(LG2XX_SCMD32_OP_WB32, 0);
		q[off / 4 + 1] = (uint32_t)(target_va & 0xFFFFFFFFu);
		q[off / 4 + 2] = (uint32_t)(target_va >> 32);
		q[off / 4 + 3] = value;
	}
	__sync_synchronize();

	printf("  IB at 0x%llx (offset %d, %d bytes), page 1 %s\n",
	       (unsigned long long)(va_base + off), off, size,
	       next_mapped ? "MAPPED" : "UNMAPPED");
	printf("  page 0 spans 0x%llx..0x%llx\n",
	       (unsigned long long)va_base,
	       (unsigned long long)(va_base + BO_SIZE - 1));

	resources[0] = ib_bo;
	resources[1] = target;
	resources[2] = next_bo;
	r = loonggpu_bo_list_create(lg.dev, next_bo ? 3 : 2, resources, NULL, &list);
	report("bo_list_create", r);
	if (r)
		goto out;

	memset(&ib, 0, sizeof(ib));
	ib.ib_mc_address = va_base + off;
	ib.size = size;
	memset(&req, 0, sizeof(req));
	req.context = ctx;
	req.ip_type = LOONGGPU_HW_IP_GFX;
	req.resources = list;
	req.number_of_ibs = 1;
	req.ibs = &ib;

	r = loonggpu_cs_submit(lg.dev, 0, &req, 1);
	report("cs_submit", r);
	if (r) {
		if (mode == 4 && r == -EINVAL)
			printf("  expected: a 0-byte IB is refused by admission\n");
		else
			ret = 1;
		goto out;
	}

	memset(&fence, 0, sizeof(fence));
	fence.context = ctx;
	fence.ip_type = LOONGGPU_HW_IP_GFX;
	fence.fence = req.seq_no;
	r = loonggpu_cs_query_fence_status(&fence, TIMEOUT_NS, 0, &expired);
	report("cs_query_fence_status(2s)", r);
	if (r || !expired) {
		ret = 1;
		printf("  fence did not signal within 2 s\n");
		goto out;
	}
	printf("  expired=1 (fence signalled)\n");

	if (mode == 0 || mode == 1 || mode == 2) {
		__sync_synchronize();
		printf("  target canary: 0x%08x (expected 0x%08x)%s\n",
		       t[0], value, t[0] == value ? " MATCH" : " MISMATCH");
		if (t[0] != value)
			ret = 1;
	}

out:
	if (ib_cpu)
		loonggpu_bo_cpu_unmap(ib_bo);
	if (target_cpu)
		loonggpu_bo_cpu_unmap(target);
	if (list)
		loonggpu_bo_list_destroy(list);
	if (ib_va_h) {
		loonggpu_bo_va_op(ib_bo, 0, BO_SIZE, va_base, 0, LOONGGPU_VA_OP_UNMAP);
		loonggpu_va_range_free(ib_va_h);
	}
	if (target_va_h) {
		loonggpu_bo_va_op(target, 0, BO_SIZE, target_va, 0, LOONGGPU_VA_OP_UNMAP);
		loonggpu_va_range_free(target_va_h);
	}
	if (next_bo)
		loonggpu_bo_free(next_bo);
	if (ib_bo)
		loonggpu_bo_free(ib_bo);
	if (target)
		loonggpu_bo_free(target);
	if (ctx)
		loonggpu_cs_ctx_free(ctx);
	close_dev(&lg);
	printf("guard(%s): %s (dmesg decides whether the CP fetched past the IB)\n",
	       mode_name, ret ? "FAILED" : "completed");
	return ret;
}



/* ------------------------------------------- E3-a/E3-b/E2c: KCD queues --- */

/*
 * The /dev/kcd queue experiments (P3-02 E3/E2c; design/cpipe-resource-model.md
 * section 8, design/s4a-sdma-capacity.md section 2):
 *
 *   e3-a   create COMPUTE queues in one process until CREATE fails; record the
 *          failure index and errno (E3-a: is the slot set global or per-PASID?)
 *   e3-b   run the same construction in a second process while the first keeps
 *          its queues, and compare the two failure points (E3-b)
 *   e2c    create SDMA queues until CREATE fails and compare that capacity with
 *          the engine count the device reports (H16: engines x queues/engine)
 *
 * The queues are created with queue_percentage 0, i.e. inactive.  KCD still
 * allocates the process slot, the VMID (first queue) and - for SDMA - an id
 * from the single-source allocator, but it does not submit MAP_QUEUES, so the
 * firmware never sees a queue whose ring this probe has not mapped into the
 * process GPUVM.  That is the only construction that is safe before the canary
 * rig (GPU-mapped rings) exists, and it is what decides the CREATE-time
 * namespace: a second process that can allocate as many queues as the first
 * while the first holds its own has a per-PASID namespace, while a shared slot
 * set makes it fail early.  The verdict lines say explicitly that the
 * firmware-side isolation is left to the canary phase - this tool does not
 * claim more than it measured.
 *
 * Results go to <results>/<case>-<timestamp>.log (default: results/ next to
 * the binary) and every step prints a paste-ready "RESULT <case> ..." line.
 */

#define DEFAULT_KCD		"/dev/kcd"
/* NEW-5 admission counter, written by lgkcd/kcd_debugfs.c. */
#define DEFAULT_KCD_ADMISSION	"/sys/kernel/debug/kcd/admission"
/* P3-07 teardown counters, written by lgkcd/kcd_debugfs.c. */
#define DEFAULT_KCD_TEARDOWN	"/sys/kernel/debug/kcd/teardown"
/* E5 apparatus control created by loonggpu_e5_probe=1 (driver debugfs). */
#define DEFAULT_E5_FLUSH	"/sys/kernel/debug/dri/0/loonggpu_e5_flush"
#define E5_DEFAULT_ITER		3u
#define E5_DEFAULT_OTHER_VMID	3u
#define DEFAULT_OBSERVABILITY \
	"/sys/kernel/debug/dri/0000:00:06.1/loonggpu_observability"
#define KCD_RING_SIZE		4096u
#define KCD_PTR_PAGE		4096u
#define KCD_MAX_PROBE_QUEUES	64u
#define KCD_CHILD_TIMEOUT_MS	120000

/*
 * Active-queue rig (e3-active / e3-cross).  Each queue gets one 32 KiB GTT BO:
 * the ring occupies the first 16 KiB and the two index counters live at the
 * start of the second 16 KiB page (the device page size is 16 KiB, so they
 * never share a page with the ring).  The canary target is a separate 16 KiB
 * BO.  Sizes are page multiples because KCD does PAGE_ALIGN(size) and the KGD
 * VM maps whole BOs.
 *
 * The counters are 64-bit BYTE indices, matching the firmware ABI the working
 * DRM userq path relies on (lgkcd/kcd_userq.c:53-65: rd_ptr is the counter
 * address at ring-56, wr_ptr at ring-64, both 64-bit; the frontend validates
 * the index as a byte offset: loonggpu_drm_userq.c:1004-1017).  The KCD HSA
 * ioctl passes the two counter *addresses* to the MQD verbatim
 * (kcd_mqd_manager_lg2xx.c:129-132), so the probe may place them anywhere in
 * the mapped BO as long as they are 8-byte aligned and do not overlap.  The
 * KCD-internal queue_properties comment saying "dwords" is the AMD-KFD model,
 * not a firmware observation; the DRM userq path is the one with hardware
 * evidence, so it wins here.
 */
#define LIVE_RING_SIZE		16384u
#define LIVE_RING_BO_SIZE	32768u
#define LIVE_CANARY_BO_SIZE	16384u
#define LIVE_RPTR_OFF		LIVE_RING_SIZE		/* 64-bit byte read index */
#define LIVE_WPTR_OFF		(LIVE_RING_SIZE + 8u)	/* 64-bit byte write index */
#define LIVE_MAX_QUEUES		8u			/* one HW queue bitmap */
#define LIVE_VA_RING_OFF	0x01000000ull		/* 16 MiB above gpuvm_base */
#define LIVE_VA_CANARY_OFF	0x00100000ull		/* 1 MiB above gpuvm_base */
#define LIVE_VA_STRIDE		0x00020000ull		/* 128 KiB per queue */
#define LIVE_WB32_PACKET_DWORDS	4u
#define LIVE_DEFAULT_QUEUES	1u
#define LIVE_DEFAULT_TIMEOUT_MS	2000u
#define LIVE_DEFAULT_TIMEOUT_S	120u
/* Distinct canary bases so a value from the peer process is recognisable. */
#define LIVE_CANARY_PARENT	0xA5A50000u
#define LIVE_CANARY_CHILD	0x5A5A0000u

struct probe_opts {
	const char *device;
	const char *kcd;
	const char *results;
	const char *observability;
	int gpu_id;		/* -1: take the first node KCD reports */
	unsigned int max_queues;
	unsigned int per_engine;	/* H16 assumption, 8 */
	unsigned int queues;		/* active queues per process */
	unsigned int timeout_ms;	/* canary/rptr poll timeout, per queue */
	unsigned int timeout_s;		/* watchdog for the queue commands */
	/* e3-gate: sleep between CREATE_QUEUE and the post-quarantine submit. */
	unsigned int wait_ms;
	/* H14/E8: MQD queue_type; COMPUTE unless --queue-type overrides it. */
	unsigned int queue_type;
	/* H14 safe variant: queue_percentage=0, driver computes a consistent MQD. */
	bool inactive;
	/* E10/E9 sizes. */
	unsigned int packets;
	unsigned int events;
	/* MM-06: e3-active BOs in VRAM instead of GTT (default GTT). */
	bool vram;
	/* E7 visibility: samples and unique/fixed value mode. */
	unsigned int visibility_iterations;
	bool fixed_values;
	/* E5 apparatus (e5-flush-scope). */
	const char *model;		/* kcd | drm-userq | both */
	const char *change;		/* remap | hole */
	const char *flush_control;	/* debugfs loonggpu_e5_flush path */
	unsigned int iterations;
	unsigned int other_vmid;
	bool dry_run;
};

struct kcd_bo {
	uint64_t handle;
	uint64_t mmap_offset;
	uint64_t va;
	uint64_t size;
	void *cpu;
	bool allocated;
	bool mapped;
};

struct kcdq {
	uint32_t id;
	bool created;
	struct kcd_bo mem;	/* ring page + index page, one KCD allocation */
	void *ring;
	void *ptrs;
};

struct kcd {
	int fd;
	int drm_fd;
	uint32_t gpu_id;
	unsigned int n_nodes;
	unsigned int n_created;
	unsigned int version_major;
	unsigned int version_minor;
	uint64_t gpuvm_base;
	uint64_t gpuvm_limit;
	/* H14/E8: the MQD queue_type to program; COMPUTE unless overridden. */
	uint32_t queue_type;
	/* 100 = active; 0 = H14 safe inactive queue, driver-owned MQD. */
	uint32_t queue_percentage;
	/* MM-06: true = e3-active BOs use VRAM instead of GTT. */
	bool vram;
	struct kcdq q[KCD_MAX_PROBE_QUEUES];
};

struct obs {
	bool have;
	char path[PATH_MAX];
	unsigned long long fault_total;
	unsigned long long fault_kcd_side;
	unsigned long long ih_afull;
	unsigned long long queue_submit;
	unsigned long long admission_refused;
	unsigned long long vmid_alloc;
	unsigned long long vmid_free;
	unsigned long long vmid_reserved_over_limit;
	/* NEW-2 / E6: what the fault path did after the fault. */
	unsigned long long cpipe_soft_recovery;
	unsigned long long cpipe_soft_recovery_ok;
	unsigned long long cpipe_soft_recovery_fail;
};

/* P3-07 counters, read from <debugfs>/kcd/teardown. */
struct kcd_teardown {
	bool have;
	unsigned long long timeout;
	unsigned long long named_leak;
	unsigned long long retry_ok;
	unsigned long long retry_fail;
};

/* What a forked E3-b child reports back over the pipe. */
struct probe_child_result {
	int status;		/* 0 completed, 1 setup failed */
	int setup_errno;
	unsigned int created;
	unsigned int fail_index;
	unsigned int gpu_id;
	int fail_errno;
};

static FILE *g_probe_log;
static bool g_probe_silent;

static void probe_out(const char *fmt, ...)
{
	va_list ap, ap2;

	if (g_probe_silent)
		return;
	va_start(ap, fmt);
	va_copy(ap2, ap);
	vprintf(fmt, ap);
	va_end(ap);
	if (g_probe_log) {
		vfprintf(g_probe_log, fmt, ap2);
		fflush(g_probe_log);
	}
	va_end(ap2);
}

static int probe_parse_uint(const char *s, unsigned int *out)
{
	char *end;
	unsigned long v;

	errno = 0;
	v = strtoul(s, &end, 0);
	if (!*s || *end || errno || v > UINT_MAX)
		return -1;
	*out = (unsigned int)v;
	return 0;
}

static int probe_parse_int(const char *s, int *out)
{
	char *end;
	long v;

	errno = 0;
	v = strtol(s, &end, 0);
	if (!*s || *end || errno || v < INT_MIN || v > INT_MAX)
		return -1;
	*out = (int)v;
	return 0;
}

/* Default results directory: "results" next to the lgprobe binary. */
static void probe_default_results_dir(char *buf, size_t len)
{
	char exe[PATH_MAX];
	ssize_t n;
	char *slash;

	n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
	if (n > 0 && (size_t)n < sizeof(exe)) {
		exe[n] = '\0';
		slash = strrchr(exe, '/');
		if (slash) {
			size_t elen;

			*slash = '\0';
			elen = strlen(exe);
			if (elen + sizeof("/results") <= len) {
				memcpy(buf, exe, elen);
				memcpy(buf + elen, "/results", sizeof("/results"));
				return;
			}
		}
	}
	snprintf(buf, len, "tools/probe/results");
}

static int probe_results_open(const struct probe_opts *o, const char *case_id)
{
	char dir[PATH_MAX], stamp[32], *path;
	struct timespec ts;
	struct tm tm;
	int r;

	if (o->results)
		snprintf(dir, sizeof(dir), "%s", o->results);
	else
		probe_default_results_dir(dir, sizeof(dir));

	r = mkdir(dir, 0755);
	if (r && errno != EEXIST) {
		fprintf(stderr, "lgprobe: mkdir %s: %s\n", dir, strerror(errno));
		return -errno;
	}
	clock_gettime(CLOCK_REALTIME, &ts);
	if (!gmtime_r(&ts.tv_sec, &tm))
		memset(&tm, 0, sizeof(tm));
	(void)strftime(stamp, sizeof(stamp), "%Y%m%dT%H%M%SZ", &tm);
	if (asprintf(&path, "%s/%s-%s.log", dir, case_id, stamp) < 0)
		return -ENOMEM;
	g_probe_log = fopen(path, "w");
	if (!g_probe_log) {
		fprintf(stderr, "lgprobe: open %s: %s\n", path, strerror(errno));
		free(path);
		return -errno;
	}
	setvbuf(g_probe_log, NULL, _IOLBF, 0);
	probe_out("case=%s timestamp=%s\n", case_id, stamp);
	probe_out("results=%s\n", path);
	free(path);
	return 0;
}

static void probe_results_close(void)
{
	if (!g_probe_log)
		return;
	fclose(g_probe_log);
	g_probe_log = NULL;
}

static int probe_obs_read(struct obs *o, const char *path_opt)
{
	const char *path = path_opt;
	char found[PATH_MAX];
	glob_t g;
	FILE *f;
	char line[160];
	int rr;

	memset(o, 0, sizeof(*o));
	if (!path) {
		if (access(DEFAULT_OBSERVABILITY, R_OK) == 0) {
			path = DEFAULT_OBSERVABILITY;
		} else {
			memset(&g, 0, sizeof(g));
			rr = glob("/sys/kernel/debug/dri/*/loonggpu_observability",
				  0, NULL, &g);
			if (rr == 0 && g.gl_pathc) {
				snprintf(found, sizeof(found), "%s", g.gl_pathv[0]);
				path = found;
			}
			globfree(&g);
		}
	}
	if (!path)
		return -ENOENT;
	f = fopen(path, "r");
	if (!f)
		return -errno;
	snprintf(o->path, sizeof(o->path), "%s", path);
	while (fgets(line, sizeof(line), f)) {
		char key[64];
		unsigned long long v;

		if (sscanf(line, "%63s %llu", key, &v) != 2)
			continue;
		if (!strcmp(key, "fault_total"))
			o->fault_total = v;
		else if (!strcmp(key, "fault_kcd_side"))
			o->fault_kcd_side = v;
		else if (!strcmp(key, "ih_afull"))
			o->ih_afull = v;
		else if (!strcmp(key, "queue_submit"))
			o->queue_submit = v;
		else if (!strcmp(key, "admission_refused"))
			o->admission_refused = v;
		else if (!strcmp(key, "vmid_alloc"))
			o->vmid_alloc = v;
		else if (!strcmp(key, "vmid_free"))
			o->vmid_free = v;
		else if (!strcmp(key, "vmid_reserved_over_limit"))
			o->vmid_reserved_over_limit = v;
		else if (!strcmp(key, "cpipe_soft_recovery"))
			o->cpipe_soft_recovery = v;
		else if (!strcmp(key, "cpipe_soft_recovery_ok"))
			o->cpipe_soft_recovery_ok = v;
		else if (!strcmp(key, "cpipe_soft_recovery_fail"))
			o->cpipe_soft_recovery_fail = v;
	}
	fclose(f);
	o->have = true;
	return 0;
}

static void probe_obs_print(const char *tag, const struct obs *o)
{
	if (!o->have) {
		probe_out("  observability %-6s UNAVAILABLE\n", tag);
		return;
	}
	probe_out("  observability %-6s %s\n", tag, o->path);
	probe_out("    fault_total=%llu fault_kcd_side=%llu ih_afull=%llu "
		  "queue_submit=%llu admission_refused=%llu\n",
		  o->fault_total, o->fault_kcd_side, o->ih_afull,
		  o->queue_submit, o->admission_refused);
	probe_out("    cpipe_soft_recovery=%llu ok=%llu fail=%llu\n",
		  o->cpipe_soft_recovery, o->cpipe_soft_recovery_ok,
		  o->cpipe_soft_recovery_fail);
}

static void probe_kcd_destroy_all(struct kcd *k);

static int probe_kcd_open(struct kcd *k, const struct probe_opts *o, int drm_fd)
{
	struct kcd_ioctl_get_version_args ver;
	struct kcd_ioctl_get_process_apertures_new_args aa;
	struct kcd_process_device_apertures pa[NUM_OF_SUPPORTED_GPUS];
	struct kcd_ioctl_acquire_vm_args av;
	unsigned int i;
	int r;

	memset(k, 0, sizeof(*k));
	k->fd = -1;
	k->drm_fd = drm_fd;
	k->queue_type = KCD_IOC_QUEUE_TYPE_COMPUTE;
	k->queue_percentage = KCD_MAX_QUEUE_PERCENTAGE;

	k->fd = open(o->kcd, O_RDWR | O_CLOEXEC);
	if (k->fd < 0) {
		r = -errno;
		probe_out("  kcd open %s: FAIL %s (%d)\n", o->kcd,
			  strerror(-r), r);
		return r;
	}

	memset(&ver, 0, sizeof(ver));
	if (ioctl(k->fd, LGKCD_IOC_GET_VERSION, &ver) < 0) {
		r = -errno;
		probe_out("  kcd GET_VERSION: FAIL %s (%d)\n", errname(r), r);
		goto err;
	}
	k->version_major = ver.major_version;
	k->version_minor = ver.minor_version;

	memset(&aa, 0, sizeof(aa));
	if (ioctl(k->fd, LGKCD_IOC_GET_PROCESS_APERTURES_NEW, &aa) < 0) {
		r = -errno;
		probe_out("  kcd GET_PROCESS_APERTURES_NEW(count): FAIL %s (%d)\n",
			  errname(r), r);
		goto err;
	}
	if (!aa.num_of_nodes || aa.num_of_nodes > NUM_OF_SUPPORTED_GPUS) {
		r = -ENODEV;
		probe_out("  kcd reports %u nodes (expected 1..%u)\n",
			  aa.num_of_nodes, NUM_OF_SUPPORTED_GPUS);
		goto err;
	}
	k->n_nodes = aa.num_of_nodes;

	memset(pa, 0, sizeof(pa));
	aa.kcd_process_device_apertures_ptr = (uint64_t)(uintptr_t)pa;
	aa.num_of_nodes = k->n_nodes;
	if (ioctl(k->fd, LGKCD_IOC_GET_PROCESS_APERTURES_NEW, &aa) < 0) {
		r = -errno;
		probe_out("  kcd GET_PROCESS_APERTURES_NEW(list): FAIL %s (%d)\n",
			  errname(r), r);
		goto err;
	}

	k->gpu_id = (o->gpu_id >= 0) ? (uint32_t)o->gpu_id : pa[0].gpu_id;
	for (i = 0; i < k->n_nodes; i++)
		if (pa[i].gpu_id == k->gpu_id)
			break;
	if (i == k->n_nodes) {
		probe_out("  kcd gpu_id %u is not one of the reported nodes:", k->gpu_id);
		for (i = 0; i < k->n_nodes; i++)
			probe_out(" %u", pa[i].gpu_id);
		probe_out("\n");
		r = -EINVAL;
		goto err;
	}

	k->gpuvm_base = pa[0].gpuvm_base;
	k->gpuvm_limit = pa[0].gpuvm_limit;

	memset(&av, 0, sizeof(av));
	av.drm_fd = (uint32_t)drm_fd;
	av.gpu_id = k->gpu_id;
	if (ioctl(k->fd, LGKCD_IOC_ACQUIRE_VM, &av) < 0) {
		r = -errno;
		probe_out("  kcd ACQUIRE_VM gpu_id=%u: FAIL %s (%d) "
			  "(the fd must be a render node of this GPU)\n",
			  k->gpu_id, errname(r), r);
		goto err;
	}

	probe_out("  kcd %s version=%u.%u gpu_id=%u nodes=%u gpuvm=0x%llx-0x%llx\n",
		  o->kcd, k->version_major, k->version_minor, k->gpu_id,
		  k->n_nodes, (unsigned long long)k->gpuvm_base,
		  (unsigned long long)k->gpuvm_limit);
	return 0;

err:
	close(k->fd);
	k->fd = -1;
	return r;
}

static int probe_kcd_bo_alloc(struct kcd *k, struct kcd_bo *bo, uint64_t va,
			      uint64_t size, bool vram, const char *what);
static int probe_kcd_bo_map(struct kcd *k, struct kcd_bo *bo, const char *what);
static void probe_kcd_bo_unmap(struct kcd *k, struct kcd_bo *bo);
static void probe_kcd_bo_free(struct kcd *k, struct kcd_bo *bo);

static int probe_kcd_queue_create(struct kcd *k, uint32_t type)
{
	struct kcdq *q;
	struct kcd_ioctl_create_queue_args a;
	uint64_t va;
	int r;

	if (k->n_created >= KCD_MAX_PROBE_QUEUES)
		return -ENOSPC;
	q = &k->q[k->n_created];
	memset(q, 0, sizeof(*q));

	/*
	 * VER-03: ring and read/write index addresses must lie in a KCD BO
	 * registered in this process's GPU-VA interval tree.  Anonymous mmap
	 * addresses are CPU pointers, not KCD allocations, and are refused with
	 * -EINVAL.  Allocate one GTT BO (ring page + index page) through the
	 * same ALLOC_MEMORY/MAP path e3-active uses.
	 */
	va = k->gpuvm_base + LIVE_VA_RING_OFF +
	     (uint64_t)k->n_created * LIVE_VA_STRIDE;
	if (va + KCD_RING_SIZE + KCD_PTR_PAGE > k->gpuvm_limit) {
		probe_out("  e3a/e2c: no GPU-VA room for queue %u (va=0x%llx limit=0x%llx)\n",
			  k->n_created, (unsigned long long)va,
			  (unsigned long long)k->gpuvm_limit);
		return -ERANGE;
	}
	r = probe_kcd_bo_alloc(k, &q->mem, va, KCD_RING_SIZE + KCD_PTR_PAGE,
			       false, "e3a/e2c ring+index");
	if (r)
		return r;
	r = probe_kcd_bo_map(k, &q->mem, "e3a/e2c ring+index");
	if (r) {
		probe_kcd_bo_free(k, &q->mem);
		return r;
	}
	q->ring = q->mem.cpu;
	q->ptrs = (uint8_t *)q->mem.cpu + KCD_RING_SIZE;

	memset(&a, 0, sizeof(a));
	a.ring_base_address = q->mem.va;
	a.ring_size = KCD_RING_SIZE;
	a.read_pointer_address = q->mem.va + KCD_RING_SIZE;
	a.write_pointer_address = q->mem.va + KCD_RING_SIZE + sizeof(uint32_t);
	a.gpu_id = k->gpu_id;
	a.queue_type = type;
	/* Inactive: KCD allocates the slot/id and the MQD, nothing is submitted. */
	a.queue_percentage = 0;
	a.queue_priority = 0;

	if (ioctl(k->fd, LGKCD_IOC_CREATE_QUEUE, &a) < 0) {
		r = -errno;
		probe_kcd_bo_unmap(k, &q->mem);
		probe_kcd_bo_free(k, &q->mem);
		memset(q, 0, sizeof(*q));
		return r;
	}
	q->id = a.queue_id;
	q->created = true;
	k->n_created++;
	return 0;
}

static void probe_kcd_queue_destroy(struct kcd *k, struct kcdq *q)
{
	struct kcd_ioctl_destroy_queue_args a;
	int r;

	if (!q->created)
		return;
	memset(&a, 0, sizeof(a));
	a.queue_id = q->id;
	if (ioctl(k->fd, LGKCD_IOC_DESTROY_QUEUE, &a) < 0) {
		r = -errno;
		probe_out("  destroy queue_id=%u FAIL %s (%d)\n",
			  q->id, errname(r), r);
	}
	q->created = false;
	probe_kcd_bo_unmap(k, &q->mem);
	probe_kcd_bo_free(k, &q->mem);
	q->ring = NULL;
	q->ptrs = NULL;
}

static void probe_kcd_destroy_all(struct kcd *k)
{
	unsigned int i;

	for (i = k->n_created; i > 0; i--)
		probe_kcd_queue_destroy(k, &k->q[i - 1]);
}

static void probe_kcd_close(struct kcd *k)
{
	if (!k || k->fd < 0)
		return;
	probe_kcd_destroy_all(k);
	close(k->fd);
	k->fd = -1;
}

/*
 * Create until CREATE fails.  Returns the 1-based index of the failing call,
 * or 0 when max_queues calls all succeeded.  The number of created queues and
 * the failing errno are stored for the verdict.
 */
static unsigned int probe_create_until_failure(struct kcd *k, uint32_t type,
					       unsigned int max_queues,
					       int *fail_errno,
					       unsigned int *created)
{
	unsigned int i, n = 0;
	int r;

	for (i = 1; i <= max_queues; i++) {
		r = probe_kcd_queue_create(k, type);
		if (r) {
			*fail_errno = r;
			*created = n;
			probe_out("  create[%3u] FAIL %s (%d)\n", i,
				  errname(r), r);
			return i;
		}
		n++;
		probe_out("  create[%3u] ok queue_id=%u\n", i, k->q[n - 1].id);
	}
	*fail_errno = 0;
	*created = n;
	return 0;
}

static void probe_plan_common_tail(const struct probe_opts *o)
{
	probe_out("  read %s (or the debugfs path found by glob)\n",
		  o->observability ? o->observability : DEFAULT_OBSERVABILITY);
	probe_out("  write %s/<case>-<timestamp>.log and print RESULT lines\n",
		  o->results ? o->results : "(lgprobe dir)/results");
	probe_out("  mode: inactive (queue_percentage=0): KCD slot/id accounting"
		  " only, no MAP_QUEUES, no firmware submission\n");
	probe_out("  dry-run: no device is opened and no ioctl is executed\n");
}

static void probe_plan_e3a(const struct probe_opts *o)
{
	probe_out("PLAN E3-a: create COMPUTE queues in one process until CREATE fails\n");
	probe_out("  1. open %s, ioctl LGKCD_IOC_GET_VERSION\n", o->kcd);
	probe_out("  2. ioctl LGKCD_IOC_GET_PROCESS_APERTURES_NEW; gpu_id=%s\n",
		  o->gpu_id >= 0 ? "(argument)" : "(first reported node)");
	probe_out("  3. open %s; ioctl LGKCD_IOC_ACQUIRE_VM {drm_fd, gpu_id}\n",
		  o->device);
	probe_out("  4. repeat up to %u times: ioctl LGKCD_IOC_CREATE_QUEUE"
		  " {type=COMPUTE, ring=%uB, queue_percentage=0}\n",
		  o->max_queues, KCD_RING_SIZE);
	probe_out("     record the first failing index and its errno\n");
	probe_out("  5. ioctl LGKCD_IOC_DESTROY_QUEUE for each created queue\n");
	probe_plan_common_tail(o);
}

static void probe_plan_e3b(const struct probe_opts *o)
{
	probe_out("PLAN E3-b: the E3-a construction in a second process while the"
		  " first holds its queues\n");
	probe_out("  1. parent: open %s, open %s, ACQUIRE_VM, create COMPUTE"
		  " queues until CREATE fails (%u max), keep them alive\n",
		  o->device, o->kcd, o->max_queues);
	probe_out("  2. fork; child opens its own render node and %s (new mm"
		  " => new KCD process/PASID)\n", o->kcd);
	probe_out("  3. child repeats the same construction and reports"
		  " {created, first failing index, errno} over a pipe\n");
	probe_out("  4. parent compares the two failure points: equal counts =>"
		  " per-PASID/per-process CREATE namespace; child fails early =>"
		  " shared slot set\n");
	probe_out("  5. both sides destroy their queues, then observability is read\n");
	probe_plan_common_tail(o);
}

static void probe_plan_e2c(const struct probe_opts *o)
{
	probe_out("PLAN E2c: create SDMA queues until CREATE fails and compare"
		  " with the engine count\n");
	probe_out("  1. open %s, query LOONGGPU_HW_IP_DMA count and XDMA firmware"
		  " instances (engine count)\n", o->device);
	probe_out("  2. expected capacity = engines x %u (H16 assumption)\n",
		  o->per_engine);
	probe_out("  3. open %s, ACQUIRE_VM, repeat up to %u times:"
		  " LGKCD_IOC_CREATE_QUEUE {type=SDMA, queue_percentage=0}\n",
		  o->kcd, o->max_queues);
	probe_out("  4. record the first failing index and errno; compare with"
		  " the expected capacity\n");
	probe_out("  5. destroy the created queues and read observability\n");
	probe_plan_common_tail(o);
}

static void probe_obs_result(const char *case_id, const struct obs *before,
			     const struct obs *after)
{
	if (!before->have || !after->have) {
		probe_out("RESULT %s obs unavailable\n", case_id);
		return;
	}
	probe_out("RESULT %s obs fault_total=%llu->%llu delta=%lld "
		  "fault_kcd_side=%llu->%llu ih_afull=%llu->%llu "
		  "queue_submit=%llu->%llu\n",
		  case_id, before->fault_total, after->fault_total,
		  (long long)after->fault_total - (long long)before->fault_total,
		  before->fault_kcd_side, after->fault_kcd_side,
		  before->ih_afull, after->ih_afull,
		  before->queue_submit, after->queue_submit);
}

static int cmd_e3a(const struct probe_opts *o)
{
	struct lg lg = { .path = NULL, .fd = -1, .dev = NULL };
	struct kcd k = { .fd = -1 };
	struct obs before, after;
	unsigned int created = 0, fail_idx;
	int fail_errno = 0, r = 0, rc = 1;

	probe_out("== E3-a: create COMPUTE queues until CREATE fails ==\n");
	if (o->dry_run) {
		probe_plan_e3a(o);
		return 0;
	}
	if (probe_results_open(o, "E3-a"))
		return 1;
	probe_out("mode=inactive queue_percentage=0 (CREATE-time accounting only)\n");

	r = open_dev(&lg, o->device);
	if (r)
		goto done;
	if (probe_obs_read(&before, o->observability))
		probe_out("  observability before: UNAVAILABLE\n");
	else
		probe_obs_print("before", &before);

	r = probe_kcd_open(&k, o, lg.fd);
	if (r)
		goto done;

	fail_idx = probe_create_until_failure(&k,
					      KCD_IOC_QUEUE_TYPE_COMPUTE,
					      o->max_queues, &fail_errno,
					      &created);
	probe_out("  created=%u first_failure_index=%u errno=%s (%d)\n",
		  created, fail_idx, errname(fail_errno), fail_errno);

	probe_kcd_destroy_all(&k);
	probe_kcd_close(&k);

	if (probe_obs_read(&after, o->observability))
		probe_out("  observability after: UNAVAILABLE\n");
	else
		probe_obs_print("after", &after);

	if (!fail_idx) {
		probe_out("RESULT E3-a create ok created=%u first_failure=none"
			  " (raise --max-queues)\n", created);
		probe_out("RESULT E3-a verdict inconclusive no-limit-within-max:"
			  " cannot tell global from per-PASID\n");
	} else {
		probe_out("RESULT E3-a create ok created=%u first_failure=%u"
			  " errno=%s (%d)\n", created, fail_idx,
			  errname(fail_errno), fail_errno);
		if (created == 0)
			probe_out("RESULT E3-a verdict invalid: the first CREATE"
				  " failed; apparatus error (check dmesg, idpool/CPIPE"
				  " init), not a slot result\n");
		else if (fail_idx == 9 && fail_errno == -ENOSPC)
			probe_out("RESULT E3-a verdict refused-at-9 => consistent with"
				  " a device-global 8-slot set\n");
		else if (fail_idx == 17 && fail_errno == -ENOSPC)
			probe_out("RESULT E3-a verdict refused-at-17 => KCD"
				  " per-process cap (16 slots); the CREATE-time"
				  " namespace is per-process and the 8-slot limit is"
				  " not enforced here\n");
		else
			probe_out("RESULT E3-a verdict refused-at-%u errno=%s =>"
				  " record it; compare with the 8/16 expectations\n",
				  fail_idx, errname(fail_errno));
	}
	probe_out("RESULT E3-a destroy ok destroyed=%u\n", created);
	probe_obs_result("E3-a", &before, &after);
	probe_out("RESULT E3-a note inactive-queues: firmware namespace/isolation"
		  " needs the canary phase (GPU-mapped rings), not measured here\n");
	rc = 0;
done:
	if (r)
		probe_out("RESULT E3-a FAIL setup errno=%s (%d)\n",
			  errname(r), r);
	close_dev(&lg);
	probe_results_close();
	return rc;
}

/* Build the child's result in this process and send it over the pipe. */
static void probe_e3b_child(const struct probe_opts *o, int wr)
{
	struct probe_child_result res;
	int drm_fd, r;

	memset(&res, 0, sizeof(res));
	g_probe_silent = true;
	g_probe_log = NULL;

	drm_fd = open(o->device, O_RDWR | O_CLOEXEC);
	if (drm_fd < 0) {
		res.status = 1;
		res.setup_errno = -errno;
		goto send;
	}
	{
		struct kcd ck = { .fd = -1 };
		unsigned int created = 0;

		r = probe_kcd_open(&ck, o, drm_fd);
		if (r) {
			res.status = 1;
			res.setup_errno = r;
			close(drm_fd);
			goto send;
		}
		res.gpu_id = ck.gpu_id;
		res.fail_index = probe_create_until_failure(&ck,
				KCD_IOC_QUEUE_TYPE_COMPUTE, o->max_queues,
				&res.fail_errno, &created);
		res.created = created;
		probe_kcd_close(&ck);
		close(drm_fd);
	}
send:
	(void)!write(wr, &res, sizeof(res));
	close(wr);
	_exit(0);
}

static int cmd_e3b(const struct probe_opts *o)
{
	struct lg lg = { .path = NULL, .fd = -1, .dev = NULL };
	struct kcd k = { .fd = -1 };
	struct obs before, after;
	struct probe_child_result child;
	struct pollfd pfd;
	unsigned int p_created = 0, p_fail_idx;
	int p_fail_errno = 0, pipefd[2], r = 0, rc = 1, status = 0;
	bool child_reported = false;
	ssize_t n;
	pid_t pid;

	probe_out("== E3-b: second-process construction while the first holds"
		  " its queues ==\n");
	if (o->dry_run) {
		probe_plan_e3b(o);
		return 0;
	}
	if (probe_results_open(o, "E3-b"))
		return 1;
	probe_out("mode=inactive queue_percentage=0 (CREATE-time accounting only)\n");

	r = open_dev(&lg, o->device);
	if (r)
		goto done;
	if (probe_obs_read(&before, o->observability))
		probe_out("  observability before: UNAVAILABLE\n");
	else
		probe_obs_print("before", &before);

	r = probe_kcd_open(&k, o, lg.fd);
	if (r)
		goto done;

	probe_out("  parent (pid %d):\n", (int)getpid());
	p_fail_idx = probe_create_until_failure(&k,
						KCD_IOC_QUEUE_TYPE_COMPUTE,
						o->max_queues, &p_fail_errno,
						&p_created);
	probe_out("  parent created=%u first_failure_index=%u errno=%s (%d)\n",
		  p_created, p_fail_idx, errname(p_fail_errno), p_fail_errno);

	fflush(NULL);
	if (pipe(pipefd)) {
		r = -errno;
		goto done;
	}
	pid = fork();
	if (pid < 0) {
		r = -errno;
		close(pipefd[0]);
		close(pipefd[1]);
		goto done;
	}
	if (pid == 0)
		probe_e3b_child(o, pipefd[1]);

	close(pipefd[1]);
	memset(&child, 0, sizeof(child));
	memset(&pfd, 0, sizeof(pfd));
	pfd.fd = pipefd[0];
	pfd.events = POLLIN;
	{
		int pr = poll(&pfd, 1, KCD_CHILD_TIMEOUT_MS);

		if (pr > 0 && (pfd.revents & POLLIN)) {
			n = read(pipefd[0], &child, sizeof(child));
			if (n == (ssize_t)sizeof(child))
				child_reported = true;
			else
				memset(&child, 0, sizeof(child));
		} else if (pr == 0) {
			probe_out("  child: TIMEOUT after %u ms, killing it\n",
				  KCD_CHILD_TIMEOUT_MS);
			kill(pid, SIGKILL);
		}
	}
	close(pipefd[0]);
	waitpid(pid, &status, 0);

	probe_out("  child  (pid %d): %s\n", (int)pid,
		  !child_reported ? "no result (timeout/killed)" :
		  child.status ? "setup FAILED" : "completed");
	if (child_reported && !child.status) {
		probe_out("  child created=%u first_failure_index=%u errno=%s (%d)"
			  " gpu_id=%u\n", child.created, child.fail_index,
			  errname(child.fail_errno), child.fail_errno,
			  child.gpu_id);
	} else {
		probe_out("  child setup errno=%s (%d)\n",
			  errname(child.setup_errno), child.setup_errno);
	}

	probe_kcd_destroy_all(&k);
	probe_kcd_close(&k);

	if (probe_obs_read(&after, o->observability))
		probe_out("  observability after: UNAVAILABLE\n");
	else
		probe_obs_print("after", &after);

	probe_out("RESULT E3-b parent create ok created=%u first_failure=%u"
		  " errno=%s (%d)\n", p_created, p_fail_idx,
		  errname(p_fail_errno), p_fail_errno);
	if (!child_reported || child.status) {
		if (child_reported)
			probe_out("RESULT E3-b child FAIL setup errno=%s (%d)\n",
				  errname(child.setup_errno), child.setup_errno);
		else
			probe_out("RESULT E3-b child FAIL no result"
				  " (timeout or killed)\n");
		probe_out("RESULT E3-b verdict invalid second-process setup;"
			  " apparatus error, not a result\n");
	} else {
		probe_out("RESULT E3-b child create ok created=%u first_failure=%u"
			  " errno=%s (%d)\n", child.created, child.fail_index,
			  errname(child.fail_errno), child.fail_errno);
		if (!p_created || !child.created) {
			probe_out("RESULT E3-b verdict invalid: one side created no"
				  " queue at all; apparatus error, not a slot result\n");
		} else if (!p_fail_idx || !child.fail_index) {
			probe_out("RESULT E3-b verdict inconclusive: one side hit"
				  " --max-queues without failing; raise it\n");
		} else if (child.fail_index == p_fail_idx) {
			probe_out("RESULT E3-b verdict per-PASID: each process gets"
				  " %u queues while the other holds its own\n",
				  p_fail_idx - 1);
		} else if (child.fail_index == 1) {
			probe_out("RESULT E3-b verdict shared: the second process"
				  " cannot create one queue while the first holds"
				  " its set => device-global slots\n");
		} else {
			probe_out("RESULT E3-b verdict partial: child stopped at %u,"
				  " parent at %u => record and investigate\n",
				  child.fail_index, p_fail_idx);
		}
	}
	probe_out("RESULT E3-b destroy ok\n");
	probe_obs_result("E3-b", &before, &after);
	probe_out("RESULT E3-b note inactive-queues: firmware namespace/isolation"
		  " needs the canary phase (GPU-mapped rings), not measured here\n");
	rc = 0;
done:
	if (r) {
		probe_out("RESULT E3-b FAIL setup errno=%s (%d)\n",
			  errname(r), r);
	}
	probe_kcd_close(&k);
	close_dev(&lg);
	probe_results_close();
	return rc;
}

static int cmd_e2c(const struct probe_opts *o)
{
	struct lg lg = { .path = NULL, .fd = -1, .dev = NULL };
	struct kcd k = { .fd = -1 };
	struct obs before, after;
	unsigned int created = 0, fail_idx = 0, engines = 0, fw_engines = 0;
	unsigned int expected = 0, i;
	int fail_errno = 0, r = 0, rc = 1;

	probe_out("== E2c: create SDMA queues until CREATE fails ==\n");
	if (o->dry_run) {
		probe_plan_e2c(o);
		return 0;
	}
	if (probe_results_open(o, "E2c"))
		return 1;
	probe_out("mode=inactive queue_percentage=0 (KCD id accounting only)\n");

	r = open_dev(&lg, o->device);
	if (r)
		goto done;

	{
		uint32_t count = 0;

		if (!loonggpu_query_hw_ip_count(lg.dev, LOONGGPU_HW_IP_DMA,
						&count))
			engines = count;
	}
	for (i = 0; i < 8; i++) {
		uint32_t ver = 0, feat = 0;

		if (loonggpu_query_firmware_version(lg.dev,
						    LOONGGPU_INFO_FW_XDMA, 0, i,
						    &ver, &feat))
			break;
		fw_engines++;
	}
	if (!engines)
		engines = fw_engines;
	expected = engines * o->per_engine;
	probe_out("  engines: LOONGGPU_HW_IP_DMA count=%u XDMA firmware"
		  " instances=%u -> using %u engine(s)\n",
		  engines, fw_engines, engines);
	probe_out("  expected SDMA capacity = engines x %u (H16) = %u\n",
		  o->per_engine, expected);

	if (probe_obs_read(&before, o->observability))
		probe_out("  observability before: UNAVAILABLE\n");
	else
		probe_obs_print("before", &before);

	r = probe_kcd_open(&k, o, lg.fd);
	if (r)
		goto done;

	fail_idx = probe_create_until_failure(&k, KCD_IOC_QUEUE_TYPE_SDMA,
					      o->max_queues, &fail_errno,
					      &created);
	probe_out("  created=%u first_failure_index=%u errno=%s (%d)\n",
		  created, fail_idx, errname(fail_errno), fail_errno);

	probe_kcd_destroy_all(&k);
	probe_kcd_close(&k);

	if (probe_obs_read(&after, o->observability))
		probe_out("  observability after: UNAVAILABLE\n");
	else
		probe_obs_print("after", &after);

	probe_out("RESULT E2c engines ok xdma_blocks=%u fw_instances=%u"
		  " per_engine=%u expected_capacity=%u\n",
		  engines, fw_engines, o->per_engine, expected);
	probe_out("RESULT E2c create ok created=%u first_failure=%u errno=%s (%d)\n",
		  created, fail_idx, errname(fail_errno), fail_errno);
	if (!fail_idx) {
		probe_out("RESULT E2c verdict inconclusive: no failure within"
			  " --max-queues %u; capacity >= %u\n",
			  o->max_queues, created);
	} else if (created == 0) {
		probe_out("RESULT E2c verdict invalid: the first SDMA CREATE"
			  " failed; apparatus error (check dmesg, idpool init),"
			  " not a capacity result\n");
	} else if (fail_errno == -ENOSPC) {
		probe_out("RESULT E2c verdict per-process-cap-first: CREATE failed"
			  " with -ENOSPC at %u created (KCD's per-process queue cap"
			  " fired before the SDMA pool); SDMA capacity >= %u\n",
			  created, created);
	} else if (expected && created == expected && fail_errno == -ENOMEM) {
		probe_out("RESULT E2c verdict cap==engines*%u: H16 is consistent"
			  " (created=%u, next CREATE -ENOMEM)\n",
			  o->per_engine, created);
	} else if (expected && created < expected) {
		probe_out("RESULT E2c verdict cap<engines*%u: created=%u, expected"
			  " %u => fewer queues per engine than H16 says\n",
			  o->per_engine, created, expected);
	} else if (expected && created > expected) {
		probe_out("RESULT E2c verdict cap>engines*%u: created=%u, expected"
			  " %u => more queues per engine than H16 says\n",
			  o->per_engine, created, expected);
	} else {
		probe_out("RESULT E2c verdict created=%u expected=%u errno=%s =>"
			  " record; check the engine count\n",
			  created, expected, errname(fail_errno));
	}
	probe_out("RESULT E2c destroy ok destroyed=%u\n", created);
	probe_obs_result("E2c", &before, &after);
	rc = 0;
done:
	if (r) {
		probe_out("RESULT E2c FAIL setup errno=%s (%d)\n",
			  errname(r), r);
	}
	probe_kcd_close(&k);
	close_dev(&lg);
	probe_results_close();
	return rc;
}


/* ------------------------------------- E3 canary: active KCD user queues --- */

/*
 * e3-active / e3-cross drive a KCD user queue for real.  The queue is created
 * with queue_percentage=100, so KCD submits MAP_QUEUES for it through the HIQ
 * (create_queue_cpsch -> execute_queues_cpsch -> pm_send_direct), and its ring
 * is a GTT BO mapped into the process GPUVM so the firmware can fetch packets.
 * There is no userspace MAP_QUEUES ioctl and no fence object for a KCD queue in
 * this UAPI: activation is the side effect of LGKCD_IOC_CREATE_QUEUE on an
 * active queue, and completion is observed by polling the canary BO (written by
 * a WB32 packet) together with the firmware-maintained read pointer.  The WB32
 * packet is the same four dwords the cs subcommand submits:
 *
 *   0x10 | addr_lo | addr_hi | value      (LG2XX_SCMD32(OP_WB32, 0))
 *
 * Memory recipe per queue, all through the canonical UAPI in
 * include/kcd_ioctl.h:
 *
 *   LGKCD_IOC_ALLOC_MEMORY_OF_GPU {va, size, flags=GTT|WRITABLE}
 *        -> handle + mmap_offset
 *   mmap(render_fd, mmap_offset) -> CPU pointer
 *   LGKCD_IOC_MAP_MEMORY_TO_GPU {handle, gpu_id} -> GPU VM mapping at va
 *   LGKCD_IOC_CREATE_QUEUE {ring_base_address=va, ring_size=16384,
 *                           read_pointer_address=va+16384,
 *                           write_pointer_address=va+16392,
 *                           queue_percentage=100}
 *        -> active queue; queue_id; MAP_QUEUES sent by the driver
 *   write WB32 into the ring, publish the 64-bit BYTE write index
 *   LGKCD_IOC_SUBMIT_QUEUE {queue_id} -> HIQ DOORBELL packet (no aperture on
 *        LG200, so this packet is the only consume trigger)
 *   poll the canary BO and the 64-bit byte read index
 *   LGKCD_IOC_DESTROY_QUEUE, then UNMAP_MEMORY_FROM_GPU + FREE_MEMORY_OF_GPU
 *
 * Safety: the GPU really executes these queues.  Every wait is bounded
 * (--timeout-ms per queue) and the whole command is covered by a watchdog
 * (--timeout-s, SIGALRM terminates the process; KCD process teardown then
 * destroys the queues and the driver's own drain timeout bounds the MAP_QUEUES
 * handshake).  CREATE_QUEUE itself cannot be timed out from userspace; run the
 * command under run_case.sh so the process also has a wall-clock timeout.  A
 * timeout is recorded as a case result and never retried automatically.
 *
 * e3-active is the control: one process, N active queues, one canary each.
 * e3-cross is the E3 judgement: a second process (new mm => new KCD
 * process/PASID) creates its own active queue set with the same queue ids
 * (0..N-1, the per-process slot allocator always hands out the same numbers),
 * and both sides alternate canary writes while the other side's queues stay
 * alive.  If each side's canaries land in its own BO and both read pointers
 * advance, the queue identity is per-PASID; if the second process cannot create
 * the same ids, or one side's queues stop advancing while the other runs, the
 * slot set is shared/global and S5 must keep one shared pool.
 *
 * Construction reference (2026-11-09, offline comparison with the *working*
 * DRM userq path, loonggpu/loonggpu_drm_userq.c + lgkcd/kcd_userq.c):
 *
 *   - the firmware reads a 64-bit BYTE index as the queue write pointer and
 *     writes a 64-bit byte index back as the read pointer (kcd_userq.c:53-65;
 *     the DRM frontend validates "index >= queue_size" and 4-byte alignment,
 *     loonggpu_drm_userq.c:1004-1017).  This rig used to publish a 32-bit
 *     dword count at a 4-byte offset and poll a 32-bit dword read pointer,
 *     i.e. a different firmware ABI; the DRM path is the only one with hardware
 *     evidence, so this rig now follows it: two non-overlapping 8-byte
 *     counters, byte-index values.
 *   - the working path rings the doorbell (HIQ DOORBELL SCMD32 {pasid,queue_id})
 *     after publishing the write index; LG200 has no doorbell aperture
 *     (kcd_device.c:160, kcd_userq.c:78-82), so the HIQ packet is the only
 *     trigger the driver has.  This rig now calls LGKCD_IOC_SUBMIT_QUEUE after
 *     writing the index, like lgkcd/kcd_userq.c:203-227 does.
 *   - the working path emits MAP_PROCESS for the PASID explicitly before
 *     MAP_QUEUE (kcd_userq.c:85-145); the KCD create-queue path folds
 *     MAP_PROCESS into the same MAP_QUEUES HIQ packet
 *     (kcd_packet_manager.c:100-184).  That ordering difference is left as a
 *     listed suspect, not silently "fixed".
 *   - the working path also binds the reserved VMID to the PASID with VM_BIND
 *     before CREATE (loonggpu_drm_userq.c:703-753); the KCD path allocates a
 *     VMID for accounting only and leaves the queue at vmid 0
 *     (kcd_device_queue_manager.c:614-671).  That is driver-side state the KCD
 *     UAPI cannot construct from userspace, so it stays a finding, not a probe
 *     change.
 *
 * The difference table and ranking live in tools/probe/README.md
 * ("E3 装置诊断").
 */

struct liveq {
	struct kcd_bo ring;
	struct kcd_bo canary;
	uint32_t queue_id;
	uint64_t wptr;		/* bytes published to the ring (firmware unit) */
	bool created;
};

struct round_stat {
	unsigned int ok;
	unsigned int canary_missing;
	unsigned int rptr_stuck;
	unsigned int rptr_nonzero;	/* timeouts where the firmware moved rptr */
	unsigned int first_idx;
	int first_err;
};

struct cross_report {
	int status;		/* 0 ok, 1 setup failed, 2 create loop failed */
	int created;
	int fail_index;
	int fail_errno;
	unsigned int ids[LIVE_MAX_QUEUES];
	unsigned int rounds_ok;
	unsigned int canary_ok;
	unsigned int rptr_ok;
};

static void probe_watchdog_handler(int sig)
{
	static const char msg[] =
		"lgprobe: watchdog timeout; leaving cleanup to process teardown\n";

	(void)sig;
	(void)!write(STDERR_FILENO, msg, sizeof(msg) - 1);
	_exit(2);
}

static void probe_watchdog_arm(unsigned int seconds)
{
	struct sigaction sa;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = probe_watchdog_handler;
	sigemptyset(&sa.sa_mask);
	sa.sa_flags = 0;
	if (sigaction(SIGALRM, &sa, NULL))
		return;
	alarm(seconds);
}

static void probe_sleep_ms(unsigned int ms)
{
	struct timespec ts;

	ts.tv_sec = ms / 1000u;
	ts.tv_nsec = (long)(ms % 1000u) * 1000000L;
	(void)nanosleep(&ts, NULL);
}

static void *probe_bo_mmap(int drm_fd, uint64_t offset, uint64_t size)
{
	void *p = mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE, MAP_SHARED,
		       drm_fd, (off_t)offset);

	return p == MAP_FAILED ? NULL : p;
}

static int probe_kcd_bo_alloc(struct kcd *k, struct kcd_bo *bo, uint64_t va,
			      uint64_t size, bool vram, const char *what)
{
	struct kcd_ioctl_alloc_memory_of_gpu_args a;
	struct kcd_ioctl_free_memory_of_gpu_args f;
	int r;

	memset(bo, 0, sizeof(*bo));
	memset(&a, 0, sizeof(a));
	a.va_addr = va;
	a.size = size;
	a.gpu_id = k->gpu_id;
	a.flags = (vram ? KCD_IOC_ALLOC_MEM_FLAGS_VRAM :
			     KCD_IOC_ALLOC_MEM_FLAGS_GTT) |
		  KCD_IOC_ALLOC_MEM_FLAGS_WRITABLE;

	if (ioctl(k->fd, LGKCD_IOC_ALLOC_MEMORY_OF_GPU, &a) < 0) {
		r = -errno;
		probe_out("  ALLOC_MEMORY_OF_GPU %s va=0x%llx size=%llu: FAIL %s (%d)\n",
			  what, (unsigned long long)va, (unsigned long long)size,
			  errname(r), r);
		return r;
	}
	bo->handle = a.handle;
	bo->mmap_offset = a.mmap_offset;
	bo->va = va;
	bo->size = size;
	bo->allocated = true;

	bo->cpu = probe_bo_mmap(k->drm_fd, bo->mmap_offset, size);
	if (!bo->cpu) {
		r = -errno;
		probe_out("  mmap %s handle=0x%llx off=0x%llx: FAIL %s (%d)\n",
			  what, (unsigned long long)bo->handle,
			  (unsigned long long)bo->mmap_offset, strerror(-r), r);
		memset(&f, 0, sizeof(f));
		f.handle = bo->handle;
		(void)ioctl(k->fd, LGKCD_IOC_FREE_MEMORY_OF_GPU, &f);
		memset(bo, 0, sizeof(*bo));
		return r;
	}
	return 0;
}

static int probe_kcd_bo_map(struct kcd *k, struct kcd_bo *bo, const char *what)
{
	struct kcd_ioctl_map_memory_to_gpu_args a;
	uint32_t ids[1];
	int r;

	if (!bo->allocated || bo->mapped)
		return 0;
	ids[0] = k->gpu_id;
	memset(&a, 0, sizeof(a));
	a.handle = bo->handle;
	a.device_ids_array_ptr = (uint64_t)(uintptr_t)ids;
	a.n_devices = 1;
	a.n_success = 0;
	if (ioctl(k->fd, LGKCD_IOC_MAP_MEMORY_TO_GPU, &a) < 0) {
		r = -errno;
		probe_out("  MAP_MEMORY_TO_GPU %s: FAIL %s (%d)\n", what, errname(r), r);
		return r;
	}
	bo->mapped = true;
	return 0;
}

static void probe_kcd_bo_unmap(struct kcd *k, struct kcd_bo *bo)
{
	struct kcd_ioctl_unmap_memory_from_gpu_args a;
	uint32_t ids[1];

	if (!bo->mapped)
		return;
	ids[0] = k->gpu_id;
	memset(&a, 0, sizeof(a));
	a.handle = bo->handle;
	a.device_ids_array_ptr = (uint64_t)(uintptr_t)ids;
	a.n_devices = 1;
	a.n_success = 0;
	(void)ioctl(k->fd, LGKCD_IOC_UNMAP_MEMORY_FROM_GPU, &a);
	bo->mapped = false;
}

static void probe_kcd_bo_free(struct kcd *k, struct kcd_bo *bo)
{
	struct kcd_ioctl_free_memory_of_gpu_args f;

	if (bo->cpu) {
		munmap(bo->cpu, (size_t)bo->size);
		bo->cpu = NULL;
	}
	if (!bo->allocated)
		return;
	memset(&f, 0, sizeof(f));
	f.handle = bo->handle;
	(void)ioctl(k->fd, LGKCD_IOC_FREE_MEMORY_OF_GPU, &f);
	memset(bo, 0, sizeof(*bo));
}

static void live_queue_layout(const struct kcd *k, unsigned int idx,
			      uint64_t *ring_va, uint64_t *canary_va)
{
	*ring_va = k->gpuvm_base + LIVE_VA_RING_OFF +
		   (uint64_t)idx * LIVE_VA_STRIDE;
	*canary_va = k->gpuvm_base + LIVE_VA_CANARY_OFF +
		     (uint64_t)idx * LIVE_VA_STRIDE;
}

/*
 * Create an active queue at caller-chosen VAs, using the layout e3-active
 * proved on hardware: ring at a page-aligned VA, the 64-bit byte read/write
 * counters immediately after the 16 KiB ring.  @canary_va == 0 skips the
 * canary BO (E5 only needs the ring; its target is two remappable BOs).
 *
 * This is the one queue construction in the probe: e3-active/e3-cross call it
 * through live_queue_create(), E5 calls it directly, so E5 cannot drift into a
 * privately invented MQD/ring layout again.
 */
static int live_queue_create_at(struct kcd *k, struct liveq *lq,
				uint64_t ring_va, uint64_t canary_va)
{
	struct kcd_ioctl_create_queue_args a;
	int r;

	memset(lq, 0, sizeof(*lq));

	if (!k->gpuvm_base || !k->gpuvm_limit || !ring_va ||
	    ring_va + LIVE_RING_BO_SIZE > k->gpuvm_limit ||
	    (canary_va && canary_va + LIVE_CANARY_BO_SIZE > k->gpuvm_limit)) {
		probe_out("  live: aperture misses ring=0x%llx canary=0x%llx\n",
			  (unsigned long long)ring_va,
			  (unsigned long long)canary_va);
		probe_out("    base=0x%llx limit=0x%llx\n",
			  (unsigned long long)k->gpuvm_base,
			  (unsigned long long)k->gpuvm_limit);
		return -ERANGE;
	}

	r = probe_kcd_bo_alloc(k, &lq->ring, ring_va, LIVE_RING_BO_SIZE,
			       k->vram, "ring");
	if (r)
		return r;
	r = probe_kcd_bo_map(k, &lq->ring, "ring");
	if (r)
		goto err_ring;

	if (canary_va) {
		r = probe_kcd_bo_alloc(k, &lq->canary, canary_va,
				       LIVE_CANARY_BO_SIZE, k->vram, "canary");
		if (r)
			goto err_ring;
		r = probe_kcd_bo_map(k, &lq->canary, "canary");
		if (r)
			goto err_canary;
		memset(lq->canary.cpu, 0, (size_t)LIVE_CANARY_BO_SIZE);
	}
	memset(lq->ring.cpu, 0, (size_t)LIVE_RING_BO_SIZE);

	memset(&a, 0, sizeof(a));
	a.ring_base_address = ring_va;
	a.ring_size = LIVE_RING_SIZE;
	a.read_pointer_address = ring_va + LIVE_RPTR_OFF;
	a.write_pointer_address = ring_va + LIVE_WPTR_OFF;
	a.gpu_id = k->gpu_id;
	a.queue_type = k->queue_type;
	/* >0 makes QUEUE_IS_ACTIVE() true: CREATE_QUEUE sends MAP_QUEUES. */
	a.queue_percentage = k->queue_percentage;
	a.queue_priority = 0;

	if (ioctl(k->fd, LGKCD_IOC_CREATE_QUEUE, &a) < 0) {
		r = -errno;
		probe_out("  live: CREATE_QUEUE(active) FAIL %s (%d)\n",
			  errname(r), r);
		goto err_canary;
	}
	lq->queue_id = a.queue_id;
	lq->created = true;
	return 0;

err_canary:
	probe_kcd_bo_unmap(k, &lq->canary);
	probe_kcd_bo_free(k, &lq->canary);
err_ring:
	probe_kcd_bo_unmap(k, &lq->ring);
	probe_kcd_bo_free(k, &lq->ring);
	return r;
}

static int live_queue_create(struct kcd *k, struct liveq *lq, unsigned int idx)
{
	uint64_t ring_va, canary_va;

	live_queue_layout(k, idx, &ring_va, &canary_va);
	return live_queue_create_at(k, lq, ring_va, canary_va);
}

static void live_queue_destroy(struct kcd *k, struct liveq *lq)
{
	struct kcd_ioctl_destroy_queue_args a;
	int r;

	if (lq->created) {
		memset(&a, 0, sizeof(a));
		a.queue_id = lq->queue_id;
		if (ioctl(k->fd, LGKCD_IOC_DESTROY_QUEUE, &a) < 0) {
			r = -errno;
			probe_out("  destroy queue_id=%u: FAIL %s (%d)\n",
				  lq->queue_id, errname(r), r);
		}
		lq->created = false;
	}
	probe_kcd_bo_unmap(k, &lq->canary);
	probe_kcd_bo_free(k, &lq->canary);
	probe_kcd_bo_unmap(k, &lq->ring);
	probe_kcd_bo_free(k, &lq->ring);
}

/*
 * Publish one WB32 packet and ring the HIQ doorbell.
 *
 * The write index is a 64-bit BYTE offset, the unit the working DRM userq
 * path publishes (see the construction note above); "at" stays a dword index
 * inside the ring.  The doorbell is the HIQ SCMD32 DOORBELL packet wrapped by
 * LGKCD_IOC_SUBMIT_QUEUE: on LG200 there is no doorbell aperture
 * (kcd_device.c:160), so without this packet the firmware has no reason to
 * look at the newly published index.
 */
/*
 * Publish one WB32 to @target_va and ring the HIQ doorbell.  Shared by
 * e3-active (target = canary) and E5 (target = the remappable shared VA), so
 * both use the exact submission path that hardware proved in e3-active.
 */
static int live_queue_submit_to(struct kcd *k, struct liveq *lq,
				uint64_t target_va, uint32_t value)
{
	uint32_t dwords = LIVE_RING_SIZE / 4u;
	uint32_t at = (uint32_t)((lq->wptr / 4u) % dwords);
	uint32_t *ring = lq->ring.cpu;
	uint64_t *wptr = (uint64_t *)((uint8_t *)lq->ring.cpu + LIVE_WPTR_OFF);
	struct kcd_ioctl_submit_queue_args doorbell;
	int r;

	if (at + LIVE_WB32_PACKET_DWORDS > dwords)
		return -E2BIG;	/* one wrapper per run; not reached at 4096 dwords */

	ring[at + 0] = LG2XX_SCMD32(LG2XX_SCMD32_OP_WB32, 0);
	ring[at + 1] = (uint32_t)(target_va & 0xFFFFFFFFu);
	ring[at + 2] = (uint32_t)(target_va >> 32);
	ring[at + 3] = value;
	__sync_synchronize();
	lq->wptr = (uint64_t)(at + LIVE_WB32_PACKET_DWORDS) * 4u;
	__atomic_store_n(wptr, lq->wptr, __ATOMIC_RELEASE);
	__sync_synchronize();

	memset(&doorbell, 0, sizeof(doorbell));
	doorbell.queue_id = lq->queue_id;
	if (ioctl(k->fd, LGKCD_IOC_SUBMIT_QUEUE, &doorbell) < 0) {
		r = -errno;
		probe_out("  live queue_id=%u: SUBMIT_QUEUE (doorbell) FAIL %s (%d)\n",
			  lq->queue_id, errname(r), r);
		return r;
	}
	return 0;
}

static int live_queue_submit(struct kcd *k, struct liveq *lq, uint32_t canary)
{
	return live_queue_submit_to(k, lq, lq->canary.va, canary);
}

static uint64_t live_queue_rptr(const struct liveq *lq)
{
	return __atomic_load_n((uint64_t *)((uint8_t *)lq->ring.cpu +
					    LIVE_RPTR_OFF), __ATOMIC_ACQUIRE);
}

static int live_queue_wait(struct liveq *lq, uint32_t expect,
			   unsigned int timeout_ms)
{
	volatile uint64_t *rptr =
		(volatile uint64_t *)((uint8_t *)lq->ring.cpu + LIVE_RPTR_OFF);
	volatile uint32_t *canary = lq->canary.cpu;
	uint64_t deadline = now_ms() + timeout_ms;

	for (;;) {
		/* Both sides are byte indices, the firmware ABI the working DRM
		 * userq path uses; a dword-count rptr would never equal wptr.
		 */
		if (*canary == expect && *rptr == lq->wptr)
			return 0;
		if (now_ms() >= deadline)
			return -ETIMEDOUT;
		probe_sleep_ms(1);
	}
}

static void live_round(struct kcd *k, struct liveq *q, unsigned int nq,
		       uint32_t canary_base, unsigned int timeout_ms,
		       struct round_stat *st)
{
	unsigned int i;
	int r;

	memset(st, 0, sizeof(*st));
	for (i = 0; i < nq; i++) {
		uint32_t canary = canary_base + i;
		volatile uint32_t *canary_cpu;
		volatile uint64_t *rptr;

		if (!q[i].created)
			continue;
		r = live_queue_submit(k, &q[i], canary);
		if (r) {
			st->first_err = r;
			st->first_idx = i;
			continue;
		}
		r = live_queue_wait(&q[i], canary, timeout_ms);
		if (!r) {
			st->ok++;
			continue;
		}
		st->first_err = r;
		st->first_idx = i;
		canary_cpu = q[i].canary.cpu;
		rptr = (volatile uint64_t *)((uint8_t *)q[i].ring.cpu +
					     LIVE_RPTR_OFF);
		/* Keep the raw values: "canary missing and rptr 0" means the
		 * firmware never consumed; a nonzero rptr means it did consume
		 * something, which separates the trigger/units faults.
		 */
		probe_out("  live[%u] wait timeout %u ms: canary=0x%08x want=0x%08x"
			  " rptr=%llu want=%llu\n", i, timeout_ms, *canary_cpu,
			  canary, (unsigned long long)*rptr,
			  (unsigned long long)q[i].wptr);
		if (*rptr)
			st->rptr_nonzero++;
		if (*canary_cpu == canary)
			st->rptr_stuck++;
		else
			st->canary_missing++;
	}
}

static int live_create_side(struct kcd *k, struct liveq *q,
			    const struct probe_opts *o, unsigned int *created,
			    unsigned int *fail_index, int *fail_errno)
{
	unsigned int i;
	int r;

	*created = 0;
	*fail_index = 0;
	*fail_errno = 0;
	for (i = 0; i < o->queues; i++) {
		r = live_queue_create(k, &q[i], i);
		if (r) {
			*fail_errno = r;
			*fail_index = i + 1;
			probe_out("  live[%u] CREATE fail: %s (%d)\n",
				  i, errname(r), r);
			return r;
		}
		(*created)++;
		probe_out("  live[%u] active queue_id=%u ok\n", i, q[i].queue_id);
	}
	return 0;
}

static void live_destroy_side(struct kcd *k, struct liveq *q, unsigned int nq)
{
	unsigned int i;

	for (i = nq; i > 0; i--)
		live_queue_destroy(k, &q[i - 1]);
}

/* ----------------------------------------------- E3-alloc: VA echo probe --- */

/*
 * Safe construction probe: ALLOC -> mmap -> BO readback -> MAP -> UNMAP -> FREE.
 * No queue, no ring, no MAP_QUEUES/DOORBELL, no firmware command.
 *
 * Why it exists: e3-active writes an *assumed* VA into the queue MQD
 * (ring_base_address / read_pointer_address / write_pointer_address and the
 * WB32 canary address), all relative to gpuvm_base.  The allocation UAPI
 * declares va_addr as input-only (include/kcd_ioctl.h:323-330) and KGD copies
 * it into kgd_mem->va (loonggpu/loonggpu_lgkcd_gpuvm.c:1768), so "the probe's
 * VA == the VA the driver adopted" is currently a read-code conclusion, not a
 * measurement.  This command records the measurement without touching the
 * firmware: it prints the value the kernel leaves in args->va_addr, and the
 * BO's CPU-visible content, so the MQD address inputs have a recorded
 * precondition before the next active-queue attempt.
 */
#define E3_ALLOC_BO_SIZE	0x10000ull	/* 64 KiB, one KCD mapping */
#define E3_ALLOC_VA_OFF		0x02000000ull	/* 32 MiB above gpuvm_base */
#define E3_ALLOC_VA_FALLBACK	0x00100000ull	/* 1 MiB if the aperture is small */

static uint64_t e3_alloc_pick_va(const struct kcd *k)
{
	uint64_t span;

	if (k->gpuvm_limit <= k->gpuvm_base)
		return 0;
	span = k->gpuvm_limit - k->gpuvm_base;
	if (span >= E3_ALLOC_VA_OFF + E3_ALLOC_BO_SIZE)
		return k->gpuvm_base + E3_ALLOC_VA_OFF;
	if (span >= E3_ALLOC_VA_FALLBACK + E3_ALLOC_BO_SIZE)
		return k->gpuvm_base + E3_ALLOC_VA_FALLBACK;
	return 0;
}

static void probe_plan_e3_alloc(const struct probe_opts *o)
{
	probe_out("PLAN E3-alloc: ALLOC + MAP + VA echo + BO readback + UNMAP + FREE\n");
	probe_out("  1. open %s and %s; LGKCD_IOC_ACQUIRE_VM -> gpuvm_base/limit\n",
		  o->device, o->kcd);
	probe_out("  2. request VA = gpuvm_base + 0x%llx (0x%llx when the aperture"
		  " is small); LGKCD_IOC_ALLOC_MEMORY_OF_GPU"
		  " {size=0x%llx, GTT|WRITABLE}\n",
		  (unsigned long long)E3_ALLOC_VA_OFF,
		  (unsigned long long)E3_ALLOC_VA_FALLBACK,
		  (unsigned long long)E3_ALLOC_BO_SIZE);
	probe_out("  3. print args.va_addr after ALLOC: the UAPI declares the"
		  " field input-only, so an echo means the requested VA is the"
		  " one KGD stored in kgd_mem->va\n");
	probe_out("  4. mmap(mmap_offset); write a pattern, read it back, print the"
		  " BO's CPU content (same memory the firmware would read)\n");
	probe_out("  5. LGKCD_IOC_MAP_MEMORY_TO_GPU {handle, gpu_id}; print result\n");
	probe_out("  6. LGKCD_IOC_UNMAP_MEMORY_FROM_GPU + FREE_MEMORY_OF_GPU;"
		  " print cleanup\n");
	probe_out("  mode: SAFE (no queue is created; nothing is submitted to the"
		  " firmware)\n");
	probe_out("  dry-run: no device opened, no ioctl executed\n");
}

static int cmd_e3_alloc(const struct probe_opts *o)
{
	struct lg lg = { .path = NULL, .fd = -1, .dev = NULL };
	struct kcd k = { .fd = -1 };
	struct kcd_ioctl_alloc_memory_of_gpu_args a;
	struct kcd_ioctl_map_memory_to_gpu_args m;
	struct kcd_ioctl_unmap_memory_from_gpu_args u;
	struct kcd_ioctl_free_memory_of_gpu_args f;
	uint32_t ids[1];
	uint32_t *cpu = NULL;
	uint32_t want[8], got[8];
	uint64_t requested;
	bool allocated = false, mapped = false, map_ok = false;
	unsigned int i;
	int r, rc = 1;

	probe_out("== E3-alloc: allocation VA echo and BO readback (no queue) ==\n");
	if (o->dry_run) {
		probe_plan_e3_alloc(o);
		return 0;
	}

	r = open_dev(&lg, o->device);
	if (r)
		return 1;
	r = probe_kcd_open(&k, o, lg.fd);
	if (r)
		goto done;

	requested = e3_alloc_pick_va(&k);
	if (!requested) {
		probe_out("RESULT E3-alloc FAIL: the GPUVM aperture (base=0x%llx"
			  " limit=0x%llx) does not cover a 0x%llx BO\n",
			  (unsigned long long)k.gpuvm_base,
			  (unsigned long long)k.gpuvm_limit,
			  (unsigned long long)E3_ALLOC_BO_SIZE);
		goto done;
	}

	memset(&a, 0, sizeof(a));
	a.va_addr = requested;
	a.size = E3_ALLOC_BO_SIZE;
	a.gpu_id = k.gpu_id;
	a.flags = KCD_IOC_ALLOC_MEM_FLAGS_GTT | KCD_IOC_ALLOC_MEM_FLAGS_WRITABLE;
	probe_out("  requested va=0x%llx size=0x%llx flags=GTT|WRITABLE gpu_id=%u\n",
		  (unsigned long long)requested,
		  (unsigned long long)E3_ALLOC_BO_SIZE, k.gpu_id);
	if (ioctl(k.fd, LGKCD_IOC_ALLOC_MEMORY_OF_GPU, &a) < 0) {
		r = -errno;
		probe_out("RESULT E3-alloc FAIL: ALLOC_MEMORY_OF_GPU %s (%d)\n",
			  errname(r), r);
		goto done;
	}
	allocated = true;
	probe_out("  ALLOC ok handle=0x%llx mmap_offset=0x%llx va_echo=0x%llx %s\n",
		  (unsigned long long)a.handle,
		  (unsigned long long)a.mmap_offset,
		  (unsigned long long)a.va_addr,
		  a.va_addr == requested ? "(unchanged: input-only field)" :
					  "(CHANGED by the kernel!)");

	cpu = probe_bo_mmap(lg.fd, a.mmap_offset, E3_ALLOC_BO_SIZE);
	if (!cpu) {
		r = -errno;
		probe_out("RESULT E3-alloc FAIL: mmap offset=0x%llx %s (%d)\n",
			  (unsigned long long)a.mmap_offset, strerror(-r), r);
		goto cleanup;
	}
	mapped = true;

	{
		uint64_t pattern = 0xE3A110C0F00D0000ull;
		bool same = true;

		for (i = 0; i < 8; i++)
			want[i] = (uint32_t)(pattern + i * 0x01010101u);
		for (i = 0; i < 8; i++)
			((volatile uint32_t *)cpu)[i] = want[i];
		__sync_synchronize();
		for (i = 0; i < 8; i++)
			got[i] = ((volatile uint32_t *)cpu)[i];
		probe_out("  BO[0..7] write/readback:");
		for (i = 0; i < 8; i++) {
			probe_out(" %08x", got[i]);
			if (got[i] != want[i])
				same = false;
		}
		probe_out("\n  BO content %s (the CPU mapping is the same BO the"
			  " firmware would read)\n", same ? "MATCH" : "MISMATCH");
	}

	ids[0] = k.gpu_id;
	memset(&m, 0, sizeof(m));
	m.handle = a.handle;
	m.device_ids_array_ptr = (uint64_t)(uintptr_t)ids;
	m.n_devices = 1;
	m.n_success = 0;
	r = ioctl(k.fd, LGKCD_IOC_MAP_MEMORY_TO_GPU, &m);
	map_ok = (r == 0);
	probe_out("  MAP_MEMORY_TO_GPU: %s (%d) n_success=%u\n",
		  r < 0 ? errname(-errno) : "OK", r < 0 ? -errno : 0, m.n_success);

	memset(&u, 0, sizeof(u));
	u.handle = a.handle;
	u.device_ids_array_ptr = (uint64_t)(uintptr_t)ids;
	u.n_devices = 1;
	u.n_success = 0;
	if (ioctl(k.fd, LGKCD_IOC_UNMAP_MEMORY_FROM_GPU, &u) < 0)
		probe_out("  UNMAP_MEMORY_FROM_GPU: FAIL %s (%d)\n",
			  errname(-errno), -errno);
	else
		probe_out("  UNMAP_MEMORY_FROM_GPU: ok\n");

cleanup:
	if (mapped) {
		munmap(cpu, (size_t)E3_ALLOC_BO_SIZE);
		mapped = false;
	}
	if (allocated) {
		memset(&f, 0, sizeof(f));
		f.handle = a.handle;
		if (ioctl(k.fd, LGKCD_IOC_FREE_MEMORY_OF_GPU, &f) < 0)
			probe_out("  FREE_MEMORY_OF_GPU: FAIL %s (%d)\n",
				  errname(-errno), -errno);
		else
			probe_out("  FREE_MEMORY_OF_GPU: ok\n");
		allocated = false;
	}
	probe_out("RESULT E3-alloc %s requested_va=0x%llx echo_va=0x%llx\n",
		  map_ok ? "ok" : "FAILED",
		  (unsigned long long)requested,
		  (unsigned long long)a.va_addr);
	rc = map_ok ? 0 : 1;
done:
	probe_kcd_close(&k);
	close_dev(&lg);
	return rc;
}

/*
 * NEW-5 gate probe: create the queue BEFORE the fault window, sleep, then
 * submit once.  e3-active cannot observe the gate because its setup
 * (CREATE_QUEUE / ACQUIRE_VM) is refused earlier with -EIO during quarantine,
 * so the post-setup submit path never runs.
 */
static int probe_read_submit_refused(const char *path, unsigned long long *out)
{
	FILE *f;
	char line[128];
	int e;

	f = fopen(path, "r");
	if (!f)
		return -errno;
	while (fgets(line, sizeof(line), f)) {
		if (sscanf(line, "submit_refused %llu", out) == 1) {
			fclose(f);
			return 0;
		}
	}
	e = ferror(f) ? errno : ENOENT;
	fclose(f);
	return -e;
}

static void probe_dmesg_attribution(void)
{
	FILE *p;
	char line[512];
	bool any = false;

	p = popen("dmesg 2>/dev/null | grep -Ei "
		  "'GPU fault|offender pasid|fault.*pasid|CPIPE quarantined'"
		  " | tail -n 12", "r");
	if (!p) {
		probe_out("  dmesg attribution: UNAVAILABLE\n");
		return;
	}
	while (fgets(line, sizeof(line), p)) {
		any = true;
		probe_out("  dmesg: %s", line);
	}
	pclose(p);
	if (!any)
		probe_out("  dmesg attribution: no matching line captured\n");
}

static int probe_read_kcd_teardown(struct kcd_teardown *t)
{
	FILE *f;
	char line[160];
	int e;

	memset(t, 0, sizeof(*t));
	f = fopen(DEFAULT_KCD_TEARDOWN, "r");
	if (!f)
		return -errno;
	while (fgets(line, sizeof(line), f)) {
		char key[64];
		unsigned long long v;

		if (sscanf(line, "%63s %llu", key, &v) != 2)
			continue;
		if (!strcmp(key, "queue_destroy_timeout"))
			t->timeout = v;
		else if (!strcmp(key, "queue_destroy_named_leak"))
			t->named_leak = v;
		else if (!strcmp(key, "queue_destroy_retry_ok"))
			t->retry_ok = v;
		else if (!strcmp(key, "queue_destroy_retry_fail"))
			t->retry_fail = v;
	}
	e = ferror(f) ? errno : 0;
	fclose(f);
	if (e)
		return -e;
	t->have = true;
	return 0;
}

static void probe_kcd_teardown_print(const char *tag,
				     const struct kcd_teardown *t)
{
	if (!t->have) {
		probe_out("  kcd teardown %-6s UNAVAILABLE (%s)\n", tag,
			  DEFAULT_KCD_TEARDOWN);
		return;
	}
	probe_out("  kcd teardown %-6s timeout=%llu named_leak=%llu"
		  " retry_ok=%llu retry_fail=%llu\n", tag, t->timeout,
		  t->named_leak, t->retry_ok, t->retry_fail);
}

/*
 * KCD-side fault probe: an active KCD queue writes WB32 to a VA that has no
 * mapping in this process's GPUVM.  H11 only observed DRM-side faults; this is
 * the KCD compute path's own attribution.
 */
static void probe_plan_e3_fault(const struct probe_opts *o)
{
	probe_out("PLAN E3-fault: one active COMPUTE queue, WB32 to an unmapped VA\n");
	probe_out("  1. open %s and %s; ACQUIRE_VM; CREATE_QUEUE (ring only)\n",
		  o->device, o->kcd);
	probe_out("  2. target = ring_va + %u (nothing is mapped there); publish"
		  " WB32 to it + SUBMIT_QUEUE (queue_type=0x%x)\n",
		  LIVE_RING_BO_SIZE, o->queue_type);
	probe_out("  3. poll loonggpu_observability for 5 s: fault_total,"
		  " fault_kcd_side, cpipe_soft_recovery/ok/fail before/after\n");
	probe_out("  4. print the dmesg attribution lines (GPU fault / offender"
		  " pasid / CPIPE quarantined)\n");
	probe_out("  5. DESTROY_QUEUE; watchdog %u s; dry-run opens nothing\n",
		  o->timeout_s);
}

static int cmd_e3_fault(const struct probe_opts *o)
{
	struct lg lg = { .path = NULL, .fd = -1, .dev = NULL };
	struct kcd k = { .fd = -1 };
	struct liveq q;
	struct obs before, after;
	uint64_t ring_va, canary_va, target_va, deadline;
	bool created = false, fault_found = false;
	int r = 0, submit_r = 0, rc = 1;

	probe_out("== E3-fault: KCD queue WB32 to an unmapped VA ==\n");
	if (o->dry_run) {
		probe_plan_e3_fault(o);
		return 0;
	}
	if (probe_results_open(o, "E3-fault"))
		return 1;
	probe_watchdog_arm(o->timeout_s);
	if (probe_obs_read(&before, o->observability))
		probe_out("  observability before: UNAVAILABLE\n");
	else
		probe_obs_print("before", &before);

	r = open_dev(&lg, o->device);
	if (r)
		goto done;
	r = probe_kcd_open(&k, o, lg.fd);
	if (r)
		goto done;
	k.queue_type = o->queue_type;
	live_queue_layout(&k, 0, &ring_va, &canary_va);
	target_va = ring_va + LIVE_RING_BO_SIZE;
	if (target_va + 4 > k.gpuvm_limit)
		target_va = k.gpuvm_limit - 4;
	r = live_queue_create_at(&k, &q, ring_va, 0);
	if (r) {
		probe_out("RESULT E3-fault setup FAIL errno=%s (%d)\n",
			  errname(r), r);
		goto done;
	}
	created = true;
	probe_out("  queue_id=%u created; unmapped target_va=0x%llx"
		  " (ring_va=0x%llx, canary_va=0x%llx)\n", q.queue_id,
		  (unsigned long long)target_va, (unsigned long long)ring_va,
		  (unsigned long long)canary_va);
	submit_r = live_queue_submit_to(&k, &q, target_va, 0xdeadbeefu);
	probe_out("  SUBMIT_QUEUE to unmapped VA: errno=%s (%d)\n",
		  submit_r ? errname(submit_r) : "ok", submit_r);

	deadline = now_ms() + 5000;
	memset(&after, 0, sizeof(after));
	for (;;) {
		if (probe_obs_read(&after, o->observability) == 0 &&
		    (after.fault_total > before.fault_total ||
		     after.fault_kcd_side > before.fault_kcd_side)) {
			fault_found = true;
			break;
		}
		if (now_ms() >= deadline)
			break;
		probe_sleep_ms(50);
	}
	probe_out("  fault observed in 5s: %s\n", fault_found ? "yes" : "no");
	if (after.have)
		probe_obs_print("after", &after);
	else
		probe_out("  observability after: UNAVAILABLE\n");
	probe_out("  delta fault_total=%lld fault_kcd_side=%lld"
		  " cpipe_soft_recovery=%lld ok=%lld fail=%lld\n",
		  (long long)after.fault_total - (long long)before.fault_total,
		  (long long)after.fault_kcd_side - (long long)before.fault_kcd_side,
		  (long long)after.cpipe_soft_recovery - (long long)before.cpipe_soft_recovery,
		  (long long)after.cpipe_soft_recovery_ok - (long long)before.cpipe_soft_recovery_ok,
		  (long long)after.cpipe_soft_recovery_fail - (long long)before.cpipe_soft_recovery_fail);
	probe_dmesg_attribution();
	probe_out("RESULT E3-fault submit errno=%s (%d) target_va=0x%llx"
		  " fault_total=%llu->%llu fault_kcd_side=%llu->%llu"
		  " cpipe_soft_recovery=%llu/%llu/%llu->%llu/%llu/%llu\n",
		  submit_r ? errname(submit_r) : "ok", submit_r,
		  (unsigned long long)target_va,
		  before.fault_total, after.fault_total,
		  before.fault_kcd_side, after.fault_kcd_side,
		  before.cpipe_soft_recovery, before.cpipe_soft_recovery_ok,
		  before.cpipe_soft_recovery_fail,
		  after.cpipe_soft_recovery, after.cpipe_soft_recovery_ok,
		  after.cpipe_soft_recovery_fail);
	rc = fault_found ? 0 : 1;
done:
	if (created)
		live_queue_destroy(&k, &q);
	probe_kcd_close(&k);
	close_dev(&lg);
	probe_results_close();
	return rc;
}

/*
 * P3-07 teardown-timeout probe: the queue exists before the fault window, so
 * DESTROY_QUEUE reaches the drain and can return -ETIME; retry the same id once
 * and report both attempts plus the four KCD teardown counters.
 */
static void probe_plan_e3_teardown_timeout(const struct probe_opts *o)
{
	probe_out("PLAN E3-teardown-timeout: P3-07 -ETIME path\n");
	probe_out("  1. create one active COMPUTE queue (before any fault)\n");
	probe_out("  2. sleep %u ms; inject 'lgprobe fault hole' so the pipe is"
		  " quarantined while the queue exists\n", o->wait_ms);
	probe_out("  3. DESTROY_QUEUE once; print return code and whether it is"
		  " -ETIME; if -ETIME, DESTROY_QUEUE the same id again\n");
	probe_out("  4. read %s before and after: timeout/named_leak/"
		  "retry_ok/retry_fail\n", DEFAULT_KCD_TEARDOWN);
	probe_out("  5. if the queue is still created, leave it to process"
		  " teardown instead of a third destroy; watchdog %u s\n",
		  o->timeout_s);
	probe_out("  dry-run: no device, no ioctl, no sleep\n");
}

static int probe_destroy_queue_once(struct kcd *k, struct liveq *lq)
{
	struct kcd_ioctl_destroy_queue_args a;

	memset(&a, 0, sizeof(a));
	a.queue_id = lq->queue_id;
	if (ioctl(k->fd, LGKCD_IOC_DESTROY_QUEUE, &a) < 0)
		return -errno;
	lq->created = false;
	return 0;
}

static int cmd_e3_teardown_timeout(const struct probe_opts *o)
{
	struct lg lg = { .path = NULL, .fd = -1, .dev = NULL };
	struct kcd k = { .fd = -1 };
	struct liveq q;
	struct kcd_teardown before, after;
	uint64_t ring_va, canary_va;
	bool created = false;
	int r = 0, ret1 = 0, ret2 = 0, rc = 1;

	probe_out("== E3-teardown-timeout: P3-07 -ETIME path ==\n");
	if (o->dry_run) {
		probe_plan_e3_teardown_timeout(o);
		return 0;
	}
	if (probe_results_open(o, "E3-teardown-timeout"))
		return 1;
	probe_watchdog_arm(o->timeout_s);

	r = open_dev(&lg, o->device);
	if (r)
		goto done;
	r = probe_kcd_open(&k, o, lg.fd);
	if (r)
		goto done;
	k.queue_type = o->queue_type;
	live_queue_layout(&k, 0, &ring_va, &canary_va);
	r = live_queue_create_at(&k, &q, ring_va, 0);
	if (r) {
		probe_out("RESULT E3-teardown-timeout setup FAIL errno=%s (%d)\n",
			  errname(r), r);
		goto done;
	}
	created = true;
	probe_out("  queue_id=%u created; sleeping %u ms (inject fault now)\n",
		  q.queue_id, o->wait_ms);
	probe_sleep_ms(o->wait_ms);

	(void)probe_read_kcd_teardown(&before);
	probe_kcd_teardown_print("before", &before);

	ret1 = probe_destroy_queue_once(&k, &q);
	probe_out("  DESTROY_QUEUE #1: errno=%s (%d)%s\n",
		  ret1 ? errname(ret1) : "ok", ret1,
		  ret1 == -ETIME ? " [timeout: queue retained for retry]" : "");
	if (ret1 == -ETIME) {
		ret2 = probe_destroy_queue_once(&k, &q);
		probe_out("  DESTROY_QUEUE #2 (retry): errno=%s (%d)%s\n",
			  ret2 ? errname(ret2) : "ok", ret2,
			  ret2 == -ETIME ? " [still timed out]" : "");
	}

	(void)probe_read_kcd_teardown(&after);
	probe_kcd_teardown_print("after", &after);
	if (before.have && after.have)
		probe_out("  teardown delta timeout=%lld named_leak=%lld"
			  " retry_ok=%lld retry_fail=%lld\n",
			  (long long)after.timeout - (long long)before.timeout,
			  (long long)after.named_leak - (long long)before.named_leak,
			  (long long)after.retry_ok - (long long)before.retry_ok,
			  (long long)after.retry_fail - (long long)before.retry_fail);

	if (ret1 == -ETIME || ret2 == -ETIME) {
		probe_out("RESULT E3-teardown-timeout observed: -ETIME on"
			  " DESTROY_QUEUE, retry attempted; timeout %llu->%llu\n",
			  before.timeout, after.timeout);
		rc = 0;
	} else {
		probe_out("RESULT E3-teardown-timeout not-observed: destroy #1=%s"
			  " (%d) #2=%s (%d)\n",
			  ret1 ? errname(ret1) : "ok", ret1,
			  ret2 ? errname(ret2) : "not-run", ret2);
	}
done:
	if (created && !q.created)
		live_queue_destroy(&k, &q);
	else if (created)
		probe_out("  queue_id=%u still created after teardown attempts;"
			  " leaving it to KCD process teardown\n", q.queue_id);
	probe_kcd_close(&k);
	close_dev(&lg);
	probe_results_close();
	return rc;
}

static void probe_plan_e3_gate(const struct probe_opts *o)
{
	probe_out("PLAN E3-gate: one active COMPUTE queue created BEFORE the"
		  " fault window\n");
	probe_out("  1. open %s and %s; ACQUIRE_VM; allocate ring+canary and"
		  " CREATE_QUEUE while admission is still open\n", o->device, o->kcd);
	probe_out("  2. sleep %u ms; during this window inject 'lgprobe fault"
		  " hole' so the CPIPE is quarantined after the queue exists\n",
		  o->wait_ms);
	probe_out("  3. publish one WB32 + LGKCD_IOC_SUBMIT_QUEUE and print its"
		  " errno, rptr before/after and whether the canary landed\n");
	probe_out("  4. read submit_refused from %s before and after the"
		  " submit; the expected discriminator is submit=-EAGAIN and"
		  " submit_refused +1\n", DEFAULT_KCD_ADMISSION);
	probe_out("  5. DESTROY_QUEUE and free the BOs; watchdog %u s\n",
		  o->timeout_s);
	probe_out("  dry-run: no device opened, no ioctl executed, no sleep\n");
}

static int cmd_e3_gate(const struct probe_opts *o)
{
	struct lg lg = { .path = NULL, .fd = -1, .dev = NULL };
	struct kcd k = { .fd = -1 };
	struct liveq q;
	unsigned long long refused_before = 0, refused_after = 0;
	uint64_t rptr_before = 0, rptr_after = 0;
	uint32_t canary = LIVE_CANARY_PARENT;
	uint32_t canary_value = 0;
	bool have_before = false, have_after = false;
	bool created = false, canary_ok = false;
	int r = 0, submit_r = 0, wait_r = 0, rc = 1;

	probe_out("== E3-gate: NEW-5 admission gate across a fault window ==\n");
	if (o->dry_run) {
		probe_plan_e3_gate(o);
		return 0;
	}
	if (probe_results_open(o, "E3-gate"))
		return 1;
	probe_watchdog_arm(o->timeout_s);

	r = open_dev(&lg, o->device);
	if (r)
		goto done;
	r = probe_kcd_open(&k, o, lg.fd);
	if (r)
		goto done;
	k.queue_type = o->queue_type;
	k.queue_percentage = o->inactive ? 0 : KCD_MAX_QUEUE_PERCENTAGE;
	k.vram = o->vram;
	r = live_queue_create(&k, &q, 0);
	if (r) {
		probe_out("RESULT E3-gate setup FAIL errno=%s (%d); the queue must"
			  " be created before the fault window (during quarantine"
			  " CREATE/ACQUIRE_VM is refused with -EIO first)\n",
			  errname(r), r);
		goto done;
	}
	created = true;
	rptr_before = live_queue_rptr(&q);
	probe_out("  queue_id=%u created before the window; sleeping %u ms"
		  " (inject fault now)\n", q.queue_id, o->wait_ms);
	probe_sleep_ms(o->wait_ms);
	rptr_before = live_queue_rptr(&q);
	have_before = probe_read_submit_refused(DEFAULT_KCD_ADMISSION,
						&refused_before) == 0;
	if (have_before)
		probe_out("  submit_refused before submit: %llu\n", refused_before);
	else
		probe_out("  submit_refused before submit: UNAVAILABLE (%s)\n",
			  DEFAULT_KCD_ADMISSION);

	submit_r = live_queue_submit(&k, &q, canary);
	probe_out("  SUBMIT_QUEUE: errno=%s (%d)\n",
		  submit_r ? errname(submit_r) : "ok", submit_r);
	if (!submit_r)
		wait_r = live_queue_wait(&q, canary, o->timeout_ms);

	rptr_after = live_queue_rptr(&q);
	canary_value = *(volatile uint32_t *)q.canary.cpu;
	canary_ok = (canary_value == canary) && (rptr_after == q.wptr);
	have_after = probe_read_submit_refused(DEFAULT_KCD_ADMISSION,
					       &refused_after) == 0;
	if (have_after)
		probe_out("  submit_refused after submit: %llu\n", refused_after);
	else
		probe_out("  submit_refused after submit: UNAVAILABLE (%s)\n",
			  DEFAULT_KCD_ADMISSION);

	probe_out("  rptr before=%llu after=%llu want=%llu; canary=0x%08x"
		  " want=0x%08x canary_ok=%d wait_errno=%s (%d)\n",
		  (unsigned long long)rptr_before,
		  (unsigned long long)rptr_after,
		  (unsigned long long)q.wptr, canary_value, canary,
		  canary_ok, wait_r ? errname(wait_r) : "none", wait_r);
	if (have_before && have_after)
		probe_out("  submit_refused delta=%lld\n",
			  (long long)refused_after - (long long)refused_before);

	if (submit_r == -EAGAIN && have_before && have_after &&
	    refused_after == refused_before + 1) {
		probe_out("RESULT E3-gate verdict observed: submit refused with"
			  " -EAGAIN and submit_refused advanced by one\n");
		rc = 0;
	} else if (!submit_r && wait_r == 0 && canary_ok) {
		probe_out("RESULT E3-gate verdict pass: submit executed and the"
			  " canary landed (control run without a fault window)\n");
		rc = 0;
	} else {
		probe_out("RESULT E3-gate verdict FAILED: submit errno=%s (%d),"
			  " canary_ok=%d, refused %llu->%llu\n",
			  submit_r ? errname(submit_r) : "ok", submit_r,
			  canary_ok, refused_before, refused_after);
	}
	probe_out("RESULT E3-gate submit errno=%s (%d) rptr_before=%llu"
		  " rptr_after=%llu canary_ok=%d submit_refused=%llu->%llu\n",
		  submit_r ? errname(submit_r) : "ok", submit_r,
		  (unsigned long long)rptr_before,
		  (unsigned long long)rptr_after, canary_ok,
		  refused_before, refused_after);
done:
	if (created)
		live_queue_destroy(&k, &q);
	probe_kcd_close(&k);
	close_dev(&lg);
	probe_results_close();
	return rc;
}

/*
 * H14 safe variant: instead of forcing an MQD active bit that disagrees with
 * the driver's queue_percentage, create the queue with percentage 0.  The
 * driver then computes a consistent MQD, and the experiment asks only whether
 * the firmware executes a WB32 on that logically inactive queue.  No direct
 * MQD field edit is made.
 */
static void probe_plan_h14_inactive(const struct probe_opts *o)
{
	probe_out("PLAN H14-inactive: queue_percentage=0, then submit one WB32\n");
	probe_out("  1. create an active-rig queue with queue_percentage=0; the"
		  " driver derives queue_type from that state (no MQD override)\n");
	probe_out("  2. publish one WB32 to its canary BO and SUBMIT_QUEUE\n");
	probe_out("  3. wait %u ms, then read canary and rptr; no execution means"
		  " canary stays 0 and rptr stays 0\n", o->timeout_ms);
	probe_out("  4. read fault counters before/after; DESTROY_QUEUE; watchdog"
		  " %u s\n", o->timeout_s);
	probe_out("  verdict: canary/rptr unchanged + no fault => firmware"
		  " respects the inactive state; execution => driver-only accounting\n");
	probe_out("  dry-run: no device opened, no ioctl executed\n");
}

static int cmd_h14_inactive(const struct probe_opts *o)
{
	struct lg lg = { .path = NULL, .fd = -1, .dev = NULL };
	struct kcd k = { .fd = -1 };
	struct liveq q;
	struct obs before, after;
	uint64_t ring_va, canary_va, deadline;
	volatile uint32_t *canary;
	volatile uint64_t *rptr;
	uint32_t value = 0xdeadbeefu;
	bool created = false, executed = false;
	int r = 0, submit_r = 0, rc = 1;

	probe_out("== H14-inactive: queue_percentage=0 ==\n");
	if (o->dry_run) {
		probe_plan_h14_inactive(o);
		return 0;
	}
	if (probe_results_open(o, "H14-inactive"))
		return 1;
	probe_watchdog_arm(o->timeout_s);
	if (probe_obs_read(&before, o->observability))
		probe_out("  observability before: UNAVAILABLE\n");

	r = open_dev(&lg, o->device);
	if (r)
		goto done;
	r = probe_kcd_open(&k, o, lg.fd);
	if (r)
		goto done;
	k.queue_percentage = 0;
	live_queue_layout(&k, 0, &ring_va, &canary_va);
	r = live_queue_create_at(&k, &q, ring_va, canary_va);
	if (r) {
		probe_out("RESULT H14-inactive setup FAIL errno=%s (%d)\n",
			  errname(r), r);
		goto done;
	}
	created = true;
	canary = q.canary.cpu;
	rptr = (volatile uint64_t *)((uint8_t *)q.ring.cpu + LIVE_RPTR_OFF);
	probe_out("  queue_id=%u created with percentage=0; canary before=0x%08x"
		  " rptr=%llu\n", q.queue_id, *canary,
		  (unsigned long long)*rptr);

	submit_r = live_queue_submit_to(&k, &q, q.canary.va, value);
	probe_out("  SUBMIT_QUEUE to inactive queue: errno=%s (%d)\n",
		  submit_r ? errname(submit_r) : "ok", submit_r);

	deadline = now_ms() + o->timeout_ms;
	while (now_ms() < deadline) {
		if (*canary || *rptr) {
			executed = true;
			break;
		}
		probe_sleep_ms(10);
	}
	(void)probe_obs_read(&after, o->observability);
	probe_out("  after %u ms: canary=0x%08x rptr=%llu executed=%d\n",
		  o->timeout_ms, *canary, (unsigned long long)*rptr, executed);
	if (before.have && after.have)
		probe_out("  fault_total %llu->%llu fault_kcd_side %llu->%llu\n",
			  before.fault_total, after.fault_total,
			  before.fault_kcd_side, after.fault_kcd_side);
	for (;;) {
		if (!*canary && !*rptr) {
			probe_out("RESULT H14-inactive verdict not-executed:"
				  " firmware left the percentage=0 queue idle\n");
			rc = 0;
		} else {
			probe_out("RESULT H14-inactive verdict EXECUTED: canary=0x%08x"
				  " rptr=%llu (active bit is driver-only bookkeeping)\n",
				  *canary, (unsigned long long)*rptr);
			rc = 1;
		}
		break;
	}
done:
	if (created)
		live_queue_destroy(&k, &q);
	probe_kcd_close(&k);
	close_dev(&lg);
	probe_results_close();
	return rc;
}

/* E4b: what index values does the firmware accept as a consumed wptr? */
static void probe_plan_e4b_wptr(const struct probe_opts *o)
{
	probe_out("PLAN E4b-wptr: active KCD queue, three write-index values\n");
	probe_out("  1. create one active COMPUTE queue with ring size %u\n",
		  LIVE_RING_SIZE);
	probe_out("  2. for wptr in {%u, %u, 0xfffffffc}: publish the 64-bit"
		  " byte index and ring the doorbell\n", LIVE_RING_SIZE,
		  LIVE_RING_SIZE + 4);
	probe_out("  3. wait %u ms per value and read rptr: movement means the"
		  " firmware consumed it; unchanged means it was rejected\n",
		  o->timeout_ms);
	probe_out("  dry-run: no device opened, no ioctl executed\n");
}

static int cmd_e4b_wptr(const struct probe_opts *o)
{
	struct lg lg = { .path = NULL, .fd = -1, .dev = NULL };
	struct kcd k = { .fd = -1 };
	struct liveq q;
	struct kcd_ioctl_submit_queue_args db;
	uint64_t ring_va, canary_va;
	volatile uint64_t *wptr, *rptr;
	uint64_t values[3] = { LIVE_RING_SIZE, LIVE_RING_SIZE + 4,
			       0xfffffffcull };
	unsigned int i;
	bool created = false;
	int r = 0, rc = 1;

	probe_out("== E4b-wptr: ring index range semantics ==\n");
	if (o->dry_run) {
		probe_plan_e4b_wptr(o);
		return 0;
	}
	if (probe_results_open(o, "E4b-wptr"))
		return 1;
	probe_watchdog_arm(o->timeout_s);
	r = open_dev(&lg, o->device);
	if (r)
		goto done;
	r = probe_kcd_open(&k, o, lg.fd);
	if (r)
		goto done;
	live_queue_layout(&k, 0, &ring_va, &canary_va);
	r = live_queue_create_at(&k, &q, ring_va, 0);
	if (r) {
		probe_out("RESULT E4b-wptr setup FAIL errno=%s (%d)\n",
			  errname(r), r);
		goto done;
	}
	created = true;
	wptr = (volatile uint64_t *)((uint8_t *)q.ring.cpu + LIVE_WPTR_OFF);
	rptr = (volatile uint64_t *)((uint8_t *)q.ring.cpu + LIVE_RPTR_OFF);
	for (i = 0; i < 3; i++) {
		uint64_t before = *rptr;
		uint64_t deadline = now_ms() + o->timeout_ms;

		__atomic_store_n(wptr, values[i], __ATOMIC_RELEASE);
		__sync_synchronize();
		memset(&db, 0, sizeof(db));
		db.queue_id = q.queue_id;
		if (ioctl(k.fd, LGKCD_IOC_SUBMIT_QUEUE, &db) < 0)
			probe_out("  wptr=0x%llx doorbell: FAIL %s (%d)\n",
				  (unsigned long long)values[i], errname(-errno),
				  -errno);
		while (now_ms() < deadline && *rptr == before)
			probe_sleep_ms(5);
		probe_out("  wptr=0x%llx rptr=%llu->%llu consumed=%s\n",
			  (unsigned long long)values[i],
			  (unsigned long long)before, (unsigned long long)*rptr,
			  *rptr != before ? "yes" : "no");
	}
	probe_out("RESULT E4b-wptr done: see per-value consumed flags\n");
	rc = 0;
done:
	if (created)
		live_queue_destroy(&k, &q);
	probe_kcd_close(&k);
	close_dev(&lg);
	probe_results_close();
	return rc;
}

/* E9: signal/wait an event many times and count lost completions. */
static void probe_plan_e9_events(const struct probe_opts *o)
{
	probe_out("PLAN E9-events: %u signal/wait pairs on one KCD event\n",
		  o->events);
	probe_out("  1. CREATE_EVENT type=SIGNAL, auto_reset=1\n");
	probe_out("  2. per iteration: SET_EVENT, then WAIT_EVENTS with a 1 s"
		  " timeout; count complete/timeout/fail\n");
	probe_out("  3. destroy the event; dry-run opens no device\n");
}

static int cmd_e9_events(const struct probe_opts *o)
{
	struct lg lg = { .path = NULL, .fd = -1, .dev = NULL };
	struct kcd k = { .fd = -1 };
	struct kcd_ioctl_create_event_args ce;
	struct kcd_ioctl_set_event_args se;
	struct kcd_ioctl_wait_events_args we;
	struct kcd_ioctl_destroy_event_args de;
	struct kcd_event_data ev;
	unsigned int i, complete = 0, timeout = 0, fail = 0;
	int r = 0, rc = 1;
	bool event_created = false;

	probe_out("== E9-events: event ring signal/wait barrier ==\n");
	if (o->dry_run) {
		probe_plan_e9_events(o);
		return 0;
	}
	if (probe_results_open(o, "E9-events"))
		return 1;
	probe_watchdog_arm(o->timeout_s);
	r = open_dev(&lg, o->device);
	if (r)
		goto done;
	r = probe_kcd_open(&k, o, lg.fd);
	if (r)
		goto done;
	memset(&ce, 0, sizeof(ce));
	ce.event_type = 0;	/* KCD_EVENT_TYPE_SIGNAL */
	ce.auto_reset = 1;
	if (ioctl(k.fd, LGKCD_IOC_CREATE_EVENT, &ce) < 0) {
		r = -errno;
		probe_out("RESULT E9-events setup FAIL CREATE_EVENT %s (%d)\n",
			  errname(r), r);
		goto done;
	}
	event_created = true;
	probe_out("  event_id=%u slot=%u\n", ce.event_id, ce.event_slot_index);

	for (i = 0; i < o->events; i++) {
		memset(&se, 0, sizeof(se));
		se.event_id = ce.event_id;
		if (ioctl(k.fd, LGKCD_IOC_SET_EVENT, &se) < 0) {
			fail++;
			continue;
		}
		memset(&ev, 0, sizeof(ev));
		ev.event_id = ce.event_id;
		memset(&we, 0, sizeof(we));
		we.events_ptr = (uint64_t)(uintptr_t)&ev;
		we.num_events = 1;
		we.wait_for_all = 1;
		we.timeout = 1000;
		if (ioctl(k.fd, LGKCD_IOC_WAIT_EVENTS, &we) < 0) {
			fail++;
		} else if (we.wait_result == KCD_IOC_WAIT_RESULT_COMPLETE) {
			complete++;
		} else if (we.wait_result == KCD_IOC_WAIT_RESULT_TIMEOUT) {
			timeout++;
		} else {
			fail++;
		}
	}
	probe_out("RESULT E9-events iterations=%u complete=%u timeout=%u"
		  " fail=%u\n", o->events, complete, timeout, fail);
	rc = (!timeout && !fail) ? 0 : 1;
done:
	if (event_created) {
		memset(&de, 0, sizeof(de));
		de.event_id = ce.event_id;
		ioctl(k.fd, LGKCD_IOC_DESTROY_EVENT, &de);
	}
	probe_kcd_close(&k);
	close_dev(&lg);
	probe_results_close();
	return rc;
}

/* E10: is the GFX fence ordered after the last write of a long IB? */
static void probe_plan_e10_writeback(const struct probe_opts *o)
{
	probe_out("PLAN E10-writeback: %u WB32 packets in one long IB\n",
		  o->packets);
	probe_out("  1. submit the IB on GFX ring 0; poll fence and final canary"
		  " at 1 ms resolution\n");
	probe_out("  2. record t_fence, t_canary and qual_lag ="
		  " t_canary - t_fence\n");
	probe_out("  3. after the fence, UNMAP the target VA, allocate a fresh"
		  " BO, map it at the same VA, fill 0 and poll for 200 ms; a late"
		  " write landing there means the GPU was still writing after fence\n");
	probe_out("  dry-run: no device opened, no ioctl executed\n");
}

static uint64_t now_us(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000u;
}

static int cmd_e10_writeback(const struct probe_opts *o)
{
	struct lg lg = { .path = NULL, .fd = -1, .dev = NULL };
	struct cs_ctx c;
	struct loonggpu_cs_ib_info ib;
	struct loonggpu_cs_request req;
	struct loonggpu_cs_fence fence;
	loonggpu_bo_handle new_target = NULL;
	uint32_t *p, *np = NULL;
	void *pcpu = NULL, *npcpu = NULL;
	uint32_t final = 0xE1000000u + o->packets;
	uint64_t t0, t_fence = 0, t_canary = 0;
	bool seen_fence = false, seen_canary = false, late = false;
	unsigned int i;
	int r = 0, rc = 1;

	probe_out("== E10-writeback: fence vs final write ==\n");
	if (o->dry_run) {
		probe_plan_e10_writeback(o);
		return 0;
	}
	if (probe_results_open(o, "E10-writeback"))
		return 1;
	probe_watchdog_arm(o->timeout_s);
	r = open_dev(&lg, o->device);
	if (r)
		goto done;
	if (cs_setup(&lg, &c)) {
		r = -ENODEV;
		goto cs_cleanup;
	}
	r = loonggpu_bo_cpu_map(c.target_bo, &pcpu);
	if (r)
		goto cs_cleanup;
	p = pcpu;
	p[0] = 0;
	__sync_synchronize();
	for (i = 0; i < o->packets; i++) {
		uint32_t *q = (uint32_t *)c.ib_cpu + i * 4;

		q[0] = LG2XX_SCMD32(LG2XX_SCMD32_OP_WB32, 0);
		q[1] = (uint32_t)(c.target_va_base & 0xFFFFFFFFu);
		q[2] = (uint32_t)(c.target_va_base >> 32);
		q[3] = final - (o->packets - 1) + i;
	}
	__sync_synchronize();
	memset(&ib, 0, sizeof(ib));
	ib.ib_mc_address = c.ib_va_base;
	ib.size = (uint64_t)o->packets * 4 * 4;
	memset(&req, 0, sizeof(req));
	req.context = c.ctx;
	req.ip_type = LOONGGPU_HW_IP_GFX;
	req.resources = c.list;
	req.number_of_ibs = 1;
	req.ibs = &ib;
	t0 = now_us();
	r = loonggpu_cs_submit(lg.dev, 0, &req, 1);
	if (r)
		goto cs_cleanup;
	memset(&fence, 0, sizeof(fence));
	fence.context = c.ctx;
	fence.ip_type = LOONGGPU_HW_IP_GFX;
	fence.ring = 0;
	fence.fence = req.seq_no;
	for (i = 0; i < 10000; i++) {
		uint32_t expired = 0;

		usleep(1000);
		r = loonggpu_cs_query_fence_status(&fence, 0, 0, &expired);
		if (!seen_fence && expired) {
			seen_fence = true;
			t_fence = now_us() - t0;
		}
		if (!seen_canary && *p == final) {
			seen_canary = true;
			t_canary = now_us() - t0;
		}
		if (seen_fence && seen_canary)
			break;
	}
	probe_out("  packets=%u final=0x%08x t_fence_us=%llu"
		  " t_canary_us=%llu qual_lag_us=%lld\n", o->packets, final,
		  (unsigned long long)t_fence, (unsigned long long)t_canary,
		  seen_fence && seen_canary ?
			  (long long)t_canary - (long long)t_fence : -1);
	if (!seen_fence || !seen_canary) {
		probe_out("RESULT E10-writeback inconclusive: fence=%d canary=%d\n",
			  seen_fence, seen_canary);
		goto cs_cleanup;
	}
	if (t_canary > t_fence)
		probe_out("RESULT E10-writeback POSSIBLE-PREMATURE: qual_lag_us=%lld\n",
			  (long long)t_canary - (long long)t_fence);
	else
		probe_out("RESULT E10-writeback fence-not-early: qual_lag_us=0\n");

	/* Reuse the VA: any late GPU write must now land in the fresh BO. */
	loonggpu_bo_cpu_unmap(c.target_bo);
	loonggpu_bo_va_op(c.target_bo, 0, BO_SIZE, c.target_va_base, 0,
			  LOONGGPU_VA_OP_UNMAP);
	loonggpu_bo_free(c.target_bo);
	c.target_bo = NULL;
	if (alloc_bo(&lg, LOONGGPU_GEM_DOMAIN_GTT, BO_SIZE, &new_target,
		     "bo_alloc(reuse-target)")) {
		probe_out("RESULT E10-writeback reuse setup failed\n");
		goto cs_cleanup;
	}
	c.target_bo = new_target;
	r = loonggpu_bo_va_op(new_target, 0, BO_SIZE, c.target_va_base,
			      LOONGGPU_VM_PAGE_READABLE | LOONGGPU_VM_PAGE_WRITEABLE,
			      LOONGGPU_VA_OP_MAP);
	if (r || loonggpu_bo_cpu_map(new_target, &npcpu)) {
		probe_out("RESULT E10-writeback reuse map failed (%d)\n", r);
		goto cs_cleanup;
	}
	np = npcpu;
	memset(np, 0, BO_SIZE);
	__sync_synchronize();
	for (i = 0; i < 200; i++) {
		usleep(1000);
		if (np[0]) {
			late = true;
			break;
		}
	}
	probe_out("  reuse canary=0x%08x late_write=%d\n", np[0], late);
	probe_out("RESULT E10-writeback verdict late_write=%d"
		  " qual_lag_us=%lld\n", late,
		  (long long)t_canary - (long long)t_fence);
	rc = late ? 1 : 0;
cs_cleanup:
	cs_teardown(&lg, &c);
	close_dev(&lg);
done:
	probe_results_close();
	return rc;
}

/*
 * E7 / C10: does a CPU-written WB32 packet in a BO become visible to the GPU
 * after the doorbell?  Every round writes a unique canary value, resets the
 * target to zero, submits, and classifies the observed value as ok, stale
 * (a previous round's value), missing (target stayed zero) or wrong.  This is
 * a visibility test, not a fault injector: only legal canary values are used.
 */
static void probe_plan_e7_visibility(const struct probe_opts *o)
{
	probe_out("PLAN E7-visibility: %u rounds, values=%s\n",
		  o->visibility_iterations,
		  o->fixed_values ? "fixed control" : "unique");
	probe_out("  1. create one active COMPUTE queue + ring/canary BO"
		  " (same e3-active construction)\n");
	probe_out("  2. per round: reset canary to 0, CPU-write a WB32 carrying"
		  " this round's value, publish wptr and doorbell\n");
	probe_out("  3. poll canary (per-round cap 250 ms, --timeout-ms %u):"
		  " expected => ok, previous round's value => stale, zero => missing\n",
		  o->timeout_ms);
	probe_out("  4. fixed mode uses one value every round; it cannot"
		  " distinguish stale values, only ok/missing\n");
	probe_out("  dry-run: no device opened, no ioctl executed\n");
}

static int cmd_e7_visibility(const struct probe_opts *o)
{
	struct lg lg = { .path = NULL, .fd = -1, .dev = NULL };
	struct kcd k = { .fd = -1 };
	struct liveq q;
	volatile uint32_t *canary;
	volatile uint64_t *rptr;
	uint32_t *history = NULL;
	uint32_t fixed_value = 0xE7E7E7E7u;
	unsigned int i, ok = 0, stale = 0, missing = 0, timeout = 0, wrong = 0;
	bool created = false;
	int r = 0, rc = 1;

	probe_out("== E7-visibility: CPU -> GPU visibility ===\n");
	if (o->dry_run) {
		probe_plan_e7_visibility(o);
		return 0;
	}
	if (probe_results_open(o, "E7-visibility"))
		return 1;
	probe_watchdog_arm(o->timeout_s);
	history = calloc(o->visibility_iterations, sizeof(*history));
	if (!history)
		return 1;
	r = open_dev(&lg, o->device);
	if (r)
		goto done;
	r = probe_kcd_open(&k, o, lg.fd);
	if (r)
		goto done;
	k.queue_percentage = KCD_MAX_QUEUE_PERCENTAGE;
	r = live_queue_create(&k, &q, 0);
	if (r) {
		probe_out("RESULT E7-visibility setup FAIL errno=%s (%d)\n",
			  errname(r), r);
		goto done;
	}
	created = true;
	canary = q.canary.cpu;
	rptr = (volatile uint64_t *)((uint8_t *)q.ring.cpu + LIVE_RPTR_OFF);
	probe_out("  queue_id=%u ring_va=0x%llx canary_va=0x%llx\n",
		  q.queue_id, (unsigned long long)q.ring.va,
		  (unsigned long long)q.canary.va);

	for (i = 0; i < o->visibility_iterations; i++) {
		uint32_t value = o->fixed_values ? fixed_value :
				 (0xE7000000u | (i & 0xffffffu));
		/* Keep 120 rounds inside the default watchdog: a per-round poll
		 * of up to 250 ms is enough for a doorbell on a healthy pipe.
		 */
		unsigned int round_ms = o->timeout_ms < 250u ? o->timeout_ms : 250u;
		uint64_t deadline = now_ms() + round_ms;
		bool classified = false;

		*canary = 0;
		__sync_synchronize();
		r = live_queue_submit_to(&k, &q, q.canary.va, value);
		if (r) {
			probe_out("  round %u: SUBMIT_QUEUE FAIL %s (%d)\n",
				  i, errname(r), r);
			missing++;
			break;
		}
		while (now_ms() < deadline) {
			uint32_t seen = *canary;
			unsigned int j;

			if (seen == value) {
				ok++;
				classified = true;
				break;
			}
			if (seen && !o->fixed_values) {
				for (j = 0; j < i; j++) {
					if (seen == history[j]) {
						stale++;
						classified = true;
						break;
					}
				}
				if (classified)
					break;
			}
			if (seen && o->fixed_values) {
				wrong++;
				classified = true;
				break;
			}
			probe_sleep_ms(1);
		}
		if (!classified) {
			timeout++;
			if (*canary == 0)
				missing++;
			else
				wrong++;
		}
		history[i] = value;
		if (!classified && i < 8)
			probe_out("  round %u: canary=0x%08x expected=0x%08x\n",
				  i, *canary, value);
	}

	probe_out("  rptr=%llu wptr=%llu\n",
		  (unsigned long long)*rptr, (unsigned long long)q.wptr);
	probe_out("RESULT E7-visibility iterations=%u ok=%u stale=%u"
		  " missing=%u timeout=%u wrong=%u domain=gtt values=%s\n",
		  o->visibility_iterations, ok, stale, missing, timeout, wrong,
		  o->fixed_values ? "fixed" : "unique");
	if (stale)
		probe_out("RESULT E7-visibility verdict STALE: CPU-written packets"
			  " were observed as previous-round values => explicit"
			  " writeback/flush needed\n");
	else if (ok == o->visibility_iterations)
		probe_out("RESULT E7-visibility verdict ok: every unique CPU-written"
			  " canary was visible after the doorbell (H12 holds)\n");
	else
		probe_out("RESULT E7-visibility verdict PARTIAL: ok=%u missing=%u"
			  " wrong=%u; classify the apparatus before drawing H12\n",
			  ok, missing, wrong);
	rc = (!stale && ok == o->visibility_iterations) ? 0 : 1;
done:
	if (created)
		live_queue_destroy(&k, &q);
	probe_kcd_close(&k);
	close_dev(&lg);
	probe_results_close();
	free(history);
	return rc;
}

static void probe_plan_e3_active(const struct probe_opts *o)
{
	probe_out("PLAN E3-active: %u active COMPUTE queue(s) + WB32 canary\n",
		  o->queues);
	probe_out("  1. open %s and %s; LGKCD_IOC_ACQUIRE_VM; read gpuvm_base/limit\n",
		  o->device, o->kcd);
	probe_out("  2. per queue i: LGKCD_IOC_ALLOC_MEMORY_OF_GPU {%s|WRITABLE},"
		  " mmap(render fd), LGKCD_IOC_MAP_MEMORY_TO_GPU\n",
		  o->vram ? "VRAM" : "GTT");
	probe_out("     ring BO %u B at gpuvm_base+0x%x+%u*i, canary BO %u B at"
		  " gpuvm_base+0x%x+%u*i\n",
		  LIVE_RING_BO_SIZE, (unsigned)LIVE_VA_RING_OFF,
		  (unsigned)LIVE_VA_STRIDE, LIVE_CANARY_BO_SIZE,
		  (unsigned)LIVE_VA_CANARY_OFF, (unsigned)LIVE_VA_STRIDE);
	probe_out("  3. LGKCD_IOC_CREATE_QUEUE {ring_size=%u, 64-bit byte-index"
		  " read pointer at ring+%u, write pointer at ring+%u,"
		  " queue_percentage=%u, queue_type=0x%x} -> driver sends"
		  " MAP_QUEUES only when percentage > 0\n", LIVE_RING_SIZE,
		  (unsigned)LIVE_RPTR_OFF, (unsigned)LIVE_WPTR_OFF,
		  o->inactive ? 0 : 100, o->queue_type);
	probe_out("  4. write WB32 {0x10, canary_va_lo, canary_va_hi, value},"
		  " publish the 64-bit BYTE write index, then ring the doorbell"
		  " with LGKCD_IOC_SUBMIT_QUEUE\n");
	probe_out("  5. poll canary BO and the 64-bit byte read pointer up to"
		  " %u ms/queue\n", o->timeout_ms);
	probe_out("  6. LGKCD_IOC_DESTROY_QUEUE then UNMAP + FREE the BOs;"
		  " watchdog %u s\n", o->timeout_s);
	probe_out("  mode: ACTIVE (firmware executes); nothing is submitted"
		  " until step 4\n");
	probe_out("  dry-run: no device opened, no ioctl executed\n");
}

static int cmd_e3_active(const struct probe_opts *o)
{
	struct lg lg = { .path = NULL, .fd = -1, .dev = NULL };
	struct kcd k = { .fd = -1 };
	struct obs before, after;
	struct liveq q[LIVE_MAX_QUEUES];
	struct round_stat st;
	unsigned int created = 0, fail_index = 0;
	int fail_errno = 0, r = 0, rc = 1;

	probe_out("== E3-active: active COMPUTE queue(s) driven by WB32 canaries ==\n");
	if (o->dry_run) {
		probe_plan_e3_active(o);
		return 0;
	}
	if (probe_results_open(o, "E3-active"))
		return 1;
	probe_out("mode=active queue_percentage=100 domain=%s (firmware MAP_QUEUES;"
		  " ring/index/canary are GPUVM-mapped KCD BOs; 64-bit byte-index"
		  " wptr/rptr + HIQ doorbell)\n", o->vram ? "vram" : "gtt");
	probe_out("  MM-06: vram path exercises the bit48 VRAM data-page PTE;"
		  " vram_base_offset/gmc.mc_mask are not exposed by the UAPI, so the"
		  " comparison key is gpuvm_base/limit + BO VA in the RESULT line\n");
	probe_watchdog_arm(o->timeout_s);

	r = open_dev(&lg, o->device);
	if (r)
		goto done;
	if (probe_obs_read(&before, o->observability))
		probe_out("  observability before: UNAVAILABLE\n");
	else
		probe_obs_print("before", &before);

	r = probe_kcd_open(&k, o, lg.fd);
	if (r)
		goto done;
	k.queue_type = o->queue_type;
	k.queue_percentage = o->inactive ? 0 : KCD_MAX_QUEUE_PERCENTAGE;
	k.vram = o->vram;

	memset(&st, 0, sizeof(st));
	r = live_create_side(&k, q, o, &created, &fail_index, &fail_errno);
	if (!r) {
		unsigned int bi;

		for (bi = 0; bi < created; bi++)
			probe_out("  domain=%s queue[%u] ring_va=0x%llx canary_va=0x%llx\n",
				  o->vram ? "vram" : "gtt", bi,
				  (unsigned long long)q[bi].ring.va,
				  (unsigned long long)q[bi].canary.va);
		live_round(&k, q, created, LIVE_CANARY_PARENT, o->timeout_ms,
			   &st);
	}

	live_destroy_side(&k, q, created);
	probe_kcd_close(&k);

	if (probe_obs_read(&after, o->observability))
		probe_out("  observability after: UNAVAILABLE\n");
	else
		probe_obs_print("after", &after);

	probe_out("RESULT E3-active create %s created=%u first_failure=%u"
		  " errno=%s (%d)\n", r ? "FAIL" : "ok", created, fail_index,
		  errname(fail_errno), fail_errno);
	if (created == 0) {
		probe_out("RESULT E3-active verdict invalid: no active queue could"
			  " be created; apparatus error, do not run e3-cross\n");
	} else if (st.ok == created) {
		probe_out("RESULT E3-active verdict ok: %u active queue(s) executed"
			  " the WB32 canary and the firmware advanced rptr\n",
			  created);
		probe_out("RESULT E3-active canary ok=%u missing=%u rptr_stuck=%u"
			  " rptr_nonzero=%u timeout_ms=%u\n", st.ok,
			  st.canary_missing, st.rptr_stuck, st.rptr_nonzero,
			  o->timeout_ms);
	} else {
		probe_out("RESULT E3-active verdict FAILED: canary ok=%u/%u"
			  " missing=%u rptr_stuck=%u (MAP_QUEUES not executed or"
			  " the queue stalled); do not run e3-cross yet\n",
			  st.ok, created, st.canary_missing, st.rptr_stuck);
	}
	probe_out("RESULT E3-active destroy ok destroyed=%u\n", created);
	probe_obs_result("E3-active", &before, &after);
	if (o->vram && created && st.ok != created) {
		probe_out("  MM-06 vram failure: inspect GPU fault addr/vmid below"
			  " (expectation: a fault here is a real bit48 PTE defect)\n");
		probe_dmesg_attribution();
	}
	rc = (created == o->queues && st.ok == created) ? 0 : 1;
done:
	if (r)
		probe_out("RESULT E3-active FAIL setup errno=%s (%d)\n",
			  errname(r), r);
	probe_kcd_close(&k);
	close_dev(&lg);
	probe_results_close();
	return rc;
}

static void probe_plan_e3_cross(const struct probe_opts *o)
{
	probe_out("PLAN E3-cross: two PASIDs, the same queue ids, interleaved"
		  " canaries (%u queue(s) per side)\n", o->queues);
	probe_out("  1. fork; each side opens its own %s and %s and does"
		  " ACQUIRE_VM (child = new mm => new PASID)\n", o->device, o->kcd);
	probe_out("  2. parent creates active queue ids 0..%u and keeps them alive\n",
		  o->queues - 1);
	probe_out("  3. child (signalled by the parent) creates its own active"
		  " queue set; the per-process slot allocator also hands out ids"
		  " 0..%u\n", o->queues - 1);
	probe_out("  4. if both created: interleave rounds - child writes canary"
		  " 0x%08x+i, parent 0x%08x+i, each side polls its own canary BO"
		  " and read pointer (%u ms/queue)\n",
		  LIVE_CANARY_CHILD, LIVE_CANARY_PARENT, o->timeout_ms);
	probe_out("  5. verdict: both sides complete every round => queue"
		  " identity is per-PASID; child cannot create the same ids or a"
		  " side stalls => shared/global slot set\n");
	probe_out("  6. both sides DESTROY_QUEUE, UNMAP+FREE their BOs; watchdog"
		  " %u s; CREATE_QUEUE itself is unbounded from userspace\n",
		  o->timeout_s);
	probe_out("  mode: ACTIVE (firmware executes); dry-run opens nothing\n");
}

static void e3_cross_child(const struct probe_opts *o, int rd, int wr)
{
	struct lg lg = { .path = NULL, .fd = -1, .dev = NULL };
	struct kcd k = { .fd = -1 };
	struct liveq q[LIVE_MAX_QUEUES];
	struct cross_report rep;
	struct round_stat st;
	unsigned int created = 0, fail_index = 0, i;
	unsigned int rounds_ok = 0, canary_ok = 0, rptr_ok = 0;
	int fail_errno = 0, r = 0;
	char cmd = 0;

	probe_watchdog_arm(o->timeout_s);
	g_probe_silent = true;
	g_probe_log = NULL;
	{
		/* open_dev() prints through printf(), not probe_out(). */
		int dn = open("/dev/null", O_WRONLY | O_CLOEXEC);

		if (dn >= 0) {
			(void)dup2(dn, STDOUT_FILENO);
			if (dn != STDOUT_FILENO)
				close(dn);
		}
	}
	memset(&rep, 0, sizeof(rep));

	r = open_dev(&lg, o->device);
	if (r) {
		rep.status = 1;
		rep.fail_errno = r;
		goto send;
	}
	r = probe_kcd_open(&k, o, lg.fd);
	if (r) {
		rep.status = 1;
		rep.fail_errno = r;
		goto send;
	}
	r = live_create_side(&k, q, o, &created, &fail_index, &fail_errno);
	rep.created = (int)created;
	rep.fail_index = (int)fail_index;
	rep.fail_errno = fail_errno;
	rep.status = r ? 2 : 0;
	for (i = 0; i < created && i < LIVE_MAX_QUEUES; i++)
		rep.ids[i] = q[i].queue_id;

send:
	if (write(wr, &rep, sizeof(rep)) != (ssize_t)sizeof(rep))
		goto cleanup;
	if (rep.status)
		goto cleanup;

	for (;;) {
		unsigned char bad = 1;

		if (read(rd, &cmd, 1) != 1)
			goto cleanup;
		if (cmd >= '1' && cmd <= '9') {
			unsigned int rnd = (unsigned int)(cmd - '0');

			live_round(&k, q, created,
				   LIVE_CANARY_CHILD + (rnd << 8),
				   o->timeout_ms, &st);
			if (st.ok == created)
				rounds_ok++;
			canary_ok += st.ok;
			rptr_ok += created - st.rptr_stuck;
			bad = (st.ok == created) ? 0 : 1;
			if (write(wr, &bad, 1) != 1)
				goto cleanup;
		} else if (cmd == 'Q' || cmd == 'A') {
			break;
		}
	}
	if (cmd == 'Q') {
		struct cross_report fin;

		memset(&fin, 0, sizeof(fin));
		fin.created = (int)created;
		fin.rounds_ok = rounds_ok;
		fin.canary_ok = canary_ok;
		fin.rptr_ok = rptr_ok;
		(void)!write(wr, &fin, sizeof(fin));
	}

cleanup:
	live_destroy_side(&k, q, created);
	probe_kcd_close(&k);
	close_dev(&lg);
	_exit(0);
}

static int cmd_e3_cross(const struct probe_opts *o)
{
	struct lg lg = { .path = NULL, .fd = -1, .dev = NULL };
	struct kcd k = { .fd = -1 };
	struct obs before, after;
	struct liveq q[LIVE_MAX_QUEUES];
	struct cross_report crep, fin;
	struct round_stat pst;
	unsigned int created = 0, fail_index = 0, i;
	int fail_errno = 0, r = 0, rc = 1;
	int c2p[2] = { -1, -1 }, p2c[2] = { -1, -1 };
	unsigned int round, rounds_run = 0;
	unsigned int p_rounds_ok = 0, c_rounds_ok = 0;
	unsigned int p_canary = 0, c_canary = 0, p_rptr = 0, c_rptr = 0;
	bool child_reported = false, child_ok = false, child_done = false;
	bool crosstalk = false;
	pid_t pid = -1;
	ssize_t n;

	probe_out("== E3-cross: two PASIDs, the same queue ids, interleaved canaries ==\n");
	if (o->dry_run) {
		probe_plan_e3_cross(o);
		return 0;
	}
	if (probe_results_open(o, "E3-cross"))
		return 1;
	probe_out("mode=active queue_percentage=100; parent canary 0x%08x,"
		  " child canary 0x%08x\n", LIVE_CANARY_PARENT, LIVE_CANARY_CHILD);
	probe_watchdog_arm(o->timeout_s);

	fflush(NULL);
	if (pipe(c2p) || pipe(p2c)) {
		r = -errno;
		goto done;
	}
	pid = fork();
	if (pid < 0) {
		r = -errno;
		goto done;
	}
	if (pid == 0) {
		close(c2p[0]);
		close(p2c[1]);
		e3_cross_child(o, p2c[0], c2p[1]);
	}
	close(c2p[1]);
	close(p2c[0]);
	c2p[1] = -1;
	p2c[0] = -1;

	r = open_dev(&lg, o->device);
	if (r)
		goto abort_child;
	if (probe_obs_read(&before, o->observability))
		probe_out("  observability before: UNAVAILABLE\n");
	else
		probe_obs_print("before", &before);

	r = probe_kcd_open(&k, o, lg.fd);
	if (r)
		goto abort_child;

	r = live_create_side(&k, q, o, &created, &fail_index, &fail_errno);
	if (r)
		goto abort_child;
	probe_out("  parent holds %u active queue(s) (ids 0..%u)\n",
		  created, created - 1);

	if (write(p2c[1], "G", 1) != 1) {
		r = -EIO;
		goto abort_child;
	}
	n = read(c2p[0], &crep, sizeof(crep));
	if (n == (ssize_t)sizeof(crep)) {
		child_reported = true;
		child_ok = (crep.status == 0 && crep.fail_index == 0);
	}
	if (!child_reported) {
		probe_out("  child: no report (setup failed or process died)\n");
	} else if (crep.status == 1) {
		probe_out("  child: setup FAILED errno=%s (%d)\n",
			  errname(crep.fail_errno), crep.fail_errno);
	} else if (crep.status == 2) {
		probe_out("  child: CREATE failed at index %d errno=%s (%d),"
			  " created=%d\n", crep.fail_index,
			  errname(crep.fail_errno), crep.fail_errno,
			  crep.created);
	} else {
		probe_out("  child created=%d ids:", crep.created);
		for (i = 0; i < (unsigned int)crep.created &&
			    i < LIVE_MAX_QUEUES; i++)
			probe_out(" %u", crep.ids[i]);
		probe_out(" (parent ids:");
		for (i = 0; i < created; i++)
			probe_out(" %u", q[i].queue_id);
		probe_out(")\n");
	}

	if (child_ok && crep.created == (int)created) {
		for (round = 1; round <= 3; round++) {
			unsigned char ack = 1;
			char rcmd = (char)('0' + round);

			if (write(p2c[1], &rcmd, 1) != 1)
				break;
			live_round(&k, q, created, LIVE_CANARY_PARENT +
				   (round << 8), o->timeout_ms, &pst);
			if (pst.ok == created)
				p_rounds_ok++;
			p_canary += pst.ok;
			p_rptr += created - pst.rptr_stuck;
			probe_out("  round %u parent: canary_ok=%u/%u missing=%u"
				  " rptr_stuck=%u err=%s\n", round, pst.ok,
				  created, pst.canary_missing, pst.rptr_stuck,
				  errname(pst.first_err));
			if (read(c2p[0], &ack, 1) != 1)
				break;
			rounds_run++;
			if (!ack)
				c_rounds_ok++;
			if (pst.ok != created || ack)
				break;
		}
		if (write(p2c[1], "Q", 1) == 1) {
			memset(&fin, 0, sizeof(fin));
			n = read(c2p[0], &fin, sizeof(fin));
			if (n == (ssize_t)sizeof(fin)) {
				child_done = true;
				c_canary = fin.canary_ok;
				c_rptr = fin.rptr_ok;
				if (fin.rounds_ok > c_rounds_ok)
					c_rounds_ok = fin.rounds_ok;
			}
		}
	}

	/*
	 * Explicit cross-talk check: a peer canary value in our own BO is the
	 * direct "the two PASIDs wrote into the same queue/BO namespace"
	 * observation that the completion counts alone would only suggest.
	 */
	for (i = 0; i < created && q[i].created; i++) {
		unsigned int rr;

		for (rr = 1; rr <= 3; rr++) {
			uint32_t peer = LIVE_CANARY_CHILD + (rr << 8) + i;

			if (*(volatile uint32_t *)q[i].canary.cpu == peer) {
				crosstalk = true;
				probe_out("  CROSS-TALK: parent canary[%u] holds the"
					  " child value 0x%08x\n", i, peer);
			}
		}
	}

	live_destroy_side(&k, q, created);
	probe_kcd_close(&k);
	close_dev(&lg);

	if (probe_obs_read(&after, o->observability))
		probe_out("  observability after: UNAVAILABLE\n");
	else
		probe_obs_print("after", &after);

	/*
	 * RESULT / verdict.  "same queue ids" is verified by printing both
	 * sides' ids; the parent's create is the control, and the cross-talk
	 * judgement is the per-side canary/read-pointer completion of every
	 * interleaved round.
	 */
	probe_out("RESULT E3-cross parent create ok created=%u first_failure=%u"
		  " errno=%s (%d)\n", created, fail_index,
		  errname(fail_errno), fail_errno);
	if (!child_reported) {
		probe_out("RESULT E3-cross child FAIL no-report\n");
		probe_out("RESULT E3-cross verdict invalid: child did not report;"
			  " apparatus error, not a slot result\n");
	} else if (crep.status == 1) {
		probe_out("RESULT E3-cross child FAIL setup errno=%s (%d)\n",
			  errname(crep.fail_errno), crep.fail_errno);
		probe_out("RESULT E3-cross verdict invalid: second-process setup"
			  " failed; apparatus error, not a slot result\n");
	} else if (crep.status == 2 || crep.created == 0) {
		probe_out("RESULT E3-cross child create FAIL created=%d"
			  " first_failure=%d errno=%s (%d)\n", crep.created,
			  crep.fail_index, errname(crep.fail_errno),
			  crep.fail_errno);
		probe_out("RESULT E3-cross verdict shared-or-refused: the second"
			  " PASID could not create the queue id set while the first"
			  " held %u active queue(s) (errno=%s); if that errno is a"
			  " local allocation/mapping failure (-ENOMEM/-EFAULT/-ERANGE)"
			  " treat it as apparatus, otherwise it is the shared-slot"
			  " signal and S5 must keep one shared pool\n",
			  created, errname(crep.fail_errno));
	} else if (crep.created != (int)created) {
		probe_out("RESULT E3-cross child create ok created=%d"
			  " first_failure=%d\n", crep.created, crep.fail_index);
		probe_out("RESULT E3-cross verdict asymmetric: child got %d queues,"
			  " parent %u while both alive => slot accounting is not"
			  " per-PASID; record\n", crep.created, created);
	} else {
		unsigned int p_ok = (p_rounds_ok == rounds_run &&
				     p_canary == created * rounds_run &&
				     p_rptr == created * rounds_run);
		unsigned int c_ok = (c_rounds_ok == rounds_run &&
				     c_canary == created * rounds_run &&
				     c_rptr == created * rounds_run);

		probe_out("RESULT E3-cross child create ok created=%d"
			  " first_failure=%d\n", crep.created, crep.fail_index);
		probe_out("RESULT E3-cross rounds run=%u parent_ok=%u child_ok=%u"
			  " parent_canary=%u/%u child_canary=%u/%u"
			  " parent_rptr=%u/%u child_rptr=%u/%u\n",
			  rounds_run, p_rounds_ok, c_rounds_ok, p_canary,
			  created * rounds_run, c_canary, created * rounds_run,
			  p_rptr, created * rounds_run, c_rptr,
			  created * rounds_run);
		probe_out("RESULT E3-cross crosstalk=%s\n",
			  crosstalk ? "yes" : "no");
		if (rounds_run && p_ok && c_ok && !crosstalk) {
			probe_out("RESULT E3-cross verdict per-PASID: both processes"
				  " created queue ids 0..%u and each side's"
				  " interleaved canaries landed in its own BO with"
				  " rptr advancing => (pasid, queue_id) is the queue"
				  " identity; the static partition can be removed\n",
				  created - 1);
		} else if (crosstalk) {
			probe_out("RESULT E3-cross verdict collision: a peer canary"
				  " value appeared in this process's own BO => the two"
				  " PASIDs share the queue/BO namespace; global slots,"
				  " do not overcommit\n");
		} else if (rounds_run && (p_ok || c_ok)) {
			probe_out("RESULT E3-cross verdict collision: one side"
				  " completed, the other stalled while both held"
				  " the same queue ids => the ids are not isolated"
				  " per PASID; do not overcommit\n");
		} else {
			probe_out("RESULT E3-cross verdict both-stalled: both sides"
				  " hold the same queue ids and neither completed"
				  " the canary rounds => global identity or firmware"
				  " rejection; record as UNRESOLVED\n");
		}
	}
	probe_out("RESULT E3-cross destroy ok destroyed=%u\n", created);
	probe_obs_result("E3-cross", &before, &after);
	rc = (child_reported && crep.status != 1) ? 0 : 1;
	goto cleanup_child;

abort_child:
	probe_out("RESULT E3-cross FAIL setup errno=%s (%d)\n", errname(r), r);

cleanup_child:
	if (p2c[1] >= 0) {
		if (pid > 0 && !child_done)
			(void)!write(p2c[1], "A", 1);
		close(p2c[1]);
		p2c[1] = -1;
	}
	if (c2p[0] >= 0) {
		close(c2p[0]);
		c2p[0] = -1;
	}
	if (pid > 0)
		waitpid(pid, NULL, 0);
	probe_kcd_close(&k);
	close_dev(&lg);
	probe_results_close();
	return rc;

done:
	probe_out("RESULT E3-cross FAIL setup errno=%s (%d)\n", errname(r), r);
	if (c2p[0] >= 0)
		close(c2p[0]);
	if (c2p[1] >= 0)
		close(c2p[1]);
	if (p2c[0] >= 0)
		close(p2c[0]);
	if (p2c[1] >= 0)
		close(p2c[1]);
	probe_results_close();
	return rc;
}

/* ---------------------------------------------------- e5-flush-scope --- */

/*
 * E5 (P2-02 2b): invalidation scope and synchronism.
 *
 * One sentence: after a mapping changes at one VA, does a submission see the
 * old translation or the new one, and which invalidation makes it
 * deterministic?  Four modes per translation model:
 *
 *   none    no invalidation at all              (stale walk expected)
 *   own     invalidate the queue's own vmid     (per-VMID flush)
 *   other   invalidate a different vmid         (scope negative control)
 *   all     FLUSH_ALL                           (the conservative answer)
 *
 * Two models, because E1 measured two: a KCD compute queue is PASID-keyed and
 * executes in vmid 0; a DRM userq is VMID-keyed (its reserved vmid).  The
 * observation is one WB32 whose target is the changed VA: the old BO receiving
 * the value means the walk used the old page (stale), the new BO means the new
 * page, neither means a fault or a dropped write.
 *
 * This command is apparatus, not a test: it must be dry-run first, and a real
 * run needs loonggpu_e5_probe=1 (the debugfs control), an isolated device and
 * the authorization in cases/E5.md.  Failure shapes are printed by --dry-run
 * and documented in tools/probe/README.md section 18.
 */
#define E5_RING_SIZE		16384u
#define E5_RING_BO_SIZE		32768u
#define E5_BO_SIZE		16384u
#define E5_RING_BASE_OFF	64ull	/* index block, then the MCS ring */
/* The KCD counters must not overlap the ring, so they follow it. */
#define E5_KCD_RPTR_OFF		(E5_RING_BASE_OFF + E5_RING_SIZE)
#define E5_KCD_WPTR_OFF		(E5_KCD_RPTR_OFF + 8u)
/* DRM userq publishes a 64-byte-aligned byte offset; one packet per slot. */
#define E5_PACKET_STRIDE	64u
/*
 * E5 KCD ring: same layout/offsets e3-active proved (page-aligned ring,
 * counters right after the 16 KiB ring).
 */
#define E5_KCD_RING_OFF		0x01000000ull
#define E5_DRM_WPTR_OFF		0u
#define E5_DRM_RPTR_OFF		8u
#define E5_VALUE_BASE		0xE5001000u
#define E5_VALUE_PRIME		0xE5E5B001u	/* caches the old translation */
#define E5_VALUE_CTRL		0xE5E5D003u
#define E5_MODEL_KCD		(1u << 0)
#define E5_MODEL_DRM_USERQ	(1u << 1)

struct e5_bo {
	loonggpu_bo_handle bo;
	loonggpu_va_handle va;
	uint64_t base;
	uint64_t size;
	void *cpu;
	bool mapped;
};

struct e5_ctx {
	struct lg lg;
	struct kcd kcd;
	bool kcd_open;
	/* KCD model: the shared e3-active rig owns the ring and queue. */
	struct liveq lq;
	/* DRM userq model: its own ring BO and queue id. */
	struct e5_bo ring;
	struct e5_bo old;
	struct e5_bo new;
	uint64_t shared_va;
	uint64_t wptr;
	uint32_t queue_id;
	bool drm_userq;
	bool queue_created;
	const struct probe_opts *o;
};

static const char *e5_mode_name(unsigned int mode)
{
	switch (mode) {
	case 0: return "none";
	case 1: return "own";
	case 2: return "other";
	case 3: return "all";
	default: return "?";
	}
}

static int e5_flush_write(const char *path, const char *cmd)
{
	char line[96];
	ssize_t n;
	int fd;

	fd = open(path, O_WRONLY | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	n = snprintf(line, sizeof(line), "%s\n", cmd);
	if (n < 0 || write(fd, line, (size_t)n) != n) {
		int r = errno;

		close(fd);
		return -r;
	}
	close(fd);
	return 0;
}

/* Issue the invalidation the mode calls for, before the submission. */
static int e5_issue_flush(struct e5_ctx *c, unsigned int mode)
{
	const char *path = c->o->flush_control;
	char cmd[64];

	if (c->drm_userq) {
		switch (mode) {
		case 0: return e5_flush_write(path, "userq none");
		case 1: return e5_flush_write(path, "userq own");
		case 2:
			snprintf(cmd, sizeof(cmd), "userq other %u",
				 c->o->other_vmid);
			return e5_flush_write(path, cmd);
		default: return e5_flush_write(path, "userq all");
		}
	}

	switch (mode) {
	case 0:
		return 0;
	case 1:
		return e5_flush_write(path, "vmid 0");
	case 2:
		snprintf(cmd, sizeof(cmd), "vmid %u", c->o->other_vmid);
		return e5_flush_write(path, cmd);
	default:
		return e5_flush_write(path, "all");
	}
}

static int e5_bo_alloc(struct lg *lg, struct e5_bo *b, uint64_t size)
{
	int r;

	memset(b, 0, sizeof(*b));
	r = alloc_bo(lg, LOONGGPU_GEM_DOMAIN_GTT, size, &b->bo, "e5:bo_alloc");
	if (r)
		return r;
	r = loonggpu_va_range_alloc(lg->dev, loonggpu_gpu_va_range_general,
				    size, size, 0, &b->base, &b->va, 0);
	if (r) {
		loonggpu_bo_free(b->bo);
		return r;
	}
	b->size = size;
	r = loonggpu_bo_cpu_map(b->bo, &b->cpu);
	if (r) {
		loonggpu_va_range_free(b->va);
		loonggpu_bo_free(b->bo);
		return r;
	}
	memset(b->cpu, 0, (size_t)size);
	return 0;
}

static int e5_bo_map(struct e5_bo *b, uint64_t va)
{
	int r;

	if (b->mapped)
		return 0;
	r = loonggpu_bo_va_op(b->bo, 0, b->size, va,
			      LOONGGPU_VM_PAGE_READABLE |
			      LOONGGPU_VM_PAGE_WRITEABLE |
			      LOONGGPU_VM_PAGE_EXECUTABLE,
			      LOONGGPU_VA_OP_MAP);
	if (!r)
		b->mapped = true;
	return r;
}

static void e5_bo_unmap(struct e5_bo *b, uint64_t va)
{
	if (!b->mapped)
		return;
	loonggpu_bo_va_op(b->bo, 0, b->size, va, 0, LOONGGPU_VA_OP_UNMAP);
	b->mapped = false;
}

static void e5_bo_free(struct e5_bo *b)
{
	e5_bo_unmap(b, b->base);
	if (b->cpu)
		loonggpu_bo_cpu_unmap(b->bo);
	if (b->va)
		loonggpu_va_range_free(b->va);
	if (b->bo)
		loonggpu_bo_free(b->bo);
	memset(b, 0, sizeof(*b));
}

/* DRM userq model only; the KCD model uses live_queue_create_at(). */
static int e5_queue_create(struct e5_ctx *c)
{
	int r;

	r = loonggpu_userq_create(c->lg.dev, LOONGGPU_HW_IP_COMPUTE,
				  c->ring.base + E5_RING_BASE_OFF,
				  E5_RING_SIZE, &c->queue_id);
	if (r)
		return r;
	c->queue_created = true;
	return 0;
}

/* One WB32 to the shared VA, then publish the write pointer / doorbell. */
static int e5_submit(struct e5_ctx *c, uint32_t value)
{
	uint32_t at;
	uint8_t *ring;
	uint32_t *p;
	uint64_t *w;

	if (!c->drm_userq)
		return live_queue_submit_to(&c->kcd, &c->lq, c->shared_va,
					    value);

	at = (uint32_t)(c->wptr % E5_RING_SIZE);
	ring = (uint8_t *)c->ring.cpu + E5_RING_BASE_OFF + at;
	p = (uint32_t *)ring;

	if (at + E5_PACKET_STRIDE > E5_RING_SIZE)
		return -E2BIG;
	p[0] = LG2XX_SCMD32(LG2XX_SCMD32_OP_WB32, 0);
	p[1] = (uint32_t)(c->shared_va & 0xFFFFFFFFu);
	p[2] = (uint32_t)(c->shared_va >> 32);
	p[3] = value;
	__sync_synchronize();
	c->wptr = at + E5_PACKET_STRIDE;
	w = (uint64_t *)((uint8_t *)c->ring.cpu + E5_DRM_WPTR_OFF);
	__atomic_store_n(w, c->wptr, __ATOMIC_RELEASE);
	__sync_synchronize();
	if (loonggpu_userq_doorbell(c->lg.dev, c->queue_id, c->wptr))
		return -EIO;
	return 0;
}

/* Which BO received the value: 1 old, 2 new, 0 neither (timeout/fault). */
static int e5_wait(struct e5_ctx *c, uint32_t value, unsigned int timeout_ms)
{
	uint64_t deadline = now_ms() + timeout_ms;

	for (;;) {
		if (__atomic_load_n((uint32_t *)c->old.cpu, __ATOMIC_ACQUIRE) ==
		    value)
			return 1;
		if (__atomic_load_n((uint32_t *)c->new.cpu, __ATOMIC_ACQUIRE) ==
		    value)
			return 2;
		if (now_ms() >= deadline)
			return 0;
		probe_sleep_ms(1);
	}
}

static int e5_snapshot(struct obs *o, const struct probe_opts *opts)
{
	memset(o, 0, sizeof(*o));
	return probe_obs_read(o, opts->observability);
}

/*
 * Put the shared VA back on the old BO, invalidate everything and prove the
 * apparatus is clean again: the control write must land in the old BO.  A
 * failure here means the next mode would measure leftover state.
 */
static int e5_control(struct e5_ctx *c)
{
	int r;

	e5_bo_unmap(&c->new, c->shared_va);
	r = e5_bo_map(&c->old, c->shared_va);
	if (r)
		return r;
	if (c->drm_userq) {
		r = e5_flush_write(c->o->flush_control, "userq default");
		if (r)
			return r;
	}
	r = e5_issue_flush(c, 3);
	if (r)
		return r;
	r = e5_submit(c, E5_VALUE_CTRL);
	if (r)
		return r;
	if (e5_wait(c, E5_VALUE_CTRL, c->o->timeout_ms) != 1)
		return -EIO;
	__atomic_store_n((uint32_t *)c->old.cpu, 0, __ATOMIC_RELAXED);
	return 0;
}

static int e5_setup(struct e5_ctx *c, const struct probe_opts *o, bool drm)
{
	int r;

	memset(c, 0, sizeof(*c));
	c->o = o;
	c->drm_userq = drm;

	r = open_dev(&c->lg, o->device);
	if (r)
		return r;
	r = e5_bo_alloc(&c->lg, &c->old, E5_BO_SIZE);
	if (r)
		goto err_old;
	r = e5_bo_alloc(&c->lg, &c->new, E5_BO_SIZE);
	if (r)
		goto err_old;
	c->shared_va = c->old.base;

	/*
	 * KCD model: ACQUIRE_VM first (make_compute refuses a non-empty VM),
	 * then hand the ring to the e3-active rig.  That rig's queue creation,
	 * MQD layout, wptr publication and doorbell are the hardware-proven
	 * ones; E5 must not invent a second ring layout (the first run did:
	 * ring_va=base+64 and the WB32 never landed).
	 */
	if (!drm) {
		uint64_t ring_va;

		r = probe_kcd_open(&c->kcd, o, c->lg.fd);
		if (r)
			goto err_new;
		c->kcd_open = true;
		ring_va = c->kcd.gpuvm_base + E5_KCD_RING_OFF;
		r = live_queue_create_at(&c->kcd, &c->lq, ring_va, 0);
		if (r)
			goto err_kcd;
	} else {
		r = e5_bo_alloc(&c->lg, &c->ring, E5_RING_BO_SIZE);
		if (r)
			goto err_new;
	}

	r = e5_bo_map(&c->old, c->shared_va);
	if (r)
		goto err_ring;
	if (drm) {
		r = e5_bo_map(&c->ring, c->ring.base);
		if (r)
			goto err_shared;
	}

	/*
	 * First-touch faults after ACQUIRE_VM: make_compute reinitialises the
	 * PD, so the firmware's first access to the ring/index pages can hit a
	 * stale negative TLB entry ("GPU fault on a present mapping", the
	 * driver flushes and retries).  That is handled, but the apparatus must
	 * not start its measurement with a fault, so invalidate every vmid
	 * before the queue is used.  The zero-fault check then proves the
	 * measurement starts clean.
	 */
	r = e5_flush_write(o->flush_control, "all");
	if (r)
		goto err_ringmap;

	{
		struct obs setup_before, setup_after;

		e5_snapshot(&setup_before, o);
		if (drm)
			r = e5_queue_create(c);
		if (r)
			goto err_ringmap;
		e5_snapshot(&setup_after, o);
		if (setup_before.have && setup_after.have &&
		    (setup_after.fault_total > setup_before.fault_total ||
		     setup_after.fault_kcd_side > setup_before.fault_kcd_side)) {
			probe_out("  e5: setup faulted (fault %llu->%llu kcd %llu->%llu)\n",
				  setup_before.fault_total, setup_after.fault_total,
				  setup_before.fault_kcd_side,
				  setup_after.fault_kcd_side);
			r = -EIO;
			goto err_ringmap;
		}
	}
	probe_out("  e5[%s]: queue_id=%u shared_va=0x%llx ring_va=0x%llx\n",
		  drm ? "drm-userq" : "kcd",
		  drm ? c->queue_id : c->lq.queue_id,
		  (unsigned long long)c->shared_va,
		  (unsigned long long)(drm ? c->ring.base + E5_RING_BASE_OFF :
				       c->lq.ring.va));
	return 0;

err_ringmap:
	if (drm)
		e5_bo_unmap(&c->ring, c->ring.base);
err_shared:
	e5_bo_unmap(&c->old, c->shared_va);
err_ring:
	if (drm)
		e5_bo_free(&c->ring);
err_kcd:
	if (!drm && c->lq.created)
		live_queue_destroy(&c->kcd, &c->lq);
	if (c->kcd_open)
		probe_kcd_close(&c->kcd);
err_new:
	e5_bo_free(&c->new);
err_old:
	e5_bo_free(&c->old);
	return r;
}

static void e5_teardown(struct e5_ctx *c)
{
	if (c->queue_created && c->drm_userq)
		loonggpu_userq_free(c->lg.dev, c->queue_id);
	if (!c->drm_userq && c->lq.created)
		live_queue_destroy(&c->kcd, &c->lq);
	if (c->kcd_open)
		probe_kcd_close(&c->kcd);
	/* new may still be mapped at the shared VA, which is old's base. */
	e5_bo_unmap(&c->new, c->shared_va);
	e5_bo_free(&c->new);
	e5_bo_free(&c->old);
	e5_bo_free(&c->ring);
	close_dev(&c->lg);
}

static uint64_t e5_ring_rptr(const struct e5_ctx *c)
{
	return c->drm_userq ? 0 : live_queue_rptr(&c->lq);
}

static uint64_t e5_ring_wptr(const struct e5_ctx *c)
{
	return c->drm_userq ? c->wptr : c->lq.wptr;
}

static uint64_t e5_ring_va(const struct e5_ctx *c)
{
	return c->drm_userq ? c->ring.base + E5_RING_BASE_OFF : c->lq.ring.va;
}

/* One model: four modes, and after every submission a control that proves the
 * apparatus survived.  Any dirty control stops the model immediately.
 */
static int e5_run_model(struct e5_ctx *c)
{
	const struct probe_opts *o = c->o;
	unsigned int mode, it;
	int dirty = 0;

	for (mode = 0; mode < 4; mode++) {
		unsigned int saw_old = 0, saw_new = 0, saw_fault = 0;
		unsigned int saw_none = 0, submit_err = 0;

		for (it = 0; it < o->iterations; it++) {
			uint32_t value = E5_VALUE_BASE + (it & 0xff);
			struct obs before, after;
			int r, which;

			/*
			 * Prime the TLB with the old translation.  Without this
			 * step the first walk after the change has no stale
			 * entry to trip, and "mode=none sees new" means only
			 * "the PT update won the race", not "the flush worked".
			 * Prime, then change the mapping; a correct none mode
			 * must now see old.
			 */
			__atomic_store_n((uint32_t *)c->old.cpu, 0,
					 __ATOMIC_RELAXED);
			__atomic_store_n((uint32_t *)c->new.cpu, 0,
					 __ATOMIC_RELAXED);
			r = e5_flush_write(o->flush_control, "all");
			if (r)
				return r;
			{
				uint64_t rptr_before = e5_ring_rptr(c);
				uint64_t rptr_after;

				r = e5_submit(c, E5_VALUE_PRIME);
				rptr_after = e5_ring_rptr(c);
				if (r || e5_wait(c, E5_VALUE_PRIME,
						 o->timeout_ms) != 1) {
					probe_out("  e5: prime failed submit=%d target=0x%llx\n",
						  r,
						  (unsigned long long)c->shared_va);
					probe_out("    shared=0x%llx ring=0x%llx queue=%u\n",
						  (unsigned long long)c->shared_va,
						  (unsigned long long)e5_ring_va(c),
						  c->drm_userq ? c->queue_id :
								 c->lq.queue_id);
					probe_out("    wptr=%llu rptr=%llu->%llu advanced=%d\n",
						  (unsigned long long)e5_ring_wptr(c),
						  (unsigned long long)rptr_before,
						  (unsigned long long)rptr_after,
						  rptr_after != rptr_before);
					probe_out("    old[0]=0x%08x new[0]=0x%08x want=0x%08x\n",
						  __atomic_load_n((uint32_t *)c->old.cpu,
								  __ATOMIC_ACQUIRE),
						  __atomic_load_n((uint32_t *)c->new.cpu,
								  __ATOMIC_ACQUIRE),
						  E5_VALUE_PRIME);
					probe_out("    cannot prime; stale state not built\n");
					return r ? r : -EIO;
				}
			}

			__atomic_store_n((uint32_t *)c->old.cpu, 0,
					 __ATOMIC_RELAXED);
			__atomic_store_n((uint32_t *)c->new.cpu, 0,
					 __ATOMIC_RELAXED);
			e5_bo_unmap(&c->old, c->shared_va);
			if (!strcmp(o->change, "remap")) {
				r = e5_bo_map(&c->new, c->shared_va);
				if (r)
					return r;
			}

			e5_snapshot(&before, o);
			r = e5_issue_flush(c, mode);
			if (r) {
				probe_out("  e5: mode=%s flush control failed: %s (%d)\n",
					  e5_mode_name(mode), errname(r), r);
				return r;
			}
			r = e5_submit(c, value);
			if (r) {
				probe_out("  e5: mode=%s submit failed: %s (%d)\n",
					  e5_mode_name(mode), errname(r), r);
				submit_err++;
			} else {
				which = e5_wait(c, value, o->timeout_ms);
				if (which == 1)
					saw_old++;
				else if (which == 2)
					saw_new++;
				else {
					e5_snapshot(&after, o);
					if (after.have && before.have &&
					    after.fault_total > before.fault_total)
						saw_fault++;
					else
						saw_none++;
				}
			}

			if (e5_control(c)) {
				probe_out("  e5: dirty apparatus after mode=%s iter=%u\n",
					  e5_mode_name(mode), it);
				dirty = 1;
				break;
			}
		}
		probe_out("RESULT E5 mode=%s model=%s change=%s\n",
			  e5_mode_name(mode), c->drm_userq ? "drm-userq" : "kcd",
			  o->change);
		probe_out("  old=%u new=%u fault=%u none=%u submit_err=%u\n",
			  saw_old, saw_new, saw_fault, saw_none, submit_err);
		if (mode == 0 && saw_new) {
			probe_out("  e5: STALE-STATE-NOT-ESTABLISHED: none saw new\n");
			dirty = 1;
		}
		if (dirty)
			break;
	}
	return dirty ? -EIO : 0;
}

static void e5_print_plan(const struct probe_opts *o)
{
	probe_out("== e5-flush-scope (E5: invalidation scope and synchronism) ==\n");
	probe_out("  model=%s change=%s iterations=%u other-vmid=%u\n",
		  o->model, o->change, o->iterations, o->other_vmid);
	probe_out("  flush control: %s (needs loonggpu_e5_probe=1)\n",
		  o->flush_control);
	probe_out("  setup per model: GTT BOs ring(32K)/old/new(16K); map old at\n");
	probe_out("    shared VA, ring at ring VA; queue created once (KCD active\n");
	probe_out("    queue, or DRM userq with its 64-byte index block).\n");
	probe_out("  KCD order is load-bearing: ACQUIRE_VM runs before any VA\n");
	probe_out("    mapping (make_compute rejects a non-empty VM with EINVAL).\n");
	probe_out("  run as root: the debugfs control is 0644 root:root and\n");
	probe_out("    chmod 666 has no effect on debugfs; a user preflight exits 2.\n");
	probe_out("  prerequisite: vm_update_mode=2 (CPU updater).  The LG200\n");
	probe_out("    default (-1 resolves to 0) uses the GPU updater, whose PT\n");
	probe_out("    job runs loonggpu_vm_flush() (loonggpu_ib.c:223 -> loonggpu_vm.c:1450):\n");
	probe_out("    that implicit invalidation precedes the PTE write, so no\n");
	probe_out("    stale state exists and none mode sees new.  The CPU updater\n");
	probe_out("    writes PTEs synchronously in the ioctl and submits no PT job.\n");
	probe_out("    CPU-written PTE visibility is E7's question; E5 results are\n");
	probe_out("    interpreted for this updater mode only.\n");
	probe_out("  setup: after ring/old maps, FLUSH_ALL every vmid before the\n");
	probe_out("    queue exists; a setup fault (first rptr touch, 0x104040\n");
	probe_out("    class) invalidates the run instead of being measured.\n");
	probe_out("  each iteration: FLUSH_ALL, prime a WB32 while old is mapped\n");
	probe_out("    (old receives it; the TLB caches the old translation), then\n");
	probe_out("    unmap old / change mapping (remap: map new; hole: leave it\n");
	probe_out("    unmapped), issue the mode, submit one WB32, classify\n");
	probe_out("    old/new/fault (fault_total delta) or none.\n");
	probe_out("  four modes per model: none / own / other / all\n");
	probe_out("    none: no invalidation (stale walk is the measurement)\n");
	probe_out("    own:  KCD vmid 0; DRM userq its reserved vmid\n");
	probe_out("    other: vmid %u (negative control)\n", o->other_vmid);
	probe_out("    all: FLUSH_ALL\n");
	probe_out("  after every submit: control = remap old, flush all, WB32 ctrl;\n");
	probe_out("    it must land in old, else the apparatus is dirty and the\n");
	probe_out("    model stops.  With the CPU updater the remap is synchronous,\n");
	probe_out("    so the control is deterministic; the first real run's dirty\n");
	probe_out("    control was the GPU updater's async PT job racing it.\n");
	probe_out("  judgement: own/all -> new expected; none/other -> old expected\n");
	probe_out("    (stale).  none seeing new means the stale state was not built\n");
	probe_out("    -> the run is INVALID, not an E5 result.  A fault on a hole\n");
	probe_out("    means the walk reached a present-to-nothing change; the\n");
	probe_out("    fault counters and cpipe_soft_recovery* are recorded.\n");
	probe_out("  failure shapes (all recorded, never retried blind):\n");
	probe_out("    setup/ring faults: 0x104040 is ring_va+0x4000, the KCD read\n");
	probe_out("      pointer after make_compute cleared the PD; flush-and-retry\n");
	probe_out("      handles it (good evidence for fault handling) but a setup\n");
	probe_out("      fault invalidates the run because counters are not clean.\n");
	probe_out("    fault: fault_total/fault_kcd_side rises; NEW-2 soft recovery\n");
	probe_out("      counters (cpipe_soft_recovery*) say whether it self-healed;\n");
	probe_out("      stop the mode after the control check, note quarantine risk.\n");
	probe_out("    hang: no old/new value and rptr not advancing within timeout;\n");
	probe_out("      stop the model, leave cleanup to process teardown, watchdog.\n");
	probe_out("    indeterminate: value in both/neither BO without a fault\n");
	probe_out("      delta, control failed, or flush-control write failed -> the\n");
	probe_out("      mode is UNRESOLVED and must not be counted as a result.\n");
	probe_out("    device gone / observability unreadable: stop the campaign.\n");
	probe_out("  preconditions: e5_probe=1, debugfs control present, one probe\n");
	probe_out("    instance, isolated device, cases/E5.md authorization.\n");
}

/*
 * The CPU updater is what makes stale state constructible: it writes PTEs
 * synchronously in the mapping ioctl and submits no page-table job, so the
 * only invalidation in the window is the one the mode under test issues.  The
 * default GPU updater is not usable here: every PT job calls
 * loonggpu_vm_flush() (ib.c:223) and that emits an invalidation before the
 * job's PTE write (vm.c:1320 -> vm.c:1450), which is the implicit flush the
 * first real run measured instead of the mode.
 */
static int e5_require_cpu_updater(void)
{
	const char *path = "/sys/module/loonggpu/parameters/vm_update_mode";
	FILE *f;
	int v = -1;

	f = fopen(path, "r");
	if (!f) {
		probe_out("  e5: cannot read %s; E5 needs vm_update_mode=2\n", path);
		return -ENOENT;
	}
	if (fscanf(f, "%d", &v) != 1)
		v = -1;
	fclose(f);
	if (v == 2)
		return 0;

	probe_out("  e5: vm_update_mode=%d, E5 needs an explicit 2 (CPU updater)\n",
		  v);
	probe_out("    default -1 resolves to the GPU updater on LG200, whose PT\n");
	probe_out("    job emits an invalidation before writing the PTE; that is\n");
	probe_out("    the implicit flush that makes none mode indistinguishable.\n");
	probe_out("    load the module with loonggpu.vm_update_mode=2 (or write the\n");
	probe_out("    value at modprobe time; the sysfs parameter is read-only).\n");
	return -EPERM;
}

static int cmd_e5_flush_scope(const struct probe_opts *o)
{
	int models = 0, r;

	e5_print_plan(o);
	if (o->dry_run) {
		probe_out("  dry-run: no device is opened and no ioctl is executed\n");
		return 0;
	}

	if (access(o->flush_control, W_OK)) {
		if (geteuid() != 0)
			probe_out("  e5: %s is root-only; run the whole command as root\n",
				  o->flush_control);
		else
			probe_out("  e5: flush control %s not writable (knob off?)\n",
				  o->flush_control);
		return 2;
	}
	if (e5_require_cpu_updater())
		return 2;
	if (!strcmp(o->model, "kcd") || !strcmp(o->model, "both"))
		models |= E5_MODEL_KCD;
	if (!strcmp(o->model, "drm-userq") || !strcmp(o->model, "both"))
		models |= E5_MODEL_DRM_USERQ;

	if ((models & E5_MODEL_KCD)) {
		struct e5_ctx c;

		probe_out("  e5: model kcd (PASID-keyed, vmid 0)\n");
		r = e5_setup(&c, o, false);
		if (r) {
			probe_out("  e5: kcd setup FAILED: %s (%d)\n", errname(r), r);
			if (c.lg.dev)
				e5_teardown(&c);
		} else {
			r = e5_run_model(&c);
			e5_teardown(&c);
		}
		if (r)
			return 1;
	}
	if ((models & E5_MODEL_DRM_USERQ)) {
		struct e5_ctx c;

		probe_out("  e5: model drm-userq (VMID-keyed, reserved vmid)\n");
		r = e5_setup(&c, o, true);
		if (r) {
			probe_out("  e5: drm-userq setup FAILED: %s (%d)\n",
				  errname(r), r);
			if (c.lg.dev)
				e5_teardown(&c);
		} else {
			r = e5_run_model(&c);
			e5_teardown(&c);
		}
		if (r)
			return 1;
	}
	probe_out("RESULT E5-flush-scope done; fault/dirty -> quarantine ledger\n");
	return 0;
}

/* ---------------------------------------------------------------- main --- */

static void usage(void)
{
	fprintf(stderr,
		"usage: lgprobe [options] <command> [command-arg]\n"
		"commands:\n"
		"  info         read device/GPU/heap/sensor/firmware information\n"
		"  bo           allocate VRAM and GTT BOs and verify a CPU canary\n"
		"  cs           submit one WB32 IB on the GFX ring, wait 2 s for its fence\n"
		"  fault [hole|unmap]  submit the same IB against an unmapped GPU address\n"
		"  fence-probe  submit, then time the fence signal against the write landing\n"
		"  alias-write  two fds map the same VA; which BO receives a WB32 write\n"
		"  guard <mid|end|guard|nop|empty>  IB at a page end, next page unmapped (E11)\n"
		"  e3-a         create COMPUTE queues until CREATE fails (E3-a)\n"
		"  e3-b         e3-a in a second process while the first holds its queues (E3-b)\n"
		"  e2c          create SDMA queues until CREATE fails; compare with engines x 8 (E2c)\n"
		"  e3-alloc     ALLOC+MAP+VA echo+BO readback+UNMAP+FREE (no queue)\n"
		"  e3-active    create N active COMPUTE queues, submit a WB32 canary, poll it\n"
		"  e3-cross     two PASIDs with the same queue ids, interleaved canaries\n"
		"  e3-gate      create a queue, sleep, then submit once (NEW-5 admission gate)\n"
		"  h14-inactive queue_percentage=0 and a non-execution verdict (H14 safe)\n"
		"  e4b-wptr     ring wptr range semantics: size / size+4 / 2^32-4\n"
		"  e9-events    high-frequency signal/wait barrier test\n"
		"  e10-writeback long IB: fence vs final write, then VA reuse\n"
		"  e7-visibility unique CPU-written canaries: ok/stale/missing\n"
		"  e3-fault     active queue writes WB32 to an unmapped VA (KCD-side fault)\n"
		"  e3-teardown-timeout  queue, sleep/fault, DESTROY_QUEUE twice (-ETIME path)\n"
		"  e5-flush-scope [--model kcd|drm-userq|both] [--change remap|hole]\n"
		"                four invalidation modes, old/new mapping after a change\n"
		"options:\n"
		"  --flush-control PATH debugfs loonggpu_e5_flush node (E5 apparatus)\n"
		"  --iterations N       E5 submissions per mode (default 3, max 16)\n"
		"  --other-vmid N       vmid the OTHER flush mode invalidates (default 3)\n"
		"  --device PATH        DRM render node (default " DEFAULT_DEVICE ")\n"
		"  --kcd PATH           KCD character device (default " DEFAULT_KCD ")\n"
		"  --gpu-id N           KCD gpu id (default: the first node KCD reports)\n"
		"  --max-queues N       cap on CREATE attempts (default %u)\n"
		"  --per-engine N       H16 SDMA queues per engine assumption (default 8)\n"
		"  --queues N           active queues per process for e3-active/e3-cross (default 1)\n"
		"  --timeout-ms N       canary/read-pointer poll timeout per queue (default 2000)\n"
		"  --timeout-s N        watchdog seconds for the queue commands (default 120)\n"
		"  --wait-ms N          e3-gate/e3-teardown-timeout sleep (default 3000)\n"
		"  --queue-type N       MQD queue_type for e3-active/e3-gate (default 0=COMPUTE)\n"
		"  --inactive           create queue_percentage=0 (H14 safe variant; e3-active/e3-gate/h14-inactive)\n"
		"  --domain gtt|vram    e3-active/e3-gate BO placement (default gtt)\n"
		"  --samples N          e7-visibility rounds (default 120)\n"
		"  --values unique|fixed e7-visibility value mode (default unique)\n"
		"  --packets N          E10 WB32 packets in the long IB (default 256, max 256)\n"
		"  --events N           E9 signal/wait iterations (default 2000)\n"
		"  --results DIR        result directory (default: results/ next to lgprobe)\n"
		"  --observability PATH loonggpu_observability file\n"
		"  --dry-run            print the plan; opens no device, runs no ioctl\n"
		"  -h, --help           this text\n",
		KCD_MAX_PROBE_QUEUES);
}

int main(int argc, char **argv)
{
	struct probe_opts o = {
		.device = DEFAULT_DEVICE,
		.kcd = DEFAULT_KCD,
		.results = NULL,
		.observability = NULL,
		.gpu_id = -1,
		.max_queues = KCD_MAX_PROBE_QUEUES,
		.per_engine = 8,
		.queues = LIVE_DEFAULT_QUEUES,
		.timeout_ms = LIVE_DEFAULT_TIMEOUT_MS,
		.timeout_s = LIVE_DEFAULT_TIMEOUT_S,
		.wait_ms = 3000,
		.queue_type = KCD_IOC_QUEUE_TYPE_COMPUTE,
		.inactive = false,
		.packets = 256,
		.events = 2000,
		.visibility_iterations = 120,
		.fixed_values = false,
		.model = "both",
		.change = "remap",
		.flush_control = DEFAULT_E5_FLUSH,
		.iterations = E5_DEFAULT_ITER,
		.other_vmid = E5_DEFAULT_OTHER_VMID,
		.dry_run = false,
	};
	const char *cmd = NULL, *mode = NULL;
	bool help = false;
	int i;

	/*
	 * Options may appear before or after the command: "lgprobe e3-a
	 * --dry-run" and "lgprobe --device ... info" both work.  The first
	 * non-option is the command, the second (guard/fault only) its mode.
	 */
	for (i = 1; i < argc; i++) {
		const char *a = argv[i];

		if (!strcmp(a, "--device")) {
			if (++i >= argc) { usage(); return 2; }
			o.device = argv[i];
		} else if (!strcmp(a, "--kcd")) {
			if (++i >= argc) { usage(); return 2; }
			o.kcd = argv[i];
		} else if (!strcmp(a, "--results")) {
			if (++i >= argc) { usage(); return 2; }
			o.results = argv[i];
		} else if (!strcmp(a, "--observability")) {
			if (++i >= argc) { usage(); return 2; }
			o.observability = argv[i];
		} else if (!strcmp(a, "--gpu-id")) {
			if (++i >= argc || probe_parse_int(argv[i], &o.gpu_id)) {
				usage();
				return 2;
			}
		} else if (!strcmp(a, "--max-queues")) {
			if (++i >= argc || probe_parse_uint(argv[i], &o.max_queues) ||
			    !o.max_queues || o.max_queues > KCD_MAX_PROBE_QUEUES) {
				fprintf(stderr, "lgprobe: --max-queues must be 1..%u\n",
					KCD_MAX_PROBE_QUEUES);
				return 2;
			}
		} else if (!strcmp(a, "--per-engine")) {
			if (++i >= argc || probe_parse_uint(argv[i], &o.per_engine) ||
			    !o.per_engine) {
				usage();
				return 2;
			}
		} else if (!strcmp(a, "--model")) {
			if (++i >= argc ||
			    (strcmp(argv[i], "kcd") &&
			     strcmp(argv[i], "drm-userq") &&
			     strcmp(argv[i], "both"))) {
				fprintf(stderr, "lgprobe: --model kcd|drm-userq|both\n");
				return 2;
			}
			o.model = argv[i];
		} else if (!strcmp(a, "--change")) {
			if (++i >= argc ||
			    (strcmp(argv[i], "remap") && strcmp(argv[i], "hole"))) {
				fprintf(stderr, "lgprobe: --change remap|hole\n");
				return 2;
			}
			o.change = argv[i];
		} else if (!strcmp(a, "--flush-control")) {
			if (++i >= argc) {
				usage();
				return 2;
			}
			o.flush_control = argv[i];
		} else if (!strcmp(a, "--iterations")) {
			if (++i >= argc || probe_parse_uint(argv[i], &o.iterations) ||
			    !o.iterations || o.iterations > 10000) {
				fprintf(stderr, "lgprobe: --iterations must be 1..10000\n");
				return 2;
			}
			o.visibility_iterations = o.iterations;
		} else if (!strcmp(a, "--other-vmid")) {
			if (++i >= argc || probe_parse_uint(argv[i], &o.other_vmid) ||
			    o.other_vmid >= 8) {
				fprintf(stderr, "lgprobe: --other-vmid must be 0..7\n");
				return 2;
			}
		} else if (!strcmp(a, "--queues")) {
			if (++i >= argc || probe_parse_uint(argv[i], &o.queues) ||
			    !o.queues || o.queues > LIVE_MAX_QUEUES) {
				fprintf(stderr, "lgprobe: --queues must be 1..%u\n",
					LIVE_MAX_QUEUES);
				return 2;
			}
		} else if (!strcmp(a, "--timeout-ms")) {
			if (++i >= argc || probe_parse_uint(argv[i], &o.timeout_ms) ||
			    !o.timeout_ms) {
				usage();
				return 2;
			}
		} else if (!strcmp(a, "--timeout-s")) {
			if (++i >= argc || probe_parse_uint(argv[i], &o.timeout_s) ||
			    !o.timeout_s) {
				usage();
				return 2;
			}
		} else if (!strcmp(a, "--wait-ms")) {
			if (++i >= argc || probe_parse_uint(argv[i], &o.wait_ms) ||
			    !o.wait_ms || o.wait_ms > 600000) {
				fprintf(stderr, "lgprobe: --wait-ms must be 1..600000\n");
				return 2;
			}
		} else if (!strcmp(a, "--values")) {
			if (++i >= argc) {
				fprintf(stderr, "lgprobe: --values unique|fixed\n");
				return 2;
			}
			if (!strcmp(argv[i], "fixed"))
				o.fixed_values = true;
			else if (!strcmp(argv[i], "unique"))
				o.fixed_values = false;
			else {
				fprintf(stderr, "lgprobe: --values unique|fixed\n");
				return 2;
			}
		} else if (!strcmp(a, "--samples")) {
			if (++i >= argc ||
			    probe_parse_uint(argv[i], &o.visibility_iterations) ||
			    !o.visibility_iterations || o.visibility_iterations > 10000) {
				fprintf(stderr, "lgprobe: --samples must be 1..10000\n");
				return 2;
			}
		} else if (!strcmp(a, "--domain")) {
			if (++i >= argc) {
				fprintf(stderr, "lgprobe: --domain gtt|vram\n");
				return 2;
			}
			if (!strcmp(argv[i], "vram"))
				o.vram = true;
			else if (!strcmp(argv[i], "gtt"))
				o.vram = false;
			else {
				fprintf(stderr, "lgprobe: --domain gtt|vram\n");
				return 2;
			}
		} else if (!strcmp(a, "--inactive")) {
			o.inactive = true;
		} else if (!strcmp(a, "--packets")) {
			if (++i >= argc || probe_parse_uint(argv[i], &o.packets) ||
			    !o.packets || o.packets > 256) {
				fprintf(stderr, "lgprobe: --packets must be 1..256\n");
				return 2;
			}
		} else if (!strcmp(a, "--events")) {
			if (++i >= argc || probe_parse_uint(argv[i], &o.events) ||
			    !o.events || o.events > 100000) {
				fprintf(stderr, "lgprobe: --events must be 1..100000\n");
				return 2;
			}
		} else if (!strcmp(a, "--queue-type")) {
			if (++i >= argc ||
			    probe_parse_uint(argv[i], &o.queue_type)) {
				fprintf(stderr, "lgprobe: --queue-type N\n");
				return 2;
			}
		} else if (!strcmp(a, "--dry-run")) {
			o.dry_run = true;
		} else if (!strcmp(a, "-h") || !strcmp(a, "--help")) {
			help = true;
		} else if (a[0] == '-') {
			fprintf(stderr, "lgprobe: unknown option %s\n", a);
			usage();
			return 2;
		} else if (!cmd) {
			cmd = a;
		} else if (!mode) {
			mode = a;
		} else {
			fprintf(stderr, "lgprobe: unexpected argument %s\n", a);
			usage();
			return 2;
		}
	}

	/* A closed pipe (harness, or a child that already exited) reports EPIPE
	 * instead of killing the probe with SIGPIPE. */
	signal(SIGPIPE, SIG_IGN);

	if (help) {
		usage();
		return 0;
	}
	if (!cmd) {
		usage();
		return 2;
	}

	if (!strcmp(cmd, "info"))
		return cmd_info(o.device);
	if (!strcmp(cmd, "bo"))
		return cmd_bo(o.device);
	if (!strcmp(cmd, "cs"))
		return cmd_cs(o.device);
	if (!strcmp(cmd, "fence-probe"))
		return cmd_fence_probe(o.device);
	if (!strcmp(cmd, "alias-write"))
		return cmd_alias_write(o.device);
	if (!strcmp(cmd, "guard")) {
		if (o.dry_run) {
			probe_plan_guard(mode ? mode : "guard");
			return 0;
		}
		return cmd_guard(o.device, mode ? mode : "guard");
	}
	if (!strcmp(cmd, "fault")) {
		mode = mode ? mode : "hole";
		if (strcmp(mode, "hole") && strcmp(mode, "unmap")) {
			usage();
			return 2;
		}
		return cmd_fault(o.device, mode);
	}
	if (!strcmp(cmd, "e3-a"))
		return cmd_e3a(&o);
	if (!strcmp(cmd, "e3-b"))
		return cmd_e3b(&o);
	if (!strcmp(cmd, "e2c"))
		return cmd_e2c(&o);
	if (!strcmp(cmd, "e3-alloc"))
		return cmd_e3_alloc(&o);
	if (!strcmp(cmd, "e3-active"))
		return cmd_e3_active(&o);
	if (!strcmp(cmd, "e3-gate"))
		return cmd_e3_gate(&o);
	if (!strcmp(cmd, "e3-fault"))
		return cmd_e3_fault(&o);
	if (!strcmp(cmd, "h14-inactive"))
		return cmd_h14_inactive(&o);
	if (!strcmp(cmd, "e4b-wptr"))
		return cmd_e4b_wptr(&o);
	if (!strcmp(cmd, "e9-events"))
		return cmd_e9_events(&o);
	if (!strcmp(cmd, "e10-writeback"))
		return cmd_e10_writeback(&o);
	if (!strcmp(cmd, "e7-visibility"))
		return cmd_e7_visibility(&o);
	if (!strcmp(cmd, "e3-teardown-timeout"))
		return cmd_e3_teardown_timeout(&o);
	if (!strcmp(cmd, "e3-cross"))
		return cmd_e3_cross(&o);
	if (!strcmp(cmd, "e5-flush-scope"))
		return cmd_e5_flush_scope(&o);

	usage();
	return 2;
}

