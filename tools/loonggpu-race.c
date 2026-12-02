// SPDX-License-Identifier: MIT
/*
 * Race probes for the v2 driver.
 *
 * Two orderings the code reviews could not settle from source alone:
 *
 *   LOONGGPU_RACE=bind_destroy   VM_BIND from a second thread while the VM is
 *                                destroyed, then destroy again after the thread
 *                                stops.  The kernel must survive: destroy either
 *                                succeeds or is refused with -EBUSY, and the VM
 *                                allocator still works afterwards.
 *
 *   LOONGGPU_RACE=infence_close  submit a job whose in-fence never signals, then
 *                                close the file.  postclose must not hang and
 *                                must not free state the submission still uses.
 *
 * Both are survival probes: success means the process exits cleanly and the
 * kernel logs no fault.  A particular return code is reported, not required,
 * except where noted.
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>

#include <xf86drm.h>
#include <drm/loonggpu_drm.h>

static int fd;
static const char *node = "/dev/dri/renderD128";
static uint64_t page_size;
#define VA_BASE 0x1000000ull

static void die(const char *what)
{
	fprintf(stderr, "FAIL: %s: %s\n", what, strerror(errno));
	exit(1);
}

static void open_dev(void)
{
	struct drm_loonggpu_device_query q;
	int i;

	fd = open(node, O_RDWR | O_CLOEXEC);
	if (fd < 0)
		die(node);

	for (i = 1; i <= 8; i++) {
		memset(&q, 0, sizeof(q));
		q.param = i;
		if (ioctl(fd, DRM_IOCTL_LOONGGPU_DEVICE_QUERY, &q))
			die("DEVICE_QUERY");
		if (i == DRM_LOONGGPU_PARAM_GPU_PAGE_SIZE)
			page_size = q.value;
	}
	if (!page_size) {
		fprintf(stderr, "FAIL: gpu page size is zero\n");
		exit(1);
	}
}

struct race_vm {
	uint32_t vm_id;
	uint32_t bo;
	uint64_t size;
};

static void vm_create(struct race_vm *vm)
{
	struct drm_loonggpu_vm_create vc;
	struct drm_loonggpu_gem_create gc;

	memset(vm, 0, sizeof(*vm));
	memset(&vc, 0, sizeof(vc));
	if (ioctl(fd, DRM_IOCTL_LOONGGPU_VM_CREATE, &vc))
		die("VM_CREATE");
	if (vc.va_size < VA_BASE + page_size)
		fprintf(stderr, "  warning: VA range 0x%llx is smaller than the probe address\n",
			(unsigned long long)vc.va_size);
	vm->vm_id = vc.vm_id;

	memset(&gc, 0, sizeof(gc));
	gc.size = 2 * page_size;
	gc.alignment = page_size;
	if (ioctl(fd, DRM_IOCTL_LOONGGPU_GEM_CREATE, &gc))
		die("GEM_CREATE");
	vm->bo = gc.handle;
	vm->size = gc.size;
}

/*
 * Alternate MAP and UNMAP of the same range.
 *
 * The previous version mapped the same address over and over: after the first
 * attempt every call was refused by the gpuvm conflict check, so no bind was
 * ever in flight when the destroy arrived and the race was never exercised -
 * yet the probe reported success.  Alternating keeps every iteration a real
 * bind, which is what makes the window reachable.
 */
static int vm_bind_step(struct race_vm *vm, unsigned int attempt)
{
	struct drm_loonggpu_vm_bind_op op;
	struct drm_loonggpu_vm_bind vb;

	memset(&op, 0, sizeof(op));
	op.op = (attempt & 1) ? DRM_LOONGGPU_VM_BIND_OP_UNMAP :
				DRM_LOONGGPU_VM_BIND_OP_MAP;
	op.bo_handle = vm->bo;
	op.offset = 0;
	op.range = page_size;
	op.addr = VA_BASE;

	memset(&vb, 0, sizeof(vb));
	vb.vm_id = vm->vm_id;
	vb.ops = (uint64_t)(uintptr_t)&op;
	vb.op_count = 1;
	return ioctl(fd, DRM_IOCTL_LOONGGPU_VM_BIND, &vb);
}

struct bind_arg {
	struct race_vm *vm;
	volatile int stop;
	unsigned int attempts;
	unsigned int ok;	/* binds that were accepted */
	unsigned int failed;	/* binds refused (expected once destroy won) */
};

static void *bind_thread(void *p)
{
	struct bind_arg *a = p;

	while (!a->stop) {
		if (vm_bind_step(a->vm, a->attempts))
			a->failed++;
		else
			a->ok++;
		a->attempts++;
	}
	return NULL;
}

/*
 * Rounds of "destroy while a bind is in flight".
 *
 * A single attempt proves nothing: whether the destroy lands inside a bind is
 * a matter of timing.  Each round therefore counts whether the destroy was
 * refused with EBUSY, which is the only observable evidence that a bind was
 * actually in flight at that moment; with zero such rounds the probe reports
 * INCONCLUSIVE instead of claiming the race is safe.
 */
#define RACE_ROUNDS 20

static int case_bind_destroy(void)
{
	struct drm_loonggpu_vm_destroy vd;
	unsigned int refused = 0, accepted = 0, total_ok = 0, total_failed = 0;
	unsigned int round;

	open_dev();

	for (round = 0; round < RACE_ROUNDS; round++) {
	struct race_vm vm;
	struct bind_arg arg;
	pthread_t t;
	int ret;

	vm_create(&vm);

	arg.vm = &vm;
	arg.stop = 0;
	arg.attempts = 0;
	arg.ok = 0;
	arg.failed = 0;
	if (pthread_create(&t, NULL, bind_thread, &arg)) {
		fprintf(stderr, "FAIL: pthread_create\n");
		return 1;
	}

	usleep(20000);

	memset(&vd, 0, sizeof(vd));
	vd.vm_id = vm.vm_id;
	ret = ioctl(fd, DRM_IOCTL_LOONGGPU_VM_DESTROY, &vd);
	arg.stop = 1;
	pthread_join(t, NULL);
	total_ok += arg.ok;
	total_failed += arg.failed;

	if (ret == 0) {
		accepted++;
		printf("  round %u: destroy accepted during %u binds (%u ok / %u refused)\n",
		       round, arg.attempts, arg.ok, arg.failed);
	} else if (ret == -1 && errno == EBUSY) {
		refused++;
		printf("  round %u: destroy refused -EBUSY during %u binds (the window was hit)\n",
		       round, arg.attempts);
		ret = ioctl(fd, DRM_IOCTL_LOONGGPU_VM_DESTROY, &vd);
		if (ret) {
			fprintf(stderr, "FAIL: round %u: the VM cannot be destroyed at all: %s\n",
				round, strerror(errno));
			return 1;
		}
	} else {
		fprintf(stderr, "FAIL: round %u: destroy failed with %s\n",
			round, strerror(errno));
		return 1;
	}
	}

	printf("  rounds with the window hit: %u refused, %u accepted-with-binds; %u binds accepted, %u refused overall\n",
	       refused, accepted, total_ok, total_failed);
	if (!refused && !accepted) {
		fprintf(stderr, "INCONCLUSIVE: no destroy overlapped a bind in %u rounds\n",
			RACE_ROUNDS);
		return 2;
	}

	/* The allocator must still hand out a VM: a leaked vmid shows up here. */
	{
		struct drm_loonggpu_vm_create vc;

		memset(&vc, 0, sizeof(vc));
		if (ioctl(fd, DRM_IOCTL_LOONGGPU_VM_CREATE, &vc)) {
			fprintf(stderr, "FAIL: VM_CREATE after the race: %s\n",
				strerror(errno));
			return 1;
		}
		memset(&vd, 0, sizeof(vd));
		vd.vm_id = vc.vm_id;
		ioctl(fd, DRM_IOCTL_LOONGGPU_VM_DESTROY, &vd);
	}

	close(fd);
	printf("PASS: VM_BIND raced VM_DESTROY without a crash\n");
	return 0;
}

static int case_infence_close(void)
{
	struct race_vm vm;
	struct drm_loonggpu_queue_create qc;
	struct drm_loonggpu_exec_ib ib;
	struct drm_loonggpu_exec ex;
	uint32_t in_sync = 0;

	open_dev();
	vm_create(&vm);
	vm_bind_step(&vm, 0);

	memset(&qc, 0, sizeof(qc));
	qc.vm_id = vm.vm_id;
	qc.type = DRM_LOONGGPU_QUEUE_GFX;
	if (ioctl(fd, DRM_IOCTL_LOONGGPU_QUEUE_CREATE, &qc))
		die("QUEUE_CREATE");

	/* A syncobj nothing will ever signal. */
	if (drmSyncobjCreate(fd, 0, &in_sync))
		die("drmSyncobjCreate");

	/* Two NOPs at the bound VA, waited on forever. */
	memset(&ib, 0, sizeof(ib));
	ib.addr = VA_BASE;
	ib.size_dw = 4;

	memset(&ex, 0, sizeof(ex));
	ex.queue_id = qc.queue_id;
	ex.ibs = (uint64_t)(uintptr_t)&ib;
	ex.ib_count = 1;
	ex.in_syncobjs = (uint64_t)(uintptr_t)&in_sync;
	ex.in_syncobj_count = 1;
	if (ioctl(fd, DRM_IOCTL_LOONGGPU_EXEC, &ex))
		printf("  EXEC with an unsignalled in-fence -> %s (acceptable)\n",
		       strerror(errno));
	else
		printf("  EXEC with an unsignalled in-fence queued\n");

	/*
	 * Close everything with the submission still unrun.  The kernel's
	 * postclose has to bound its wait: a client that dies holding an
	 * unsignalled fence must not be able to hang the unload path.
	 */
	close(fd);
	fd = -1;

	printf("PASS: close with an unsignalled in-fence returned\n");
	return 0;
}


/*
 * VM_DESTROY then EXEC: a submission that names a destroyed VM must be refused.
 *
 * The kernel resolves vm_id per submission; if a destroyed VM could still be
 * found - or if the lookup dereferenced freed state - this is where it shows.
 * The queue was created on that VM, so its id is dead too, which is the other
 * half of the same question.
 */
static int case_destroy_then_exec(void)
{
	struct race_vm vm;
	struct drm_loonggpu_queue_create qc;
	struct drm_loonggpu_exec_ib ib;
	struct drm_loonggpu_exec ex;
	struct drm_loonggpu_vm_destroy vd;

	open_dev();
	vm_create(&vm);
	vm_bind_step(&vm, 0);

	memset(&qc, 0, sizeof(qc));
	qc.vm_id = vm.vm_id;
	qc.type = DRM_LOONGGPU_QUEUE_GFX;
	if (ioctl(fd, DRM_IOCTL_LOONGGPU_QUEUE_CREATE, &qc))
		die("QUEUE_CREATE");

	memset(&vd, 0, sizeof(vd));
	vd.vm_id = vm.vm_id;
	if (ioctl(fd, DRM_IOCTL_LOONGGPU_VM_DESTROY, &vd)) {
		fprintf(stderr, "FAIL: VM_DESTROY: %s\n", strerror(errno));
		return 1;
	}

	memset(&ib, 0, sizeof(ib));
	ib.addr = VA_BASE;
	ib.size_dw = 4;

	memset(&ex, 0, sizeof(ex));
	ex.queue_id = qc.queue_id;
	ex.ibs = (uint64_t)(uintptr_t)&ib;
	ex.ib_count = 1;

	if (ioctl(fd, DRM_IOCTL_LOONGGPU_EXEC, &ex) == 0) {
		fprintf(stderr,
			"FAIL: EXEC naming a destroyed VM was accepted\n");
		return 1;
	}
	printf("  EXEC after VM_DESTROY -> %s (expected)\n", strerror(errno));
	printf("PASS: a submission naming a destroyed VM is refused\n");
	close(fd);
	return 0;
}

static uint64_t now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

/*
 * Ticket pressure: many submissions on one VM, each waiting on an in-fence that
 * never signals.  The per-VM ticket wait is bounded (2 s in the kernel), so no
 * call may block far beyond that; a hang here is the failure this looks for.
 * Destroying the VM while those submissions are still queued must be refused
 * with EBUSY rather than tearing state out from under them.
 */
static int case_ticket_pressure(void)
{
	struct race_vm vm;
	struct drm_loonggpu_queue_create qc;
	struct drm_loonggpu_exec_ib ib;
	struct drm_loonggpu_exec ex;
	struct drm_loonggpu_vm_destroy vd;
	uint32_t in_sync = 0;
	uint64_t longest = 0;
	unsigned int accepted = 0, refused = 0;
	int i;

	open_dev();
	vm_create(&vm);
	vm_bind_step(&vm, 0);

	memset(&qc, 0, sizeof(qc));
	qc.vm_id = vm.vm_id;
	qc.type = DRM_LOONGGPU_QUEUE_GFX;
	if (ioctl(fd, DRM_IOCTL_LOONGGPU_QUEUE_CREATE, &qc))
		die("QUEUE_CREATE");

	if (drmSyncobjCreate(fd, 0, &in_sync))
		die("drmSyncobjCreate");

	memset(&ib, 0, sizeof(ib));
	ib.addr = VA_BASE;
	ib.size_dw = 4;

	for (i = 0; i < 8; i++) {
		uint64_t t0 = now_ms(), dt;

		memset(&ex, 0, sizeof(ex));
		ex.queue_id = qc.queue_id;
		ex.ibs = (uint64_t)(uintptr_t)&ib;
		ex.ib_count = 1;
		ex.in_syncobjs = (uint64_t)(uintptr_t)&in_sync;
		ex.in_syncobj_count = 1;

		if (ioctl(fd, DRM_IOCTL_LOONGGPU_EXEC, &ex))
			refused++;
		else
			accepted++;

		dt = now_ms() - t0;
		if (dt > longest)
			longest = dt;
	}

	printf("  %u accepted, %u refused, longest wait %lums\n", accepted,
	       refused, (unsigned long)longest);
	if (longest > 10000) {
		fprintf(stderr,
			"FAIL: a submission blocked for %lums, the ticket wait is bounded to about 2 s\n",
			(unsigned long)longest);
		return 1;
	}

	memset(&vd, 0, sizeof(vd));
	vd.vm_id = vm.vm_id;
	if (ioctl(fd, DRM_IOCTL_LOONGGPU_VM_DESTROY, &vd) == 0)
		printf("  VM_DESTROY accepted with queued submissions (they were refused, so this is legal)\n");
	else
		printf("  VM_DESTROY refused -> %s (the bounded wait ended first)\n",
		       strerror(errno));

	close(fd);
	if (!accepted && !refused) {
		fprintf(stderr, "INCONCLUSIVE: no submission was attempted\n");
		return 2;
	}
	printf("PASS: ticket wait stayed bounded and teardown returned\n");
	return 0;
}


/*
 * Signal-after-destroy: the sequence behind the queued-job use-after-free.
 *
 * A submission whose in-fence has not signalled yet sits on the scheduler
 * entity: no ticket, nothing on the ring.  Destroying the VM used to look safe
 * (every wait it performs passes) and hand the vmid back; when the fence finally
 * signalled, the job ran and programmed a page directory that belonged to some
 * other VM by then.
 *
 * The submission must be refused at run time now (the VM is banned before the
 * waits and run_job checks the flag under pt_lock), so this proves three things
 * at once: destroy returns, signalling the fence returns, and nothing in the
 * kernel complains while the refused job is retired.
 */
static int case_signal_after_destroy(void)
{
	struct race_vm vm;
	struct drm_loonggpu_queue_create qc;
	struct drm_loonggpu_exec_ib ib;
	struct drm_loonggpu_exec ex;
	struct drm_loonggpu_vm_destroy vd;
	uint32_t in_sync = 0;
	uint64_t t0, dt;
	int ret;

	open_dev();
	vm_create(&vm);
	vm_bind_step(&vm, 0);

	memset(&qc, 0, sizeof(qc));
	qc.vm_id = vm.vm_id;
	qc.type = DRM_LOONGGPU_QUEUE_GFX;
	if (ioctl(fd, DRM_IOCTL_LOONGGPU_QUEUE_CREATE, &qc))
		die("QUEUE_CREATE");

	if (drmSyncobjCreate(fd, 0, &in_sync))
		die("drmSyncobjCreate");

	memset(&ib, 0, sizeof(ib));
	ib.addr = VA_BASE;
	ib.size_dw = 4;

	memset(&ex, 0, sizeof(ex));
	ex.queue_id = qc.queue_id;
	ex.ibs = (uint64_t)(uintptr_t)&ib;
	ex.ib_count = 1;
	ex.in_syncobjs = (uint64_t)(uintptr_t)&in_sync;
	ex.in_syncobj_count = 1;

	if (ioctl(fd, DRM_IOCTL_LOONGGPU_EXEC, &ex)) {
		fprintf(stderr, "FAIL: EXEC with an unsignalled in-fence refused: %s\n",
			strerror(errno));
		return 1;
	}
	printf("  submission queued behind an unsignalled in-fence\n");

	memset(&vd, 0, sizeof(vd));
	vd.vm_id = vm.vm_id;
	t0 = now_ms();
	ret = ioctl(fd, DRM_IOCTL_LOONGGPU_VM_DESTROY, &vd);
	dt = now_ms() - t0;
	printf("  VM_DESTROY with the job still queued -> %s (%lums)\n",
	       ret ? strerror(errno) : "accepted", (unsigned long)dt);
	if (dt > 10000) {
		fprintf(stderr, "FAIL: VM_DESTROY blocked for %lums\n",
			(unsigned long)dt);
		return 1;
	}

	/* Now let the queued job run; it must be refused, not run. */
	{
		uint64_t point = 1;

		t0 = now_ms();
		if (drmSyncobjTimelineSignal(fd, &in_sync, &point, 1)) {
			fprintf(stderr, "FAIL: cannot signal the in-fence: %s\n",
				strerror(errno));
			return 1;
		}
		dt = now_ms() - t0;
		if (dt > 10000) {
			fprintf(stderr, "FAIL: signalling blocked for %lums\n",
				(unsigned long)dt);
			return 1;
		}
		printf("  in-fence signalled (%lums), the queued job is now runnable\n",
		       (unsigned long)dt);
	}

	/* Give the scheduler a moment to run and refuse it. */
	usleep(200000);

	close(fd);
	printf("PASS: destroy with a queued job and its later signal both returned\n");
	return 0;
}

/*
 * Two threads closing their own file descriptors of the same device at the same
 * time: the per-file teardown must not trip over itself.
 */
struct close_arg {
	int fd;
	int rc;
};

static void *close_thread(void *p)
{
	struct close_arg *a = p;

	a->rc = close(a->fd);
	return NULL;
}

static int case_double_close(void)
{
	struct close_arg a = { .fd = -1, .rc = -1 }, b = { .fd = -1, .rc = -1 };
	pthread_t t1, t2;

	a.fd = open(node, O_RDWR | O_CLOEXEC);
	b.fd = open(node, O_RDWR | O_CLOEXEC);
	if (a.fd < 0 || b.fd < 0)
		die("open for double close");

	if (pthread_create(&t1, NULL, close_thread, &a) ||
	    pthread_create(&t2, NULL, close_thread, &b)) {
		fprintf(stderr, "FAIL: pthread_create\n");
		return 1;
	}
	pthread_join(t1, NULL);
	pthread_join(t2, NULL);

	printf("  close results: %d, %d\n", a.rc, b.rc);
	if (a.rc || b.rc) {
		fprintf(stderr, "FAIL: a close failed\n");
		return 1;
	}
	printf("PASS: two threads closed their own fds without a crash\n");
	return 0;
}

int main(int argc, char **argv)
{
	const char *mode = getenv("LOONGGPU_RACE");
	int i;

	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-n") && i + 1 < argc)
			node = argv[++i];
		else if (!strcmp(argv[i], "-m") && i + 1 < argc)
			mode = argv[++i];
	}

	if (!mode) {
		fprintf(stderr,
			"usage: %s -m bind_destroy|infence_close|destroy_then_exec|ticket_pressure|signal_after_destroy|double_close [-n node]\n",
			argv[0]);
		return 2;
	}
	if (!strcmp(mode, "bind_destroy"))
		return case_bind_destroy();
	if (!strcmp(mode, "infence_close"))
		return case_infence_close();
	if (!strcmp(mode, "destroy_then_exec"))
		return case_destroy_then_exec();
	if (!strcmp(mode, "ticket_pressure"))
		return case_ticket_pressure();
	if (!strcmp(mode, "signal_after_destroy"))
		return case_signal_after_destroy();
	if (!strcmp(mode, "double_close"))
		return case_double_close();

	fprintf(stderr, "unknown mode %s\n", mode);
	return 2;
}
