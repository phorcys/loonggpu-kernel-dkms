// SPDX-License-Identifier: MIT
/*
 * LoongGPU PRIME end-to-end test.
 *
 * Proves that a dma-buf exported by one DRM file can be imported by a second
 * file, bound into that file's VM, executed as an indirect buffer, and written
 * by the GPU - i.e. the imported BO is not just referenceable but usable.
 *
 * Flow:
 *   fd A: GEM_CREATE (TT) + GEM_MMAP, write an SCMD32 program
 *   fd A: PRIME export  ->  dma-buf fd
 *   fd B: PRIME import  ->  GEM handle
 *   fd B: VM_CREATE (reads the bring-up VA contract: va_gpu_base / va_size)
 *   fd B: VM_BIND imported BO at client VA 0 (READ|WRITE|EXEC)
 *   fd B: QUEUE_CREATE + EXEC of the IB at that VA
 *   IB content: WB32 <va_gpu_base + page> 0xDEADBEEF ; DBAR ; INTR
 *   fd B: wait on the out syncobj (absolute CLOCK_MONOTONIC deadline)
 *   fd A: read the writeback slot through the original mmap
 *
 * The WB32 address must be the *GPU* address of the client VA: the VMID0
 * identity window maps client VA v at GPU address va_gpu_base + v, which is
 * what VM_CREATE reports.  A driver without that contract cannot make an
 * imported buffer useful to a command stream, so its absence is a hard FAIL.
 *
 * Build (against the tree's UAPI header):
 *   gcc -O2 -Wall -Wextra -Iinclude/uapi -I/usr/include/libdrm \
 *       tools/loonggpu-prime.c -o /tmp/loonggpu-prime $(pkg-config --libs libdrm)
 * Run:
 *   /tmp/loonggpu-prime [/dev/dri/renderD128]
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include <xf86drm.h>

#include <drm/loonggpu_drm.h>

#define WAIT_MS 5000
#define WB_VALUE 0xdeadbeefu

/* SCMD32: 8-bit opcode, 24-bit config (gpu/loonggpu_scmd.h). */
#define SCMD32(op, cfg) (((uint32_t)(op) & 0xffu) | (((uint32_t)(cfg) & 0xffffffu) << 8))
#define SCMD32_NOP 0x00u
#define SCMD32_WB32 0x10u
#define SCMD32_INTR 0x14u
#define SCMD32_DBAR 0x16u

static void die(const char *what)
{
	fprintf(stderr, "FAIL: %s: %s\n", what, strerror(errno));
	exit(1);
}

static void step(const char *what)
{
	printf("  ok: %s\n", what);
}

/* This kernel's drm_syncobj_wait.timeout_nsec is an absolute CLOCK_MONOTONIC
 * timestamp (see include/uapi/drm/drm.h), not a relative timeout. */
static int syncobj_wait_ms(int fd, uint32_t handle, int64_t ms)
{
	struct drm_syncobj_wait w;
	uint64_t h = handle;
	struct timespec now;

	memset(&w, 0, sizeof(w));
	clock_gettime(CLOCK_MONOTONIC, &now);
	w.handles = (uint64_t)(uintptr_t)&h;
	w.count_handles = 1;
	w.timeout_nsec = (int64_t)now.tv_sec * 1000000000ll + now.tv_nsec +
			 ms * 1000000ll;
	return ioctl(fd, DRM_IOCTL_SYNCOBJ_WAIT, &w);
}

static uint64_t dev_param(int fd, uint64_t param)
{
	struct drm_loonggpu_device_query q;

	memset(&q, 0, sizeof(q));
	q.param = param;
	if (ioctl(fd, DRM_IOCTL_LOONGGPU_DEVICE_QUERY, &q))
		die("DEVICE_QUERY");
	return q.value;
}

static unsigned long irq_count(void)
{
	FILE *f = fopen("/proc/interrupts", "r");
	char line[512];
	unsigned long count = 0;

	if (!f)
		return 0;
	while (fgets(line, sizeof(line), f)) {
		if (strstr(line, "loonggpu")) {
			/* "<irq>: <cpu0> <cpu1> ..." */
			char *p = strchr(line, ':');
			if (p)
				count = strtoul(p + 1, NULL, 10);
			break;
		}
	}
	fclose(f);
	return count;
}

int main(int argc, char **argv)
{
	const char *node = argc > 1 ? argv[1] : "/dev/dri/renderD128";
	struct drm_loonggpu_gem_create gc1;
	struct drm_loonggpu_gem_mmap gm;
	struct drm_loonggpu_vm_create vc;
	struct drm_loonggpu_vm_bind vb;
	struct drm_loonggpu_vm_bind_op op;
	struct drm_loonggpu_queue_create qc;
	struct drm_loonggpu_queue_destroy qd;
	struct drm_loonggpu_exec ex;
	struct drm_loonggpu_exec_ib ib;
	uint64_t page, va_gpu_base, va_size, va = 0;
	uint32_t out_sync = 0, imported = 0;
	int dfd = -1;
	uint32_t *program;
	uint32_t *wb;
	unsigned long irq0, irq1;
	int fda, fdb = -1;
	int ret;

	fda = open(node, O_RDWR | O_CLOEXEC);
	if (fda < 0)
		die(node);

	page = dev_param(fda, DRM_LOONGGPU_PARAM_GPU_PAGE_SIZE);
	if (!page) {
		fprintf(stderr, "FAIL: gpu page size is zero\n");
		return 1;
	}
	if (!(dev_param(fda, DRM_LOONGGPU_PARAM_FEATURES) &
	      DRM_LOONGGPU_FEATURE_VM_BIND)) {
		fprintf(stderr, "FAIL: VM_BIND not advertised\n");
		return 1;
	}
	step("device query (page size, VM_BIND)");

	/* Two pages: the IB in the first, the writeback slot in the second. */
	memset(&gc1, 0, sizeof(gc1));
	gc1.size = 2 * page;
	gc1.alignment = page;
	if (ioctl(fda, DRM_IOCTL_LOONGGPU_GEM_CREATE, &gc1))
		die("GEM_CREATE");
	memset(&gm, 0, sizeof(gm));
	gm.handle = gc1.handle;
	if (ioctl(fda, DRM_IOCTL_LOONGGPU_GEM_MMAP, &gm))
		die("GEM_MMAP");
	program = mmap(NULL, 2 * page, PROT_READ | PROT_WRITE, MAP_SHARED, fda,
		       gm.offset);
	if (program == MAP_FAILED)
		die("mmap");
	wb = (uint32_t *)((char *)program + page);
	*wb = 0;
	step("exporter: gem create + mmap");

	ret = drmPrimeHandleToFD(fda, gc1.handle, DRM_CLOEXEC, &dfd);
	if (ret) {
		fprintf(stderr, "FAIL: PRIME export: %d (%s)\n", ret,
			strerror(errno));
		return 1;
	}
	step("PRIME export");

	fdb = open(node, O_RDWR | O_CLOEXEC);
	if (fdb < 0)
		die("open second fd");
	if (drmPrimeFDToHandle(fdb, dfd, &imported)) {
		fprintf(stderr, "FAIL: PRIME import: %s\n", strerror(errno));
		return 1;
	}
	step("PRIME import on a second DRM file");

	/*
	 * The imported handle lives in the second file's GEM namespace; the
	 * kernel must accept it as a VM_BIND source (ttm_bo_type_sg BO).
	 */
	memset(&vc, 0, sizeof(vc));
	if (ioctl(fdb, DRM_IOCTL_LOONGGPU_VM_CREATE, &vc))
		die("VM_CREATE");
	va_gpu_base = vc.va_gpu_base;
	va_size = vc.va_size;
	if (!va_size || !va_gpu_base) {
		fprintf(stderr,
			"FAIL: kernel does not expose the identity VA contract (base 0x%llx size 0x%llx)\n",
			(unsigned long long)va_gpu_base,
			(unsigned long long)va_size);
		return 1;
	}
	if (va_size < 2 * page) {
		fprintf(stderr, "FAIL: VM window 0x%llx < 2 pages\n",
			(unsigned long long)va_size);
		return 1;
	}
	printf("  vm: client VA [0, 0x%llx) -> GPU 0x%llx\n",
	       (unsigned long long)va_size, (unsigned long long)va_gpu_base);
	step("vm create with identity VA contract");

	/* Build the IB now that the GPU address of the writeback slot is known. */
	memset(program, 0, 2 * page);
	program[0] = SCMD32(SCMD32_WB32, 0);
	program[1] = (uint32_t)(va_gpu_base + page);
	program[2] = (uint32_t)((va_gpu_base + page) >> 32);
	program[3] = WB_VALUE;
	program[4] = SCMD32(SCMD32_DBAR, 0);
	program[5] = SCMD32(SCMD32_INTR, 0);
	program[6] = SCMD32(SCMD32_NOP, 0);
	program[7] = SCMD32(SCMD32_NOP, 0);
	__sync_synchronize();

	memset(&op, 0, sizeof(op));
	op.op = DRM_LOONGGPU_VM_BIND_OP_MAP;
	op.flags = DRM_LOONGGPU_VM_BIND_READ | DRM_LOONGGPU_VM_BIND_WRITE |
		   DRM_LOONGGPU_VM_BIND_EXEC;
	op.bo_handle = imported;
	op.addr = va;
	op.range = 2 * page;
	memset(&vb, 0, sizeof(vb));
	vb.vm_id = vc.vm_id;
	vb.ops = (uint64_t)(uintptr_t)&op;
	vb.op_count = 1;
	if (ioctl(fdb, DRM_IOCTL_LOONGGPU_VM_BIND, &vb)) {
		fprintf(stderr, "FAIL: VM_BIND imported BO: %s\n",
			strerror(errno));
		return 1;
	}
	step("vm bind imported BO");

	if (drmSyncobjCreate(fdb, 0, &out_sync))
		die("syncobj create");

	memset(&qc, 0, sizeof(qc));
	qc.vm_id = vc.vm_id;
	qc.type = DRM_LOONGGPU_QUEUE_COMPUTE;
	if (ioctl(fdb, DRM_IOCTL_LOONGGPU_QUEUE_CREATE, &qc))
		die("QUEUE_CREATE");
	step("queue create");

	irq0 = irq_count();
	memset(&ib, 0, sizeof(ib));
	ib.addr = va;
	ib.size_dw = 8;
	memset(&ex, 0, sizeof(ex));
	ex.queue_id = qc.queue_id;
	ex.ibs = (uint64_t)(uintptr_t)&ib;
	ex.ib_count = 1;
	ex.out_syncobjs = (uint64_t)(uintptr_t)&out_sync;
	ex.out_syncobj_count = 1;
	if (ioctl(fdb, DRM_IOCTL_LOONGGPU_EXEC, &ex)) {
		fprintf(stderr, "FAIL: EXEC from imported BO: %s\n",
			strerror(errno));
		return 1;
	}
	step("exec submitted (IB lives in the imported BO)");

	if (syncobj_wait_ms(fdb, out_sync, WAIT_MS) < 0) {
		fprintf(stderr, "FAIL: exec fence not signaled: %s\n",
			strerror(errno));
		return 1;
	}
	irq1 = irq_count();
	step("exec fence signaled");
	printf("  irq: %lu -> %lu\n", irq0, irq1);

	/* The GPU wrote into the imported pages; observe it via the exporter. */
	__sync_synchronize();
	if (*wb != WB_VALUE) {
		fprintf(stderr,
			"FAIL: writeback through the imported BO is 0x%08x, expected 0x%08x\n",
			*wb, WB_VALUE);
		return 1;
	}
	step("GPU wrote 0xdeadbeef into the imported BO (read via exporter mmap)");

	/* Bound, executed, written: the imported buffer is usable end to end. */
	memset(&qd, 0, sizeof(qd));
	qd.queue_id = qc.queue_id;
	if (ioctl(fdb, DRM_IOCTL_LOONGGPU_QUEUE_DESTROY, &qd))
		die("QUEUE_DESTROY");
	{
		struct drm_loonggpu_vm_destroy vd = { .vm_id = vc.vm_id };
		struct drm_gem_close close_fdb = { .handle = imported };
		struct drm_gem_close close_fda = { .handle = gc1.handle };

		if (ioctl(fdb, DRM_IOCTL_LOONGGPU_VM_DESTROY, &vd))
			die("VM_DESTROY");
		if (ioctl(fdb, DRM_IOCTL_GEM_CLOSE, &close_fdb))
			die("GEM_CLOSE imported");
		if (ioctl(fda, DRM_IOCTL_GEM_CLOSE, &close_fda))
			die("GEM_CLOSE exporter");
	}
	drmSyncobjDestroy(fdb, out_sync);
	munmap(program, 2 * page);
	if (dfd >= 0)
		close(dfd);
	close(fdb);
	close(fda);
	step("cleanup");

	printf("PASS: imported BO is usable end to end (bind + exec + GPU writeback)\n");
	return 0;
}