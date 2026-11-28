// SPDX-License-Identifier: MIT
/* Actual diagnostic functions, independent lock/owner/list/fence state model.
 * No hardware operations or fence callbacks are provided to the extracted code.
 */
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint64_t u64;
#define READ_ONCE(x) (x)
#include "constants.inc"
#define DMA_FENCE_FLAG_SIGNALED_BIT 0
struct lock { bool held; bool busy; };
struct list_head { struct list_head *next, *prev; };
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
#define list_for_each_entry(p, h, m) \
	for (struct list_head *it = (h)->next; \
	     it != (h) && ((p) = container_of(it, __typeof__(*(p)), m), 1); it = it->next)
static void init_list(struct list_head *h) { h->next = h->prev = h; }
static void add(struct list_head *n, struct list_head *h)
{
	n->prev = h->prev; n->next = h; h->prev->next = n; h->prev = n;
}
struct drm_gpuvm { int refs; };
struct gem { u64 size; };
struct loonggpu_bo { struct { struct gem base; } tbo; };
struct loonggpu_vm_pt_bo { struct list_head list; struct loonggpu_bo *bo; };
struct loonggpu_vm_pin { struct list_head node; struct gem *obj; };
struct dma_fence { unsigned long flags; int error; };
struct loonggpu_vm {
	struct drm_gpuvm gpuvm;
	unsigned id, vmid;
	bool retained, banned, rollback_failed, update_pending;
	const char *retained_stage;
	int retained_error;
	int bind_inflight, ticket_count;
	struct lock lock, pins_lock, pt_lock;
	u64 mapping_seq, installed_seq, pt_gen, update_pt_gen;
	unsigned update_reset_gen;
	struct dma_fence *mapping_fence, *update_fence, *last_use[LOONGGPU_RING_COUNT];
	struct list_head pins, pt_list, pt_reserved, pt_free_pending;
	struct loonggpu_bo *root_bo;
};
struct loonggpu_device {
	bool dma_retained;
	struct { int leaked; } vmid_mgr;
	struct lock file_lock, vmid_lock;
	struct loonggpu_vm *vmid_vm[LOONGGPU_NUM_VMID];
};
struct seq_file { char buf[16384]; size_t used; };
static struct loonggpu_device dev;
static int ref_gets, ref_puts;
static int atomic_read(const int *p) { return *p; }
static bool test_bit(unsigned bit, const unsigned long *p) { return (*p >> bit) & 1; }
static bool mutex_trylock(struct lock *l)
{
	assert(!dev.vmid_lock.held);
	if (l->busy) return false;
	assert(!l->held); l->held = true; return true;
}
static void mutex_unlock(struct lock *l) { assert(l->held); l->held = false; }
static bool down_read_trylock(struct lock *l) { return mutex_trylock(l); }
static void up_read(struct lock *l) { mutex_unlock(l); }
#define spin_lock_irqsave(l, f) do { \
	assert(dev.file_lock.held && !(l)->held); (l)->held = true; (f) = 1; \
} while (0)
#define spin_unlock_irqrestore(l, f) do { \
	assert((l)->held && (f) == 1); (l)->held = false; \
} while (0)
static void drm_gpuvm_get(struct drm_gpuvm *v)
{
	assert(dev.vmid_lock.held && dev.file_lock.held && v->refs >= 1);
	struct loonggpu_vm *vm = container_of(v, struct loonggpu_vm, gpuvm);
	assert(vm->retained); v->refs++; ref_gets++;
}
static void drm_gpuvm_put(struct drm_gpuvm *v)
{
	assert(!dev.vmid_lock.held && dev.file_lock.held && v->refs >= 2);
	struct loonggpu_vm *vm = container_of(v, struct loonggpu_vm, gpuvm);
	assert(!vm->lock.held && !vm->pins_lock.held && !vm->pt_lock.held);
	v->refs--; ref_puts++;
}
static void seq_printf(struct seq_file *m, const char *fmt, ...)
{
	assert(!dev.vmid_lock.held);
	va_list ap; va_start(ap, fmt);
	int n = vsnprintf(m->buf + m->used, sizeof(m->buf) - m->used, fmt, ap);
	va_end(ap);
	assert(n >= 0 && (size_t)n < sizeof(m->buf) - m->used);
	m->used += n;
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

static void init_vm(struct loonggpu_vm *vm, unsigned id, bool retained)
{
	memset(vm, 0, sizeof(*vm)); vm->gpuvm.refs = 1; vm->id = id;
	vm->retained = retained; vm->banned = retained;
	init_list(&vm->pins); init_list(&vm->pt_list);
	init_list(&vm->pt_reserved); init_list(&vm->pt_free_pending);
}
static struct seq_file dump(void)
{
	struct seq_file seq = {0};
	loonggpu_vm_dump_retirement(&dev, &seq);
	assert(!dev.file_lock.held && !dev.vmid_lock.held && ref_gets == ref_puts);
	return seq;
}
static void has(struct seq_file *s, const char *v) { assert(strstr(s->buf, v)); }
static void lacks(struct seq_file *s, const char *v) { assert(!strstr(s->buf, v)); }
int main(void)
{
	struct loonggpu_vm retained, live;
	struct seq_file s = dump(); has(&s, "retained_vmids 0");
	init_vm(&retained, 81, true); init_vm(&live, 99, false);
	retained.vmid = 1; dev.vmid_vm[1] = &retained; dev.vmid_vm[3] = &live;
	dev.dma_retained = true; dev.vmid_mgr.leaked = 1;
	retained.retained_stage = "use"; retained.retained_error = -5;
	retained.bind_inflight = 2; retained.ticket_count = 3;
	retained.mapping_seq = 7; retained.installed_seq = 5;
	retained.rollback_failed = true; retained.update_pending = true;
	retained.pt_gen = 9; retained.update_pt_gen = 6; retained.update_reset_gen = 4;
	struct dma_fence pending = {0, -5}, success = {1, 0}, failed = {1, -5};
	retained.mapping_fence = &pending; retained.update_fence = &failed;
	retained.last_use[0] = &success; retained.last_use[1] = &pending;
	retained.last_use[2] = &failed;
	struct gem obj = {16384};
	struct loonggpu_vm_pin pins[2] = {{.obj = &obj}, {.obj = &obj}};
	for (unsigned i = 0; i < 2; i++) add(&pins[i].node, &retained.pins);
	struct loonggpu_bo bo = {.tbo.base.size = 16384};
	struct loonggpu_vm_pt_bo tables[3] = {{.bo=&bo}, {.bo=&bo}, {.bo=&bo}};
	add(&tables[0].list, &retained.pt_list); add(&tables[1].list, &retained.pt_reserved);
	add(&tables[2].list, &retained.pt_free_pending); retained.root_bo = &bo;
	struct loonggpu_vm before = retained;
	s = dump(); has(&s, "vmid 1 vm 81 retained 1 banned 1 binds 2 tickets 3");
	has(&s, "close_stage use close_error -5");
	has(&s, "mapping_seq 7 installed_seq 5"); has(&s, "mapping pending");
	has(&s, "update signaled error -5"); has(&s, "last_use signaled error 0");
	has(&s, "last_use pending"); has(&s, "last_use signaled error -5");
	has(&s, "ring 3\n  last_use absent");
	has(&s, "pin_refs 2 referenced_bytes 32768 truncated 0");
	has(&s, "pt_installed owners 1 bytes 16384 truncated 0");
	has(&s, "pt_reserved owners 1 bytes 16384 truncated 0");
	has(&s, "pt_detached owners 1 bytes 16384 truncated 0");
	has(&s, "root_bytes 16384"); has(&s, "live_vms_omitted 1"); lacks(&s, "vm 99");
	assert(!memcmp(&retained, &before, sizeof(before)) && live.gpuvm.refs == 1);
	dev.file_lock.busy = true; s = dump(); has(&s, "retained registry busy"); lacks(&s, "vmid 1");
	dev.file_lock.busy = false;
	retained.lock.busy = true; s = dump(); has(&s, "vm busy"); lacks(&s, "mapping_seq");
	retained.lock.busy = false;
	retained.pins_lock.busy = true; s = dump(); has(&s, "pins busy"); has(&s, "pt_gen 9");
	retained.pins_lock.busy = false;
	retained.pt_lock.busy = true; s = dump(); has(&s, "pt busy"); has(&s, "pin_refs 2");
	retained.pt_lock.busy = false;
	retained.mapping_fence = NULL; s = dump(); has(&s, "mapping absent");
	/* Exact limit is complete; one additional owner marks lower-bound totals. */
	struct loonggpu_vm_pin *many = calloc(LOONGGPU_VM_DUMP_LIMIT + 1, sizeof(*many));
	struct loonggpu_vm_pt_bo *pts = calloc(LOONGGPU_VM_DUMP_LIMIT + 1, sizeof(*pts));
	assert(many && pts); init_list(&retained.pins); init_list(&retained.pt_list);
	for (unsigned i = 0; i <= LOONGGPU_VM_DUMP_LIMIT; i++) {
		many[i].obj = &obj; add(&many[i].node, &retained.pins);
		pts[i].bo = &bo; add(&pts[i].list, &retained.pt_list);
		if (i + 1 == LOONGGPU_VM_DUMP_LIMIT) {
			s = dump(); has(&s, "pin_refs 4096 referenced_bytes 67108864 truncated 0");
			has(&s, "pt_installed owners 4096 bytes 67108864 truncated 0");
		}
	}
	s = dump(); has(&s, "pin_refs 4096 referenced_bytes 67108864 truncated 1");
	has(&s, "pt_installed owners 4096 bytes 67108864 truncated 1");
	free(many); free(pts);
	printf("PASS: retained-only lifetime, busy sections, software fence states, alias accounting, bounded traversal; %d refs balanced\n", ref_gets);
	return 0;
}
