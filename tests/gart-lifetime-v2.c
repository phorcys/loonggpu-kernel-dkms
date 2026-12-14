// SPDX-License-Identifier: MIT
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
typedef uint64_t u64;
typedef uint32_t u32;
typedef u64 dma_addr_t;
#define atomic64_t atomic_ulong
#define __rcu
#define LOONGGPU_PAGE_SHIFT 14
#define LOONGGPU_PAGE_SIZE (1ULL << LOONGGPU_PAGE_SHIFT)
#define LOONGGPU_PTE_SIZE 8
#define LOONGGPU_PTE_VALID 1
#define LOONGGPU_PTE_WRITEABLE 8
#define LOONGGPU_GEM_DOMAIN_VRAM 1
#define IS_ERR(p) ((uintptr_t)(p) >= (uintptr_t)-4095)
#define PTR_ERR(p) ((long)(p))
#define ERR_PTR(e) ((void *)(intptr_t)(e))
#define dev_err(...) ((void)0)
#define pr_info(...) ((void)0)
/* Model the ordering of published table initialization. */
#define wmb() atomic_thread_fence(memory_order_seq_cst)
#define atomic64_set(p, v) atomic_store(p, v)
#define atomic64_inc(p) atomic_fetch_add(p, 1)
static bool test_warn(bool v) { return v; }
#define WARN_ON_ONCE(v) test_warn(v)
struct mutex { bool initialized; };
static void mutex_init(struct mutex *m) { m->initialized = true; }
struct dma_fence { int refs; };
static void dma_fence_put(struct dma_fence *f)
{
	if (f)
		assert(f->refs-- > 0);
}
struct ttm_buffer_object { bool locked, pin_count; };
struct loonggpu_bo {
	struct ttm_buffer_object tbo;
	void *kptr, *storage;
	size_t size;
	unsigned int id;
};
#include "gart-type.inc"
struct loonggpu_device { struct loonggpu_gart gart; struct { void *dev; } drm; };
static struct loonggpu_device adev;
static unsigned int alloc_count, live, fail_stage, stages;
static bool signal_pending;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static unsigned int readers, captured;
static _Thread_local bool in_reader, has_table;
static bool pause_access, access_paused, resume_access, grace_waiting, fini_done;
static unsigned int writes, flushes;
static void rcu_read_lock(void)
{
	pthread_mutex_lock(&lock);
	assert(!in_reader);
	in_reader = true;
	readers++;
	pthread_mutex_unlock(&lock);
}
static struct loonggpu_bo *dereference(struct loonggpu_bo **p)
{
	pthread_mutex_lock(&lock);
	assert(in_reader && !has_table);
	struct loonggpu_bo *bo = *p;

	if (bo) {
		captured++;
		has_table = true;
	}
	pthread_mutex_unlock(&lock);
	return bo;
}
#define rcu_dereference(p) dereference(&(p))
static void publish(struct loonggpu_bo **p, struct loonggpu_bo *bo)
{
	pthread_mutex_lock(&lock);
	if (bo) {
		assert(adev.gart.ready && bo->kptr && bo->tbo.pin_count);
		assert(adev.gart.dummy && adev.gart.dummy->tbo.pin_count);
		for (size_t i = 0; i < bo->size; i++)
			assert(!((unsigned char *)bo->kptr)[i]);
	}
	*p = bo;
	pthread_cond_broadcast(&changed);
	pthread_mutex_unlock(&lock);
}
#define rcu_assign_pointer(p, v) publish(&(p), (v))
static void rcu_read_unlock(void)
{
	pthread_mutex_lock(&lock);
	assert(in_reader && readers);
	if (has_table) {
		captured--;
		has_table = false;
	}
	in_reader = false;
	readers--;
	pthread_cond_broadcast(&changed);
	pthread_mutex_unlock(&lock);
}
static void synchronize_rcu(void)
{
	pthread_mutex_lock(&lock);
	assert(!in_reader && !adev.gart.active_bo);
	grace_waiting = true;
	pthread_cond_broadcast(&changed);
	while (readers)
		pthread_cond_wait(&changed, &lock);
	pthread_mutex_unlock(&lock);
}
static bool fail_next(void) { return ++stages == fail_stage; }
static struct loonggpu_bo *create(size_t size)
{
	assert(!adev.gart.active_bo);
	if (fail_next())
		return ERR_PTR(-ENOMEM);
	struct loonggpu_bo *bo = calloc(1, sizeof(*bo));

	assert(bo);
	bo->storage = malloc(size);
	assert(bo->storage);
	memset(bo->storage, 0xab, size);
	bo->size = size;
	bo->id = ++alloc_count;
	live++;
	return bo;
}
static struct loonggpu_bo *loonggpu_bo_create_topdown(struct loonggpu_device *a,
						    u64 size, u64 align, int domain)
{
	return create(size);
}
static struct loonggpu_bo *loonggpu_bo_create(struct loonggpu_device *a,
					   u64 size, u64 align, int domain)
{
	return create(size);
}
static int loonggpu_bo_kmap_noresv(struct loonggpu_bo *bo)
{
	if (fail_next())
		return -ENOMEM;
	bo->kptr = bo->storage;
	return 0;
}
static void loonggpu_bo_kunmap(struct loonggpu_bo *bo)
{
	pthread_mutex_lock(&lock);
	assert(!captured && !adev.gart.active_bo);
	bo->kptr = NULL;
	pthread_mutex_unlock(&lock);
}
static void loonggpu_bo_free(struct loonggpu_bo *bo)
{
	assert(!bo->tbo.pin_count && !bo->tbo.locked && !bo->kptr && live);
	free(bo->storage);
	free(bo);
	live--;
}
static int ttm_bo_reserve(struct ttm_buffer_object *bo, bool intr, bool nowait, void *ctx)
{
	assert(!in_reader && !bo->locked);
	if ((!bo->pin_count && fail_next()) || (bo->pin_count && signal_pending && intr))
		return -EBUSY;
	bo->locked = true;
	return 0;
}
static void ttm_bo_pin(struct ttm_buffer_object *bo)
{
	assert(bo->locked && !bo->pin_count); bo->pin_count = true;
}
static void ttm_bo_unpin(struct ttm_buffer_object *bo)
{
	assert(bo->locked && bo->pin_count); bo->pin_count = false;
}
static void ttm_bo_unreserve(struct ttm_buffer_object *bo)
{
	assert(bo->locked); bo->locked = false;
}
static u64 loonggpu_bo_gpu_offset(struct loonggpu_bo *bo) { return bo->id * 0x4000; }
static u64 loonggpu_pte_encode(u64 addr, u64 flags) { return addr | flags; }
static void access_table(struct loonggpu_bo *bo, unsigned int index)
{
	pthread_mutex_lock(&lock);
	assert(in_reader && has_table && bo->kptr && index < bo->size / 8);
	if (pause_access && !access_paused) {
		access_paused = true;
		pthread_cond_broadcast(&changed);
		while (!resume_access)
			pthread_cond_wait(&changed, &lock);
	}
	pthread_mutex_unlock(&lock);
}
static u64 loonggpu_bo_read64(struct loonggpu_bo *bo, unsigned int index)
{
	access_table(bo, index);
	return ((u64 *)bo->kptr)[index];
}
static void loonggpu_bo_write64(struct loonggpu_bo *bo, unsigned int index, u64 value)
{
	access_table(bo, index);
	((u64 *)bo->kptr)[index] = value;
	writes++;
}
static void loonggpu_bo_flush_writes(struct loonggpu_bo *bo, unsigned int index)
{
	access_table(bo, index); flushes++;
}
static void loonggpu_bo_zero_pt(struct loonggpu_bo *bo, size_t bytes)
{
	assert(bytes <= bo->size);
	memset(bo->kptr, 0, bytes);
}
void loonggpu_gart_fini(struct loonggpu_device *a);
#include "production.inc"
static void reset(unsigned int fail)
{
	assert(!live && !readers && !captured);
	memset(&adev, 0, sizeof(adev));
	fail_stage = fail; stages = alloc_count = writes = flushes = 0;
	pause_access = access_paused = resume_access = grace_waiting = fini_done = false;
	signal_pending = false;
}
static void *retire(void *unused)
{
	loonggpu_gart_fini(&adev);
	pthread_mutex_lock(&lock); fini_done = true;
	pthread_cond_broadcast(&changed); pthread_mutex_unlock(&lock);
	return NULL;
}
static void *accessor(void *kind)
{
	u64 dma = 0x18000;

	switch ((uintptr_t)kind) {
	case 0:
		assert(!loonggpu_gart_bind(&adev, 0, 1, &dma));
		break;
	case 1:
		loonggpu_gart_unbind(&adev, 0, 1);
		break;
	case 2:
		assert(loonggpu_gart_read_pte(&adev, 0));
		break;
	case 3:
		assert(loonggpu_gart_mapped(&adev, 0, 1));
		break;
	}
	return NULL;
}
int main(void)
{
	alarm(18);
	for (unsigned int failure = 1; failure <= 6; failure++) {
		reset(failure);
		assert(loonggpu_gart_init(&adev) < 0);
		assert(!adev.gart.active_bo && !adev.gart.ready && !live);
		loonggpu_gart_fini(&adev);
	}
	puts("PASS: six init allocation/map/pin failures never publish a table");
	reset(0);
	assert(!loonggpu_gart_init(&adev));
	u64 dma[2] = {0x20000, 0x24000};

	assert(!loonggpu_gart_bind(&adev, 0, 2, dma));
	assert(loonggpu_gart_read_pte(&adev, 0) == 0x20009);
	assert(loonggpu_gart_mapped(&adev, 0, 2));
	assert(adev.gart.bo->size == 256 * 1024);
	assert(adev.gart.usable_ptes == 16384);
	u64 last = LOONGGPU_GART_WINDOW - LOONGGPU_PAGE_SIZE;
	assert(!loonggpu_gart_bind(&adev, last, 1, dma));
	assert(loonggpu_gart_read_pte(&adev, last) == 0x20009);
	unsigned int old_writes = writes;
	u64 gen = atomic_load(&adev.gart.table_gen);
	u64 bad[] = {0, 0x20001, 1ULL << 40, 1ULL << 48, UINT64_MAX};
	for (unsigned int i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		u64 batch[] = {0x40000, bad[i]};

		assert(loonggpu_gart_bind(&adev, 0, 2, batch) == -EINVAL);
		assert(loonggpu_gart_read_pte(&adev, 0) == 0x20009);
		assert(loonggpu_gart_read_pte(&adev, 16384) == 0x24009);
		assert(atomic_load(&adev.gart.table_gen) == gen);
	}
	assert(loonggpu_gart_bind(&adev, 0, 1, NULL) == -EINVAL);
	assert(loonggpu_gart_bind(&adev, 0, 0, dma) == -EINVAL);
	assert(loonggpu_gart_bind(&adev, last, 2, dma) == -EINVAL);
	assert(!loonggpu_gart_mapped(&adev, last, 2));
	loonggpu_gart_unbind(&adev, last, 2);
	assert(!((u64 *)adev.gart.table)[adev.gart.usable_ptes]);

	assert(loonggpu_gart_bind(&adev, 1, 1, dma) == -EINVAL);
	assert(loonggpu_gart_bind(&adev, LOONGGPU_GART_WINDOW, 1, dma) == -EINVAL);
	assert(!loonggpu_gart_mapped(&adev, UINT64_MAX, 1));
	assert(!loonggpu_gart_read_pte(&adev, LOONGGPU_GART_WINDOW));
	loonggpu_gart_unbind(&adev, 1, 1);
	assert(writes == old_writes);
	loonggpu_gart_unbind(&adev, 0, 2);
	assert(loonggpu_gart_read_pte(&adev, 0) == (adev.gart.dummy_addr | 9));
	signal_pending = true;
	loonggpu_gart_fini(&adev);
	assert(!live && !adev.gart.active_bo && !adev.gart.bo && !adev.gart.dummy);
	signal_pending = false;
	assert(!loonggpu_gart_init(&adev) && live == 2);
	loonggpu_gart_fini(&adev);
	assert(!live);
	puts("PASS: bounded PTE edits/readback; pending signal cannot leave final GART pins");
	for (uintptr_t kind = 0; kind < 4; kind++) {
		pthread_t reader, finalizer;

		reset(0);
		assert(!loonggpu_gart_init(&adev));
		assert(!loonggpu_gart_bind(&adev, 0, 2, dma));
		pause_access = true;
		assert(!pthread_create(&reader, NULL, accessor, (void *)kind));
		pthread_mutex_lock(&lock);
		while (!access_paused)
			pthread_cond_wait(&changed, &lock);
		pthread_mutex_unlock(&lock);
		assert(!pthread_create(&finalizer, NULL, retire, NULL));
		pthread_mutex_lock(&lock);
		while (!grace_waiting && !fini_done)
			pthread_cond_wait(&changed, &lock);
		assert(grace_waiting && !fini_done && live == 2 && !adev.gart.active_bo);
		pthread_mutex_unlock(&lock);
		assert(loonggpu_gart_bind(&adev, 0, 1, dma) == -EINVAL);
		assert(!loonggpu_gart_mapped(&adev, 0, 1));
		assert(!loonggpu_gart_read_pte(&adev, 0));
		loonggpu_gart_unbind(&adev, 0, 1);
		pthread_mutex_lock(&lock); resume_access = true;
		pthread_cond_broadcast(&changed); pthread_mutex_unlock(&lock);
		assert(!pthread_join(reader, NULL) && !pthread_join(finalizer, NULL));
		assert(!live && fini_done && !readers);
	}
	puts("PASS: captured bind/unbind/read/mapped readers precede free; late access rejected");
	return 0;
}
