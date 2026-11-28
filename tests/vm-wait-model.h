/* SPDX-License-Identifier: MIT */
/* Transaction fixtures model completion delivery; vm-wait-v2 separately runs
 * the actual notifier with real pthread races and ownership checks. */
struct loonggpu_vm_wait_state { unsigned int refs, active; };
struct loonggpu_vm_waiter { struct dma_fence *target; };
static inline struct loonggpu_vm_wait_state *loonggpu_vm_wait_alloc(void)
{
	struct loonggpu_vm_wait_state *s = calloc(1, sizeof(*s));
	assert(s); s->refs = 1; return s;
}
static inline void loonggpu_vm_wait_put(struct loonggpu_vm_wait_state *s)
{
	if (s && !--s->refs) { assert(!s->active); free(s); }
}
static inline void loonggpu_vm_wait_source_begin(struct loonggpu_vm_wait_state *s)
{
	assert(s && s->refs); s->refs++; s->active++;
}
static inline void loonggpu_vm_wait_source_end(struct loonggpu_vm_wait_state *s, int error)
{
	(void)error; assert(s && s->active); s->active--; loonggpu_vm_wait_put(s);
}
static inline void loonggpu_vm_waiter_init(struct loonggpu_vm_waiter *w) { w->target = NULL; }
static inline int test_vm_wait_prepare(struct loonggpu_vm *vm, struct loonggpu_vm_waiter *w)
{
	w->target = vm->mapping_fence;
	if (w->target && !dma_fence_get_status(w->target)) return 1;
	struct dma_resv *resv = vm->gpuvm.r_obj->resv;
	w->target = NULL;
	for (unsigned int i = 0; i < resv->count; i++)
		if (!dma_fence_get_status(resv->fences[i])) { w->target = resv->fences[i]; return 1; }
	return 0;
}
#define loonggpu_vm_wait_prepare(state, w) ((void)(state), test_vm_wait_prepare(vm, w))
static inline int loonggpu_vm_wait_sleep(struct loonggpu_vm_waiter *w)
{
	assert(w->target);
	int ret = dma_fence_wait(w->target, true);
	if (!ret) { ret = dma_fence_get_status(w->target); ret = ret > 0 ? 0 : ret ?: -EAGAIN; }
	return ret;
}
static inline void loonggpu_vm_wait_finish(struct loonggpu_vm_wait_state *s, struct loonggpu_vm_waiter *w)
{ (void)s; (void)w; }
