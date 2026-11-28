// SPDX-License-Identifier: MIT
/* Actual reaper + diagnostic code, deterministic pthread schedules. Hardware
 * withdrawal is a controlled service, not a model or proof of DMA shutdown. */
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

typedef uint64_t u64;
#include "constants.inc"
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, v) ((x) = (v))
#define ARRAY_SIZE(x) (sizeof(x) / sizeof((x)[0]))
#define atomic_read(p) (*(p))
#define atomic_dec(p) (--*(p))
#define DMA_FENCE_FLAG_SIGNALED_BIT 0
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
struct list_head { struct list_head *next; };
#define list_for_each_entry(p, h, m) \
	for (struct list_head *it = (h)->next; \
	     it != (h) && ((p) = container_of(it, __typeof__(*(p)), m), 1); it = it->next)
struct lock { pthread_mutex_t native; unsigned slot; };
static _Thread_local u64 held;
static _Thread_local int role, pause_at;
static _Thread_local bool after_lookup, after_unmap, after_remove;
enum { REAPER = 1, DIAGNOSTIC, CONTROL };
enum { WITHDRAW = 1, LOOKUP, DIAG_REF, REMOVED };
static pthread_mutex_t gate_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t gate_changed = PTHREAD_COND_INITIALIZER;
static bool paused[5], proceed[5], final_lock_attempt;
static void pause_here(int point)
{
	if (pause_at != point) return;
	pause_at = 0;
	assert(!pthread_mutex_lock(&gate_lock));
	paused[point] = true;
	pthread_cond_broadcast(&gate_changed);
	while (!proceed[point]) pthread_cond_wait(&gate_changed, &gate_lock);
	pthread_mutex_unlock(&gate_lock);
}
static void await_pause(int point)
{
	pthread_mutex_lock(&gate_lock);
	while (!paused[point]) pthread_cond_wait(&gate_changed, &gate_lock);
	pthread_mutex_unlock(&gate_lock);
}
static void resume_thread(int point)
{
	pthread_mutex_lock(&gate_lock); proceed[point] = true;
	pthread_cond_broadcast(&gate_changed); pthread_mutex_unlock(&gate_lock);
}
static void reset_gate(void)
{
	memset(paused, 0, sizeof(paused)); memset(proceed, 0, sizeof(proceed));
	final_lock_attempt = false;
}
static void lock_init(struct lock *l, unsigned slot)
{
	l->slot = slot; assert(!pthread_mutex_init(&l->native, NULL));
}
static bool owns(struct lock *l) { return held & (UINT64_C(1) << l->slot); }
static void mutex_lock(struct lock *l)
{
	assert(!owns(l));
	if (!l->slot && role == REAPER && after_unmap) {
		pthread_mutex_lock(&gate_lock); final_lock_attempt = true;
		pthread_cond_broadcast(&gate_changed); pthread_mutex_unlock(&gate_lock);
	}
	assert(!pthread_mutex_lock(&l->native)); held |= UINT64_C(1) << l->slot;
}
static bool mutex_trylock(struct lock *l)
{
	assert(!owns(l));
	int ret = pthread_mutex_trylock(&l->native);
	assert(!ret || ret == EBUSY);
	if (ret) return false;
	held |= UINT64_C(1) << l->slot; return true;
}
static void mutex_unlock(struct lock *l)
{
	assert(owns(l)); held &= ~(UINT64_C(1) << l->slot);
	assert(!pthread_mutex_unlock(&l->native));
	if (!l->slot && role == REAPER) {
		if (after_remove) pause_here(REMOVED);
		else if (after_lookup) pause_here(LOOKUP);
	}
}
#define down_read_trylock(l) mutex_trylock(l)
#define up_read(l) mutex_unlock(l)
#define spin_lock_irqsave(l, f) do { (f) = 0; mutex_lock(l); } while (0)
#define spin_unlock_irqrestore(l, f) do { (void)(f); mutex_unlock(l); } while (0)
struct drm_gpuvm { atomic_int refs; };
struct gem { u64 size; };
struct loonggpu_bo { struct { struct gem base; } tbo; };
struct loonggpu_vm_pt_bo { struct list_head list; struct loonggpu_bo *bo; };
struct loonggpu_vm_pin { struct list_head node; struct gem *obj; };
struct dma_fence { unsigned long flags; int error; };
struct loonggpu_vm {
	struct drm_gpuvm gpuvm;
	unsigned id, vmid;
	atomic_bool retained;
	bool banned, rollback_failed, update_pending;
	const char *retained_stage;
	int retained_error, bind_inflight, ticket_count;
	struct lock lock, pins_lock, pt_lock, bind_admission_lock;
	u64 mapping_seq, installed_seq, pt_gen, update_pt_gen;
	unsigned update_reset_gen;
	struct dma_fence *mapping_fence, *update_fence, *last_use[LOONGGPU_RING_COUNT];
	struct list_head pins, pt_list, pt_reserved, pt_free_pending;
	struct loonggpu_bo *root_bo;
	atomic_int drains, withdrawals, frees;
	int unmap_error;
};
struct loonggpu_device {
	bool dma_retained;
	struct { atomic_int leaked; } vmid_mgr;
	struct lock file_lock, vmid_lock;
	struct loonggpu_vm *vmid_vm[LOONGGPU_NUM_VMID];
};
struct seq_file { char buf[16384]; size_t used; };
static struct loonggpu_device dev;
static struct loonggpu_vm vms[3];
static atomic_int vmid_frees, diagnostic_puts;
static bool test_bit(unsigned bit, const unsigned long *p) { return (*p >> bit) & 1; }
static void drm_gpuvm_get(struct drm_gpuvm *v)
{
	assert(owns(&dev.file_lock) && owns(&dev.vmid_lock));
	assert(atomic_fetch_add(&v->refs, 1) > 0);
	after_lookup = true;
}
static void drm_gpuvm_put(struct drm_gpuvm *v)
{
	struct loonggpu_vm *vm = container_of(v, struct loonggpu_vm, gpuvm);
	if (role == DIAGNOSTIC) {
		assert(owns(&dev.file_lock) && vm->retained && v->refs >= 2);
		diagnostic_puts++;
	}
	int old = atomic_fetch_sub(&v->refs, 1); assert(old > 0);
	if (old == 1) {
		assert(role != DIAGNOSTIC && !held && !vm->retained);
		vm->frees++;
	}
}
static bool loonggpu_vm_idle(struct loonggpu_vm *vm)
{
	assert(owns(&vm->bind_admission_lock) && !owns(&dev.file_lock));
	return !vm->bind_inflight;
}
static int dma_fence_get_status(struct dma_fence *f) { return f->error ?: !!f->flags; }
static int loonggpu_vm_wait_tickets(struct loonggpu_vm *vm, unsigned timeout)
{
	assert(!timeout); return vm->ticket_count ? -EBUSY : 0;
}
static int loonggpu_vm_bind_drain(struct loonggpu_vm *vm)
{
	assert(owns(&vm->bind_admission_lock) && !owns(&dev.file_lock));
	vm->drains++; return 0;
}
static int loonggpu_vm_wait_idle(struct loonggpu_vm *vm)
{
	assert(owns(&vm->bind_admission_lock) && !owns(&dev.file_lock)); return 0;
}
static int loonggpu_vm_unmap_all(struct loonggpu_vm *vm)
{
	assert(owns(&vm->bind_admission_lock) && !owns(&dev.file_lock));
	assert(vm->retained && vm->gpuvm.refs >= 2);
	vm->withdrawals++; pause_here(WITHDRAW); after_unmap = true;
	return vm->unmap_error;
}
static void loonggpu_vm_unregister_vmid(struct loonggpu_device *d, struct loonggpu_vm *vm)
{
	assert(d == &dev && owns(&d->file_lock) && owns(&vm->bind_admission_lock));
	mutex_lock(&d->vmid_lock); assert(d->vmid_vm[vm->vmid] == vm);
	d->vmid_vm[vm->vmid] = NULL; mutex_unlock(&d->vmid_lock);
	after_remove = true;
}
static void loonggpu_vmid_free(void *mgr, unsigned id)
{
	assert(mgr == &dev.vmid_mgr && id > 0 && owns(&dev.file_lock)); vmid_frees++;
}
static void seq_printf(struct seq_file *m, const char *fmt, ...)
{
	if (!strncmp(fmt, "vmid ", 5)) pause_here(DIAG_REF);
	va_list ap; va_start(ap, fmt);
	int n = vsnprintf(m->buf + m->used, sizeof(m->buf) - m->used, fmt, ap);
	va_end(ap); assert(n >= 0 && (size_t)n < sizeof(m->buf) - m->used); m->used += n;
}
static void seq_puts(struct seq_file *m, const char *s) { seq_printf(m, "%s", s); }
static struct loonggpu_vm *loonggpu_vm_next_owner(struct loonggpu_device *d,
						  unsigned long *index,
						  unsigned int *live)
{
	unsigned long flags;
	struct loonggpu_vm *vm = NULL;

	spin_lock_irqsave(&d->vmid_lock, flags);
	while (*index < LOONGGPU_NUM_VMID) {
		vm = d->vmid_vm[(*index)++];
		if (!vm)
			continue;
		if (vm->retained) {
			drm_gpuvm_get(&vm->gpuvm);
			break;
		}
		(*live)++;
		vm = NULL;
	}
	spin_unlock_irqrestore(&d->vmid_lock, flags);
	return vm;
}
#include "production.inc"
static void *reap(void *point)
{
	role = REAPER; pause_at = (intptr_t)point;
	after_lookup = after_unmap = after_remove = false;
	loonggpu_vm_reap_retained(&dev); assert(!held); return NULL;
}
static void *dump(void *point)
{
	role = DIAGNOSTIC; pause_at = (intptr_t)point;
	struct seq_file seq = {0}; loonggpu_vm_dump_retirement(&dev, &seq);
	assert(!held); return NULL;
}
static void setup(unsigned count)
{
	memset(&dev, 0, sizeof(dev)); memset(vms, 0, sizeof(vms));
	lock_init(&dev.file_lock, 0); lock_init(&dev.vmid_lock, 1);
	for (unsigned i = 0; i < 3; i++) {
		struct loonggpu_vm *v = &vms[i];
		lock_init(&v->lock, 2 + 4*i); lock_init(&v->pins_lock, 3 + 4*i);
		lock_init(&v->pt_lock, 4 + 4*i); lock_init(&v->bind_admission_lock, 5 + 4*i);
		v->pins.next = &v->pins; v->pt_list.next = &v->pt_list;
		v->pt_reserved.next = &v->pt_reserved; v->pt_free_pending.next = &v->pt_free_pending;
		v->id = 10+i; v->vmid = i+1; v->gpuvm.refs = 1;
		v->retained_stage = "unmap"; v->retained_error = -EAGAIN;
		if (i < count) { v->retained = v->banned = true; dev.vmid_vm[i+1] = v; }
	}
	dev.dma_retained = true; dev.vmid_mgr.leaked = count;
	vmid_frees = diagnostic_puts = 0; role = CONTROL; held = 0; reset_gate();
}
static void finish(void)
{
	assert(!held);
	for (unsigned i = 0; i < 3; i++) {
		assert(!pthread_mutex_destroy(&vms[i].lock.native));
		assert(!pthread_mutex_destroy(&vms[i].pins_lock.native));
		assert(!pthread_mutex_destroy(&vms[i].pt_lock.native));
		assert(!pthread_mutex_destroy(&vms[i].bind_admission_lock.native));
	}
	assert(!pthread_mutex_destroy(&dev.file_lock.native));
	assert(!pthread_mutex_destroy(&dev.vmid_lock.native));
}
/* A failed reset fence remains terminal across reaper passes. A pending
 * fence can instead retire normally after its producer signals success. */
static void test_last_use(unsigned ring, int terminal_error)
{
	struct dma_fence last_use = {0};
	struct loonggpu_vm *owner = &vms[0];

	setup(2);
	owner->last_use[ring] = &last_use;
	reap(NULL);
	assert(vms[1].frees == 1 && vmid_frees == 1);
	assert(owner->retained && !owner->withdrawals && !owner->frees);
	last_use.error = terminal_error;
	last_use.flags = 1ul << DMA_FENCE_FLAG_SIGNALED_BIT;
	for (unsigned pass = 0; pass < 2; pass++) {
		reap(NULL);
		if (terminal_error) {
			assert(dev.vmid_vm[1] == owner && owner->retained);
			assert(owner->gpuvm.refs == 1 && !owner->frees);
			assert(!owner->drains && !owner->withdrawals);
			assert(dev.vmid_mgr.leaked == 1 && vmid_frees == 1);
		} else {
			assert(!dev.vmid_vm[1] && !owner->retained);
			assert(owner->withdrawals == 1 && owner->frees == 1);
			assert(!dev.vmid_mgr.leaked && vmid_frees == 2);
		}
	}
	finish();
}

int main(void)
{
	alarm(10);
	pthread_t first, reader;

	for (unsigned ring = 0; ring < LOONGGPU_RING_COUNT; ring++) {
		test_last_use(ring, -ECANCELED);
		test_last_use(ring, 0);
	}
	puts("PASS: pending last_use on each ring retains its VM; only success permits withdrawal");
	setup(2);
	vms[0].rollback_failed = true;
	for (unsigned pass = 0; pass < 2; pass++) {
		reap(NULL);
		assert(dev.vmid_vm[1] == &vms[0] && vms[0].retained);
		assert(vms[0].gpuvm.refs == 1 && !vms[0].frees);
		assert(!vms[0].drains && !vms[0].withdrawals);
		assert(!dev.vmid_vm[2] && !vms[1].retained && vms[1].frees == 1);
		assert(vms[1].drains == 1 && vms[1].withdrawals == 1);
		assert(dev.vmid_mgr.leaked == 1 && vmid_frees == 1);
	}
	finish();
	puts("PASS: rollback-failed VM keeps its owner across reaping while peer retires once");

	setup(2);
	assert(!pthread_create(&first, NULL, reap, (void *)WITHDRAW)); await_pause(WITHDRAW);
	/* A normal collection operation and a diagnostic can finish, and a
	 * competing reaper skips the busy VM while retiring a different one. */
	mutex_lock(&dev.file_lock); mutex_unlock(&dev.file_lock);
	dump(NULL); assert(diagnostic_puts == 2);
	reap(NULL);
	assert(vms[0].gpuvm.refs == 2 && !vms[0].frees && vms[0].withdrawals == 1);
	assert(vms[1].frees == 1 && vmid_frees == 1 && dev.vmid_mgr.leaked == 1);
	resume_thread(WITHDRAW); assert(!pthread_join(first, NULL));
	assert(vms[0].frees == 1 && vmid_frees == 2 && !dev.vmid_mgr.leaked); finish();
	puts("PASS: slow withdrawal leaves collection available; competing reaper skips busy VM and retires independent VM");

	setup(1);
	assert(!pthread_create(&first, NULL, reap, (void *)LOOKUP)); await_pause(LOOKUP);
	assert(vms[0].gpuvm.refs == 2);
	reap(NULL); assert(!vms[0].retained && vms[0].gpuvm.refs == 1 && !vms[0].frees);
	mutex_lock(&dev.file_lock); mutex_lock(&dev.vmid_lock);
	vms[1].vmid = 1; dev.vmid_vm[1] = &vms[1];
	mutex_unlock(&dev.vmid_lock); mutex_unlock(&dev.file_lock);
	resume_thread(LOOKUP); assert(!pthread_join(first, NULL));
	assert(vms[0].frees == 1 && vms[0].withdrawals == 1 && vmid_frees == 1);
	assert(dev.vmid_vm[1] == &vms[1] && vms[1].gpuvm.refs == 1 && !vms[1].withdrawals); finish();
	puts("PASS: delayed lookup revalidates old retained state after competing retirement and numeric VMID reuse");

	setup(1);
	assert(!pthread_create(&first, NULL, reap, (void *)WITHDRAW)); await_pause(WITHDRAW);
	/* Hold a diagnostic reference while the reaper reaches final removal.
	 * The reader must put before removal can release the retained owner. */
	assert(!pthread_create(&reader, NULL, dump, (void *)DIAG_REF)); await_pause(DIAG_REF);
	assert(vms[0].gpuvm.refs == 3);
	resume_thread(WITHDRAW);
	pthread_mutex_lock(&gate_lock);
	while (!final_lock_attempt) pthread_cond_wait(&gate_changed, &gate_lock);
	pthread_mutex_unlock(&gate_lock);
	assert(!vms[0].frees && vms[0].gpuvm.refs == 3 && vms[0].retained);
	resume_thread(DIAG_REF);
	assert(!pthread_join(reader, NULL)); assert(!pthread_join(first, NULL));
	assert(diagnostic_puts == 1 && vms[0].frees == 1 && vmid_frees == 1); finish();
	puts("PASS: overlapping diagnostic reference cannot become the final VM put");

	setup(1);
	assert(!pthread_create(&first, NULL, reap, (void *)REMOVED)); await_pause(REMOVED);
	assert(!vms[0].retained && !dev.vmid_vm[1] && vms[0].gpuvm.refs == 2);
	dump(NULL); assert(!diagnostic_puts);
	resume_thread(REMOVED); assert(!pthread_join(first, NULL));
	assert(vms[0].frees == 1 && vmid_frees == 1); finish();
	puts("PASS: diagnostic after registry removal takes no reference before reaper's final put");
	return 0;
}
