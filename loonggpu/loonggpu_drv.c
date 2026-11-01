#include "loonggpu.h"
#include "loonggpu_drm.h"
#include <drm/drm_gem.h>
#include "loonggpu_drv.h"

#include <linux/delay.h>
#include <linux/pci.h>
#include <linux/delay.h>

#if __has_include(<drm/clients/drm_client_setup.h>)
#include <drm/clients/drm_client_setup.h>
#else
#include <drm/drm_client_setup.h>
#endif

#include <drm/drm_file.h>
#include <drm/drm_drv.h>
#include <drm/drm_device.h>
#include <drm/drm_pciids.h>
#include <linux/console.h>
#include <linux/module.h>
#include <linux/pm_runtime.h>
#include <linux/vga_switcheroo.h>
#include <drm/drm_crtc_helper.h>

#include "loonggpu_irq.h"
#include "loonggpu_dc_vbios.h"
#include "loonggpu_dc_reg.h"
#include "loonggpu_helper.h"
#include "loonggpu_lgkcd.h"

#define KMS_DRIVER_MAJOR	1
#define KMS_DRIVER_MINOR	0
#define KMS_DRIVER_PATCHLEVEL	0

int loonggpu_vram_limit;
int loonggpu_vis_vram_limit;
int loonggpu_gart_size = -1; /* auto */
int loonggpu_gtt_size = -1; /* auto */
int loonggpu_moverate = -1; /* auto */
int loonggpu_benchmarking;
int loonggpu_testing;
int loonggpu_disp_priority;
int loonggpu_msi = -1;
int loonggpu_lockup_timeout = 10000;
/*
 * The timeout has to cover one legitimate long submission: 2000 ms does not,
 * and a ring that times out while the command processor is still moving costs
 * a device reset.  The value is latched into the ring at init, so writing the
 * parameter does not change a live ring.
 */
int loonggpu_gfx_lockup_timeout = 30000;
/*
 * Submit-time pipe sync: which completion fact to wait on, if any.
 *
 * 0 (default): do not wait.  Both waiting arms run inside the ring's emit path,
 * so one slow submission blocks every later submission on that ring and then
 * refuses them: a single stalled transform-feedback submission holds the gfx
 * ring for the whole lockup timeout, and the submissions queued behind it fail
 * with -ETIMEDOUT.
 *
 * 1: wait on the last submission's dma_fence, which signals when the pipe has
 * finished the work.  Bounded by gfx_lockup_timeout, and a refusal rather than
 * a retry when it expires.
 * 2: poll the ring writeback word, i.e. the command processor's progress.  That
 * word is written as soon as the CP issues the fence packet, before the pipe
 * has finished reading the work, so a page directory can be reprogrammed
 * underneath a pipe that is still walking it; the CP stalls and no reset brings
 * it back.
 *
 * Neither arm provides the ordering a VMID or page-directory reprogram needs -
 * see loonggpu_vm_flush() - so the default is "do not pretend".
 */
int loonggpu_pipe_sync_fence;
int loonggpu_dpm = 0;
int loonggpu_runtime_pm = -1;
int loonggpu_vm_size = -1;
int loonggpu_vm_block_size = -1;
int loonggpu_vm_fault_stop;
int loonggpu_vm_debug;
int loonggpu_vram_page_split = 2048;
int loonggpu_vm_update_mode = -1;

/*
 * Diagnostic: log the VMID each VM is bound to, with its PASID and page
 * directory.  A fault that names a VMID from the KCD partition for a DRM queue
 * is either an allocator handing out the wrong partition or a firmware that
 * ignores the binding, and this trace tells the two apart.  Runtime writable.
 */
bool loonggpu_vmid_trace;
/*
 * Log every page-table clear job with the fences it waited on.  One dev_info()
 * per page-table job fills the kernel ring buffer and evicts the fault and BUG
 * lines that matter, so this is off by default.
 */
bool loonggpu_vm_trace_pte;
/*
 * The out-of-band host-command TLB invalidate that loonggpu_vm_flush() issues
 * for a client job.  Off by default because it runs synchronously, before the
 * job is submitted, while the VMID may still have the previous owner's work in
 * flight: forcing that work to re-walk under a page directory that is being
 * reprogrammed for the new owner is what a protection fault at an address
 * nothing maps looks like.  The ring-ordered flush emitted just after it does
 * the same invalidation in order.
 */
int loonggpu_host_tlb_flush;
/*
 * With this set, an unresolvable fault at address 0 that belongs to a vmid with
 * no submission in flight is logged, counted and dropped: no quarantine and no
 * reset.  Off by default, because it deliberately leaves a possibly stuck
 * engine alone: if the device keeps rendering the quarantine was the problem,
 * and if the ring wedges instead the fault really did poison the pipe.
 */
int loonggpu_fault_addr0_lenient;
/*
 * DOC: fault_stale_lenient (int)
 *
 * A graphics fault whose vmid has nothing in flight, at an address this VM's
 * page tables did have and no longer do, is counted and dropped instead of
 * quarantining the pipe.
 *
 * This is not the address-0 case in disguise.  The clear that removed the entry
 * was submitted by loonggpu_vm_clear_freed(), the page-table log records the
 * flush generation it was handed, and a FLUSH_ALL was acknowledged afterwards -
 * so the entry is gone and the hardware has already executed the invalidation,
 * and no submission of this vmid is outstanding.  What is left is an access
 * that was already inside the memory system when the entry went away.  Nothing
 * in this driver observes "no request is in flight" (the gfx is_idle stub
 * returns true unconditionally, and the FTLB acknowledgement does not drain
 * pending translations), so no ordering can prevent it and no fence can wait
 * for it.  Treating it as fatal turns one abandoned access into a quarantine,
 * failed resets and a reboot.
 *
 * The evidence requirement is what keeps this from hiding real bugs: a fault
 * only counts as stale when the page-table log shows this VM removed that exact
 * address within fault_stale_window_ms.  Anything else - a client bug, a table
 * that never had the entry, a fault with work still in flight - keeps the fatal
 * handling, and after fault_stale_max drops in one boot the fatal handling
 * comes back as well.
 */
int loonggpu_fault_stale_lenient = 1;
int loonggpu_fault_stale_window_ms = 5000;
int loonggpu_fault_stale_max = 64;
/*
 * Require "nothing of this vmid in flight" before a stale fault is dropped.
 *
 * On by default, and it is the condition most likely to block the drop:
 * loonggpu_vmid_has_inflight() compares the per-ring submit log against the
 * ring's retired sequence, and that sequence advances in the fence interrupt,
 * so under a report backlog the answer at fault time can be "still in flight"
 * while the same question a few milliseconds later answers "empty".  Turning
 * this off keeps the evidence requirement (the page-table log must show that
 * this VM removed that address) and drops only the idleness one.
 */
int loonggpu_fault_stale_need_idle = 1;
/*
 * Classify a fault by the VMID partition whenever the faulting VM is not a
 * *compute* VM.
 *
 * Off by default.  With the fallback on, a live graphics client whose VMID is
 * in the KCD half (4..7) is classified compute, so the fault takes the compute
 * path (quarantine; a DRM VM has no graceful handler) and
 * mmu_process_interrupt() returns before printing the vector, ring and
 * in-flight block - the only record a graphics fault has.  The fallback runs
 * only when the VM is gone.  Writable so the rule can be restored in a running
 * system.
 */
int loonggpu_fault_class_legacy;
/*
 * How much of the bottom of the GPU address space stays unmapped.
 *
 * A client VM never maps anything below 1 MiB (see loonggpu_vm.h), so any
 * address the hardware reports below it is an address nobody owns.  With the
 * floor at 0 a client can map VA 0 itself, which answers whether the hardware
 * really accesses address 0 or reports 0 for a cause that is not an address at
 * all.  Default 1024 KiB; diagnostic only, because a VM that maps VA 0 hides a
 * real null-pointer access instead of reporting it.
 */
unsigned loonggpu_va_reserved_kb = 1024;
/*
 * When a graphics fault lands on a VA the VM has mapped and the per-vmid FTLB
 * plus retry does not release the engine, additionally invalidate *every* vmid
 * before retrying.  The fault vector carries the vmid the pipeline is
 * currently bound to, and a graphics vmid is recycled between clients, so the
 * negative translation that has to go can belong to a different vmid than the
 * one reported.  Off by default.
 */
int loonggpu_fault_flush_all;
int loonggpu_exp_hw_support;
int loonggpu_sched_jobs = 32;
int loonggpu_sched_hw_submission = 2;
int loonggpu_job_hang_limit;
int loonggpu_gpu_recovery = 1; /* auto */
int loonggpu_using_ram; /* using system memory for gpu*/
int loonggpu_noretry = -1;
int loonggpu_virtual_apu = 0;
int loonggpu_support = 1;
int loonggpu_panel_cfg_clk_pol = -1;
int loonggpu_panel_cfg_de_pol = -1;
int loonggpu_gpu_uart = 0;
int loonggpu_ls7a2000_mode_limit = 0;
int loonggpu_ls7a2000_mode_limit_soft = 0;

/**
 * DOC: panel_cfg_clk_pol (int)
 * Panel config register clock polarity.  The variable ships as -1 and nothing
 * reads it: there is no panel-config writer in this driver, so the parameter
 * changes nothing.
 */
MODULE_PARM_DESC(panel_cfg_clk_pol, "Panel config register clock pol");
module_param_named(panel_cfg_clk_pol, loonggpu_panel_cfg_clk_pol, int, 0600);

/**
 * DOC: panel_cfg_de_pol (int)
 * Panel config register data-enable polarity.  The variable ships as -1 and
 * nothing reads it, exactly like panel_cfg_clk_pol.
 */
MODULE_PARM_DESC(panel_cfg_de_pol, "Panel config register de pol");
module_param_named(panel_cfg_de_pol, loonggpu_panel_cfg_de_pol, int, 0600);

MODULE_PARM_DESC(support, "LOONGGPU support (1 = enabled (default), 0 = disabled");
module_param_named(support, loonggpu_support, int, 0444);

/**
 * DOC: vramlimit (int)
 * Restrict the total amount of VRAM in MiB for testing.  The default is 0 (Use full VRAM).
 */
MODULE_PARM_DESC(vramlimit, "Restrict VRAM for testing, in megabytes");
module_param_named(vramlimit, loonggpu_vram_limit, int, 0600);

/**
 * DOC: vis_vramlimit (int)
 * Restrict the amount of CPU visible VRAM in MiB for testing.  The default is 0 (Use full CPU visible VRAM).
 */
MODULE_PARM_DESC(vis_vramlimit, "Restrict visible VRAM for testing, in megabytes");
module_param_named(vis_vramlimit, loonggpu_vis_vram_limit, int, 0444);

/**
 * DOC: gartsize (uint)
 * Restrict the size of GART in Mib (32, 64, etc.) for testing. The default is -1 (The size depends on asic).
 */
MODULE_PARM_DESC(gartsize, "Size of GART to setup in megabytes (32, 64, etc., -1=auto)");
module_param_named(gartsize, loonggpu_gart_size, uint, 0600);

/**
 * DOC: gttsize (int)
 * Restrict the size of GTT domain in MiB for testing. The default is -1 (It's VRAM size if 3GB < VRAM < 3/4 RAM,
 * otherwise 3/4 RAM size).
 */
MODULE_PARM_DESC(gttsize, "Size of the GTT domain in megabytes (-1 = auto)");
module_param_named(gttsize, loonggpu_gtt_size, int, 0600);

/**
 * DOC: moverate (int)
 * Set maximum buffer migration rate in MB/s. The default is -1 (8 MB/s).
 */
MODULE_PARM_DESC(moverate, "Maximum buffer migration rate in MB/s. (32, 64, etc., -1=auto, 0=1=disabled)");
module_param_named(moverate, loonggpu_moverate, int, 0600);

/**
 * DOC: benchmark (int)
 * Run benchmarks. The default is 0 (Skip benchmarks).
 */
MODULE_PARM_DESC(benchmark, "Run benchmark");
module_param_named(benchmark, loonggpu_benchmarking, int, 0444);

/**
 * DOC: test (int)
 * Test BO GTT->VRAM and VRAM->GTT GPU copies. The default is 0 (Skip test, only set 1 to run test).
 */
MODULE_PARM_DESC(test, "Run tests");
module_param_named(test, loonggpu_testing, int, 0444);

/**
 * DOC: disp_priority (int)
 * Set display Priority (1 = normal, 2 = high). Only affects non-DC display handling. The default is 0 (auto).
 */
MODULE_PARM_DESC(disp_priority, "Display Priority (0 = auto, 1 = normal, 2 = high)");
module_param_named(disp_priority, loonggpu_disp_priority, int, 0444);

/**
 * DOC: msi (int)
 * To disable Message Signaled Interrupts (MSI) functionality (1 = enable, 0 = disable). The default is -1 (auto, enabled).
 */
MODULE_PARM_DESC(msi, "MSI support (1 = enable, 0 = disable, -1 = auto)");
module_param_named(msi, loonggpu_msi, int, 0444);

/**
 * DOC: lockup_timeout (int)
 * Set GPU scheduler timeout value in ms. Value 0 is invalidated, will be adjusted to 10000.
 * Negative values mean 'infinite timeout' (MAX_JIFFY_OFFSET). The default is 10000.
 */
MODULE_PARM_DESC(lockup_timeout, "GPU lockup timeout in ms > 0 (default 10000)");
module_param_named(lockup_timeout, loonggpu_lockup_timeout, int, 0444);

/**
 * DOC: gfx_lockup_timeout (int)
 * Set GPU gfx scheduler timeout value in ms.  Value 0 is invalidated and
 * adjusted to 2000.  Negative values mean 'infinite timeout'
 * (MAX_JIFFY_OFFSET).  The default is 30000.
 */
MODULE_PARM_DESC(gfx_lockup_timeout,
	"GPU gfx lockup timeout in ms > 0 (default 30000); latched into the ring at init, so a runtime write does not change a live ring");
/* Writable (0644), so that "the pipe is dead" can be told from "this draw
 * legitimately takes longer than the timeout" without a rebuild. */
module_param_named(gfx_lockup_timeout, loonggpu_gfx_lockup_timeout, int, 0644);

MODULE_PARM_DESC(pipe_sync_fence,
	"Submit-time pipe sync: 0 = off (default), 1 = wait on the last submission's dma_fence, 2 = poll the writeback word");
module_param_named(pipe_sync_fence, loonggpu_pipe_sync_fence, int, 0644);

/**
 * DOC: dpm (int)
 * Override for dynamic power management setting (1 = enable, 0 = disable,
 * -1 = auto).  The default is 0: DPM is off unless asked for.
 */
MODULE_PARM_DESC(dpm, "DPM support (1 = enable, 0 = disable, -1 = auto)");
module_param_named(dpm, loonggpu_dpm, int, 0644);

/**
 * DOC: runpm (int)
 * Override for runtime power management control for dGPUs in PX/HG laptops. The loonggpu driver can dynamically power down
 * the dGPU on PX/HG laptops when it is idle. The default is -1 (auto enable). Setting the value to 0 disables this functionality.
 */
MODULE_PARM_DESC(runpm, "PX runtime pm (1 = force enable, 0 = disable, -1 = PX only default)");
module_param_named(runpm, loonggpu_runtime_pm, int, 0444);

/**
 * DOC: vm_size (int)
 * Override the size of the GPU's per client virtual address space in GiB.  The default is -1 (automatic for each asic).
 */
MODULE_PARM_DESC(vm_size, "VM address space size in gigabytes (default 64GB)");
module_param_named(vm_size, loonggpu_vm_size, int, 0444);

/**
 * DOC: vm_block_size (int)
 * Override VM page table size in bits (default depending on vm_size and hw setup). The default is -1 (automatic for each asic).
 */
MODULE_PARM_DESC(vm_block_size, "VM page table size in bits (default depending on vm_size)");
module_param_named(vm_block_size, loonggpu_vm_block_size, int, 0444);

/**
 * DOC: vm_fault_stop (int)
 * Stop on VM fault for debugging (0 = never, 1 = print first, 2 = always). The default is 0 (No stop).
 */
MODULE_PARM_DESC(vm_fault_stop, "Stop on VM fault (0 = never (default), 1 = print first, 2 = always)");
module_param_named(vm_fault_stop, loonggpu_vm_fault_stop, int, 0444);

/**
 * DOC: vm_debug (int)
 * Debug VM handling (0 = disabled, 1 = enabled). The default is 0 (Disabled).
 */
MODULE_PARM_DESC(vm_debug, "Debug VM handling (0 = disabled (default), 1 = enabled)");
module_param_named(vm_debug, loonggpu_vm_debug, int, 0644);

/**
 * DOC: vm_update_mode (int)
 * Override VM update mode. VM updated by using CPU (0 = never, 1 = Graphics only, 2 = Compute only, 3 = Both). The default
 * is -1 (Only in large BAR(LB) systems Compute VM tables will be updated by CPU, otherwise 0, never).
 */
MODULE_PARM_DESC(vm_update_mode, "VM update using CPU (0 = never (default except for large BAR(LB)), 1 = Graphics only, 2 = Compute only (default for LB), 3 = Both");
module_param_named(vm_update_mode, loonggpu_vm_update_mode, int, 0444);
/*
 * Counters for the page-directory programming decision in
 * mmu_emit_flush_gpu_tlb(): how many times the two PGD WREGs were emitted and
 * how many times they were skipped because the register already held the
 * value.  Read-only module parameters rather than a printk, because a printk
 * on this per-submission path is slow enough to time a submission out.
 */
unsigned long loonggpu_pgd_writes;
unsigned long loonggpu_pgd_skips;
/*
 * Treat a VMID that is about to change owner as busy until the previous
 * owner's work has retired, not merely been scheduled (default 1).
 *
 * loonggpu_sync_peek_fence() relaxes same-ring fences to "the scheduled fence
 * has signalled", which is sound while a VMID keeps its owner - the ring orders
 * the work - and unsound when the VMID is handed to another VM, because the
 * reuse reprograms the page-directory register underneath work that is still
 * executing.  Runtime writable.
 */
int loonggpu_vmid_strict_idle = 1;
module_param_named(vmid_strict_idle, loonggpu_vmid_strict_idle, int, 0644);
MODULE_PARM_DESC(vmid_strict_idle,
	"Wait for a VMID's previous owner to retire before giving it to another VM (default 1; 0 = accept the scheduled fence)");
/*
 * Skip the page-directory WREGs when the MMU already holds that base.
 *
 * Default 0: write the pair on every submission, as the vendor driver does.
 * The skip cannot be made honest on this part - host reads of the whole 0x10000
 * block return 0, so the driver's own bookkeeping is the only input, and the
 * register is shared with the other pipe and with anything the firmware
 * reprograms.  A skip that turns out to be wrong leaves the walker with a page
 * directory nobody programmed, which is not worth the few percent it buys.
 */
int loonggpu_pgd_skip;
/*
 * Write only the page-directory base halves that move (default 0).
 *
 * A 32-bit WREG cannot be sampled half-way through, so only a base that moves
 * both halves can tear.  Off: the unconditional pair is what the vendor driver
 * programs.
 */
int loonggpu_pgd_partial_write;
/*
 * Microseconds to pause before reprogramming a page-directory base that really
 * changes, so a walk already in the memory system can land before the base it
 * was translating for moves.  0 disables it.
 */
int loonggpu_vmid_grace_us;
/*
 * Debug only: drop a queued VA clear without writing the page table.
 *
 * With 1, loonggpu_vm_clear_freed() frees the queued mapping and leaves the PTE
 * present: the range is not returned to the allocator (the mapping is gone from
 * vm->freed and the bo_va goes with it), so nothing else can map over it, but
 * the translation keeps pointing at memory TTM may hand out again.  That is why
 * this defaults to 0 and must never ship as anything else: it is a diagnostic
 * that trades correctness for a yes/no answer about one mechanism.
 */
int loonggpu_vm_skip_clear_freed;
module_param_named(vmid_grace_us, loonggpu_vmid_grace_us, int, 0644);
MODULE_PARM_DESC(vmid_grace_us,
	"Microseconds to pause before a real page-directory base change (default 0, 0 disables)");
/*
 * 1 = ask the command processor for idle when a VMID changes owner and before a
 * VM's page tables are freed.
 *
 * Both are events where the hardware may still be executing against the *old*
 * page directory: the handover rewrites the PD base of a VMID that the previous
 * client's packets may still name, and loonggpu_vm_fini() frees the levels of a
 * VM whose last packets may still be walking them.  The waits those paths
 * already take are fence waits, and a fence is a command-processor event, so
 * what this observes is the walker's own idle state, not a pipe drain.  A walk
 * in that window reports an access at an address nothing maps, either in-window
 * but unmapped or plainly outside the client VA window - the shape a walk that
 * read freed memory as a page-table entry produces.
 *
 * The wait is bounded and silent (loonggpu_wait_cp_idle_at_boundary): it polls
 * the CP status word for vmid_handover_idle_us and counts a timeout instead of
 * printing one, because a busy CP at a client switch is normal.  On by default.
 */
int loonggpu_vmid_handover_idle = 1;
module_param_named(vmid_handover_idle, loonggpu_vmid_handover_idle, int, 0644);
MODULE_PARM_DESC(vmid_handover_idle,
	"1 = wait (bounded) for the command processor to report idle at a VMID handover and before a VM's page tables are freed (default 1)");

/*
 * How long that wait may take, in microseconds.
 *
 * 20 ms covers a normal client switch against a busy CP (a few ms of queued
 * draws) without stalling a submission path for a multi-second draw; the count
 * of expiries is exposed as cp_idle_timeouts so a boot can show whether it is
 * enough.  0 disables the wait even when vmid_handover_idle=1.
 */
int loonggpu_vmid_handover_idle_us = 20000;
module_param_named(vmid_handover_idle_us, loonggpu_vmid_handover_idle_us, int, 0644);
MODULE_PARM_DESC(vmid_handover_idle_us,
	"Microseconds the VMID-handover/VM-teardown CP idle wait may take (default 20000, 0 disables)");
/*
 * 1 = on a ring timeout, dump where the command processor stopped (its read
 * pointer, the fence writeback, the 96 ring dwords around rptr, the timed-out
 * job's indirect buffer and the vmid bookkeeping) before the recovery destroys
 * that state.  Read-only; see loonggpu_ring_dump_stuck() in loonggpu_job.c.
 */
int loonggpu_stuck_dump = 1;
module_param_named(stuck_dump, loonggpu_stuck_dump, int, 0644);
MODULE_PARM_DESC(stuck_dump,
	"1 = dump the command processor's position and the ring around it on a ring timeout (default 1)");
/*
 * 1 = skip the per-submission FLUSH_VMID when the vmid's page-directory base
 * did not move in that call.  The invalidate is emitted on every submission,
 * but a page-table update that leaves the base alone still needs the
 * invalidation and is not visible from that function, so this stays 0.
 */
int loonggpu_flush_skip;
module_param_named(flush_skip, loonggpu_flush_skip, int, 0644);
MODULE_PARM_DESC(flush_skip,
	"1 = skip the vm invalidate when the page-directory base did not change (default 0)");
module_param_named(vm_skip_clear_freed, loonggpu_vm_skip_clear_freed, int, 0644);
MODULE_PARM_DESC(vm_skip_clear_freed,
	"1 = do not write the page table when a VA is freed (debugging only, default 0)");
module_param_named(pgd_partial_write, loonggpu_pgd_partial_write, int, 0644);
MODULE_PARM_DESC(pgd_partial_write,
	"Write only the page-directory base dwords that changed (default 0)");

module_param_named(pgd_skip, loonggpu_pgd_skip, int, 0644);
MODULE_PARM_DESC(pgd_skip,
	"Skip the page-directory register write when the MMU already holds that base (default 0 = always write; 1 = read back and skip)");
module_param_named(pgd_writes, loonggpu_pgd_writes, ulong, 0444);
MODULE_PARM_DESC(pgd_writes,
	"Times a page-directory base was actually programmed into the MMU");
module_param_named(pgd_skips, loonggpu_pgd_skips, ulong, 0444);
MODULE_PARM_DESC(pgd_skips,
	"Times the program was skipped because the register already held that base");
module_param_named(vmid_trace, loonggpu_vmid_trace, bool, 0644);
module_param_named(host_tlb_flush, loonggpu_host_tlb_flush, int, 0644);
MODULE_PARM_DESC(host_tlb_flush,
	"Out-of-band host-command TLB invalidate per submission (default 0: the ring-ordered flush in loonggpu_vm_flush() is used instead)");
/*
 * Recovery retires the access bundles of every ring after a successful reset,
 * which is only correct when that reset really replaced every engine.  A path
 * that cannot say which domains it stopped - a per-IP soft reset stops nothing
 * this driver can name - makes that inference an assumption.  This knob
 * chooses what happens to a ring whose domain the path did not cover:
 *
 *   0  retire it anyway (default)
 *   1  escalate once to a full reset and latch if that is not covered either
 *   2  latch immediately: close admission with OFFLINE_UNQUIESCED, keep the
 *      bundles, and say which domain was not proven stopped
 */
unsigned int loonggpu_domain_stop_policy;
module_param_named(domain_stop_policy, loonggpu_domain_stop_policy, uint, 0644);
MODULE_PARM_DESC(domain_stop_policy,
	"Recovery policy for a ring whose domain the reset did not prove stopped: 0 retire (default), 1 escalate once then latch, 2 latch");
module_param_named(fault_class_legacy, loonggpu_fault_class_legacy, int, 0644);
module_param_named(fault_addr0_lenient, loonggpu_fault_addr0_lenient, int, 0644);
MODULE_PARM_DESC(fault_addr0_lenient,
	"An unresolvable fault at address 0 whose vmid has no submission in flight is counted and dropped instead of quarantining the pipe (default 0: keep the fatal handling)");
module_param_named(fault_stale_lenient, loonggpu_fault_stale_lenient, int, 0644);
MODULE_PARM_DESC(fault_stale_lenient,
	"Count and drop a graphics fault with nothing in flight whose address this VM's page tables removed recently, instead of quarantining the pipe (default 1)");
module_param_named(fault_stale_window_ms, loonggpu_fault_stale_window_ms, int, 0644);
MODULE_PARM_DESC(fault_stale_window_ms,
	"How long a page-table clear stays current evidence for fault_stale_lenient, in ms (default 5000)");
module_param_named(fault_stale_need_idle, loonggpu_fault_stale_need_idle, int, 0644);
MODULE_PARM_DESC(fault_stale_need_idle,
	"Require that nothing of the faulting vmid is in flight before dropping a stale fault (default 1; 0 keeps only the page-table-log evidence)");
module_param_named(fault_stale_max, loonggpu_fault_stale_max, int, 0644);
MODULE_PARM_DESC(fault_stale_max,
	"How many stale faults may be dropped in one boot before the fatal handling returns (default 64)");
module_param_named(va_reserved_kb, loonggpu_va_reserved_kb, uint, 0644);
MODULE_PARM_DESC(va_reserved_kb,
	"Bottom of the GPU address space left unmapped, in KiB (default 1024, the client-VM floor; 0 lets a client map VA 0 so the address-0 fault can be told from a hardware report that carries no address)");
MODULE_PARM_DESC(fault_class_legacy,
	"Classify a fault by the VMID partition whenever the VM is not compute (default 0: classify by the VM that owns the PASID, and use the partition only when that VM is gone)");
MODULE_PARM_DESC(vmid_trace, "Log VM to VMID bindings (diagnostic, default 0)");
module_param_named(vm_trace_pte, loonggpu_vm_trace_pte, bool, 0644);
MODULE_PARM_DESC(vm_trace_pte,
	"Log every page-table clear job with the fences it waited on (diagnostic, default 0; one line per PTE job can flood dmesg)");
module_param_named(fault_flush_all, loonggpu_fault_flush_all, int, 0644);
MODULE_PARM_DESC(fault_flush_all,
	"Also invalidate every vmid before retrying a present-mapping fault (default 0)");

/**
 * DOC: vram_page_split (int)
 * Override the number of pages after the driver splits VRAM allocations
 * (default 2048, -1 = disable).
 */
MODULE_PARM_DESC(vram_page_split, "Number of pages after the driver splits VRAM allocations (default 2048, -1 = disable)");
module_param_named(vram_page_split, loonggpu_vram_page_split, int, 0444);

/**
 * DOC: exp_hw_support (int)
 * Enable experimental hw support (1 = enable). The default is 0 (disabled).
 */
MODULE_PARM_DESC(exp_hw_support, "experimental hw support (1 = enable, 0 = disable (default))");
module_param_named(exp_hw_support, loonggpu_exp_hw_support, int, 0444);

/**
 * DOC: sched_jobs (int)
 * Override the max number of jobs supported in the sw queue. The default is 32.
 */
MODULE_PARM_DESC(sched_jobs, "the max number of jobs supported in the sw queue (default 32)");
module_param_named(sched_jobs, loonggpu_sched_jobs, int, 0444);

/**
 * DOC: sched_hw_submission (int)
 * Override the max number of HW submissions. The default is 2.
 */
MODULE_PARM_DESC(sched_hw_submission, "the max number of HW submissions (default 2)");
module_param_named(sched_hw_submission, loonggpu_sched_hw_submission, int, 0444);

/**
 * DOC: job_hang_limit (int)
 * Set how much time allow a job hang and not drop it. The default is 0.
 */
MODULE_PARM_DESC(job_hang_limit, "how much time allow a job hang and not drop it (default 0)");
module_param_named(job_hang_limit, loonggpu_job_hang_limit, int, 0444);

/**
 * DOC: gpu_recovery (int)
 * Set to enable GPU recovery mechanism (1 = enable, 0 = disable, -1 = auto).
 * The default is 1: recovery is on.
 */
MODULE_PARM_DESC(gpu_recovery, "Enable GPU recovery mechanism, (1 = enable, 0 = disable, -1 = auto)");
module_param_named(gpu_recovery, loonggpu_gpu_recovery, int, 0444);

MODULE_PARM_DESC(loonggpu_using_ram, "Gpu uses memory instead vram"
		 "0: using vram for gpu 1:use system for gpu");
module_param_named(loonggpu_using_ram, loonggpu_using_ram, uint, 0444);

/**
 * DOC: queue_preemption_timeout_ms (int)
 * queue preemption timeout in ms (1 = Minimum, 9000 = default)
 */
int queue_preemption_timeout_ms = 9000;
module_param(queue_preemption_timeout_ms, int, 0644);
MODULE_PARM_DESC(queue_preemption_timeout_ms, "queue preemption timeout in ms (1 = Minimum, 9000 = default)");

/**
 * DOC: debug_evictions(bool)
 * Enable extra debug messages to help determine the cause of evictions
 */
bool debug_evictions;
module_param(debug_evictions, bool, 0644);
MODULE_PARM_DESC(debug_evictions, "enable eviction debug messages (false = default)");

/**
 * DOC: sched_policy (int)
 * Set scheduling policy. Default is HWS(hardware scheduling) with over-subscription.
 * Setting 1 disables over-subscription. Setting 2 disables HWS and statically
 * assigns queues to HQDs.
 */
int sched_policy = KCD_SCHED_POLICY_HWS;
module_param(sched_policy, int, 0444);
MODULE_PARM_DESC(sched_policy,
	"Scheduling policy (0 = HWS (Default), 1 = HWS without over-subscription, 2 = Non-HWS (Used for debugging only)");

/**
 * DOC: hws_max_conc_proc (int)
 * Maximum number of processes that HWS can schedule concurrently. The maximum is the
 * number of VMIDs assigned to the HWS, which is also the default.
 */
int hws_max_conc_proc = -1;
module_param(hws_max_conc_proc, int, 0444);
MODULE_PARM_DESC(hws_max_conc_proc,
	"Max # processes HWS can execute concurrently when sched_policy=0 (0 = no concurrency, #VMIDs for KCD = Maximum(default))");

/**
 *  * DOC: send_sigterm (int)
 *  * Send sigterm to VDD process on unhandled exceptions. Default is not to send sigterm
 *  * but just print errors on dmesg. Setting 1 enables sending sigterm.
 **/
int send_sigterm;
module_param(send_sigterm, int, 0444);
MODULE_PARM_DESC(send_sigterm,
		"Send sigterm to VDD process on unhandled exception (0 = disable, 1 = enable)");

/**
 * DOC: debug_largebar (int)
 * Set debug_largebar as 1 to enable simulating large-bar capability on non-large bar
 * system. This limits the VRAM size reported to ROCm applications to the visible
 * size, usually 256MB.
 * Default value is 0, diabled.
 */
int debug_largebar;
module_param(debug_largebar, int, 0444);
MODULE_PARM_DESC(debug_largebar,
	"Debug large-bar flag used to simulate large-bar capability on non-large bar machine (0 = disable, 1 = enable)");

/**
 * DOC: halt_if_hws_hang (int)
 * Halt if HWS hang is detected. Default value, 0, disables the halt on hang.
 * Setting 1 enables halt on hang.
 */
int halt_if_hws_hang;
module_param(halt_if_hws_hang, int, 0644);
MODULE_PARM_DESC(halt_if_hws_hang, "Halt if HWS hang is detected (0 = off (default), 1 = on)");

/**
 * DOC: loonggpu_cwsr_enable (int)
 * CWSR(compute wave store and resume) allows the GPU to preempt shader execution in
 * the middle of a compute wave. Default is 1 to enable this feature. Setting 0
 * disables it.
 */
int loonggpu_cwsr_enable = 1;
MODULE_PARM_DESC(cwsr_enable, "CWSR enable (0 = Off, 1 = On (Default))");
module_param_named(cwsr_enable, loonggpu_cwsr_enable, int, 0444);

/**
 * DOC: no_system_mem_limit(bool)
 * Disable system memory limit, to support multiple process shared memory
 */
bool no_system_mem_limit;
module_param(no_system_mem_limit, bool, 0644);
MODULE_PARM_DESC(no_system_mem_limit, "disable system memory limit (false = default)");

/**
 * DOC: loonggpu_virtual_apu (int)
 * If set to 1 (enabled), will use virtual apu system.
 */
MODULE_PARM_DESC(virtual_apu, "virtual apu system(1 = enable, 0 = disable).");
module_param_named(virtual_apu, loonggpu_virtual_apu, uint, 0444);

/**
 * DOC: noretry (int)
 * Disable XNACK retry in the SQ by default on LG200 hardware. On ASICs that
 * do not support per-process XNACK this also disables retry page faults.
 * (0 = retry enabled, 1 = retry disabled, -1 auto (default))
 */
MODULE_PARM_DESC(noretry,
	"Disable retry faults (0 = retry enabled, 1 = retry disabled, -1 auto (default))");
module_param_named(noretry, loonggpu_noretry, int, 0644);

/**
 * DOC: gpu_uart (int)
 * Debug GPU UART (0 = disabled, 1 = enabled). The default is 0 (Disabled).
 */
MODULE_PARM_DESC(gpu_uart, "Debug GPU UART (0 = disabled (default), 1 = enabled)");
module_param_named(gpu_uart, loonggpu_gpu_uart, int, 0644);

/**
 * DOC: ls7a2000_mode_limit (bool)
 * Limit the maximum resolution to 1920x1080 for 7A2000.
 * (0 = disabled, 1 = enabled). The default is 0 (Disabled).
 */
MODULE_PARM_DESC(ls7a2000_mode_limit, "Mode limit (0 = disabled (default), 1 = enabled)");
module_param_named(ls7a2000_mode_limit, loonggpu_ls7a2000_mode_limit, int, 0644);

MODULE_PARM_DESC(ls7a2000_mode_limit_soft, "Mode limit (0 = disabled (default), 1 = enabled)");
module_param_named(ls7a2000_mode_limit_soft, loonggpu_ls7a2000_mode_limit_soft, int, 0644);

static const struct pci_device_id pciidlist[] = {
	{0x0014, 0x7A25, PCI_ANY_ID, PCI_ANY_ID, 0, 0, CHIP_LG100},
	{0x0014, 0x7A35, PCI_ANY_ID, PCI_ANY_ID, 0, 0, CHIP_LG200},
	{0, 0, 0}
};

struct pci_dev *loongson_gpu_pdev;
static unsigned long pci_gpu_flags = CHIP_NO_GPU;

static struct drm_driver kms_driver;
static int loongson_vga_pci_register(struct pci_dev *pdev,
				 const struct pci_device_id *ent);

static int loonggpu_pci_probe(struct pci_dev *pdev,
			    const struct pci_device_id *ent)
{
	unsigned long flags = ent->driver_data;
	int ret;

	if ((flags & LOONGGPU_EXP_HW_SUPPORT) && !loonggpu_exp_hw_support) {
		DRM_INFO("This hardware requires experimental hardware support.\n"
			 "See modparam exp_hw_support\n");
		return -ENODEV;
	}
	ret = pci_enable_device(pdev);
	if (ret)
		return ret;

	loongson_gpu_pdev = pdev;
	pci_gpu_flags = flags;

	return 0;
}

static void
loonggpu_pci_remove(struct pci_dev *pdev)
{
	pci_disable_device(pdev);
}

static void
loonggpu_pci_shutdown(struct pci_dev *pdev)
{
	struct drm_device *dev = pci_get_drvdata(pdev);
	struct loonggpu_device *adev = dev->dev_private;

	/* Tear the device down in case it runs in a VM and the hypervisor
	 * needs it: that is not detectable, so it is done unconditionally. */
	loonggpu_device_ip_suspend(adev);
}

static int loonggpu_pmops_suspend(struct device *dev)
{
	struct pci_dev *pdev = to_pci_dev(dev);

	struct drm_device *drm_dev = pci_get_drvdata(pdev);
	return loonggpu_device_suspend(drm_dev, true, true);
}

static int loonggpu_pmops_resume(struct device *dev)
{
	struct pci_dev *pdev = to_pci_dev(dev);
	struct drm_device *drm_dev = pci_get_drvdata(pdev);

	return loonggpu_device_resume(drm_dev, true, true);
}

static int loonggpu_pmops_freeze(struct device *dev)
{
	struct pci_dev *pdev = to_pci_dev(dev);

	struct drm_device *drm_dev = pci_get_drvdata(pdev);
	return loonggpu_device_suspend(drm_dev, false, true);
}

static int loonggpu_pmops_thaw(struct device *dev)
{
	struct pci_dev *pdev = to_pci_dev(dev);

	struct drm_device *drm_dev = pci_get_drvdata(pdev);
	return loonggpu_device_resume(drm_dev, false, true);
}

static int loonggpu_pmops_poweroff(struct device *dev)
{
	struct pci_dev *pdev = to_pci_dev(dev);

	struct drm_device *drm_dev = pci_get_drvdata(pdev);
	return loonggpu_device_suspend(drm_dev, true, true);
}

static int loonggpu_pmops_restore(struct device *dev)
{
	struct pci_dev *pdev = to_pci_dev(dev);

	struct drm_device *drm_dev = pci_get_drvdata(pdev);
	return loonggpu_device_resume(drm_dev, false, true);
}

static int loonggpu_pmops_runtime_suspend(struct device *dev)
{
	pm_runtime_forbid(dev);
	return -EBUSY;
}

static int loonggpu_pmops_runtime_resume(struct device *dev)
{
	return -EINVAL;
}

static int loonggpu_pmops_runtime_idle(struct device *dev)
{
	pm_runtime_forbid(dev);
	return -EBUSY;
}

long loonggpu_drm_ioctl(struct file *filp,
		      unsigned int cmd, unsigned long arg)
{
	struct drm_file *file_priv = filp->private_data;
	struct drm_device *dev;
	long ret;
	dev = file_priv->minor->dev;
	ret = pm_runtime_get_sync(dev->dev);
	if (ret < 0)
		return ret;

	ret = drm_ioctl(filp, cmd, arg);

	pm_runtime_mark_last_busy(dev->dev);
	pm_runtime_put_autosuspend(dev->dev);
	return ret;
}

/**
 * loongson_vga_pci_devices  -- pci device id info
 *
 * __u32 vendor, device            Vendor and device ID or PCI_ANY_ID
 * __u32 subvendor, subdevice     Subsystem ID's or PCI_ANY_ID
 * __u32 class, class_mask        (class,subclass,prog-if) triplet
 * kernel_ulong_t driver_data     Data private to the driver
 */
static struct pci_device_id loongson_vga_pci_devices[] = {
	{PCI_DEVICE(PCI_VENDOR_ID_LOONGSON, 0x7a36)},
	{PCI_DEVICE(PCI_VENDOR_ID_LOONGSON, 0x7a46)},
	{PCI_DEVICE(PCI_VENDOR_ID_LOONGSON, 0x7a06)},
	{0x0014, 0x9a10, PCI_ANY_ID, PCI_ANY_ID, 0, 0, CHIP_LG210},
	{0, 0, 0, 0, 0, 0, 0},
};

MODULE_DEVICE_TABLE(pci, loongson_vga_pci_devices);
struct pci_dev *loongson_dc_pdev;
EXPORT_SYMBOL(loongson_dc_pdev);

static const guid_t prp_guid =
    GUID_INIT(0xdaffd814, 0x6eba, 0x4d8c,
          0x8a, 0x91, 0xbc, 0x9b, 0xbf, 0x4a, 0xa3, 0x01);

void *loonggpu_get_vram_info(struct device *dev, unsigned long *size)
{
	struct acpi_buffer buf = { ACPI_ALLOCATE_BUFFER };
	const union acpi_object *desc, *uuid, *dcvram_desc = NULL;
	const union acpi_object *el0, *el1 = NULL, *el2 = NULL;
	acpi_status status;
	int i;

	status = acpi_evaluate_object_typed(ACPI_HANDLE(dev), "_DSD", NULL,
			&buf, ACPI_TYPE_PACKAGE);
	if (ACPI_FAILURE(status)) {
		dev_err(dev, "ACPI _DSD object not found\n");
		return NULL;
	}

	/* Look for the dc vram UUID */
	desc = buf.pointer;
	for (i = 0; i < desc->package.count; i++) {
		uuid = &desc->package.elements[i];

		if (uuid->type != ACPI_TYPE_BUFFER ||
				uuid->buffer.length != 16) {
			pr_info("error uuid\n");
			break;
		}
		if (memcmp(uuid->buffer.pointer, &prp_guid, 16) == 0) {
			dcvram_desc = &desc->package.elements[i + 1];
			break;
		}
	}

	if (!dcvram_desc) {
		dev_err(dev, "ACPI dc vram Descriptors not found\n");
		return NULL;
	}

	el0 = &dcvram_desc->package.elements[0];
	if (el0->type == ACPI_TYPE_STRING && !memcmp(el0->string.pointer, "vram_info", 9)) {
		el1 = &dcvram_desc->package.elements[1];
		el2 = &dcvram_desc->package.elements[2];
		if (el1->integer.value == 0 || el2->integer.value == 0) {
			printk("DC vram reserve addr/size error, please update acpi table!!!\n");
			return NULL;
		}
	}
	if (!el1 || !el2) {
		printk("loonggpu dc _DSD package info error\n");
		return NULL;
	}

	*size = el2->integer.value;
	return (void *)el1->integer.value;
}


resource_size_t g_vram_base = 0;
resource_size_t g_vram_size = 0;

/**
 * loongson_vga_pci_register -- add pci device
 *
 * @pdev PCI device
 * @ent pci device id
 */
static int loongson_vga_pci_register(struct pci_dev *pdev,
			const struct pci_device_id *ent)

{
	int ret;
	u32 crtc_cfg;
	u32 i;
	u32 hsync_val, vsync_val, crtc_pan;
	resource_size_t dc_rmmio_base;
	resource_size_t dc_rmmio_size;
	void __iomem *dc_rmmio;
	struct drm_device *dev;
	struct loonggpu_device *adev;
	int retry = 0;
	struct pci_dev *gpu_pdev;
	const struct drm_format_info *format = NULL;

	ret = pci_enable_device(pdev);
	if (ret)
		return ret;

	if (pdev->device == 0x9a10) {
		loongson_gpu_pdev = pdev;
		pci_gpu_flags = ent->driver_data;
	}

	/* LG100 GPU uses a "gsgpu" name for the drm driver */
	if (loongson_gpu_pdev && loongson_gpu_pdev->device == 0x7a25)
		kms_driver.name = "gsgpu";

	if (!loongson_gpu_pdev) {
		kms_driver.name = "loongdc";
	}

	if (pdev->device == 0x7a36) {
		gdc_reg = &ls7a2000_dc_reg;
	} else if (pdev->device == 0x7a46) {
		gdc_reg = &ls2k3000_dc_reg;
	} else if (pdev->device == 0x7a06) {
		gdc_reg = &ls7a1000_dc_reg;
		gpu_pdev = pci_get_device(0x0014, 0x7A15, NULL);
		if (gpu_pdev) {
			g_vram_base = pci_resource_start(gpu_pdev, 2);
			g_vram_size = pci_resource_len(gpu_pdev, 2);
			pci_dev_put(gpu_pdev);
		}
	} else if (pdev->device == 0x9a10) {
		gdc_reg = &ls9a1000_dc_reg;
 	}

	if (pdev->device != 0x9a10) {
		loongson_dc_pdev = pdev;
		dc_rmmio_base = pci_resource_start(pdev, 0);
		dc_rmmio_size = pci_resource_len(pdev, 0);
		dc_rmmio = pci_iomap(pdev, 0, dc_rmmio_size);

		if (pdev->device == 0x7a46) {
			for (i = 0; i < 2; i++) {
				crtc_pan = readl(dc_rmmio + gdc_reg->crtc_reg[i].panelcfg);
				hsync_val = readl(dc_rmmio + gdc_reg->crtc_reg[i].hsync);
				vsync_val = readl(dc_rmmio + gdc_reg->crtc_reg[i].vsync);
				crtc_cfg = readl(dc_rmmio + gdc_reg->crtc_reg[i].cfg);
				crtc_cfg &= ~CRTC_CFG_ENABLE;
				crtc_pan &= ~CRTC_PANCFG_DE;
				crtc_pan &= ~CRTC_PANCFG_CLKEN;
				hsync_val &= ~CRTC_HSYNC_POLSE;
				vsync_val &= ~CRTC_VSYNC_POLSE;

				writel(crtc_pan, dc_rmmio + gdc_reg->crtc_reg[i].panelcfg);
				writel(hsync_val, dc_rmmio + gdc_reg->crtc_reg[i].hsync);
				writel(vsync_val, dc_rmmio + gdc_reg->crtc_reg[i].vsync);
				writel(crtc_cfg, dc_rmmio + gdc_reg->crtc_reg[i].cfg);
			}
		} else {
			for (i = 0; i < 2; i++) {
				crtc_cfg = readl(dc_rmmio + gdc_reg->crtc_reg[i].cfg);
				crtc_cfg &= ~CRTC_CFG_ENABLE;
				writel(crtc_cfg, dc_rmmio + gdc_reg->crtc_reg[i].cfg);
			}
		}
	}

	ret = lg_kick_out_firmware_fb(0, ~0, &kms_driver);
	if (ret)
		return ret;

	dev = drm_dev_alloc(&kms_driver, &pdev->dev);
	if (IS_ERR(dev))
		return PTR_ERR(dev);

#if defined(LG_DDEV_HAS_PDEV)
	dev->pdev = pdev;
#endif

	pci_set_drvdata(pdev, dev);
	if (pdev->device != 0x9a10 && loongson_gpu_pdev)
		pci_set_drvdata(loongson_gpu_pdev, dev);

	ret = loonggpu_driver_load_kms(dev, pci_gpu_flags);
	if (ret)
		goto err_pci;

retry_init:
	ret = drm_dev_register(dev, pci_gpu_flags);
	if (ret == -EAGAIN && ++retry <= 3) {
		DRM_INFO("retry init %d\n", retry);
		/* Don't request EX mode too frequently which is attacking */
		msleep(5000);
		goto retry_init;
	}

	if (ret)
		goto err_pci;

	adev = dev->dev_private;
	/*
	 * The minors, and with them the debugfs roots, exist now, so the
	 * components registered during load can be created.
	 */
	loonggpu_debugfs_create_pending(adev);
	if (adev->gmc.real_vram_size <= (32*1024*1024))
		format = drm_format_info(DRM_FORMAT_C8);

	drm_client_setup(dev, format);

	return 0;

err_pci:
	pci_disable_device(pdev);
	drm_dev_put(dev);
	return ret;
}

/**
 * loongson_vga_pci_unregister -- release drm device
 *
 * @pdev PCI device
 */
static void loongson_vga_pci_unregister(struct pci_dev *pdev)
{
	struct drm_device *dev = pci_get_drvdata(pdev);

	drm_dev_unregister(dev);
	drm_dev_put(dev);
	pci_disable_device(pdev);
	pci_set_drvdata(pdev, NULL);
	if (pdev->device != 0x9a10)
		pci_set_drvdata(loongson_gpu_pdev, NULL);
}

static const struct dev_pm_ops loonggpu_pm_ops = {
	.suspend = loonggpu_pmops_suspend,
	.resume = loonggpu_pmops_resume,
	.freeze = loonggpu_pmops_freeze,
	.thaw = loonggpu_pmops_thaw,
	.poweroff = loonggpu_pmops_poweroff,
	.restore = loonggpu_pmops_restore,
	.runtime_suspend = loonggpu_pmops_runtime_suspend,
	.runtime_resume = loonggpu_pmops_runtime_resume,
	.runtime_idle = loonggpu_pmops_runtime_idle,
};

static int loonggpu_flush(struct file *f, fl_owner_t id)
{
	struct drm_file *file_priv = f->private_data;
	struct loonggpu_fpriv *fpriv = file_priv->driver_priv;

	loonggpu_ctx_mgr_entity_flush(&fpriv->ctx_mgr);

	return 0;
}

static const struct file_operations loonggpu_driver_kms_fops = {
	.owner = THIS_MODULE,
	.open = drm_open,
	.flush = loonggpu_flush,
	.release = drm_release,
	.unlocked_ioctl = loonggpu_drm_ioctl,
	lg_set_file_mmap_ops
	.poll = drm_poll,
	.read = drm_read,
#ifdef CONFIG_COMPAT
	.compat_ioctl = loonggpu_kms_compat_ioctl,
#endif
#ifdef FOP_UNSIGNED_OFFSET
	.fop_flags = FOP_UNSIGNED_OFFSET,
#endif
};

static bool
loonggpu_get_crtc_scanout_position(struct drm_device *dev, unsigned int pipe,
				 bool in_vblank_irq, int *vpos, int *hpos,
				 ktime_t *stime, ktime_t *etime,
				 const struct drm_display_mode *mode)
{
	return loonggpu_display_get_crtc_scanoutpos(dev, pipe, 0, vpos, hpos,
						  stime, etime, mode);
}

static struct drm_driver kms_driver = {
	.driver_features = DRIVER_HAVE_IRQ | DRIVER_GEM
#if defined(LG_DRM_DRIVER_IRQ_SHARED_FLAG_PRESENT)
		| DRIVER_IRQ_SHARED
#endif
#if defined(LG_DRM_DRIVER_PRIME_FLAG_PRESENT)
		| DRIVER_PRIME
#endif
		| DRIVER_MODESET | DRIVER_SYNCOBJ
#ifdef LG_DRM_DRIVER_SYNCOBJ_TIMELINE_PRESENT
		| DRIVER_SYNCOBJ_TIMELINE
#endif
		| DRIVER_RENDER | DRIVER_ATOMIC,
	.open = loonggpu_driver_open_kms,
	.postclose = loonggpu_driver_postclose_kms,
	.unload = loonggpu_driver_unload_kms,
	lg_drm_driver_get_vblank_counter_setting(loonggpu_get_vblank_counter_kms)
	lg_drm_driver_get_vblank_timestamp_setting()
	lg_drm_driver_get_scanout_position_setting(loonggpu_get_crtc_scanout_position)
#ifdef CONFIG_DRM_LEGACY
	.irq_handler = loonggpu_irq_handler,
#endif
	.ioctls = loonggpu_ioctls_kms,
	lg_drm_driver_gem_free_setting(loonggpu_gem_object_free)
	lg_drm_driver_gem_open_setting(loonggpu_gem_object_open)
	lg_drm_driver_gem_close_setting(loonggpu_gem_object_close)
	.dumb_create = loonggpu_mode_dumb_create,
	.dumb_map_offset = loonggpu_mode_dumb_mmap,
#if !defined(LG_DRM_FB_HELPER_FUNCS_HAS_FB_PROBE)
	.fbdev_probe = loonggpufb_create,
#endif
	.fops = &loonggpu_driver_kms_fops,

	lg_drm_driver_prime_handle_to_fd_setting(drm_gem_prime_handle_to_fd)
	lg_drm_driver_prime_fd_to_handle_setting(drm_gem_prime_fd_to_handle)
	lg_drm_driver_gem_prime_export_setting(lg_loonggpu_gem_prime_export)
	.gem_prime_import = loonggpu_gem_prime_import,

	LG_DRM_DRIVER_GEM_PRIME_RES_OBJ_CALLBACK

	lg_drm_driver_gem_prime_get_sg_setting(loonggpu_gem_prime_get_sg_table)
	lg_drm_driver_gem_prime_vmap_setting(loonggpu_gem_prime_vmap)
	lg_drm_driver_gem_prime_vunmap_setting(loonggpu_gem_prime_vunmap)
	lg_drm_driver_gem_prime_mmap_setting(loonggpu_gem_prime_mmap)
	.gem_prime_import_sg_table = loonggpu_gem_prime_import_sg_table,

	.name = DRIVER_NAME,
	.desc = DRIVER_DESC,
#if defined(LG_DRM_DRIVER_HAS_DATE)
	.date = DRIVER_DATE,
#endif
	.major = KMS_DRIVER_MAJOR,
	.minor = KMS_DRIVER_MINOR,
	.patchlevel = KMS_DRIVER_PATCHLEVEL,
	.fbdev_probe = loonggpu_driver_fbdev_probe,
};

static struct drm_driver *driver;
static struct pci_driver *pdriver;
static struct pci_driver *loongson_dc_pdriver;

static struct pci_driver loonggpu_kms_pci_driver = {
	.name = DRIVER_NAME,
	.id_table = pciidlist,
	.probe = loonggpu_pci_probe,
	.remove = loonggpu_pci_remove,
};

/**
 * loongson_vga_pci_driver -- pci driver structure
 *
 * .id_table : must be non-NULL for probe to be called
 * .probe: New device inserted
 * .remove: Device removed
 * .resume: Device suspended
 * .suspend: Device woken up
 */
static struct pci_driver loongson_vga_pci_driver = {
	.name = "loonggpu-dc",
	.id_table = loongson_vga_pci_devices,
	.probe = loongson_vga_pci_register,
	.remove = loongson_vga_pci_unregister,
	.shutdown = loonggpu_pci_shutdown,
	.driver.pm = &loonggpu_pm_ops,
};

static int __init loonggpu_init(void)
{
	int r;

	if (lg_vgacon_text_force()) {
		DRM_ERROR("VGACON disables loonggpu kernel modesetting.\n");
		return -EINVAL;
	}

	if (!loonggpu_support)
		return -EINVAL;

	if (!check_vbios_info()) {
		DRM_INFO("loonggpu can not support this board!!!\n");
		return -EINVAL;
	}

	r = loonggpu_sync_init();
	if (r)
		goto error_sync;

	r = loonggpu_fence_slab_init();
	if (r)
		goto error_fence;

	/* Ignore KCD init failures. Normal when CONFIG_VDD_LOONGSON is not set. */
	loonggpu_lgkcd_init();

	DRM_INFO("loonggpu kernel modesetting enabled.\n");
	driver = &kms_driver;
	pdriver = &loonggpu_kms_pci_driver;
	loongson_dc_pdriver = &loongson_vga_pci_driver;
	driver->num_ioctls = loonggpu_max_kms_ioctl;

	r = pci_register_driver(pdriver);
	if (r) {
		goto error_sync;
	}

	r = pci_register_driver(loongson_dc_pdriver);
	if (r) {
		goto error_sync;
	}

	return 0;

error_fence:
	loonggpu_sync_fini();

error_sync:
	return r;
}

static void __exit loonggpu_exit(void)
{
	pci_unregister_driver(loongson_dc_pdriver);
	pci_unregister_driver(pdriver);
	loonggpu_lgkcd_fini();
	loonggpu_sync_fini();
	loonggpu_fence_slab_fini();
}

module_init(loonggpu_init);
module_exit(loonggpu_exit);

MODULE_AUTHOR(DRIVER_AUTHOR);
MODULE_DESCRIPTION(DRIVER_DESC);
MODULE_LICENSE("GPL and additional rights");
