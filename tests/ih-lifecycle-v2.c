// SPDX-License-Identifier: MIT
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>

typedef uint8_t u8;
typedef uint32_t u32;
typedef uint64_t u64;
typedef u64 dma_addr_t;
#define GFP_KERNEL 0
#define WRITE_ONCE(p, value) ((p) = (value))
#define dma_wmb() ((void)0)
#define dma_rmb() ((void)0)
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define BIT(n) (1u << (n))
#define lower_32_bits(x) ((u32)(x))
#define upper_32_bits(x) ((u32)((u64)(x) >> 32))
#define IS_ERR(p) ((uintptr_t)(p) >= (uintptr_t)-4095)
#define PTR_ERR(p) ((long)(p))
#define LOONGGPU_IH_RING_SIZE 32768
#define LOONGGPU_IH_IV_BYTES 16
#define LOONGGPU_PAGE_SIZE 16384
#define LOONGGPU_FAMILY_LG200 1
#define LOONGGPU_GEM_DOMAIN_GART 8
static void log_message(const char *fmt, ...) {}
#define dev_info(dev, ...) ((void)(dev), log_message(__VA_ARGS__))
#define dev_warn_ratelimited(...) ((void)0)
#define dev_warn(...) ((void)0)
#define dev_err(...) ((void)0)
#define udelay(us) ((void)(us))
struct loonggpu_bo { void *kptr; bool pinned, mapped; };
struct loonggpu_ih {
	struct loonggpu_bo *ring_bo;
	void *ring;
	dma_addr_t dma_addr;
	u32 size, rptr, afull_seen, overruns, lost_ivs;
	unsigned int lock;
	bool enabled;
};
struct loonggpu_ring { int id; bool ready; };
struct loonggpu_reset { unsigned int lock; bool recovery_fault; };
struct pci_dev { bool bus_master; };
struct loonggpu_device {
	const struct test_chip { u32 ih_size_field; int (*soft_reset)(struct loonggpu_device *); } *chip;
	struct pci_dev *pdev;
	struct loonggpu_reset *reset;
	struct { void *dev; } drm;
	struct loonggpu_ih ih;
	struct loonggpu_ring gpipe, cpipe, bpipe, xdma;
	unsigned char mmio[256];
	bool hw_up, mq_faulted;
	int hw_stop_error;
	int vmid_gen, exec_reset_gen, family;
};
struct loonggpu_iv { u32 unused; };
static struct loonggpu_device *active;
static struct pci_dev host_pci;

static void pci_clear_master(struct pci_dev *pdev)
{
	assert(pdev == active->pdev && pdev->bus_master);
	assert(active->hw_stop_error);
	pdev->bus_master = false;
}
static unsigned int allocs, frees, pins, unpins, maps, unmaps, reads, dispatches;
static bool native;
static const dma_addr_t ih_bus_address = UINT64_C(0x4012340000);
static unsigned int irq_uninstalls, quiesces, fw_stops;
static bool controller_running, irq_installed, mmu_enabled, late_quiesce;
static bool loonggpu_skip_fw, loonggpu_reset_on_load;
static bool loonggpu_skip_ih, loonggpu_enable_cpipe, loonggpu_enable_bpipe, loonggpu_enable_xdma;
static int fail_stage;
static unsigned int stop_failures, stop_mask, load_count, stop_calls;
static bool require_invalidation, retry_open;
static int installed_generation, soft_reset_error;

static void observe_hw_mutation(struct loonggpu_device *adev)
{
	if (require_invalidation)
		assert(adev->vmid_gen != installed_generation);
}
static const int stop_errors[] = {-EFAULT, -ENOSPC, -ETIMEDOUT, -EIO, -EBUSY, -EPERM};
static void atomic_inc(int *value) { ++*value; }
static struct loonggpu_reset reset;
static struct loonggpu_ring *failed_ring;
static unsigned int probe_failures;
static void loonggpu_reset_assert_exclusive(struct loonggpu_device *adev)
{
	assert(adev == active);
}
static bool loonggpu_ring_probe_alive(struct loonggpu_ring *ring)
{
	if (ring == failed_ring && probe_failures) {
		--probe_failures;
		return false;
	}
	return ring->ready;
}
static const char *loonggpu_ring_name(const struct loonggpu_ring *ring) { return "model"; }
static void *firmware_target;
enum {
	FAIL_NONE, FAIL_ALLOC, FAIL_PIN, FAIL_MAP, FAIL_GART, FAIL_HBEQ,
	FAIL_CLEAR, FAIL_RING, FAIL_IRQ, FAIL_FW_START,
};
#define spin_lock_init(p) (*(p) = 0)
static void spin_lock_mock(unsigned int *lock)
{
	/* A host drain was delayed until quiesce completed on another CPU. */
	if (late_quiesce) {
		late_quiesce = false;
		active->ih.enabled = false;
		quiesces++;
	}
	assert(!*lock);
	++*lock;
}
#define spin_lock_irqsave(p, flags) do { (flags) = 0; spin_lock_mock(p); } while (0)
#define spin_unlock_irqrestore(p, flags) \
	do { (void)(flags); assert(*(p) == 1); --*(p); } while (0)
static struct loonggpu_bo *loonggpu_bo_create(struct loonggpu_device *adev,
					    u32 size, u32 align, u32 domain)
{
	struct loonggpu_bo *bo;

	if (fail_stage == FAIL_ALLOC)
		return (void *)-ENOMEM;
	bo = calloc(1, sizeof(*bo));
	assert(bo);
	bo->kptr = calloc(1, size);
	assert(bo->kptr);
	allocs++;
	return bo;
}
static int loonggpu_bo_pin(struct loonggpu_bo *bo)
{
	if (fail_stage == FAIL_PIN)
		return -EBUSY;
	bo->pinned = true;
	pins++;
	return 0;
}
static int loonggpu_bo_kmap_noresv(struct loonggpu_bo *bo)
{
	if (fail_stage == FAIL_MAP)
		return -ENOMEM;
	bo->mapped = true;
	maps++;
	return 0;
}
static int loonggpu_bo_bind_gart(struct loonggpu_bo *bo)
{
	return fail_stage == FAIL_GART ? -ENOSPC : 0;
}
static void loonggpu_bo_kunmap(struct loonggpu_bo *bo)
{
	assert(bo->mapped);
	bo->mapped = false;
	unmaps++;
}
static void loonggpu_bo_unpin(struct loonggpu_bo *bo)
{
	assert(bo->pinned);
	bo->pinned = false;
	unpins++;
}
static void loonggpu_bo_free(struct loonggpu_bo *bo)
{
	assert(!bo->pinned && !bo->mapped);
	assert(bo != firmware_target || !controller_running);
	assert(!irq_installed && !active->ih.lock);
	free(bo->kptr);
	free(bo);
	frees++;
}
static bool loonggpu_native_compute_configured(const struct loonggpu_device *adev)
{
	return native;
}
static void *dma_alloc_coherent(void *dev, u32 size, dma_addr_t *addr, int flags)
{
	if (fail_stage == FAIL_ALLOC)
		return NULL;
	assert(native && size == LOONGGPU_IH_RING_SIZE);
	allocs++;
	*addr = ih_bus_address;
	return calloc(1, size);
}
static void dma_free_coherent(void *dev, u32 size, void *ring, dma_addr_t addr)
{
	assert(native && size == LOONGGPU_IH_RING_SIZE && addr == ih_bus_address);
	assert(!irq_installed && !active->ih.lock);
	assert(ring != firmware_target || !controller_running);
	free(ring);
	frees++;
}
static u64 loonggpu_bo_gpu_offset(struct loonggpu_bo *bo) { return 0x12340000; }
static u64 loonggpu_cmd_exec(struct loonggpu_device *adev, u32 cmd, u32 a, u32 b)
{
	assert(controller_running);
	/* Even a missing response may have installed the supplied address. */
	if (native) {
		assert(cmd == 0x1b10409 && (a | (u64)b << 32) == ih_bus_address);
		assert(!adev->ih.ring_bo && adev->ih.ring);
		firmware_target = adev->ih.ring;
	} else {
		assert(cmd == 0x00b10409 && (a | (u64)b << 32) == 0x12340000);
		assert(adev->ih.ring_bo && adev->ih.ring_bo->pinned);
		firmware_target = adev->ih.ring_bo;
	}
	return fail_stage == FAIL_HBEQ ? ~0ULL : 0;
}
static u32 readl(void *address)
{
	u32 value;

	reads++;
	memcpy(&value, address, sizeof(value));
	if (fail_stage != FAIL_CLEAR)
		value &= ~BIT(31);
	return value;
}
static void writel(u32 value, void *address) { memcpy(address, &value, sizeof(value)); }
static void loonggpu_ih_set_rptr(struct loonggpu_device *adev, u32 rptr)
{
	assert(adev->ih.lock && adev->ih.enabled);
}
static void loonggpu_ih_decode(const u32 *dw, struct loonggpu_iv *iv)
{
	assert(active->ih.lock && active->ih.enabled);
}
static void loonggpu_ih_dispatch(struct loonggpu_device *adev, struct loonggpu_iv *iv)
{
	assert(adev->ih.lock && adev->ih.enabled);
	dispatches++;
}
static int loonggpu_fw_load(struct loonggpu_device *adev)
{
	observe_hw_mutation(adev);
	assert(!controller_running && !irq_installed);
	load_count++;
	return 0;
}
static int loonggpu_fw_enable(struct loonggpu_device *adev, bool enable)
{
	observe_hw_mutation(adev);
	controller_running = enable;
	if (!enable) {
		stop_calls++;
		fw_stops++;
		stop_mask |= BIT(5);
		if (stop_failures & BIT(5))
			return stop_errors[5];
	}
	return enable && fail_stage == FAIL_FW_START ? -ETIMEDOUT : 0;
}
static u32 loonggpu_fw_version(struct loonggpu_device *adev) { return 1; }
static int loonggpu_hw_gpipe_reset(struct loonggpu_device *adev)
{
	assert(!retry_open);
	observe_hw_mutation(adev);
	return soft_reset_error;
}
static int loonggpu_fwq_selftest(void) { return 0; }
static int loonggpu_mmu_enable(struct loonggpu_device *adev)
{
	observe_hw_mutation(adev);
	mmu_enabled = true;
	return 0;
}
static int loonggpu_mmu_disable(struct loonggpu_device *adev)
{
	stop_calls++;
	assert(!retry_open);
	observe_hw_mutation(adev);
	mmu_enabled = false;
	stop_mask |= BIT(4);
	return stop_failures & BIT(4) ? stop_errors[4] : 0;
}
static int loonggpu_ring_enable(struct loonggpu_ring *ring)
{
	if (fail_stage == FAIL_RING)
		return -EIO;
	ring->ready = true;
	return 0;
}
static int loonggpu_ring_disable(struct loonggpu_ring *ring)
{
	stop_calls++;
	ring->ready = false;
	stop_mask |= BIT(ring->id);
	return stop_failures & BIT(ring->id) ? stop_errors[ring->id] : 0;
}
static int loonggpu_irq_install(struct loonggpu_device *adev)
{
	if (fail_stage == FAIL_IRQ)
		return -EIO;
	irq_installed = true;
	return 0;
}
static void loonggpu_irq_uninstall(struct loonggpu_device *adev)
{
	irq_installed = false;
	irq_uninstalls++;
}
static void loonggpu_mmu_fault_quiesce(struct loonggpu_device *adev)
{
	retry_open = false;
}
static void loonggpu_mmu_fault_resume(struct loonggpu_device *adev)
{
	assert(adev->hw_up && irq_installed == !loonggpu_skip_ih &&
	       controller_running && mmu_enabled);
	retry_open = true;
}
#include "production.inc"

static void setup(struct loonggpu_device *adev)
{
	static const struct test_chip chip = { .ih_size_field = 0xb0, .soft_reset = loonggpu_hw_gpipe_reset };
	*adev = (struct loonggpu_device){ .chip = &chip };
	active = adev;
	reset = (struct loonggpu_reset){0};
	adev->reset = &reset;
	failed_ring = NULL;
	probe_failures = 0;
	host_pci.bus_master = true;
	adev->pdev = &host_pci;
	adev->family = LOONGGPU_FAMILY_LG200;
	adev->xdma.id = 0;
	adev->bpipe.id = 1;
	adev->cpipe.id = 2;
	adev->gpipe.id = 3;
	stop_failures = stop_mask = load_count = stop_calls = 0;
	loonggpu_enable_xdma = loonggpu_enable_bpipe = loonggpu_enable_cpipe = false;
	allocs = frees = pins = unpins = maps = unmaps = reads = dispatches = 0;
	irq_uninstalls = quiesces = fw_stops = 0;
	controller_running = irq_installed = mmu_enabled = late_quiesce = false;
	firmware_target = NULL;
	native = false;
	loonggpu_skip_ih = false;
	fail_stage = FAIL_NONE;
	require_invalidation = retry_open = false;
	soft_reset_error = 0;
}
static void balanced(void)
{
	assert(allocs == frees && pins == unpins && maps == unmaps);
	assert(!controller_running && !irq_installed);
	assert(!mmu_enabled || active->hw_stop_error);
	assert(active->pdev->bus_master == !active->hw_stop_error);
	assert(!active->ih.ring_bo && !active->ih.ring && !active->ih.enabled);
}

/* A late caller must neither launder failure nor restart the command port. */
static void assert_failed_stop_sticks(struct loonggpu_device *adev, int error)
{
	unsigned int stops = stop_calls, loads = load_count;
	int generation = adev->vmid_gen;

	assert(error && adev->hw_stop_error == error && !adev->hw_up);
	stop_failures = 0;
	fail_stage = FAIL_NONE;
	for (unsigned int i = 0; i < 3; i++) {
		assert(loonggpu_hw_fini(adev) == error);
		assert(loonggpu_hw_init(adev) == error);
		assert(loonggpu_hw_reset(adev) == error);
		assert(adev->hw_stop_error == error && !adev->hw_up);
		assert(stop_calls == stops && load_count == loads);
		assert(adev->vmid_gen == generation && !retry_open);
	}
}

static void test_reset_probe_retry(void)
{
	struct loonggpu_device adev;
	static const struct {
		bool xdma, fault;
		unsigned int failures, attempts;
		int result;
	} cases[] = {
		{true, false, 0, 1, 0},
		{true, false, 1, 2, 0},
		{true, false, 2, 2, -ENODEV},
		{true, true, 1, 1, -EIO},
		{false, false, 1, 1, -ENODEV},
	};
	for (unsigned int i = 0; i < ARRAY_SIZE(cases); i++) {
		setup(&adev);
		loonggpu_enable_xdma = loonggpu_enable_bpipe = true;
		assert(!loonggpu_ih_sw_init(&adev));
		assert(!loonggpu_hw_init(&adev));
		failed_ring = cases[i].xdma ? &adev.xdma : &adev.bpipe;
		probe_failures = cases[i].failures;
		reset.recovery_fault = cases[i].fault;
		assert(loonggpu_reset_rebuild(&adev) == cases[i].result);
		assert(!probe_failures && load_count == 1 + cases[i].attempts);
		assert(!loonggpu_hw_fini(&adev));
		loonggpu_ih_sw_fini(&adev);
		balanced();
	}
	puts("PASS: fresh XDMA probes gate the single reset retry");
}

int main(void)
{
	struct loonggpu_device adev;
	struct loonggpu_bo *saved;

	test_reset_probe_retry();
	setup(&adev);
	native = true;
	fail_stage = FAIL_ALLOC;
	assert(loonggpu_ih_sw_init(&adev) == -ENOMEM);
	assert(loonggpu_ih_init(&adev) == -EINVAL);
	balanced();
	fail_stage = FAIL_NONE;
	assert(!loonggpu_ih_sw_init(&adev));
	void *ring = adev.ih.ring;
	for (unsigned int i = 0; i < 3; i++) {
		adev.mq_faulted = true;
		fail_stage = i == 0 ? FAIL_HBEQ : FAIL_NONE;
		if (i == 0) {
			assert(loonggpu_hw_init(&adev) == -ETIMEDOUT);
			assert(adev.mq_faulted);
		} else {
			assert(!loonggpu_hw_init(&adev));
			assert(!adev.mq_faulted);
			assert(!loonggpu_hw_fini(&adev));
		}
		assert(adev.ih.ring == ring && !frees);
	}
	loonggpu_ih_sw_fini(&adev);
	balanced();
	puts("PASS: coherent IH allocation, HBEQ encoding and backing lifetime across restart");

	for (int fail = FAIL_ALLOC; fail <= FAIL_GART; fail++) {
		const int errors[] = {0, -ENOMEM, -EBUSY, -ENOMEM, -ENOSPC};

		setup(&adev);
		fail_stage = fail;
		assert(loonggpu_ih_sw_init(&adev) == errors[fail]);
		assert(loonggpu_ih_init(&adev) == -EINVAL);
		balanced();
	}
	puts("PASS: allocation/pin/map/GART errors retain errno and balance resources");

	setup(&adev);
	assert(!loonggpu_ih_sw_init(&adev));
	saved = adev.ih.ring_bo;
	for (unsigned int cycle = 0; cycle < 3; cycle++) {
		installed_generation = adev.vmid_gen;
		require_invalidation = true;
		assert(!loonggpu_hw_init(&adev));
		assert(adev.vmid_gen != installed_generation);
		assert(!adev.exec_reset_gen);
		assert(adev.hw_up && adev.ih.enabled && irq_installed && retry_open);
		/* An accidental duplicate init cannot rewrite active hardware. */
		assert(loonggpu_hw_init(&adev) == -EBUSY);
		assert(load_count == cycle + 1 && !adev.hw_stop_error);
		assert(adev.ih.ring_bo == saved && allocs == 1 && !frees);
		writel(1, adev.mmio + LOONGGPU_REG_HOST_INT);
		assert(loonggpu_ih_process(&adev) == 1);
		assert(dispatches == cycle + 1);
		installed_generation = adev.vmid_gen;
		assert(!loonggpu_hw_fini(&adev));
		assert(adev.vmid_gen != installed_generation);
		assert(!adev.hw_up && !adev.ih.enabled && !controller_running && !retry_open);
		assert(adev.ih.ring_bo == saved && !frees && !unpins && !unmaps);
		unsigned int before = reads;

		assert(!loonggpu_ih_process(&adev) && reads == before);
	}
	assert(irq_uninstalls == 3 && fw_stops == 3);
	loonggpu_ih_sw_fini(&adev);
	balanced();
	assert(!loonggpu_ih_process(&adev));
	loonggpu_ih_sw_fini(&adev);
	balanced();
	puts("PASS: three hardware rebuilds retain one IH BO; final release occurs after stop");

	for (int fail = FAIL_HBEQ; fail <= FAIL_FW_START; fail++) {
		setup(&adev);
		assert(!loonggpu_ih_sw_init(&adev));
		saved = adev.ih.ring_bo;
		fail_stage = fail;
		installed_generation = adev.vmid_gen;
		require_invalidation = true;
		assert(loonggpu_hw_init(&adev) < 0);
		assert(adev.vmid_gen != installed_generation);
		assert(!controller_running && !irq_installed && !mmu_enabled);
		assert(!adev.hw_up && !adev.ih.enabled);
		assert(adev.ih.ring_bo == saved && allocs == 1 && !frees);
		fail_stage = FAIL_NONE;
		assert(!loonggpu_hw_init(&adev));
		assert(adev.ih.ring_bo == saved && allocs == 1);
		assert(!loonggpu_hw_fini(&adev));
		loonggpu_ih_sw_fini(&adev);
		balanced();
	}
	puts("PASS: HBEQ/clear/ring/IRQ/firmware-start failures stop HW before storage release");

	setup(&adev);
	assert(!loonggpu_ih_sw_init(&adev));
	assert(!loonggpu_hw_init(&adev));
	unsigned int before = reads;

	late_quiesce = true;
	assert(!loonggpu_ih_process(&adev));
	assert(!dispatches && reads == before && quiesces == 1);
	assert(!loonggpu_hw_fini(&adev));
	loonggpu_ih_sw_fini(&adev);
	balanced();
	puts("PASS: drain delayed until after quiesce makes no MMIO or ring access");

	setup(&adev);
	assert(!loonggpu_ih_sw_init(&adev));
	loonggpu_skip_ih = true;
	assert(!loonggpu_hw_init(&adev));
	assert(!adev.ih.enabled && !firmware_target);
	assert(!loonggpu_hw_fini(&adev));
	loonggpu_ih_sw_fini(&adev);
	balanced();
	puts("PASS: skipped IH still has initialized lock and balanced software cleanup");
	/* Each unwind depth, crossed with all six stop-error sources. */
	for (int fail = FAIL_HBEQ; fail <= FAIL_FW_START; fail++) {
		for (unsigned int mask = 0; mask < BIT(6); mask++) {
			int original, expected = 0;

			setup(&adev);
			assert(!loonggpu_ih_sw_init(&adev));
			fail_stage = fail;
			stop_failures = mask;
			original = loonggpu_hw_init(&adev);
			assert(original == ((fail == FAIL_RING || fail == FAIL_IRQ) ?
					    -EIO : -ETIMEDOUT));
			assert(!controller_running && !adev.hw_up && !adev.ih.enabled);
			for (unsigned int stage = 0; stage < ARRAY_SIZE(stop_errors); stage++) {
				if (mask & stop_mask & BIT(stage)) {
					expected = stop_errors[stage];
					break;
				}
			}
			assert(adev.hw_stop_error == expected);
			if (expected)
				assert_failed_stop_sticks(&adev, expected);
			else
				assert(!loonggpu_hw_fini(&adev));
			/* Host backing only; this does not model safe DMA retirement. */
			loonggpu_ih_sw_fini(&adev);
			balanced();
		}
	}
	puts("PASS: 320 init/unwind combinations keep both init and persistent stop errors");

	/* Every shutdown stage is attempted; preserve the first failure. */
	for (unsigned int mask = 0; mask < BIT(6); mask++) {
		int expected = 0;
		bool ring_failed = mask & (BIT(4) - 1);
		unsigned int expected_stages = BIT(6) - 1;

		if (ring_failed)
			expected_stages &= ~BIT(4);
		for (unsigned int stage = 0; stage < ARRAY_SIZE(stop_errors); stage++) {
			if (mask & BIT(stage)) {
				expected = stop_errors[stage];
				break;
			}
		}
		setup(&adev);
		loonggpu_enable_xdma = loonggpu_enable_bpipe = loonggpu_enable_cpipe = true;
		assert(!loonggpu_ih_sw_init(&adev));
		assert(!loonggpu_hw_init(&adev));
		saved = adev.ih.ring_bo;
		stop_failures = mask;
		installed_generation = adev.vmid_gen;
		require_invalidation = true;
		assert(loonggpu_hw_reset(&adev) == expected);
		assert(adev.exec_reset_gen == 1);
		/* A failed ring stop preserves MMU translations until CP stop. */
		assert(stop_mask == expected_stages);
		assert(mmu_enabled == (ring_failed || !mask));
		assert(load_count == (mask ? 1u : 2u));
		assert(adev.hw_up == !mask && adev.ih.enabled == !mask);
		assert(adev.ih.ring_bo == saved && !frees);
		assert(adev.vmid_gen != installed_generation);
		if (expected)
			assert_failed_stop_sticks(&adev, expected);
		else
			assert(!loonggpu_hw_fini(&adev));
		loonggpu_ih_sw_fini(&adev);
		balanced();
	}
	puts("PASS: 64 stop-error combinations preserve failure across fini/init/reset");

	setup(&adev);
	assert(!loonggpu_ih_sw_init(&adev));
	assert(!loonggpu_hw_init(&adev));
	installed_generation = adev.vmid_gen;
	require_invalidation = true;
	soft_reset_error = -ETIMEDOUT;
	assert(loonggpu_hw_reset(&adev) == -ETIMEDOUT);
	assert(adev.exec_reset_gen == 1);
	assert(adev.vmid_gen != installed_generation && load_count == 1 && !fw_stops);
	assert(!loonggpu_hw_fini(&adev));
	loonggpu_ih_sw_fini(&adev);
	balanced();
	puts("PASS: failed soft reset invalidates before its first hardware operation");

	return 0;
}
