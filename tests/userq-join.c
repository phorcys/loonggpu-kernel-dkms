/* SPDX-License-Identifier: MIT
 * Host shim for the userq doorbell's wait on the page-table fences it depends
 * on, and the status it reads afterwards.
 *
 * Extracted by tests/verify-userq-join.py: lg_userq_wait_fence() from
 * loonggpu/loonggpu_drm_userq.c.  The whole decision path, including
 * lg_userq_update_vm(), is driven by tests/userq-update-vm.c.
 *
 * Two facts are invisible from userspace: a timeout or a cancelled fence stops
 * the doorbell instead of returning success, and the clear's fence is waited
 * for as well as the moved-update fence, because the two are submitted to
 * different entities and neither covers the other.
 */
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t u8;
typedef uint32_t u32;
typedef uint64_t u64;

#define BIT(n) (1u << (n))
#define unlikely(x) (x)
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, v) ((x) = (v))
#define MAX_SCHEDULE_TIMEOUT ((long)(~0UL >> 1))
#define ERESTARTSYS 512
#define msecs_to_jiffies(x) ((unsigned long)(x))

#define LOONGGPU_FENCE_OWNER_VM 2
#define LOONGGPU_FENCE_OWNER_UNDEFINED 0

struct dma_fence {
	int scripted;      /* what dma_fence_wait_timeout returns */
	int status;        /* what dma_fence_get_status reports */
	int refs;
	int waits;
};

static struct dma_fence *last_waited;

static inline int dma_fence_get_status(struct dma_fence *f)
{
	return f ? f->status : 1;
}

static inline long dma_fence_wait_timeout(struct dma_fence *f, bool intr,
					  long timeout)
{
	(void)intr;
	(void)timeout;
	if (!f)
		return 1;
	f->waits++;
	last_waited = f;
	return f->scripted;
}

static inline struct dma_fence *dma_fence_get(struct dma_fence *f)
{
	if (f)
		f->refs++;
	return f;
}

static inline void dma_fence_put(struct dma_fence *f)
{
	if (f && --f->refs == 0)
		free(f);
}

int loonggpu_lockup_timeout = 30000;

#include "production.inc"

static int failures;

static void check(bool ok, const char *name, const char *detail)
{
	printf("{\"case\":\"%s\",\"result\":\"%s\"}\n", name, ok ? "pass" : "fail");
	if (!ok) {
		printf("  %s\n", detail ? detail : "");
		failures++;
	}
}

static struct dma_fence *fence(int scripted, int status)
{
	struct dma_fence *f = calloc(1, sizeof(*f));

	if (!f)
		abort();
	f->scripted = scripted;
	f->status = status;
	f->refs = 1;
	return f;
}

int main(void)
{
	struct dma_fence *f;

	f = fence(1, 1);
	check(lg_userq_wait_fence(f) == 0 && f->waits == 1, "signalled",
	      "a signalled fence is waited for once and reports success");
	dma_fence_put(f);

	check(lg_userq_wait_fence(NULL) == 0, "no-fence",
	      "no fence means nothing to wait for");

	f = fence(0, 1);
	check(lg_userq_wait_fence(f) == -ETIME, "timeout",
	      "a timeout is an error, not success");
	dma_fence_put(f);

	f = fence(-ERESTARTSYS, 1);
	check(lg_userq_wait_fence(f) == -ERESTARTSYS, "interrupted",
	      "an interrupted wait is propagated");
	dma_fence_put(f);

	f = fence(1, -5);
	check(lg_userq_wait_fence(f) == -5, "error-after-signal",
	      "a signalled fence that carries an error still fails");
	dma_fence_put(f);

	printf("{\"case\":\"userq-join\",\"result\":\"%s\",\"failures\":%d}\n",
	       failures ? "fail" : "pass", failures);
	return failures ? 1 : 0;
}
