// SPDX-License-Identifier: MIT
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

typedef uint64_t u64;
typedef u64 dma_addr_t;
#define LOONGGPU_PAGE_SHIFT 14
#define PAGE_SHIFT LOONGGPU_PAGE_SHIFT
#define LOONGGPU_PAGE_SIZE (1ull << LOONGGPU_PAGE_SHIFT)
#define PAGE_SIZE LOONGGPU_PAGE_SIZE
#define LOONGGPU_PTE_COUNT 2048
#define LOONGGPU_PTE_SIZE 8
#define LOONGGPU_VA_RANGE (1ull << 40)
#define LOONGGPU_VM_GART_SLICE (32ull << 20)
#define LOONGGPU_PTE_VALID 1
#define LOONGGPU_GEM_DOMAIN_VRAM 4
#define IS_ERR(p) ((uintptr_t)(p) >= (uintptr_t)-4095)
#define PTR_ERR(p) ((intptr_t)(p))
#define TTM_PL_SYSTEM 0
#define TTM_PL_TT 1
#define TTM_PL_VRAM 2
#define dev_info(...) ((void)0)
#define dev_err(...) ((void)0)
#define dev_warn_ratelimited(...) ((void)0)
/* Host model checks writes and cleanup, not device memory ordering. */
#define wmb() ((void)0)
struct ttm_resource { unsigned int mem_type; };
struct page { u64 dma; };
struct sg_table { u64 dma[8]; };
struct ttm_tt {
	u64 *dma_address;
	struct page **pages;
	struct sg_table *sg;
	u64 num_pages;
};
struct ttm_buffer_object { struct ttm_resource *resource; struct ttm_tt *ttm; };
struct loonggpu_bo {
	struct ttm_buffer_object tbo;
	u64 size;
	int pins, kmaps;
	u64 words[LOONGGPU_PTE_COUNT];
	void *kptr;
	bool is_iomem;
};
struct loonggpu_gart {
	bool ready;
	struct loonggpu_bo *bo;
	u64 table_size, words[8];
};
struct loonggpu_device { struct loonggpu_gart gart; };
struct loonggpu_vm_pt_plan { int unused; };
struct loonggpu_vm {
	struct loonggpu_device *adev;
	bool gart_identity, banned, needs_flush;
	u64 pt_gen;
	int pt_lock;
	u64 gart_base;
};
struct loonggpu_vm_pin { struct loonggpu_bo *bo; };
static struct loonggpu_vm_pin *test_pin;
static struct ttm_resource resident;
static struct loonggpu_bo leaf;
static int validate_error, pin_error, kmap_error, leaf_error, gart_error, lookup_error;
static int validates, bases, kmaps, writes, flushes, leaf_allocs, gart_writes;
static bool forbid_prepare;
static int wait_error;
static int create_error, allocated, io_clears;
static bool create_iomem;
static int loonggpu_bo_validate_gtt(struct loonggpu_bo *bo)
{
	assert(!bo->pins && !forbid_prepare);
	validates++;
	if (validate_error)
		return validate_error;
	resident.mem_type = TTM_PL_TT;
	bo->tbo.resource = &resident;
	return 0;
}
static int loonggpu_vm_pin_add(struct loonggpu_vm *vm, struct loonggpu_bo *bo,
			       struct loonggpu_vm_pin **out)
{
	assert(!forbid_prepare);
	assert(bo->tbo.resource && bo->tbo.resource->mem_type != TTM_PL_SYSTEM);
	if (pin_error)
		return pin_error;
	assert(!*out);
	*out = calloc(1, sizeof(**out));
	assert(*out);
	(*out)->bo = bo;
	bo->pins++;
	return 0;
}
static void loonggpu_vm_pin_remove(struct loonggpu_vm *vm,
				  struct loonggpu_vm_pin **owner)
{
	assert(*owner && (*owner)->bo->pins == 1);
	(*owner)->bo->pins--;
	free(*owner);
	*owner = NULL;
}
static u64 loonggpu_bo_pte_base(struct loonggpu_bo *bo)
{
	assert(bo->tbo.resource && bo->tbo.resource->mem_type != TTM_PL_SYSTEM);
	bases++;
	return 1ull << 48; /* VRAM allocation at offset zero. */
}
static int loonggpu_vm_pt_prepare_leaf(struct loonggpu_vm *vm,
				      struct loonggpu_vm_pt_plan *plan, u64 va)
{
	assert(!forbid_prepare && va < 8 * PAGE_SIZE);
	leaf_allocs++;
	return leaf_error && va == PAGE_SIZE ? -ENOMEM : 0;
}
static int loonggpu_vm_get_leaf(struct loonggpu_vm *vm, u64 va,
			       struct loonggpu_bo **out)
{
	if (lookup_error && va == PAGE_SIZE)
		return -ENOENT;
	assert(va < 8 * PAGE_SIZE);
	*out = &leaf;
	return 0;
}
static struct loonggpu_bo *loonggpu_bo_create(struct loonggpu_device *adev,
					     u64 size, u64 alignment, int domain)
{
	assert(size == PAGE_SIZE && alignment == PAGE_SIZE && domain == 4);
	if (create_error)
		return (void *)(intptr_t)create_error;
	struct loonggpu_bo *bo = calloc(1, sizeof(*bo));

	assert(bo);
	bo->size = size;
	bo->is_iomem = create_iomem;
	memset(bo->words, 0x5a, sizeof(bo->words));
	allocated++;
	return bo;
}
static int loonggpu_bo_pin(struct loonggpu_bo *bo)
{
	assert(!bo->pins);
	if (pin_error)
		return pin_error;
	bo->pins = 1;
	return 0;
}
static void loonggpu_bo_unpin(struct loonggpu_bo *bo)
{
	assert(bo->pins == 1 && !bo->kmaps && !bo->kptr);
	bo->pins = 0;
}
static void loonggpu_bo_free(struct loonggpu_bo *bo)
{
	assert(!bo->pins && !bo->kmaps && !bo->kptr);
	allocated--;
	free(bo);
}
static int loonggpu_bo_kmap_noresv(struct loonggpu_bo *bo)
{
	assert(bo->pins && !bo->kmaps);
	if (++kmaps == kmap_error)
		return -ENOMEM;
	bo->kmaps++;
	bo->kptr = bo->words;
	return 0;
}
static void loonggpu_bo_kunmap(struct loonggpu_bo *bo)
{
	assert(bo->pins && bo->kmaps == 1 && bo->kptr);
	bo->kmaps--;
	bo->kptr = NULL;
}
static void memset_io(void *ptr, int value, size_t len)
{
	io_clears++;
	memset(ptr, value, len);
}
static void loonggpu_bo_write64(struct loonggpu_bo *bo, unsigned int i, u64 value)
{
	assert(bo->kmaps && bo->kptr && i < LOONGGPU_PTE_COUNT);
	bo->words[i] = value;
	writes++;
}
static void loonggpu_bo_flush_writes(struct loonggpu_bo *bo, unsigned int i)
{
	assert(bo->kmaps && bo->kptr && i < LOONGGPU_PTE_COUNT);
	flushes++;
}
static u64 loonggpu_pte_encode(u64 addr, u64 flags) { return addr | flags; }
static u64 page_to_phys(struct page *p) { return p->dma; }
static int loonggpu_vm_sg_page_dma(struct sg_table *sg, u64 index, u64 *dma)
{
	if (!sg || index >= 8)
		return -EINVAL;
	*dma = sg->dma[index];
	return 0;
}
static int loonggpu_gart_bind(struct loonggpu_device *adev, u64 va, int n, u64 *dma)
{
	assert(va / PAGE_SIZE < 8 && n == 1);
	if (gart_error && va == PAGE_SIZE)
		return -EIO;
	adev->gart.words[va / PAGE_SIZE] = *dma | 1;
	gart_writes++;
	return 0;
}
static void loonggpu_gart_unbind(struct loonggpu_device *adev, u64 va, u64 n)
{
	assert(va / PAGE_SIZE + n <= 8);
	for (u64 i = 0; i < n; i++)
		adev->gart.words[va / PAGE_SIZE + i] = 0;
}
static void loonggpu_vm_ban(struct loonggpu_vm *vm) { vm->banned = true; }
static void mutex_lock(int *lock)
{
	assert(!*lock);
	*lock = 1;
}
static void mutex_unlock(int *lock)
{
	assert(*lock == 1);
	*lock = 0;
}
static int loonggpu_vm_wait_last_use(struct loonggpu_vm *vm)
{
	assert(vm->pt_lock);
	return wait_error;
}
#include "production.inc"

/* Compose the tested phases for individual prepare-failure cases. */
static int test_map(struct loonggpu_vm *vm, u64 va, struct loonggpu_bo *bo,
		    u64 offset, u64 range, u64 flags)
{
	int ret = loonggpu_vm_pte_prepare_locked(vm, NULL, va, bo, offset, range, &test_pin);

	if (ret)
		return ret;
	ret = loonggpu_vm_pte_map(vm, va, bo, offset, range, flags);
	if (ret)
		loonggpu_vm_pin_remove(vm, &test_pin);
	return ret;
}

int main(void)
{
	struct loonggpu_device adev = {.gart = {.ready = true, .bo = &leaf,
						.table_size = 8 * LOONGGPU_PTE_SIZE}};
	struct loonggpu_vm vm = {.adev = &adev};
	struct ttm_resource source = {.mem_type = TTM_PL_VRAM};
	u64 dma[4] = {0x80000, 0x94000, 0xa8000, 0xbc000};
	struct ttm_tt tt = {.dma_address = dma, .num_pages = 4};
	struct loonggpu_bo bo = {.tbo = {.resource = &source, .ttm = &tt},
				.size = 4 * PAGE_SIZE};

	for (int fail = 0; fail < 5; fail++) {
		struct loonggpu_bo *pt = NULL;

		create_error = fail == 0 ? -ENOMEM : 0;
		pin_error = fail == 1 ? -ENOSPC : 0;
		kmap_error = fail == 2 ? 1 : 0;
		create_iomem = fail == 4;
		kmaps = flushes = 0;
		int ret = loonggpu_vm_pt_bo_alloc(&vm, &pt);

		if (fail < 3) {
			assert(ret < 0 && !pt && !allocated);
		} else {
			assert(!ret && pt && allocated == 1);
			assert(pt->pins == 1 && pt->kmaps == 1 && pt->kptr);
			assert(flushes == 1);
			for (unsigned int i = 0; i < LOONGGPU_PTE_COUNT; i++)
				assert(!pt->words[i]);
			loonggpu_vm_pt_bo_free(pt);
			assert(!allocated);
		}
	}
	assert(io_clears == 1);
	puts("PASS: PT allocation prepares pinned, mapped, zeroed storage; failures never publish");
	create_error = pin_error = 0;
	kmaps = flushes = 0;
	kmap_error = 1; /* Runtime must not request another temporary mapping. */
	leaf.kmaps = leaf.pins = 1;
	leaf.kptr = leaf.words;
	leaf.words[7] = 0xdeadbeef;
	assert(!test_map(&vm, 0, &bo, 0, 2 * PAGE_SIZE, 8));
	assert(bo.pins == 1 && !validates && bases == 4 && writes == 2 && flushes == 2);
	assert(leaf.words[0] == ((1ull << 48) | 9));
	assert(leaf.words[1] == ((1ull << 48) + PAGE_SIZE + 9));
	loonggpu_vm_pin_remove(&vm, &test_pin);
	memset(leaf.words, 0, 2 * sizeof(u64));
	for (int mode = 0; mode < 2; mode++) {
		vm.gart_identity = mode;
		for (int fail = 0; fail < 5; fail++) {
			source.mem_type = TTM_PL_SYSTEM;
			bo.tbo.resource = fail & 1 ? NULL : &source;
			validates = bases = kmaps = writes = flushes = 0;
			leaf_allocs = gart_writes = 0;
			validate_error = fail == 1 ? -ENOSPC : 0;
			pin_error = fail == 2 ? -ENOMEM : 0;
			leaf_error = !mode && fail == 3;
			kmap_error = 1;
			gart_error = mode && fail == 3;
			dma[1] = fail == 4 ? 0 : 0x94000;
			int ret = test_map(&vm, 0, &bo, 0, 2 * PAGE_SIZE, 0);

			assert(validates == 1 && leaf.kmaps == 1 && leaf.kptr);
			assert(!vm.banned && !kmaps);
			if (!fail) {
				assert(!ret && bo.pins == 1 && !bases);
				u64 *pt = mode ? adev.gart.words : leaf.words;

				assert(pt[0] == 0x80001 && pt[1] == 0x94001);
				loonggpu_vm_pin_remove(&vm, &test_pin);
				assert(!loonggpu_vm_pte_clear_locked(&vm, 0, 2 * PAGE_SIZE));
				assert(!pt[0] && !pt[1] && !kmaps);
				assert(mode || flushes == writes);
			} else {
				assert(ret < 0 && !bo.pins);
				assert(!leaf.words[0] && !leaf.words[1]);
				assert(!adev.gart.words[0] && !adev.gart.words[1]);
				assert(!bases && !writes);
				/* A bad later DMA page cannot publish the earlier one. */
				if (fail != 3 || !mode)
					assert(!gart_writes);
				if (fail == 4)
					assert(!leaf_allocs);
			}
			assert(mode || flushes == writes);
			assert(leaf.words[7] == 0xdeadbeef);
		}
	}
	puts("PASS: VRAM zero offset; SYSTEM residency before pin; native/identity DMA mapping");
	puts("PASS: preparation errors write no leaf PTE; map/clear keep persistent CPU mappings");
	validate_error = pin_error = leaf_error = kmap_error = gart_error = 0;
	dma[1] = 0x94000;
	/* Exercise the actual phase boundary with all preparation forbidden. */
	for (int mode = 0; mode < 2; mode++) {
		vm.gart_identity = mode;
		writes = flushes = leaf_allocs = gart_writes = 0;
		assert(!loonggpu_vm_pte_prepare_locked(&vm, NULL, 0, &bo, 0, 2 * PAGE_SIZE, &test_pin));
		assert(bo.pins == 1 && !writes && !gart_writes);
		assert(leaf_allocs == (mode ? 0 : 2));
		forbid_prepare = true;
		validate_error = pin_error = -ENOMEM;
		leaf_error = kmap_error = 1;
		assert(!loonggpu_vm_pte_map(&vm, 0, &bo, 0, 2 * PAGE_SIZE, 8));
		assert(!vm.pt_lock && vm.needs_flush);
		assert(!loonggpu_vm_pte_clear_locked(&vm, 0, 2 * PAGE_SIZE));
		assert(bo.pins == 1 && !kmaps && leaf.words[7] == 0xdeadbeef);
		loonggpu_vm_pin_remove(&vm, &test_pin);
		forbid_prepare = false;
		validate_error = pin_error = leaf_error = kmap_error = 0;
	}
	puts("PASS: prepared native/identity writes acquire no pins, mappings or child tables");
	/* Cancellation preserves pre-existing translations and drops only its pin. */
	vm.gart_identity = false;
	leaf.words[0] = 0x55550009;
	leaf.words[1] = 0x77770009;
	writes = 0;
	assert(!loonggpu_vm_pte_prepare_locked(&vm, NULL, 0, &bo, 0, 2 * PAGE_SIZE, &test_pin));
	loonggpu_vm_pin_remove(&vm, &test_pin);
	assert(!writes && leaf.words[0] == 0x55550009 && leaf.words[1] == 0x77770009);
	leaf.words[0] = leaf.words[1] = 0;
	/* An unexpected missing prepared leaf still withdraws earlier writes. */
	lookup_error = 1;
	writes = flushes = 0;
	assert(test_map(&vm, 0, &bo, 0, 2 * PAGE_SIZE, 0) == -ENOENT);
	assert(!bo.pins && !leaf.words[0] && !leaf.words[1]);
	assert(writes == 2 && flushes == writes && !vm.banned);
	lookup_error = 0;
	puts("PASS: cancellation preserves translations; failed apply withdraws its writes");
	/* Exact resolver branches: DMA wins over pages/sg; no address is invented. */
	struct page page = {.dma = 0x100000};
	struct page *pages[4] = {&page};
	struct sg_table sg = {.dma = {0x180000}};
	u64 resolved;

	tt.pages = pages;
	tt.sg = &sg;
	assert(!loonggpu_vm_pte_address(&bo, 0, &resolved) && resolved == dma[0]);
	tt.dma_address = NULL;
	assert(!loonggpu_vm_pte_address(&bo, 0, &resolved) && resolved == page.dma);
	tt.pages = NULL;
	assert(!loonggpu_vm_pte_address(&bo, 0, &resolved) && resolved == sg.dma[0]);
	tt.sg = NULL;
	tt.pages = pages;
	assert(loonggpu_vm_pte_address(&bo, PAGE_SIZE, &resolved) == -EINVAL);
	tt.pages = NULL;
	tt.dma_address = dma;
	/* A rejected GART state/capacity must not alter another client's slice. */
	vm.gart_identity = true;
	for (int fail = 0; fail < 3; fail++) {
		adev.gart.ready = fail != 0;
		adev.gart.bo = fail == 1 ? NULL : &leaf;
		adev.gart.table_size = fail == 2 ? LOONGGPU_PTE_SIZE : 8 * LOONGGPU_PTE_SIZE;
		gart_writes = 0;
		assert(loonggpu_vm_pte_prepare_locked(&vm, NULL, 0, &bo, 0,
						     2 * PAGE_SIZE, &test_pin) == -EINVAL);
		assert(!bo.pins && !gart_writes);
	}
	adev.gart.ready = true;
	adev.gart.bo = &leaf;
	adev.gart.table_size = 8 * LOONGGPU_PTE_SIZE;
	assert(loonggpu_vm_pte_prepare_locked(&vm, NULL, 0, &bo, 1, PAGE_SIZE, &test_pin) == -EINVAL);
	assert(!bo.pins);

	assert(test_map(&vm, UINT64_MAX - PAGE_SIZE + 1,
					 &bo, 0, 2 * PAGE_SIZE, 0) == -EINVAL);
	assert(test_map(&vm, 0, &bo, bo.size,
					 PAGE_SIZE, 0) == -EINVAL);
	wait_error = -EIO;
	writes = 0;
	assert(loonggpu_vm_pte_map(&vm, 0, &bo, 0, PAGE_SIZE, 8) == -EIO);
	assert(!vm.pt_lock && !writes);
	assert(!bo.pins && leaf.kmaps == 1 && leaf.kptr && !kmaps);
	puts("PASS: VA overflow and BO bounds cannot publish or retain a pin");
	return 0;
}
