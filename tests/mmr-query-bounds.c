/* SPDX-License-Identifier: MIT
 * Host shim for the register-query bounds.
 *
 * loonggpu_kms_read_mmr_regs() is production code extracted from
 * loonggpu/loonggpu_kms.c into production.inc.  The shim supplies the
 * environment: a counting allocator, a copy_to_user that can fail, and a
 * register reader that records how many times it was asked.  No DRM node, no
 * device, no MMIO.
 *
 * Run with tests/verify-mmr-query-bounds.py.
 */
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* UAPI constants; verify-mmr-query-bounds.py checks these against the
 * header. */
#define LOONGGPU_INFO_MMR_SE_INDEX_SHIFT 0
#define LOONGGPU_INFO_MMR_SE_INDEX_MASK 0xff
#define LOONGGPU_INFO_MMR_SH_INDEX_SHIFT 8
#define LOONGGPU_INFO_MMR_SH_INDEX_MASK 0xff

/* The kernel's address-space annotation; a host build has one address space. */
#define __user
#define GFP_KERNEL 0
#define min(a, b) ((a) < (b) ? (a) : (b))
#define DRM_DEBUG_KMS(fmt, ...) do { } while (0)

struct loonggpu_device {
   int unused;
};

struct drm_loonggpu_info {
   struct {
      uint32_t dword_offset;
      uint32_t count;
      uint32_t instance;
      uint32_t flags;
   } read_mmr_reg;
};

/* --- environment -------------------------------------------------------- */

static int alloc_calls, free_calls, read_calls, copy_calls;
static int alloc_fail, copy_fail;
static int read_fail_at = -1;          /* fail on the n-th read (1-based) */
static size_t last_alloc_n, last_alloc_size;
static size_t copy_bytes;
static uint32_t last_read_offset;
static uint32_t se_seen, sh_seen;

static void *kmalloc_array(size_t n, size_t size, unsigned int flags)
{
   (void)flags;
   alloc_calls++;
   last_alloc_n = n;
   last_alloc_size = size;
   if (alloc_fail)
      return NULL;
   return calloc(n ? n : 1, size);
}

static void kfree(void *pointer)
{
   free_calls++;
   free(pointer);
}

static unsigned long copy_to_user(void *to, const void *from, size_t n)
{
   copy_calls++;
   copy_bytes = n;
   if (copy_fail)
      return n;
   memcpy(to, from, n);
   return 0;
}

static int host_read_register(struct loonggpu_device *adev, uint32_t se,
                              uint32_t sh, uint32_t offset, uint32_t *value)
{
   (void)adev;
   se_seen = se;
   sh_seen = sh;
   read_calls++;
   last_read_offset = offset;
   if (read_fail_at > 0 && read_calls == read_fail_at)
      return -1;
   *value = offset;
   return 0;
}

#define loonggpu_asic_read_register(adev, se, sh, off, v) \
   host_read_register(adev, se, sh, off, v)

#include "production.inc"

/* --- harness ------------------------------------------------------------ */

#define BROADCAST 0xffffu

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
   alloc_calls = free_calls = read_calls = copy_calls = 0;
   alloc_fail = copy_fail = 0;
   read_fail_at = -1;
   last_alloc_n = last_alloc_size = 0;
   copy_bytes = 0;
   last_read_offset = 0;
   se_seen = sh_seen = 0;
}

static struct loonggpu_device adev;
static uint32_t out[256];

static int query(uint32_t count, uint32_t offset, uint32_t instance,
                 uint32_t flags, uint32_t size)
{
   struct drm_loonggpu_info info;

   memset(&info, 0, sizeof(info));
   info.read_mmr_reg.count = count;
   info.read_mmr_reg.dword_offset = offset;
   info.read_mmr_reg.instance = instance;
   info.read_mmr_reg.flags = flags;
   return loonggpu_kms_read_mmr_regs(&adev, &info, out, size);
}

int main(void)
{
   int r;

   /* C1: a bounded broadcast read of eight registers. */
   reset();
   r = query(8, 0x100, BROADCAST, 0, sizeof(uint32_t) * 8);
   check(r == 0 && read_calls == 8 && alloc_calls == 1 && free_calls == 1,
         "legal-read", "a bounded broadcast read succeeds and frees once");
   check(copy_bytes == 32 && out[0] == 0x100 && out[7] == 0x107,
         "values", "all requested offsets were read and copied");
   check(se_seen == 0xffffffffu && sh_seen == 0xffffffffu,
         "broadcast", "the reader is asked for the broadcast selector");

   /* C1d: the full budget is allowed. */
   reset();
   r = query(128, 0, BROADCAST, 0, sizeof(uint32_t) * 128);
   check(r == 0 && read_calls == 128, "budget-limit",
         "count == the budget is still accepted");

   /* C2: the limits are rejected before anything is allocated. */
   for (unsigned i = 0; i < 3; i++) {
      static const struct { uint32_t count; const char *name; } cases[] = {
         {0, "count-zero"},
         {129, "count-above-budget"},
         {0x40000001u, "count-huge"},
      };

      reset();
      r = query(cases[i].count, 0, BROADCAST, 0, sizeof(uint32_t) * 4);
      check(r == -22 && alloc_calls == 0 && read_calls == 0 && copy_calls == 0,
            cases[i].name, "rejected with -EINVAL before any allocation");
   }

   reset();
   r = query(0xffffffffu, 0, BROADCAST, 0, sizeof(uint32_t));
   check(r == -22 && alloc_calls == 0, "count-uint-max",
         "UINT_MAX is refused without touching the allocator");

   /* C3: the offset must not wrap when the loop adds to it. */
   reset();
   r = query(2, 0xffffffffu, BROADCAST, 0, sizeof(uint32_t) * 2);
   check(r == -22 && alloc_calls == 0, "offset-wrap",
         "offset + count - 1 wrap is refused before allocation");

   reset();
   r = query(2, 0xfffffffeu, BROADCAST, 0, sizeof(uint32_t) * 2);
   check(r == 0 && read_calls == 2 && last_read_offset == 0xffffffffu,
         "offset-boundary",
         "the last representable offset is still readable");

   /* C4: the instance selector is broadcast-only. */
   reset();
   r = query(1, 0, 0, 0, sizeof(uint32_t));
   check(r == -22 && alloc_calls == 0, "instance-zero",
         "SE0/SH0 is refused: the reader ignores the selector");
   reset();
   r = query(1, 0, 0x0001u, 0, sizeof(uint32_t));
   check(r == -22 && alloc_calls == 0, "instance-se1",
         "a specific engine index is refused");
   reset();
   r = query(1, 0, 0x10000u, 0, sizeof(uint32_t));
   check(r == -22 && alloc_calls == 0, "instance-reserved-bits",
         "bits outside the selector are refused");

   /* C5: undefined flags are refused. */
   reset();
   r = query(1, 0, BROADCAST, 1, sizeof(uint32_t));
   check(r == -22 && alloc_calls == 0, "flags",
         "an undefined flag bit is refused");

   /* C6: failures after admission free what they allocated. */
   reset();
   read_fail_at = 3;
   r = query(4, 0, BROADCAST, 0, sizeof(uint32_t) * 4);
   check(r == -14 && free_calls == 1 && copy_calls == 0,
         "read-failure", "a failing read returns -EFAULT, frees, copies nothing");

   reset();
   copy_fail = 1;
   r = query(4, 0, BROADCAST, 0, sizeof(uint32_t) * 4);
   check(r == -14 && free_calls == 1, "copy-failure",
         "a failing copy returns -EFAULT and still frees");

   reset();
   alloc_fail = 1;
   r = query(4, 0, BROADCAST, 0, sizeof(uint32_t) * 4);
   check(r == -12 && read_calls == 0 && free_calls == 0, "alloc-failure",
         "allocation failure is -ENOMEM and nothing was read");

   /* C7: a short output buffer copies only what was asked for. */
   reset();
   r = query(8, 0, BROADCAST, 0, 6);
   check(r == 0 && copy_bytes == 6, "copy-short",
         "the copy length is the caller's size, not the allocation");

   printf("{\"case\":\"mmr-query-bounds\",\"result\":\"%s\",\"failures\":%d}\n",
          failures ? "fail" : "pass", failures);
   return failures ? 1 : 0;
}
