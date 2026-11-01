/* SPDX-License-Identifier: MIT
 * Host shim for IB admission.
 *
 * loonggpu_ib_validate() and its residency helper are production code
 * extracted from loonggpu/loonggpu_ib.c into production.inc.  The shim supplies
 * the VM mapping lookup, the BO size and the submission's validated set.  No
 * DRM node, no MMIO.
 *
 * Run with tests/verify-ib-admission.py.
 */
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint64_t u64;
typedef uint32_t u32;

#define container_of(ptr, type, member) \
   ((type *)((char *)(ptr) - offsetof(type, member)))
#define list_entry(ptr, type, member) container_of(ptr, type, member)
#define list_for_each_entry(pos, head, member)                              \
   for (pos = list_entry((head)->next, __typeof__(*pos), member);           \
        &pos->member != (head);                                             \
        pos = list_entry(pos->member.next, __typeof__(*pos), member))

struct list_head { struct list_head *next, *prev; };
static void INIT_LIST_HEAD(struct list_head *l) { l->next = l; l->prev = l; }
static void list_add_tail(struct list_head *n, struct list_head *h)
{
   n->prev = h->prev;
   n->next = h;
   h->prev->next = n;
   h->prev = n;
}

#define LOONGGPU_GPU_PAGE_SIZE 4096u
#define LOONGGPU_PTE_PRESENT   (1ULL << 0)
#define LOONGGPU_PTE_WRITEABLE (1ULL << 3)
#define LOONGGPU_IB_FLAG_CE       (1 << 0)
#define LOONGGPU_IB_FLAG_PREAMBLE (1 << 1)
/* The production file spells the encoder field bound itself; the verifier
 * checks that it is still 24 bits wide. */
#define LOONGGPU_IB_MAX_DW 0x00ffffffu
#define LOONGGPU_IB_SUPPORTED_FLAGS (LOONGGPU_IB_FLAG_CE | LOONGGPU_IB_FLAG_PREAMBLE)

struct ttm_validate_buffer { struct list_head head; };
struct loonggpu_bo { u64 size; };
struct loonggpu_vm_bo_base { struct loonggpu_bo *bo; };
struct loonggpu_bo_va { struct loonggpu_vm_bo_base base; };

struct loonggpu_bo_va_mapping {
   u64 start;
   u64 last;
   u64 offset;
   u64 flags;
   struct loonggpu_bo_va *bo_va;
};

struct loonggpu_bo_list_entry {
   struct loonggpu_bo *robj;
   struct ttm_validate_buffer tv;
};

struct loonggpu_vm { int unused; };

struct loonggpu_cs_parser {
   struct list_head validated;
};

/* Layout of the fields this shim drives; production reads va_start as u64. */
struct drm_loonggpu_cs_chunk_ib {
   uint32_t flags;
   uint32_t _pad;
   uint64_t va_start;
   uint32_t ib_bytes;
   uint32_t ip_type;
   uint32_t ip_instance;
   uint32_t ring;
};

static u64 loonggpu_bo_size(struct loonggpu_bo *bo) { return bo->size; }

/* One mapping, scripted by the case. */
static struct loonggpu_bo_va_mapping *test_mapping;

static struct loonggpu_bo_va_mapping *
loonggpu_vm_bo_lookup_mapping(struct loonggpu_vm *vm, u64 addr)
{
   (void)vm;
   (void)addr;
   return test_mapping;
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
static struct loonggpu_cs_parser parser;
static struct loonggpu_bo_va bo_va;
static struct loonggpu_bo bo;
static struct loonggpu_bo_va_mapping mapping;
static struct loonggpu_bo_list_entry entry;

/* A legal chunk: 64 KiB range inside a 256 KiB mapping of a 1 MiB BO. */
static struct drm_loonggpu_cs_chunk_ib chunk(void)
{
   struct drm_loonggpu_cs_chunk_ib c;

   memset(&c, 0, sizeof(c));
   c.va_start = 0x40000;
   c.ib_bytes = 0x10000;
   return c;
}

static void reset(void)
{
   INIT_LIST_HEAD(&parser.validated);
   list_add_tail(&entry.tv.head, &parser.validated);
   entry.robj = &bo;
   bo.size = 0x100000;
   bo_va.base.bo = &bo;
   mapping.start = 0x40000 / LOONGGPU_GPU_PAGE_SIZE;
   mapping.last = (0x80000 / LOONGGPU_GPU_PAGE_SIZE) - 1;
   mapping.offset = 0x1000;
   mapping.flags = LOONGGPU_PTE_PRESENT;
   mapping.bo_va = &bo_va;
   test_mapping = &mapping;
}

int main(void)
{
   struct drm_loonggpu_cs_chunk_ib c;
   int r;

   /* C1: the legal buffer is admitted. */
   reset();
   c = chunk();
   r = loonggpu_ib_validate(&vm, &parser, &c);
   check(r == 0, "legal", "a fully covered, resident, in-range IB is admitted");

   /* C2: the length has to be a non-zero multiple of four bytes. */
   reset(); c = chunk(); c.ib_bytes = 0;
   check(loonggpu_ib_validate(&vm, &parser, &c) == -EINVAL, "zero-length",
         "an empty buffer is refused");
   reset(); c = chunk(); c.ib_bytes = 6;
   check(loonggpu_ib_validate(&vm, &parser, &c) == -EINVAL, "partial-dword",
         "a length that is not a multiple of four is refused");

   /* C3: the encoder packs length_dw into 24 bits. */
   reset(); c = chunk(); c.ib_bytes = 0x1000000u * 4u;
   check(loonggpu_ib_validate(&vm, &parser, &c) == -E2BIG, "length-field",
         "a dword count that would overflow the 24-bit encoder field is refused");

   /* C4: the address must be dword aligned and must not wrap. */
   reset(); c = chunk(); c.va_start = 0x40002;
   check(loonggpu_ib_validate(&vm, &parser, &c) == -EINVAL, "unaligned",
         "a buffer that does not start on a dword is refused");
   reset(); c = chunk(); c.va_start = 0xfffffffffffffffcull; c.ib_bytes = 8;
   check(loonggpu_ib_validate(&vm, &parser, &c) == -EINVAL, "wrap",
         "an address plus length that wraps is refused");

   /* C5: flags are an explicit mask. */
   reset(); c = chunk(); c.flags = 1u << 7;
   check(loonggpu_ib_validate(&vm, &parser, &c) == -EINVAL, "unknown-flag",
         "an undefined flag bit is refused");

   /* C6: the range has to be covered by one mapping. */
   reset(); test_mapping = NULL; c = chunk();
   check(loonggpu_ib_validate(&vm, &parser, &c) == -ENOENT, "unmapped",
         "an unmapped address is refused");
   reset(); c = chunk(); c.ib_bytes = 0x80000;
   check(loonggpu_ib_validate(&vm, &parser, &c) == -ERANGE, "crosses-mapping",
         "a buffer that runs past its mapping is refused");
   reset(); mapping.flags = 0; c = chunk();
   check(loonggpu_ib_validate(&vm, &parser, &c) == -EACCES, "not-present",
         "a mapping without the present bit is refused");

   /* C7: the backing BO has to be in this submission's validated set. */
   reset(); entry.robj = NULL; c = chunk();
   check(loonggpu_ib_validate(&vm, &parser, &c) == -EACCES, "not-resident",
         "a BO that is not part of the submission is refused");

   /* C8: the BO offset plus the length has to stay inside the BO. */
   reset(); bo.size = 0x2000; c = chunk();
   check(loonggpu_ib_validate(&vm, &parser, &c) == -ERANGE, "past-bo-end",
         "a buffer that runs past the end of its BO is refused");

   /* C9: the last legal byte is admitted. */
   reset(); c = chunk(); c.va_start = 0x80000 - 0x10000; bo.size = 0x100000;
   check(loonggpu_ib_validate(&vm, &parser, &c) == 0, "boundary",
         "a buffer ending exactly at the mapping end is admitted");

   /*
    * C10: a parser whose residency set was never published.  This is the shape
    * production hands to ib_validate(): the parser is a zeroed stack object and
    * loonggpu_cs_ib_fill() runs before loonggpu_cs_parser_bos(), so the head is
    * NULL and the first entry read lands before the list.  The set must be
    * refused, not walked.
    */
   reset();
   memset(&parser.validated, 0, sizeof(parser.validated));
   c = chunk();
   check(loonggpu_ib_validate(&vm, &parser, &c) == -EACCES,
         "unpublished-set",
         "an uninitialised residency set refuses instead of walking a NULL head");
   INIT_LIST_HEAD(&parser.validated);

   printf("{\"case\":\"ib-admission\",\"result\":\"%s\",\"failures\":%d}\n",
          failures ? "fail" : "pass", failures);
   return failures ? 1 : 0;
}
