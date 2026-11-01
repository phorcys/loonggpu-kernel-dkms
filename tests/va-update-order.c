/* SPDX-License-Identifier: MIT
 * Host shim for the VA-update publication path.
 *
 * loonggpu_gem_va_update_vm() is production code extracted from
 * loonggpu/loonggpu_gem.c into production.inc.  The shim supplies the device,
 * the VM readiness predicate and counters for the two things the function may
 * do: publish directories, or skip because the device is offline.  No DRM
 * node, no device, no MMIO.
 *
 * Run with tests/verify-va-update-order.py.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint64_t u64;
typedef uint32_t u32;

struct task_struct {
   int pid;
   char comm[16];
};

static struct task_struct task = { 4242, "va-ioctl" };
#define current (&task)

struct device { int unused; };
struct loonggpu_device { struct device *dev; };
#define ERESTARTSYS 512
struct loonggpu_vm { int unused; };
struct loonggpu_bo_va { int unused; };

static int ready_ret = 1;
static int cannot_submit;
static int directories_calls, directories_error;
static int offline_messages, error_logs;
static int bo_update_calls, clear_freed_calls;

static int loonggpu_vm_ready(struct loonggpu_vm *vm) { (void)vm; return ready_ret; }
static bool loonggpu_device_cannot_submit(struct loonggpu_device *adev)
{
   (void)adev;
   return cannot_submit;
}
static int loonggpu_vm_update_directories(struct loonggpu_device *adev,
                                          struct loonggpu_vm *vm)
{
   (void)adev; (void)vm;
   directories_calls++;
   return directories_error;
}
static int loonggpu_vm_bo_update(struct loonggpu_device *adev,
                                 struct loonggpu_bo_va *bo_va, bool clear)
{
   (void)adev; (void)bo_va; (void)clear;
   bo_update_calls++;
   return 0;
}
static int loonggpu_vm_clear_freed(struct loonggpu_device *adev,
                                   struct loonggpu_vm *vm, void *fence)
{
   (void)adev; (void)vm; (void)fence;
   clear_freed_calls++;
   return 0;
}

#define dev_info_ratelimited(dev, fmt, ...) do { (void)(dev); offline_messages++; } while (0)
#define DRM_ERROR(fmt, ...) do { error_logs++; } while (0)

#include "production.inc"

static int failures;

static void check(bool ok, const char *name, const char *detail)
{
   printf("{\"case\":\"%s\",\"result\":\"%s\",\"detail\":\"%s\"}\n",
          name, ok ? "pass" : "fail", detail ? detail : "");
   if (!ok)
      failures++;
}

static void reset(void)
{
   ready_ret = 1;
   cannot_submit = 0;
   directories_calls = directories_error = 0;
   offline_messages = error_logs = 0;
   bo_update_calls = clear_freed_calls = 0;
}

int main(void)
{
   struct loonggpu_device adev;
   struct loonggpu_vm vm;
   struct loonggpu_bo_va bo_va;

   memset(&adev, 0, sizeof(adev));
   memset(&vm, 0, sizeof(vm));
   memset(&bo_va, 0, sizeof(bo_va));

   /* C1: a ready VM publishes its directories exactly once. */
   reset();
   loonggpu_gem_va_update_vm(&adev, &vm, &bo_va, 0 /* MAP */);
   check(directories_calls == 1 && error_logs == 0,
         "directories-once", "the directory tree is published once");

   /* C2: the page tables are written by the ioctl, not here - for every
    * operation.  A second write here would issue two updates for the same
    * bo_va. */
   check(bo_update_calls == 0 && clear_freed_calls == 0,
         "no-second-map",
         "no page-table write and no deferred clear happen in the publication step");
   reset();
   loonggpu_gem_va_update_vm(&adev, &vm, &bo_va, 2 /* REPLACE */);
   check(bo_update_calls == 0 && directories_calls == 1,
         "replace-no-second-map",
         "REPLACE publishes directories without re-running the page-table update");

   /* C3: a VM that is not ready does nothing. */
   reset();
   ready_ret = 0;
   loonggpu_gem_va_update_vm(&adev, &vm, &bo_va, 0);
   check(directories_calls == 0 && offline_messages == 0,
         "not-ready", "an unready VM is left alone");

   /* C4: an offline device says so once and does not try. */
   reset();
   cannot_submit = 1;
   loonggpu_gem_va_update_vm(&adev, &vm, &bo_va, 0);
   check(directories_calls == 0 && offline_messages == 1,
         "offline-says-once",
         "the offline skip is reported once and issues no work");

   /* C5: a directory error is logged, and -ERESTARTSYS keeps its quiet
    * treatment (the caller retries). */
   reset();
   directories_error = -5;
   loonggpu_gem_va_update_vm(&adev, &vm, &bo_va, 0);
   check(error_logs == 1, "error-logged", "a failed publication is reported");

   reset();
   directories_error = -512; /* -ERESTARTSYS */
   loonggpu_gem_va_update_vm(&adev, &vm, &bo_va, 0);
   check(error_logs == 0, "restartsys-quiet",
         "a restartable error stays quiet for the retrying caller");

   printf("{\"case\":\"va-update-order\",\"result\":\"%s\",\"failures\":%d}\n",
          failures ? "fail" : "pass", failures);
   return failures ? 1 : 0;
}
