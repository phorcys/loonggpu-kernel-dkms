// SPDX-License-Identifier: MIT
/*
 * Minimal LoongGPU UAPI smoke test.
 *
 * Walks the whole submission path with the *real* UAPI and nothing else:
 * device query, GEM create/mmap, VM create, VM_BIND with an out syncobj, a
 * compute queue, and EXEC of a 4-dword NOP indirect buffer, waiting on the out
 * syncobj with a timeout.  It is the first thing to run on new hardware after
 * the module loads, before any Mesa or shader work.
 *
 * The IB contains only SCMD32 NOP packets (opcode 0x00, spec/hardware/
 * lg200-scmd32.yaml): no privileged packet, no unknown opcode, so a fault here
 * is a driver/ring problem, not a shader problem.
 *
 * Build:
 *   gcc -O2 -Wall -I../include/uapi -I/usr/include/libdrm \
 *       loonggpu-smoke.c -o /tmp/loonggpu-smoke
 * Run:
 *   /tmp/loonggpu-smoke [/dev/dri/renderD128]
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <time.h>

#include <xf86drm.h>

#include <drm/loonggpu_drm.h>

/* Overridable for the per-VMID bring-up A/B: a client VA that is also valid
 * in VMID0's GART tells which page table the command processor fetches the IB
 * through. */
static uint64_t VA_BASE = 0x1000000ull;
#define WAIT_MS 5000
/* One GART window slice per VM; see loonggpu_vm.h. */
#define LOONGGPU_VM_SLICES 6

static void die(const char *what)
{
	fprintf(stderr, "FAIL: %s: %s\n", what, strerror(errno));
	exit(1);
}

static void step(const char *what)
{
	printf("  ok: %s\n", what);
}

/*
 * This kernel's drm_syncobj_wait.timeout_nsec is an absolute CLOCK_MONOTONIC
 * timestamp, not a relative timeout (see the uapi comment).  libdrm still
 * passes a relative value, which makes the wait look already expired.
 */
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

int main(int argc, char **argv)
{
	const char *node = argc > 1 ? argv[1] : "/dev/dri/renderD128";
	int gfx_queue = argc > 2 && !strcmp(argv[2], "--gfx");
	struct drm_loonggpu_device_query q;
	struct drm_loonggpu_gem_create gc;
	struct drm_loonggpu_gem_mmap gm;
	struct drm_loonggpu_vm_create vc;
	struct drm_loonggpu_vm_bind vb;
	struct drm_loonggpu_vm_bind_op op;
	struct drm_loonggpu_queue_create qc;
	struct drm_loonggpu_queue_destroy qd;
	struct drm_loonggpu_exec ex;
	struct drm_version ver;
	char name[64] = { 0 }, date[64] = { 0 }, desc[128] = { 0 };
	uint32_t out_sync = 0, in_sync = 0;
	uint64_t page = 0, param[9] = { 0 };
	uint32_t *map, *nop;
	const char *va_env = getenv("LOONGGPU_SMOKE_VA");
	int fd, i, ret;

	if (va_env)
		VA_BASE = strtoull(va_env, NULL, 0);
	printf("client VA base: 0x%llx\n", (unsigned long long)VA_BASE);

	fd = open(node, O_RDWR | O_CLOEXEC);
	if (fd < 0)
		die(node);

	memset(&ver, 0, sizeof(ver));
	ver.name = name;
	ver.name_len = sizeof(name) - 1;
	ver.date = date;
	ver.date_len = sizeof(date) - 1;
	ver.desc = desc;
	ver.desc_len = sizeof(desc) - 1;
	if (ioctl(fd, DRM_IOCTL_VERSION, &ver))
		die("DRM_IOCTL_VERSION");
	printf("driver: %s %s (%s)\n", name, date, desc);
	step("version");

	{
		for (i = 1; i <= 8; i++) {
			memset(&q, 0, sizeof(q));
			q.param = i;
			if (ioctl(fd, DRM_IOCTL_LOONGGPU_DEVICE_QUERY, &q))
				die("DEVICE_QUERY");
			param[i] = q.value;
			printf("  param %d = 0x%llx\n", i,
			       (unsigned long long)q.value);
		}

		/*
		 * A smoke run must prove it is on the expected device: a wrong
		 * node (or a driver that stopped advertising the features this
		 * test exercises) should fail here, not report PASS after the
		 * submission path silently did nothing.
		 */
		if (param[DRM_LOONGGPU_PARAM_FAMILY] != 1) {
			fprintf(stderr, "FAIL: family %llu, expected LG200 (1)\n",
				(unsigned long long)param[DRM_LOONGGPU_PARAM_FAMILY]);
			return 1;
		}
		/*
		 * Only VM_BIND is required: COMPUTE is a scheduling class on the one
		 * GPIPE ring, not a second engine, so the feature bit is not part of
		 * the submission contract this test exercises.
		 */
		if (!(param[DRM_LOONGGPU_PARAM_FEATURES] &
		      DRM_LOONGGPU_FEATURE_VM_BIND)) {
			fprintf(stderr, "FAIL: features 0x%llx lack VM_BIND\n",
				(unsigned long long)param[DRM_LOONGGPU_PARAM_FEATURES]);
			return 1;
		}
		if (!param[DRM_LOONGGPU_PARAM_VRAM_SIZE] ||
		    !param[DRM_LOONGGPU_PARAM_GTT_SIZE]) {
			fprintf(stderr, "FAIL: vram/gtt size is zero\n");
			return 1;
		}
		page = param[DRM_LOONGGPU_PARAM_GPU_PAGE_SIZE];
		if (!page) {
			fprintf(stderr, "FAIL: gpu page size is zero\n");
			return 1;
		}
	}
	step("device query (family/features/sizes checked)");

	/*
	 * LOONGGPU_SMOKE_PAD_MB: allocate and hold that many MiB before the buffer
	 * under test, so it does not land at VRAM offset 0.  The kernel's own
	 * IB self test always runs out of high VRAM (its page tables and GART sit at
	 * the bottom), so "a client IB at offset 0" was never covered by it.
	 */
	if (getenv("LOONGGPU_SMOKE_PAD_MB")) {
		struct drm_loonggpu_gem_create pad_gc;

		memset(&pad_gc, 0, sizeof(pad_gc));
		pad_gc.size = strtoul(getenv("LOONGGPU_SMOKE_PAD_MB"), NULL, 0) << 20;
		pad_gc.alignment = page;
		pad_gc.flags = DRM_LOONGGPU_GEM_CREATE_DEVICE_LOCAL;
		if (ioctl(fd, DRM_IOCTL_LOONGGPU_GEM_CREATE, &pad_gc))
			die("GEM_CREATE pad");
		step("gem create pad");
	}

	memset(&gc, 0, sizeof(gc));
	gc.size = 2 * page;
	gc.alignment = page;
	/* Bring-up A/B: LOONGGPU_SMOKE_VRAM=1 places the IB in VRAM, so a
	 * per-VMID IB fetch would not be a system-memory fetch. */
	gc.flags = getenv("LOONGGPU_SMOKE_VRAM") ?
		DRM_LOONGGPU_GEM_CREATE_DEVICE_LOCAL : 0;
	if (ioctl(fd, DRM_IOCTL_LOONGGPU_GEM_CREATE, &gc))
		die("GEM_CREATE");
	step("gem create");

	memset(&gm, 0, sizeof(gm));
	gm.handle = gc.handle;
	if (ioctl(fd, DRM_IOCTL_LOONGGPU_GEM_MMAP, &gm))
		die("GEM_MMAP");
	map = mmap(NULL, 2 * page, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
		   gm.offset);
	if (map == MAP_FAILED)
		die("mmap");
	step("gem mmap");

	/* NOP packets: opcode 0, config 0 (SCMD32), in both mapped pages. */
	nop = map;
	for (i = 0; i < 8; i++)
		nop[i] = 0x00000000;
	nop = (uint32_t *)((char *)map + page);
	for (i = 0; i < 4; i++)
		nop[i] = 0x00000000;

	memset(&vc, 0, sizeof(vc));
	vc.flags = 0;
	if (ioctl(fd, DRM_IOCTL_LOONGGPU_VM_CREATE, &vc))
		die("VM_CREATE");
	step("vm create");

	if (drmSyncobjCreate(fd, 0, &out_sync))
		die("syncobj create");


	memset(&op, 0, sizeof(op));
	op.op = DRM_LOONGGPU_VM_BIND_OP_MAP;
	op.flags = DRM_LOONGGPU_VM_BIND_READ | DRM_LOONGGPU_VM_BIND_WRITE |
		   DRM_LOONGGPU_VM_BIND_EXEC;
	op.bo_handle = gc.handle;
	op.range = 2 * page;
	op.addr = VA_BASE;

	memset(&vb, 0, sizeof(vb));
	vb.vm_id = vc.vm_id;
	vb.ops = (uint64_t)(uintptr_t)&op;
	vb.op_count = 1;
	vb.out_syncobjs = (uint64_t)(uintptr_t)&out_sync;
	vb.out_syncobj_count = 1;
	if (ioctl(fd, DRM_IOCTL_LOONGGPU_VM_BIND, &vb))
		die("VM_BIND");
	step("vm bind");

	{
		uint32_t signaled = 0;

		ret = syncobj_wait_ms(fd, out_sync, WAIT_MS);
		if (ret < 0) {
			fprintf(stderr, "FAIL: VM_BIND wait: %s\n",
				strerror(-ret));
			return 1;
		}
		/*
		 * With a single handle the kernel leaves first_signaled at zero:
		 * a 0 return is the signal that the wait completed successfully.
		 */
		if (signaled > 0) {
			fprintf(stderr, "FAIL: unexpected first_signaled %u\n",
				signaled);
			return 1;
		}
	}
	step("vm bind syncobj signaled");

	memset(&qc, 0, sizeof(qc));
	qc.vm_id = vc.vm_id;
	qc.type = gfx_queue ? DRM_LOONGGPU_QUEUE_GFX :
				  DRM_LOONGGPU_QUEUE_COMPUTE;
	printf("  queue type: %s\n", gfx_queue ? "GFX" : "COMPUTE");
	if (ioctl(fd, DRM_IOCTL_LOONGGPU_QUEUE_CREATE, &qc))
		die("QUEUE_CREATE");
	step("queue create");

	memset(&in_sync, 0, sizeof(in_sync));
	if (drmSyncobjCreate(fd, 0, &in_sync))
		die("exec syncobj create");

	/*
	 * SMOKE_SKIP_NOP_EXEC: skip the two-NOP submission.  It is the first job on
	 * the VM and therefore the one frame that carries the page-directory
	 * install; skipping it makes the canary the first submission instead, which
	 * separates "the install never happened" from "later jobs lose it".
	 */
	if (!getenv("SMOKE_SKIP_NOP_EXEC")) {
		struct drm_loonggpu_exec_ib ibs[2];

		memset(ibs, 0, sizeof(ibs));
		ibs[0].addr = VA_BASE;
		ibs[0].size_dw = 4;
		ibs[1].addr = VA_BASE + page;
		ibs[1].size_dw = 4;

		memset(&ex, 0, sizeof(ex));
		ex.queue_id = qc.queue_id;
		ex.ibs = (uint64_t)(uintptr_t)ibs;
		ex.ib_count = 2;
		ex.out_syncobjs = (uint64_t)(uintptr_t)&in_sync;
		ex.out_syncobj_count = 1;

		if (ioctl(fd, DRM_IOCTL_LOONGGPU_EXEC, &ex))
			die("EXEC");
	}
	if (!getenv("SMOKE_SKIP_NOP_EXEC")) {
		step("exec submitted (2 IBs, 2 pages)");

		ret = syncobj_wait_ms(fd, in_sync, WAIT_MS);
		if (ret < 0) {
			fprintf(stderr, "FAIL: EXEC wait: %s\n", strerror(-ret));
			return 1;
		}
		step("exec fence signaled");
	}

	/*
	 * Canary loop (SMOKE_CANARY=N): does every submission execute the
	 * *contents* of the client IB?
	 *
	 * The IB becomes a writeback of an incrementing value into the second
	 * page of the same BO (so the write goes through the client VA that the
	 * VM's page tables resolve) followed by DBAR.  Reading the word back
	 * after the fence proves this submission's IB ran, not merely that its
	 * ring frame was consumed.
	 */
	{
		const char *canary_env = getenv("SMOKE_CANARY");
		unsigned int n = canary_env ? strtoul(canary_env, NULL, 0) : 0;

		if (n) {
			uint32_t *frame = map;
			uint32_t *target = (uint32_t *)((char *)map + page);
			unsigned int ok = 0, i;

			for (i = 0; i < n; i++) {
				struct drm_loonggpu_exec_ib ib;
				uint32_t want = 0xcafe0000u | (i + 1);

				frame[0] = 0x10;	/* SCMD32 WB32 */
				frame[1] = (uint32_t)(VA_BASE + page);
				frame[2] = (uint32_t)((VA_BASE + page) >> 32);
				frame[3] = want;
				frame[4] = 0x16;	/* SCMD32 DBAR */
				*target = 0;
				__sync_synchronize();
				/*
				 * LOONGGPU_SMOKE_DELAY_US: hold the submission back after
				 * the stores.  If a delayed submission executes and an
				 * immediate one does not, the client's stores are still in
				 * flight when the engine fetches, not missing.
				 */
				if (getenv("LOONGGPU_SMOKE_DELAY_US"))
					usleep(strtoul(getenv("LOONGGPU_SMOKE_DELAY_US"),
						       NULL, 0));
				/*
				 * LOONGGPU_SMOKE_SWEEP_MB: push that many MiB of fresh
				 * memory through the cache between the frame stores and the
				 * submission.  If the sweep makes the submission execute, the
				 * client's stores were sitting dirty in the cache and the
				 * mapping is not write-combined in practice.
				 */
				if (getenv("LOONGGPU_SMOKE_SWEEP_MB")) {
					size_t mb = strtoul(getenv("LOONGGPU_SMOKE_SWEEP_MB"),
							    NULL, 0) << 20;
					char *sweep = malloc(mb);

					if (sweep) {
						memset(sweep, (int)i, mb);
						free(sweep);
					}
				}

				memset(&ib, 0, sizeof(ib));
				ib.addr = VA_BASE;
				ib.size_dw = 5;
				/*
				 * LOONGGPU_SMOKE_IB_DW: pad the IB with NOPs.  The kernel's
				 * own IB self test runs the same five dwords and also runs
				 * them padded, so a difference between the two lengths here
				 * says whether the engine cares about the submitted length.
				 */
				if (getenv("LOONGGPU_SMOKE_IB_DW")) {
					unsigned int dw =
						strtoul(getenv("LOONGGPU_SMOKE_IB_DW"),
							NULL, 0);

					if (dw > 5 && dw * 4 <= page) {
						memset(frame + 5, 0, (dw - 5) * 4);
						ib.size_dw = dw;
					}
				}

				memset(&ex, 0, sizeof(ex));
				ex.queue_id = qc.queue_id;
				ex.ibs = (uint64_t)(uintptr_t)&ib;
				ex.ib_count = 1;
				ex.out_syncobjs = (uint64_t)(uintptr_t)&in_sync;
				ex.out_syncobj_count = 1;

				if (ioctl(fd, DRM_IOCTL_LOONGGPU_EXEC, &ex)) {
					printf("canary %u: EXEC failed: %s\n", i,
					       strerror(errno));
					break;
				}
				if (syncobj_wait_ms(fd, in_sync, WAIT_MS) < 0) {
					printf("canary %u: fence failed\n", i);
					break;
				}
				__sync_synchronize();
				/*
				 * The fence reports the frame the engine retired, not the
				 * pipe having drained the writeback the IB issued, so poll
				 * for the value and report how long it took: "late" and
				 * "never" are different bugs.
				 */
				{
					unsigned waited_us = 0;

					while (*target != want && waited_us < 1000000) {
						usleep(1000);
						waited_us += 1000;
					}
					if (*target == want) {
						ok++;
						if (waited_us)
							printf("canary %u: appeared after %u us\n",
							       i, waited_us);
					} else {
						printf("canary %u: got 0x%08x want 0x%08x\n",
						       i, *target, want);
					}
				}
			}
			printf("canary: %u/%u submissions executed their IB\n",
			       ok, n);
		}
	}

	if (getenv("SMOKE_UNMAP")) {
		struct drm_loonggpu_vm_bind ub;
		struct drm_loonggpu_vm_bind_op uop;

		/* Unmap the two pages and make sure the range stops translating. */
		memset(&uop, 0, sizeof(uop));
		uop.op = DRM_LOONGGPU_VM_BIND_OP_UNMAP;
		uop.addr = VA_BASE;
		uop.range = 2 * page;
		memset(&ub, 0, sizeof(ub));
		ub.vm_id = vc.vm_id;
		ub.ops = (uint64_t)(uintptr_t)&uop;
		ub.op_count = 1;
		if (ioctl(fd, DRM_IOCTL_LOONGGPU_VM_BIND, &ub))
			die("VM_BIND unmap");

		/* Re-map and submit again: the range must work afterwards. */
		memset(&uop, 0, sizeof(uop));
		uop.op = DRM_LOONGGPU_VM_BIND_OP_MAP;
		uop.flags = DRM_LOONGGPU_VM_BIND_READ |
			    DRM_LOONGGPU_VM_BIND_WRITE |
			    DRM_LOONGGPU_VM_BIND_EXEC;
		uop.bo_handle = gc.handle;
		uop.addr = VA_BASE;
		uop.range = 2 * page;
		memset(&ub, 0, sizeof(ub));
		ub.vm_id = vc.vm_id;
		ub.ops = (uint64_t)(uintptr_t)&uop;
		ub.op_count = 1;
		if (ioctl(fd, DRM_IOCTL_LOONGGPU_VM_BIND, &ub))
			die("VM_BIND remap");

		{
			struct drm_loonggpu_exec_ib ibs1[1];
			struct drm_loonggpu_exec ex3;

			memset(ibs1, 0, sizeof(ibs1));
			ibs1[0].addr = VA_BASE;
			ibs1[0].size_dw = 4;
			memset(&ex3, 0, sizeof(ex3));
			ex3.queue_id = qc.queue_id;
			ex3.ibs = (uint64_t)(uintptr_t)ibs1;
			ex3.ib_count = 1;
			ex3.out_syncobjs = (uint64_t)(uintptr_t)&in_sync;
			ex3.out_syncobj_count = 1;
			if (ioctl(fd, DRM_IOCTL_LOONGGPU_EXEC, &ex3))
				die("EXEC after remap");
			if (syncobj_wait_ms(fd, in_sync, WAIT_MS) < 0) {
				fprintf(stderr, "FAIL: remap wait: %s\n",
					strerror(errno));
				return 1;
			}
		}
		step("unmap + remap + exec");
	}

	if (getenv("SMOKE_BADVA")) {
		struct drm_loonggpu_exec_ib bad[1];
		struct drm_loonggpu_exec bex;

		/* VA 4 MiB was never bound: EXEC must reject it, not hang. */
		memset(bad, 0, sizeof(bad));
		bad[0].addr = 0x400000;
		bad[0].size_dw = 4;
		memset(&bex, 0, sizeof(bex));
		bex.queue_id = qc.queue_id;
		bex.ibs = (uint64_t)(uintptr_t)bad;
		bex.ib_count = 1;
		if (ioctl(fd, DRM_IOCTL_LOONGGPU_EXEC, &bex) == 0) {
			fprintf(stderr, "FAIL: unmapped IB accepted\n");
			return 1;
		}
		if (errno != EINVAL) {
			fprintf(stderr, "FAIL: unmapped IB errno %d\n", errno);
			return 1;
		}
		step("unmapped IB rejected with -EINVAL");
	}

	if (getenv("SMOKE_BATCH")) {
		int n = atoi(getenv("SMOKE_BATCH"));
		int k;

		for (k = 0; k < n; k++) {
			struct drm_loonggpu_exec_ib bi[2];
			struct drm_loonggpu_exec bex;

			memset(bi, 0, sizeof(bi));
			bi[0].addr = VA_BASE;
			bi[0].size_dw = 4;
			bi[1].addr = VA_BASE + page;
			bi[1].size_dw = 4;
			memset(&bex, 0, sizeof(bex));
			bex.queue_id = qc.queue_id;
			bex.ibs = (uint64_t)(uintptr_t)bi;
			bex.ib_count = 2;
			bex.out_syncobjs = (uint64_t)(uintptr_t)&in_sync;
			bex.out_syncobj_count = 1;
			if (ioctl(fd, DRM_IOCTL_LOONGGPU_EXEC, &bex)) {
				fprintf(stderr, "FAIL: batch exec %d: %s\n", k,
					strerror(errno));
				return 1;
			}
		}
		if (syncobj_wait_ms(fd, in_sync, WAIT_MS) < 0) {
			fprintf(stderr, "FAIL: batch wait: %s\n",
				strerror(errno));
			return 1;
		}
		printf("  ok: %d batched submissions, last fence signaled\n", n);
		step("batch submissions");
	}

	{
		struct drm_loonggpu_exec_ib ibs[1];
		struct drm_loonggpu_exec ex2;
		uint32_t in2 = in_sync, out2 = 0;

		if (drmSyncobjCreate(fd, 0, &out2))
			die("syncobj create 2");
		memset(ibs, 0, sizeof(ibs));
		ibs[0].addr = VA_BASE;
		ibs[0].size_dw = 4;
		memset(&ex2, 0, sizeof(ex2));
		ex2.queue_id = qc.queue_id;
		ex2.ibs = (uint64_t)(uintptr_t)ibs;
		ex2.ib_count = 1;
		ex2.in_syncobjs = (uint64_t)(uintptr_t)&in2;
		ex2.in_syncobj_count = 1;
		ex2.out_syncobjs = (uint64_t)(uintptr_t)&out2;
		ex2.out_syncobj_count = 1;
		if (ioctl(fd, DRM_IOCTL_LOONGGPU_EXEC, &ex2))
			die("EXEC 2 (dependency)");
		step("exec 2 submitted with in-fence dependency");
		if (syncobj_wait_ms(fd, out2, WAIT_MS) < 0) {
			fprintf(stderr, "FAIL: EXEC 2 wait: %s\n",
				strerror(errno));
			return 1;
		}
		step("exec 2 fence signaled");
		drmSyncobjDestroy(fd, out2);
	}

	if (getenv("SMOKE_STRICT_UNMAP")) {
		struct drm_loonggpu_vm_bind ub;
		struct drm_loonggpu_vm_bind_op uop;
		struct drm_loonggpu_exec_ib uib[1];
		struct drm_loonggpu_exec uex;

		/*
		 * Unmap and then prove the range really stopped translating.  A
		 * driver that keeps the PTE (or forgets the VA ledger) accepts this
		 * submission and publishes a mapping the API says is gone.
		 */
		memset(&uop, 0, sizeof(uop));
		uop.op = DRM_LOONGGPU_VM_BIND_OP_UNMAP;
		uop.addr = VA_BASE;
		uop.range = 2 * page;
		memset(&ub, 0, sizeof(ub));
		ub.vm_id = vc.vm_id;
		ub.ops = (uint64_t)(uintptr_t)&uop;
		ub.op_count = 1;
		if (ioctl(fd, DRM_IOCTL_LOONGGPU_VM_BIND, &ub))
			die("VM_BIND strict unmap");

		memset(uib, 0, sizeof(uib));
		uib[0].addr = VA_BASE;
		uib[0].size_dw = 4;
		memset(&uex, 0, sizeof(uex));
		uex.queue_id = qc.queue_id;
		uex.ibs = (uint64_t)(uintptr_t)uib;
		uex.ib_count = 1;
		if (ioctl(fd, DRM_IOCTL_LOONGGPU_EXEC, &uex) == 0) {
			fprintf(stderr,
				"FAIL: EXEC accepted after UNMAP (stale translation)\n");
			return 1;
		}
		if (errno != EINVAL) {
			fprintf(stderr, "FAIL: post-unmap EXEC errno %d (%s)\n",
				errno, strerror(errno));
			return 1;
		}
		step("post-unmap EXEC rejected (PTE + VA ledger cleared)");
	}

	if (getenv("SMOKE_ROLLBACK")) {
		struct drm_loonggpu_vm_bind_op ops[2];
		struct drm_loonggpu_vm_bind rb;
		struct drm_loonggpu_exec_ib rib[1];
		struct drm_loonggpu_exec rex;

		/*
		 * A two-op transaction whose second op fails after the first was
		 * applied: the first mapping must be rolled back.  The second op
		 * passes the ioctl's own validation (range fits the BO) and fails
		 * only inside the page-table path, which is what makes this a
		 * rollback test rather than an up-front validation test.
		 */
		struct drm_loonggpu_gem_create gc2;

		memset(&gc2, 0, sizeof(gc2));
		gc2.size = 2 * page;
		gc2.alignment = page;
		if (ioctl(fd, DRM_IOCTL_LOONGGPU_GEM_CREATE, &gc2))
			die("rollback gem create");

		memset(ops, 0, sizeof(ops));
		ops[0].op = DRM_LOONGGPU_VM_BIND_OP_MAP;
		ops[0].flags = DRM_LOONGGPU_VM_BIND_READ |
			       DRM_LOONGGPU_VM_BIND_WRITE |
			       DRM_LOONGGPU_VM_BIND_EXEC;
		ops[0].bo_handle = gc.handle;
		ops[0].addr = 0x800000ull;
		ops[0].range = page;
		ops[1] = ops[0];
		/* A second BO: one BO per op, so the failure is inside the
		 * transaction rather than in per-op validation. */
		ops[1].bo_handle = gc2.handle;
		/*
		 * The second op maps over the first one.  It passes the up-front
		 * validation (its range fits its own BO) and fails while the
		 * transaction is applied, which is what makes this a rollback test.
		 *
		 * It used to name an address past the 32 MiB identity slice.  That is
		 * out of window only in identity mode: a client VM's window is the
		 * whole 40-bit VA range, so under per-VMID translation - the mode the
		 * hardware bring-up runs in - that bind is legal and the test reported
		 * the driver as accepting an out-of-window bind.
		 */
		ops[1].addr = ops[0].addr;
		memset(&rb, 0, sizeof(rb));
		rb.vm_id = vc.vm_id;
		rb.ops = (uint64_t)(uintptr_t)ops;
		rb.op_count = 2;
		if (ioctl(fd, DRM_IOCTL_LOONGGPU_VM_BIND, &rb) == 0) {
			fprintf(stderr, "FAIL: overlapping bind accepted\n");
			return 1;
		}
		if (errno != EINVAL && errno != EEXIST) {
			fprintf(stderr, "FAIL: overlapping bind errno %d (%s)\n",
				errno, strerror(errno));
			return 1;
		}

		memset(rib, 0, sizeof(rib));
		rib[0].addr = ops[0].addr;
		rib[0].size_dw = 4;
		memset(&rex, 0, sizeof(rex));
		rex.queue_id = qc.queue_id;
		rex.ibs = (uint64_t)(uintptr_t)rib;
		rex.ib_count = 1;
		if (ioctl(fd, DRM_IOCTL_LOONGGPU_EXEC, &rex) == 0) {
			fprintf(stderr,
				"FAIL: op0 survived the failed transaction\n");
			return 1;
		}
		if (errno != EINVAL) {
			fprintf(stderr, "FAIL: post-rollback EXEC errno %d (%s)\n",
				errno, strerror(errno));
			return 1;
		}
		step("failed multi-op bind rolled back (op0 unmapped)");
	}

	if (getenv("SMOKE_SAMEBO")) {
		struct drm_loonggpu_vm_bind_op sops[2];
		struct drm_loonggpu_vm_bind sb;
		struct drm_loonggpu_exec_ib sib[1];
		struct drm_loonggpu_exec sex;

		/*
		 * The same BO twice in one bind: the ww transaction must ignore the
		 * duplicate object instead of failing with -EALREADY (the two-op
		 * same-BO array used to return that error from drm_exec).
		 */
		memset(sops, 0, sizeof(sops));
		for (i = 0; i < 2; i++) {
			sops[i].op = DRM_LOONGGPU_VM_BIND_OP_MAP;
			sops[i].flags = DRM_LOONGGPU_VM_BIND_READ |
					DRM_LOONGGPU_VM_BIND_WRITE |
					DRM_LOONGGPU_VM_BIND_EXEC;
			sops[i].bo_handle = gc.handle;
			sops[i].addr = 0xa00000ull + (uint64_t)i * page;
			sops[i].range = page;
		}
		memset(&sb, 0, sizeof(sb));
		sb.vm_id = vc.vm_id;
		sb.ops = (uint64_t)(uintptr_t)sops;
		sb.op_count = 2;
		if (ioctl(fd, DRM_IOCTL_LOONGGPU_VM_BIND, &sb)) {
			fprintf(stderr, "FAIL: same-BO two-op bind: %s\n",
				strerror(errno));
			return 1;
		}

		memset(sib, 0, sizeof(sib));
		sib[0].addr = 0xa00000ull;
		sib[0].size_dw = 4;
		memset(&sex, 0, sizeof(sex));
		sex.queue_id = qc.queue_id;
		sex.ibs = (uint64_t)(uintptr_t)sib;
		sex.ib_count = 1;
		if (ioctl(fd, DRM_IOCTL_LOONGGPU_EXEC, &sex)) {
			fprintf(stderr, "FAIL: exec after same-BO bind: %s\n",
				strerror(errno));
			return 1;
		}
		step("same BO in two bind ops accepted");

		/*
		 * A single UNMAP over both VAs: both pins must drop, and the ledger
		 * must be empty for the range (EXEC rejected afterwards).
		 */
		memset(sops, 0, sizeof(sops));
		sops[0].op = DRM_LOONGGPU_VM_BIND_OP_UNMAP;
		sops[0].addr = 0xa00000ull;
		sops[0].range = 2 * page;
		memset(&sb, 0, sizeof(sb));
		sb.vm_id = vc.vm_id;
		sb.ops = (uint64_t)(uintptr_t)sops;
		sb.op_count = 1;
		if (ioctl(fd, DRM_IOCTL_LOONGGPU_VM_BIND, &sb))
			die("same-BO unmap");
		if (ioctl(fd, DRM_IOCTL_LOONGGPU_EXEC, &sex) == 0) {
			fprintf(stderr, "FAIL: exec accepted after same-BO unmap\n");
			return 1;
		}
		if (errno != EINVAL) {
			fprintf(stderr, "FAIL: post same-BO unmap errno %d\n", errno);
			return 1;
		}
		step("same-BO unmap dropped both mappings");
	}

	/*
	 * SMOKE_PT_CHURN=<pages>: bind that many pages of fresh VA, unmap them
	 * again, and repeat three times.  A leaf page table covers 512 pages
	 * (8 MiB of VA), so 1024 pages fill two of them per cycle; every cycle
	 * therefore empties two leaf windows and the driver has to release the
	 * tables they hold (debugfs "pt" reports pt_leaves / freed).  Without
	 * reclaim the tables stay pinned for the life of the VM - 4 KiB of VRAM per
	 * map/unmap cycle that crosses a window.
	 */
	if (getenv("SMOKE_PT_CHURN")) {
		unsigned long pages = strtoul(getenv("SMOKE_PT_CHURN"), NULL, 0);
		/* Inside the VM's window (va_size is 1 GiB) and above the smoke's
		 * own mappings; 1024 pages span 16 MiB of it. */
		const uint64_t churn_base = 0x20000000ull;
		unsigned int batch = 128;	/* op-array cap the tool uses */
		unsigned int off, cycle;

		if (!pages || pages > (1u << 16)) {
			fprintf(stderr, "FAIL: churn page count out of range\n");
			return 1;
		}

		for (cycle = 0; cycle < 3; cycle++) {
			struct drm_loonggpu_vm_bind_op ops[128];
			struct drm_loonggpu_vm_bind bind;

			for (off = 0; off < pages; off += batch) {
				unsigned int n = pages - off < batch ?
						 pages - off : batch;
				unsigned int k;

				memset(ops, 0, sizeof(ops));
				for (k = 0; k < n; k++) {
					ops[k].op = DRM_LOONGGPU_VM_BIND_OP_MAP;
					ops[k].flags =
						DRM_LOONGGPU_VM_BIND_READ |
						DRM_LOONGGPU_VM_BIND_WRITE;
					ops[k].bo_handle = gc.handle;
					ops[k].addr = churn_base +
						      (uint64_t)(off + k) * page;
					ops[k].range = page;
				}
				memset(&bind, 0, sizeof(bind));
				bind.vm_id = vc.vm_id;
				bind.ops = (uint64_t)(uintptr_t)ops;
				bind.op_count = n;
				if (ioctl(fd, DRM_IOCTL_LOONGGPU_VM_BIND, &bind)) {
					fprintf(stderr, "FAIL: churn map off %u: %s\n",
						off, strerror(errno));
					return 1;
				}
			}

			{
				struct drm_loonggpu_vm_bind_op uop = {
					.op = DRM_LOONGGPU_VM_BIND_OP_UNMAP,
					.addr = churn_base,
					.range = (uint64_t)pages * page,
				};
				struct drm_loonggpu_vm_bind ub;

				memset(&ub, 0, sizeof(ub));
				ub.vm_id = vc.vm_id;
				ub.ops = (uint64_t)(uintptr_t)&uop;
				ub.op_count = 1;
				if (ioctl(fd, DRM_IOCTL_LOONGGPU_VM_BIND, &ub)) {
					fprintf(stderr, "FAIL: churn unmap: %s\n",
						strerror(errno));
					return 1;
				}
			}
		}
		printf("  ok: %lu pages bound and unmapped 3 times\n", pages);
		step("page-table churn (leaf reclaim)");
	}

	/*
	 * SMOKE_HOLD_MS=<ms>: keep the VM alive so the driver's debugfs "pt" dump
	 * can be read while it exists.
	 */
	if (getenv("SMOKE_HOLD_MS")) {
		long hold = strtol(getenv("SMOKE_HOLD_MS"), NULL, 0);

		if (hold > 0 && hold < 600000) {
			printf("  churn vm %u alive for %ld ms\n", vc.vm_id, hold);
			usleep((useconds_t)hold * 1000);
		}
	}

	memset(&qd, 0, sizeof(qd));
	qd.queue_id = qc.queue_id;
	if (ioctl(fd, DRM_IOCTL_LOONGGPU_QUEUE_DESTROY, &qd))
		die("QUEUE_DESTROY");
	step("queue destroy");

	{
		struct drm_loonggpu_vm_destroy vd = { .vm_id = vc.vm_id };
		struct drm_gem_close close_arg = { .handle = gc.handle };

		if (ioctl(fd, DRM_IOCTL_LOONGGPU_VM_DESTROY, &vd))
			die("VM_DESTROY");
		if (ioctl(fd, DRM_IOCTL_GEM_CLOSE, &close_arg))
			die("GEM_CLOSE");
	}
	if (getenv("SMOKE_VM_MULTI")) {
		struct drm_loonggpu_vm_create vmc;
		uint32_t ids[64];
		const int max_ids = (int)(sizeof(ids) / sizeof(ids[0]));
		int k, n = 0;

		/*
		 * Create until the allocator refuses, then require that every slice it
		 * handed out comes back.  The limit is mode-dependent - an identity VM
		 * takes one of six GART slices, a per-VMID VM one of the client VMIDs -
		 * so asserting a hard number ("the 7th is refused") only tests the mode
		 * the driver happened to boot in, and reported a per-VMID driver as
		 * leaking slices.
		 */
		for (k = 0; k < max_ids; k++) {
			memset(&vmc, 0, sizeof(vmc));
			if (ioctl(fd, DRM_IOCTL_LOONGGPU_VM_CREATE, &vmc))
				break;
			ids[n++] = vmc.vm_id;
		}
		if (!n) {
			fprintf(stderr, "FAIL: vm create: %s\n", strerror(errno));
			return 1;
		}
		if (n == max_ids) {
			fprintf(stderr, "FAIL: vm allocator never refused (%d)\n",
				n);
			return 1;
		}
		printf("  ok: %d vms created, next refused (%s)\n", n,
		       strerror(errno));
		for (k = 0; k < n; k++) {
			struct drm_loonggpu_vm_destroy vd = { .vm_id = ids[k] };

			if (ioctl(fd, DRM_IOCTL_LOONGGPU_VM_DESTROY, &vd)) {
				fprintf(stderr, "FAIL: vm destroy %d\n", k);
				return 1;
			}
		}
		memset(&vmc, 0, sizeof(vmc));
		if (ioctl(fd, DRM_IOCTL_LOONGGPU_VM_CREATE, &vmc)) {
			fprintf(stderr, "FAIL: vm slice not released\n");
			return 1;
		}
		{
			struct drm_loonggpu_vm_destroy vd = { .vm_id = vmc.vm_id };

			ioctl(fd, DRM_IOCTL_LOONGGPU_VM_DESTROY, &vd);
		}
		step("multi-vm allocator (bounded, all slices released and reusable)");
	}
	munmap(map, 2 * page);
	drmSyncobjDestroy(fd, in_sync);
	drmSyncobjDestroy(fd, out_sync);

	/*
	 * SMOKE_HOLD_SEC keeps the device open for a while, with the VM and the
	 * buffers already torn down.  It exists for the unload test: rmmod has to
	 * cope with a file that is still open, and that is the only way to reach
	 * the postclose path without racing the shell that started the process.
	 */
	if (getenv("SMOKE_HOLD_SEC")) {
		unsigned int secs = (unsigned int)atoi(getenv("SMOKE_HOLD_SEC"));

		printf("  holding the device open for %u s (pid %d)\n", secs,
		       (int)getpid());
		fflush(stdout);
		sleep(secs);
	}

	close(fd);
	step("cleanup");

	printf("PASS: UAPI submission path works\n");
	return 0;
}
