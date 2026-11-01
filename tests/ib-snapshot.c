/* SPDX-License-Identifier: MIT
 * Host shim for the client-IB diagnostic snapshot.
 *
 * loonggpu_ib_snapshot() is production code extracted from
 * loonggpu/loonggpu_ib.c into production.inc.  The shim supplies the mapping
 * lookup, the BO size and a kmap that can fail.  No DRM node, no MMIO.
 *
 * Run with tests/verify-ib-snapshot.py.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint64_t u64;
typedef uint32_t u32;

#define LOONGGPU_GPU_PAGE_SIZE 4096u
#define LOONGGPU_IB_SNAPSHOT_HEAD 32
#define LOONGGPU_IB_SNAPSHOT_TAIL 16
#define min_t(type, a, b) ((type)((a) < (b) ? (a) : (b)))

struct loonggpu_bo { u64 size; };
struct loonggpu_vm_bo_base { struct loonggpu_bo *bo; };
struct loonggpu_bo_va { struct loonggpu_vm_bo_base base; };

struct loonggpu_bo_va_mapping {
   u64 start;
   u64 last;
   u64 offset;
   struct loonggpu_bo_va *bo_va;
};

struct loonggpu_vm { int unused; };

struct loonggpu_ib {
   void *sa_bo;
   uint32_t length_dw;
   uint64_t gpu_addr;
   uint32_t *ptr;
   uint32_t flags;
   bool snapshot_valid;
   uint32_t snapshot_head_len;
   uint32_t snapshot_tail_len;
   uint32_t snapshot_head[LOONGGPU_IB_SNAPSHOT_HEAD];
   uint32_t snapshot_tail[LOONGGPU_IB_SNAPSHOT_TAIL];
};

static u64 loonggpu_bo_size(struct loonggpu_bo *bo) { return bo->size; }

static struct loonggpu_bo_va_mapping *test_mapping;
static void *kmap_result;
static int kmap_calls;

static struct loonggpu_bo_va_mapping *
loonggpu_vm_bo_lookup_mapping(struct loonggpu_vm *vm, u64 addr)
{
   (void)vm;
   (void)addr;
   return test_mapping;
}

static int loonggpu_bo_kmap(struct loonggpu_bo *bo, void **ptr)
{
   (void)bo;
   kmap_calls++;
   *ptr = kmap_result;
   return kmap_result ? 0 : -1;
}

#include "production.inc"

static int failures;

static void check(bool ok, const char *name, const char *detail)
{
   printf("{\"case\":\"%s\",\"result\":\"%s\",\"detail\":\"%s\"}\n",
          name, ok ? "pass" : "fail", detail ? detail : "");
   if (!ok)
      failures++;
}

static struct loonggpu_vm vm;
static struct loonggpu_bo_va bo_va;
static struct loonggpu_bo bo;
static struct loonggpu_bo_va_mapping mapping;
static struct loonggpu_ib ib;
static u32 buffer[256];

static void reset(u32 dwords)
{
   u32 i;

   for (i = 0; i < 256; i++)
      buffer[i] = 0x10000000u + i;
   memset(&ib, 0, sizeof(ib));
   ib.length_dw = dwords;
   ib.gpu_addr = 0x40000;
   bo.size = sizeof(buffer);
   bo_va.base.bo = &bo;
   mapping.start = 0x40000 / LOONGGPU_GPU_PAGE_SIZE;
   mapping.last = (0x40000 + 4096) / LOONGGPU_GPU_PAGE_SIZE - 1;
   mapping.offset = 0;
   mapping.bo_va = &bo_va;
   test_mapping = &mapping;
   kmap_result = buffer;
   kmap_calls = 0;
}

int main(void)
{
   int i;
   bool head_ok, tail_ok;

   /* C1: a long buffer keeps its first 32 and last 16 dwords. */
   reset(64);
   loonggpu_ib_snapshot(&vm, &ib);
   head_ok = true;
   for (i = 0; i < LOONGGPU_IB_SNAPSHOT_HEAD; i++)
      head_ok &= ib.snapshot_head[i] == buffer[i];
   tail_ok = true;
   for (i = 0; i < LOONGGPU_IB_SNAPSHOT_TAIL; i++)
      tail_ok &= ib.snapshot_tail[i] == buffer[64 - LOONGGPU_IB_SNAPSHOT_TAIL + i];
   check(ib.snapshot_valid && ib.snapshot_head_len == 32 && ib.snapshot_tail_len == 16
            && head_ok && tail_ok,
         "head-and-tail",
         "a 64-dword buffer yields its first 32 and last 16 dwords");

   /* C2: a buffer no longer than both windows has no separate tail. */
   reset(40);
   loonggpu_ib_snapshot(&vm, &ib);
   check(ib.snapshot_valid && ib.snapshot_head_len == 32 && ib.snapshot_tail_len == 0,
         "short-buffer", "a 40-dword buffer yields only a head");

   /* C3: a tiny buffer copies exactly its length. */
   reset(4);
   loonggpu_ib_snapshot(&vm, &ib);
   check(ib.snapshot_valid && ib.snapshot_head_len == 4 && ib.snapshot_tail_len == 0
            && ib.snapshot_head[3] == buffer[3],
         "tiny-buffer", "a 4-dword buffer copies four dwords");

   /* C4: an unmapped address is reported, not dereferenced. */
   reset(64);
   test_mapping = NULL;
   loonggpu_ib_snapshot(&vm, &ib);
   check(!ib.snapshot_valid && kmap_calls == 0,
         "no-mapping", "an unmapped buffer is reported unavailable");

   /* C5: a BO without CPU access is reported. */
   reset(64);
   kmap_result = NULL;
   loonggpu_ib_snapshot(&vm, &ib);
   check(!ib.snapshot_valid, "kmap-fails",
         "a BO the CPU cannot reach leaves the snapshot unavailable");

   /* C6: a range past the BO is not read at all. */
   reset(64);
   bo.size = 16 * sizeof(u32);
   loonggpu_ib_snapshot(&vm, &ib);
   check(!ib.snapshot_valid && kmap_calls == 0, "past-bo-end",
         "a buffer running past its BO is refused before any CPU access");

   /* C7: nothing to copy. */
   reset(0);
   loonggpu_ib_snapshot(&vm, &ib);
   check(!ib.snapshot_valid && kmap_calls == 0, "empty",
         "an empty buffer is reported unavailable");

   /* C8: a stale success cannot survive a failed capture. */
   reset(64);
   loonggpu_ib_snapshot(&vm, &ib);
   test_mapping = NULL;
   loonggpu_ib_snapshot(&vm, &ib);
   check(!ib.snapshot_valid && ib.snapshot_head_len == 0 && ib.snapshot_tail_len == 0,
         "no-stale-snapshot",
         "a later failed capture clears the previous lengths");

   printf("{\"case\":\"ib-snapshot\",\"result\":\"%s\",\"failures\":%d}\n",
          failures ? "fail" : "pass", failures);
   return failures ? 1 : 0;
}
