// SPDX-License-Identifier: MIT
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint64_t u64;
typedef uint32_t u32;
typedef uint8_t u8;
#include "../include/uapi/drm/loonggpu_drm.h"
#define LOONGGPU_PAGE_SHIFT 14
#define LOONGGPU_PAGE_SIZE (1ULL << LOONGGPU_PAGE_SHIFT)
#define LOONGGPU_PTE_COUNT 2048
#define LOONGGPU_PTE_SIZE 8
#define LOONGGPU_VM_GART_SLICE (32ULL << 20)
#define GFP_KERNEL 0
#define PAGE_SHIFT LOONGGPU_PAGE_SHIFT
#define TTM_PL_VRAM 2
#define TTM_PL_TT 1
#define LOONGGPU_PTE_VALID 1
#define container_of(p, type, member) ((type *)((char *)(p) - offsetof(type, member)))
#define min_t(t, a, b) ((t)(a) < (t)(b) ? (t)(a) : (t)(b))
typedef u64 dma_addr_t;
struct ttm_resource { unsigned int mem_type; };
struct page { u64 physical; };
struct sg_table { u64 *dma; u64 count; };
struct ttm_tt { u64 *dma_address; struct page **pages; struct sg_table *sg; u64 num_pages; };
static u64 page_to_phys(struct page *p) { return p->physical; }
static int loonggpu_vm_sg_page_dma(struct sg_table *sg, u64 index, dma_addr_t *dma)
{
	if (!sg || index >= sg->count) return -EINVAL;
	*dma = sg->dma[index];
	return 0;
}
static u64 loonggpu_pte_encode(u64 addr, u64 flags) { return (addr & ~(LOONGGPU_PAGE_SIZE - 1)) | flags; }
#define rcu_read_lock() ((void)0)
#define rcu_read_unlock() ((void)0)
#define rcu_dereference(p) (p)
#define DIV_ROUND_UP_ULL(n, d) (((n) + (d) - 1) / (d))
#define WARN_ON_ONCE(x) ({ bool bad = (x); assert(!bad); bad; })
struct mutex { bool held; };
#define lockdep_assert_held(m) assert((m)->held)
static void mutex_lock(struct mutex *m) { assert(!m->held); m->held = true; }
static void mutex_unlock(struct mutex *m)
{
	assert(m->held);
	m->held = false;
}
struct drm_gem_object { int refs; };
struct loonggpu_bo {
	struct { struct drm_gem_object base; struct ttm_resource *resource; struct ttm_tt *ttm; } tbo;
	u64 vram_base;
	u64 size;
	void *kptr;
	u64 entries[LOONGGPU_PTE_COUNT];
};
struct loonggpu_gart { struct loonggpu_bo *bo, *active_bo; u64 usable_ptes; };
struct loonggpu_device { struct loonggpu_gart gart; };
struct drm_gpuva {
	struct { u64 addr, range; } va;
	struct { struct drm_gem_object *obj; u64 offset; } gem;
};
struct loonggpu_vm_gpuva { struct drm_gpuva base; u64 pte_flags; };
struct dma_fence { int refs, status; };
struct loonggpu_vm {
	struct mutex lock, pt_lock;
	struct loonggpu_device *adev;
	u64 mapping_seq, last_destructive_seq, installed_seq, gart_base;
	struct dma_fence *mapping_fence, *update_fence;
	bool gart_identity;
	int gpuvm;
};
struct loonggpu_ring { int unused; };
#include "types.inc"

static struct loonggpu_device dev;
static struct loonggpu_vm vm;
static struct loonggpu_bo source, other, leaf, gart;
static struct loonggpu_vm_gpuva mapping, second;
static u64 source_dma[LOONGGPU_PTE_COUNT], other_dma[LOONGGPU_PTE_COUNT];
static struct ttm_resource source_res, other_res;
static struct ttm_tt source_tt, other_tt;
static u64 loonggpu_bo_pte_base(struct loonggpu_bo *bo) { return bo->vram_base; }
static unsigned char pixels[4 * LOONGGPU_PAGE_SIZE];
static unsigned int allocations, allocs, reads, lookups, emits, emitted_dw;
static bool fail_alloc, hole, adjacent, prohibit_lookup, missing_leaf, no_exec;
static const u32 *emitted;
static void *kvcalloc(size_t n, size_t size, int flags)
{
	void *p;

	allocs++;
	if (fail_alloc)
		return NULL;
	p = calloc(n, size);
	assert(p);
	allocations++;
	return p;
}
static void kvfree(void *p)
{
	if (p)
		assert(allocations-- > 0);
	free(p);
}
static struct loonggpu_bo *loonggpu_bo_from_obj(struct drm_gem_object *obj)
{
	return (struct loonggpu_bo *)((char *)obj - offsetof(struct loonggpu_bo, tbo.base));
}
static void drm_gem_object_get(struct drm_gem_object *obj) { assert(obj->refs > 0); obj->refs++; }
static void drm_gem_object_put(struct drm_gem_object *obj) { assert(obj->refs-- > 0); }
static struct dma_fence *dma_fence_get(struct dma_fence *f)
{
	if (f)
		f->refs++;
	return f;
}
static int dma_fence_get_status(struct dma_fence *f) { return f->status; }
static bool loonggpu_vm_range_has_access(struct loonggpu_vm *v, u64 addr,
					u64 bytes, u32 access_flags)
{
	assert(!prohibit_lookup && v->lock.held);
	lookups++;
	assert(access_flags == DRM_LOONGGPU_VM_BIND_EXEC);
	return !no_exec && !hole && addr < sizeof(source_dma) / sizeof(u64) * LOONGGPU_PAGE_SIZE &&
		bytes && bytes <= sizeof(source_dma) / sizeof(u64) * LOONGGPU_PAGE_SIZE - addr;
}
static struct drm_gpuva *loonggpu_vm_va_find(struct loonggpu_vm *v, u64 addr)
{
	assert(!prohibit_lookup && v->lock.held);
	lookups++;
	struct drm_gpuva *va = &mapping.base;
	if (adjacent && addr >= second.base.va.addr)
		va = &second.base;
	return addr >= va->va.addr && addr - va->va.addr < va->va.range ? va : NULL;
}
static struct drm_gpuva *drm_gpuva_find(int *v, u64 addr, u64 bytes)
{
	assert(!prohibit_lookup);
	lookups++;
	if (adjacent || addr < mapping.base.va.addr ||
	    bytes > mapping.base.va.range - (addr - mapping.base.va.addr))
		return NULL;
	return &mapping.base;
}
static int loonggpu_vm_get_leaf(struct loonggpu_vm *v, u64 va, struct loonggpu_bo **out)
{
	assert(v->lock.held && v->pt_lock.held && !v->gart_identity);
	if (missing_leaf)
		return -ENOENT;
	*out = &leaf;
	return 0;
}
static u64 loonggpu_bo_read64(struct loonggpu_bo *bo, unsigned int index)
{
	assert(vm.lock.held && vm.pt_lock.held && index < LOONGGPU_PTE_COUNT);
	reads++;
	return bo->entries[index];
}
static int loonggpu_bo_kmap_noresv(struct loonggpu_bo *bo)
{
	assert(bo == &source && bo->tbo.base.refs > 0);
	return 0;
}
static int loonggpu_ring_emit(struct loonggpu_ring *ring, const u32 *data, unsigned int dw)
{
	emits++;
	emitted = data;
	emitted_dw = dw;
	return 0;
}
#include "production.inc"

static void reset(void)
{
	assert(!allocations);
	memset(&source, 0, sizeof(source));
	memset(&other, 0, sizeof(other));
	memset(&leaf, 0, sizeof(leaf));
	memset(&gart, 0, sizeof(gart));
	dev.gart = (struct loonggpu_gart){
		.bo = &gart, .active_bo = &gart, .usable_ptes = sizeof(gart.entries) / LOONGGPU_PTE_SIZE,
	};
	vm = (struct loonggpu_vm){ .lock.held = true, .adev = &dev,
		.mapping_seq = 5, .installed_seq = 5 };
	source.tbo.base.refs = other.tbo.base.refs = 1;
	source.size = other.size = sizeof(pixels);
	source_res.mem_type = other_res.mem_type = TTM_PL_TT;
	source_tt = (struct ttm_tt){.dma_address = source_dma, .num_pages = LOONGGPU_PTE_COUNT};
	other_tt = (struct ttm_tt){.dma_address = other_dma, .num_pages = LOONGGPU_PTE_COUNT};
	source.tbo.resource = &source_res; source.tbo.ttm = &source_tt;
	other.tbo.resource = &other_res; other.tbo.ttm = &other_tt;
	source.vram_base = 0x800000; other.vram_base = 0xa00000;
	source.kptr = pixels;
	mapping = (struct loonggpu_vm_gpuva){ .base = {
		.va = { LOONGGPU_PAGE_SIZE, 3 * LOONGGPU_PAGE_SIZE },
		.gem = { &source.tbo.base, LOONGGPU_PAGE_SIZE } }, .pte_flags = 8 };
	second = (struct loonggpu_vm_gpuva){ .base = {
		.va = { 2 * LOONGGPU_PAGE_SIZE, 2 * LOONGGPU_PAGE_SIZE },
		.gem = { &other.tbo.base, 0 } }, .pte_flags = 8 };
	for (unsigned int i = 0; i < LOONGGPU_PTE_COUNT; i++) {
		source_dma[i] = 0x800000ULL + (u64)i * LOONGGPU_PAGE_SIZE;
		other_dma[i] = 0xa00000ULL + (u64)i * LOONGGPU_PAGE_SIZE;
		leaf.entries[i] = source_dma[i] | 9;
	}
	allocs = reads = lookups = emits = emitted_dw = 0;
	emitted = NULL;
	fail_alloc = hole = adjacent = prohibit_lookup = missing_leaf = no_exec = false;
}
static int check(struct loonggpu_vm_ib_snapshot *snapshot)
{
	int ret;

	mutex_lock(&vm.pt_lock);
	ret = loonggpu_vm_ib_check(&vm, snapshot);
	mutex_unlock(&vm.pt_lock);
	return ret;
}
static int state_check(struct loonggpu_vm_exec_state *state)
{
	int ret;

	mutex_lock(&vm.pt_lock);
	ret = loonggpu_vm_exec_check(&vm, state);
	mutex_unlock(&vm.pt_lock);
	return ret;
}

static void backing_changes(void)
{
	const u32 page_dw = LOONGGPU_PAGE_SIZE / sizeof(u32);
	for (unsigned placement = 0; placement < 4; placement++) {
		reset();
		struct loonggpu_vm_ib_snapshot snapshot = {0};
		assert(!loonggpu_vm_ib_capture(&vm, LOONGGPU_PAGE_SIZE, page_dw + 1, &snapshot));
		u64 initial = snapshot.pages[0].pte_at_capture;
		struct page ram[3] = {{0}, {0x1800000}, {0x1c00000}};
		struct page *pages[] = {ram, ram + 1, ram + 2};
		u64 dma[] = {0, 0x2800000, 0x2c00000};
		struct sg_table sg = {.dma = dma, .count = 3};
		u64 expected[2];
		if (placement == 0) {
			source_dma[1] = 0x3800000;
			source_dma[2] = 0x3c00000;
			expected[0] = source_dma[1] | 9;
			expected[1] = source_dma[2] | 9;
		} else if (placement == 1) {
			source_res.mem_type = TTM_PL_VRAM;
			source.vram_base = (1ULL << 48) | 0x4800000;
			expected[0] = source.vram_base + LOONGGPU_PAGE_SIZE + 9;
			expected[1] = source.vram_base + 2 * LOONGGPU_PAGE_SIZE + 9;
		} else if (placement == 2) {
			source_tt.dma_address = NULL;
			source_tt.pages = pages;
			source_tt.num_pages = 3;
			expected[0] = ram[1].physical | 9;
			expected[1] = ram[2].physical | 9;
		} else {
			source_tt.dma_address = NULL;
			source_tt.sg = &sg;
			source_tt.num_pages = 3;
			expected[0] = dma[1] | 9;
			expected[1] = dma[2] | 9;
		}
		/* A backing change is not enough: every installed page must agree.
		 * The real migration/rebind synchronization is outside this fixture. */
		assert(check(&snapshot) == -EINVAL);
		leaf.entries[1] = expected[0];
		assert(check(&snapshot) == -EINVAL);
		leaf.entries[2] = expected[1];
		assert(!check(&snapshot));
		assert(snapshot.pages[0].pte_at_capture == initial);
		/* New logical state cannot change the captured owner or permission. */
		mapping.base.gem.obj = &other.tbo.base;
		mapping.base.gem.offset = 0;
		mapping.pte_flags = 0;
		prohibit_lookup = true;
		assert(!check(&snapshot));
		leaf.entries[2] ^= 8;
		assert(check(&snapshot) == -EINVAL);
		loonggpu_vm_ib_fini(&snapshot);
		assert(source.tbo.base.refs == 1 && other.tbo.base.refs == 1 && !allocations);
	}

	reset();
	struct loonggpu_vm_ib_snapshot snapshot = {0};
	/* The final page reads only one dword. No whole-page tail is required. */
	source.size = 2 * LOONGGPU_PAGE_SIZE + 4;
	assert(!loonggpu_vm_ib_capture(&vm, LOONGGPU_PAGE_SIZE, page_dw + 1, &snapshot));
	loonggpu_vm_ib_fini(&snapshot);
	source.size--;
	assert(loonggpu_vm_ib_capture(&vm, LOONGGPU_PAGE_SIZE, page_dw + 1, &snapshot) == -EINVAL);
	assert(source.tbo.base.refs == 1 && !allocations);

	reset();
	assert(!loonggpu_vm_ib_capture(&vm, LOONGGPU_PAGE_SIZE, page_dw + 1, &snapshot));
	source_dma[2] = 0;
	leaf.entries[2] = 0;
	assert(check(&snapshot) == -EINVAL); /* Missing backing never equals an empty PTE. */
	loonggpu_vm_ib_fini(&snapshot);
	assert(source.tbo.base.refs == 1 && !allocations);
	puts("PASS: four modeled backing replacements require full rebind; immutable owner/flags, exact tail and partial cleanup");
}

static void current_mapping_expectation(void)
{
	reset();
	assert(loonggpu_vm_expected_pte(&vm, LOONGGPU_PAGE_SIZE) == (source_dma[1] | 9));
	mapping.pte_flags = 0;
	assert(loonggpu_vm_expected_pte(&vm, LOONGGPU_PAGE_SIZE) == (source_dma[1] | 1));
	mapping.base.gem.offset = UINT64_MAX - LOONGGPU_PAGE_SIZE / 2;
	assert(!loonggpu_vm_expected_pte(&vm, 2 * LOONGGPU_PAGE_SIZE));
	mapping.base.gem.offset = source.size;
	assert(!loonggpu_vm_expected_pte(&vm, LOONGGPU_PAGE_SIZE));
	mapping.base.gem.obj = NULL;
	assert(!loonggpu_vm_expected_pte(&vm, LOONGGPU_PAGE_SIZE));
	puts("PASS: actual diagnostic expectation preserves mapping flags and rejects invalid offsets/owners");
}

int main(void)
{
	backing_changes();
	current_mapping_expectation();
	struct loonggpu_vm_ib_snapshot snapshot = {};
	const u32 page_dw = LOONGGPU_PAGE_SIZE / sizeof(u32);

	for (unsigned int scenario = 0; scenario < 8; scenario++) {
		reset();
		if (scenario == 0)
			hole = true;
		if (scenario == 1)
			source_dma[2] = 0;
		if (scenario == 2)
			leaf.entries[2] ^= 8; /* Later page attribute error. */
		if (scenario == 3)
			fail_alloc = true;
		if (scenario == 4)
			missing_leaf = true;
		if (scenario == 5)
			mapping.base.gem.offset = UINT64_MAX - LOONGGPU_PAGE_SIZE / 2;
		if (scenario == 6)
			mapping.base.gem.offset = source.size;
		if (scenario == 7)
			no_exec = true;
		assert(loonggpu_vm_ib_capture(&vm, LOONGGPU_PAGE_SIZE, page_dw + 1,
			&snapshot) == (scenario == 3 ? -ENOMEM : -EINVAL));
		assert(!allocations && !snapshot.pages && !snapshot.inline_bo);
		assert(source.tbo.base.refs == 1 && !vm.pt_lock.held && !emits);
	}
	reset();
	assert(loonggpu_vm_ib_capture(&vm, 1, 1, &snapshot) == -EINVAL);
	assert(loonggpu_vm_ib_capture(&vm, 0, 0, &snapshot) == -EINVAL);
	assert(loonggpu_vm_ib_capture(&vm, 0, LOONGGPU_VM_IB_MAX_DW + 1,
		&snapshot) == -EINVAL);
	assert(!allocs && !lookups);
	assert(loonggpu_vm_ib_capture(&vm, UINT64_MAX - LOONGGPU_PAGE_SIZE + 1,
		page_dw + 1, &snapshot) == -EINVAL);
	puts("PASS: alignment/size/hole, later-page attribute, allocation and BO bounds errors");

	reset();
	assert(!loonggpu_vm_ib_capture(&vm, 2 * LOONGGPU_PAGE_SIZE, page_dw + 1, &snapshot));
	assert(snapshot.page_count == 2 && snapshot.pages[0].pte_at_capture == (source_dma[2] | 9) &&
	       snapshot.pages[1].pte_at_capture == (source_dma[3] | 9) && snapshot.inline_bo == &source);
	assert(snapshot.inline_offset == 2 * LOONGGPU_PAGE_SIZE && source.tbo.base.refs == 4);
	/* Change logical owner/offset; check and inline emission must use the old view. */
	mapping.base.gem.obj = &other.tbo.base;
	mapping.base.gem.offset = 0;
	other_dma[2] ^= 0x100000;
	prohibit_lookup = true;
	assert(!check(&snapshot));
	drm_gem_object_put(&source.tbo.base);
	assert(!loonggpu_job_emit_inline(NULL, &snapshot));
	assert(emitted == (u32 *)(pixels + 2 * LOONGGPU_PAGE_SIZE));
	assert(emitted_dw == page_dw + 1 && emits == 1);
	leaf.entries[3] = 0;
	assert(check(&snapshot) == -EINVAL);
	loonggpu_vm_ib_fini(&snapshot);
	loonggpu_vm_ib_fini(&snapshot);
	assert(!allocations && !source.tbo.base.refs && other.tbo.base.refs == 1);
	puts("PASS: full-IB translation and inline source survive logical changes");

	reset();
	adjacent = true;
	/* A native IB may span discontiguous BO pages. Inline requires one mapping. */
	other_dma[0] = 0xf0000000;
	leaf.entries[2] = other_dma[0] | 9;
	assert(!loonggpu_vm_ib_capture(&vm, LOONGGPU_PAGE_SIZE, page_dw + 1, &snapshot));
	assert(!snapshot.inline_bo && snapshot.pages[1].pte_at_capture == 0xf0000009 && !check(&snapshot));
	assert(loonggpu_job_emit_inline(NULL, &snapshot) == -EINVAL && !emits);
	loonggpu_vm_ib_fini(&snapshot);
	adjacent = false;
	source.size = 4 * 1024 * 1024;
	mapping.base.va.addr = mapping.base.gem.offset = 0;
	mapping.base.va.range = source.size;
	leaf.entries[2] = source_dma[2] | 9;
	assert(!loonggpu_vm_ib_capture(&vm, 0, LOONGGPU_VM_IB_MAX_DW, &snapshot));
	assert(snapshot.page_count == (4 * 1024 * 1024 / LOONGGPU_PAGE_SIZE));
	loonggpu_vm_ib_fini(&snapshot);
	puts("PASS: adjacent BO mappings, last partial page and bounded maximum IB");

	reset();
	{
		struct dma_fence old_done = { 1, 1 }, pending = { 1, 0 }, maintenance = { 1, 1 };
		struct loonggpu_vm_exec_state old, newer;

		vm.mapping_fence = &old_done;
		vm.update_fence = &maintenance;
		loonggpu_vm_exec_capture(&vm, &old);
		assert(old.update == &old_done && old_done.refs == 2 && maintenance.refs == 1);
		vm.mapping_seq = 6;
		vm.mapping_fence = &pending;
		loonggpu_vm_exec_capture(&vm, &newer);
		assert(newer.mapping_seq == 6 && newer.update == &pending && pending.refs == 2);
		assert(!state_check(&old) && state_check(&newer) == -EAGAIN);
		missing_leaf = true;
		assert(!loonggpu_vm_ib_capture(&vm, LOONGGPU_PAGE_SIZE, page_dw, &snapshot));
		assert(!reads); /* Pending logical capture cannot demand already-installed PTEs. */
		pending.status = 1;
		assert(state_check(&newer) == -EAGAIN); /* Completion alone is insufficient. */
		vm.installed_seq = 6;
		assert(!state_check(&old) && !state_check(&newer));
		missing_leaf = false;
		assert(!check(&snapshot));
		leaf.entries[1] ^= 8;
		assert(check(&snapshot) == -EINVAL); /* Compatible seq never bypasses PTEs. */
		leaf.entries[1] ^= 8;
		vm.last_destructive_seq = 6;
		assert(state_check(&old) == -ESTALE && !state_check(&newer));
		missing_leaf = false;
		assert(!check(&snapshot));
		pending.status = -EIO;
		assert(state_check(&newer) == -EIO);
		old_done.refs--;
		pending.refs--;
		loonggpu_vm_ib_fini(&snapshot);
	}
	puts("PASS: logical/installed generations, exact logical fence and pending admission");

	reset();
	vm.gart_identity = true;
	vm.gart_base = 4 * LOONGGPU_PAGE_SIZE;
	gart.entries[5] = source_dma[1] | 9;
	leaf.entries[1] = 0;
	assert(!loonggpu_vm_ib_capture(&vm, LOONGGPU_PAGE_SIZE, 1, &snapshot));
	assert(!check(&snapshot));
	gart.entries[5] ^= 8;
	assert(check(&snapshot) == -EINVAL);
	loonggpu_vm_ib_fini(&snapshot);
	mutex_lock(&vm.pt_lock);
	assert(!loonggpu_vm_read_pte(&vm, LOONGGPU_VM_GART_SLICE));
	dev.gart.usable_ptes = 5;
	assert(!loonggpu_vm_read_pte(&vm, LOONGGPU_PAGE_SIZE));
	mutex_unlock(&vm.pt_lock);
	assert(!allocations && source.tbo.base.refs == 1);
	puts("PASS: identity slice reads its bounded GART table, not the unused client root");
	return 0;
}
