/* SPDX-License-Identifier: MIT
 * Deterministic host shim for HWSEMA ownership.
 *
 * The ioctl entry point, the grab/put paths, the close-time sweep and the
 * manager lifetime are production code extracted from
 * loonggpu/loonggpu_hw_sema.c into production.inc.  This file supplies the
 * environment only: the list primitives the sweep walks, a counting mutex that
 * records use after destroy, a canary behind the array so an out-of-range slot
 * shows up as a write rather than luck, and two fake clients.
 *
 * No DRM node, no MMIO, no module load.  Run it with
 * tests/verify-hw-sema-ownership.py.
 */
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint32_t u32;
typedef uint64_t u64;

#define LOONGGPU_NUM_SEMA 32
#define LOONGGPU_HW_SEMA_GET 1
#define LOONGGPU_HW_SEMA_PUT 2

/* --- list primitives (kernel semantics, host implementations) ---------- */
struct list_head {
	struct list_head *next, *prev;
};

#define container_of(ptr, type, member) \
	((type *)((char *)(ptr) - offsetof(type, member)))
#define list_entry(ptr, type, member) container_of(ptr, type, member)
#define list_for_each_entry(pos, head, member)                              \
	for (pos = list_entry((head)->next, __typeof__(*pos), member);      \
	     &pos->member != (head);                                        \
	     pos = list_entry(pos->member.next, __typeof__(*pos), member))
#define INIT_LIST_HEAD(ptr) do { (ptr)->next = (ptr); (ptr)->prev = (ptr); } while (0)

static void list_add_tail(struct list_head *new, struct list_head *head)
{
	new->prev = head->prev;
	new->next = head;
	head->prev->next = new;
	head->prev = new;
}

/* --- environment ------------------------------------------------------- */

struct mutex {
	int held;
	int destroyed;
};

static int mutex_errors;
static int lock_balance;
static int lockdep_errors;

static void mutex_init(struct mutex *m)
{
	m->held = 0;
	m->destroyed = 0;
}

static void mutex_lock(struct mutex *m)
{
	if (m->destroyed) {
		mutex_errors++;		/* locking a destroyed mutex */
		return;
	}
	if (m->held)
		mutex_errors++;		/* recursive lock */
	m->held++;
	lock_balance++;
}

static void mutex_unlock(struct mutex *m)
{
	if (m->destroyed) {
		mutex_errors++;
		return;
	}
	if (!m->held)
		mutex_errors++;
	m->held--;
	lock_balance--;
}

static void mutex_destroy(struct mutex *m)
{
	if (m->held)
		mutex_errors++;
	m->destroyed = 1;
}

#define lockdep_assert_held(lock) \
	do { if (!(lock)->held) lockdep_errors++; } while (0)

/* --- device model ------------------------------------------------------ */

struct loonggpu_vm {
	unsigned pasid;
};

struct loonggpu_device;
struct loonggpu_fpriv {
	struct loonggpu_vm vm;
};

struct drm_file {
	void *driver_priv;
};

struct drm_device {
	void *dev_private;
};

struct drm_loonggpu_hw_sema {
	u64 id;
	u32 ctx_id;
	u32 ops;
};

struct loonggpu_hw_sema {
	struct list_head list;
	struct loonggpu_vm *vm;
	bool own;
	unsigned pasid;
	unsigned ctx;
};

struct loonggpu_hw_sema_mgr {
	struct mutex lock;
	unsigned num_ids;
	struct list_head sema_list;
	struct loonggpu_hw_sema sema[LOONGGPU_NUM_SEMA];
};

struct loonggpu_device {
	struct loonggpu_hw_sema_mgr hw_sema_mgr;
};

static int vm_task_info_calls;
static void loonggpu_vm_set_task_info(struct loonggpu_vm *vm)
{
	vm_task_info_calls++;
}

#include "production.inc"

/* --- harness ----------------------------------------------------------- */

struct arena {
	struct loonggpu_device adev;
	uint32_t canary[8];
};

static struct arena A;
static int failures;

static void check(bool ok, const char *name, const char *detail)
{
	printf("{\"case\":\"%s\",\"result\":\"%s\",\"detail\":\"%s\"}\n",
	       name, ok ? "pass" : "fail", detail ? detail : "");
	if (!ok)
		failures++;
}

static bool canary_intact(void)
{
	for (unsigned i = 0; i < 8; i++)
		if (A.canary[i] != 0xdeadbeef)
			return false;
	return true;
}

static void arena_init(void)
{
	memset(&A, 0, sizeof(A));
	for (unsigned i = 0; i < 8; i++)
		A.canary[i] = 0xdeadbeef;
}

static unsigned owned_by(struct loonggpu_vm *vm)
{
	unsigned n = 0;
	for (unsigned i = 0; i < LOONGGPU_NUM_SEMA; i++)
		if (A.adev.hw_sema_mgr.sema[i].own &&
		    A.adev.hw_sema_mgr.sema[i].vm == vm)
			n++;
	return n;
}

static unsigned owned_total(void)
{
	unsigned n = 0;
	for (unsigned i = 0; i < LOONGGPU_NUM_SEMA; i++)
		if (A.adev.hw_sema_mgr.sema[i].own)
			n++;
	return n;
}

static unsigned list_len(void)
{
	struct loonggpu_hw_sema *s;
	unsigned n = 0;

	list_for_each_entry(s, &A.adev.hw_sema_mgr.sema_list, list)
		n++;
	return n;
}

static struct drm_device dev;
static struct drm_file file_a, file_b;
static struct loonggpu_fpriv fpriv_a, fpriv_b;

static int sema_op(struct drm_file *filp, struct drm_loonggpu_hw_sema *sema)
{
	return loonggpu_hw_sema_op_ioctl(&dev, sema, filp);
}

int main(void)
{
	struct drm_loonggpu_hw_sema s;
	int r;

	arena_init();
	fpriv_a.vm.pasid = 11;
	fpriv_b.vm.pasid = 22;
	file_a.driver_priv = &fpriv_a;
	file_b.driver_priv = &fpriv_b;
	dev.dev_private = &A.adev;

	/* --- manager lifetime ------------------------------------------- */
	r = loonggpu_hw_sema_mgr_init(&A.adev);
	check(r == 0 && A.adev.hw_sema_mgr.num_ids == LOONGGPU_NUM_SEMA,
	      "init", "manager initialised with num_ids slots");
	check(list_len() == LOONGGPU_NUM_SEMA && owned_total() == 0,
	      "init-free", "every slot starts free and on the list");

	/* --- GET -------------------------------------------------------- */
	memset(&s, 0, sizeof(s));
	s.ops = LOONGGPU_HW_SEMA_GET;
	s.ctx_id = 7;
	r = sema_op(&file_a, &s);
	check(r == 0 && s.id < LOONGGPU_NUM_SEMA,
	      "get", "GET returns an in-range id");
	check(A.adev.hw_sema_mgr.sema[s.id].own &&
	      A.adev.hw_sema_mgr.sema[s.id].vm == &fpriv_a.vm &&
	      A.adev.hw_sema_mgr.sema[s.id].pasid == 11,
	      "owner", "slot records the owning VM");
	check(owned_by(&fpriv_a.vm) == 1, "single", "exactly one slot owned");
	{
		unsigned a_id = (unsigned)s.id;

		/* --- id bounds, before any cast ------------------------- */
		memset(&s, 0, sizeof(s));
		s.ops = LOONGGPU_HW_SEMA_PUT;
		s.id = LOONGGPU_NUM_SEMA;	/* first id past the array */
		r = sema_op(&file_a, &s);
		check(r == -EINVAL, "put-id-limit", "id == num_ids rejected");
		check(canary_intact() && owned_total() == 1,
		      "no-oob-write", "no write past the array");

		s.id = ~0ULL;
		r = sema_op(&file_a, &s);
		check(r == -EINVAL && canary_intact(), "put-u64-max",
		      "id == U64_MAX rejected without touching memory");

		s.id = 1ULL << 32;	/* must not truncate to slot 0 */
		r = sema_op(&file_a, &s);
		check(r == -EINVAL, "put-1shl32",
		      "id == 1<<32 rejected instead of truncating to slot 0");
		check(A.adev.hw_sema_mgr.sema[a_id].own,
		      "slot-still-owned",
		      "the client's own slot survived the out-of-range PUTs");

		/* --- ownership ------------------------------------------ */
		s.id = a_id;
		r = sema_op(&file_b, &s);
		check(r == -EPERM && A.adev.hw_sema_mgr.sema[a_id].own &&
		      A.adev.hw_sema_mgr.sema[a_id].vm == &fpriv_a.vm,
		      "foreign-put", "another client cannot release the slot");

		s.ctx_id = 7;		/* same ctx_id, still not the owner */
		r = sema_op(&file_b, &s);
		check(r == -EPERM, "ctx-is-not-owner",
		      "ctx_id does not confer ownership");

		/* --- release and reuse ----------------------------------- */
		s.id = a_id;
		s.ctx_id = 0;
		r = sema_op(&file_a, &s);
		check(r == 0 && !A.adev.hw_sema_mgr.sema[a_id].own &&
		      A.adev.hw_sema_mgr.sema[a_id].vm == NULL,
		      "owner-put", "the owner releases its slot");

		r = sema_op(&file_a, &s);
		check(r == -EINVAL, "double-put",
		      "a second PUT of the same id is refused, not a silent success");

		memset(&s, 0, sizeof(s));
		s.ops = LOONGGPU_HW_SEMA_GET;
		r = sema_op(&file_b, &s);
		check(r == 0 && (unsigned)s.id == a_id,
		      "reuse", "a released slot can be granted again");

		/* --- close only releases the closing client's slots ------ */
		{
			unsigned b_id = (unsigned)s.id;

			memset(&s, 0, sizeof(s));
			s.ops = LOONGGPU_HW_SEMA_GET;
			r = sema_op(&file_a, &s);
			check(r == 0, "second-get", "client A takes a slot again");

			loonggpu_sema_free(&A.adev, &fpriv_a.vm);
			check(owned_by(&fpriv_a.vm) == 0, "close-self",
			      "close released A's slots");
			check(A.adev.hw_sema_mgr.sema[b_id].own &&
			      A.adev.hw_sema_mgr.sema[b_id].vm == &fpriv_b.vm,
			      "close-other-intact",
			      "close left B's slot alone");

			loonggpu_sema_free(&A.adev, &fpriv_b.vm);
			check(owned_total() == 0, "close-b", "close released B's slot too");
		}
	}

	/* --- exhaustion -------------------------------------------------- */
	{
		unsigned granted = 0, last_id = 0;
		struct drm_file files[LOONGGPU_NUM_SEMA + 1];
		struct loonggpu_fpriv fprivs[LOONGGPU_NUM_SEMA + 1];

		for (unsigned i = 0; i <= LOONGGPU_NUM_SEMA; i++) {
			fprivs[i].vm.pasid = 100 + i;
			files[i].driver_priv = &fprivs[i];
			memset(&s, 0, sizeof(s));
			s.ops = LOONGGPU_HW_SEMA_GET;
			r = sema_op(&files[i], &s);
			if (r == 0) {
				granted++;
				last_id = (unsigned)s.id;
			} else {
				break;
			}
		}
		check(granted == LOONGGPU_NUM_SEMA && r == -ENODATA && s.id == ~0ULL,
		      "exhaustion",
		      "the 33rd GET fails with -ENODATA and an invalid id");
		check(last_id == LOONGGPU_NUM_SEMA - 1 && owned_total() == LOONGGPU_NUM_SEMA,
		      "no-overlap", "no slot was granted twice");
		for (unsigned i = 0; i <= LOONGGPU_NUM_SEMA; i++)
			loonggpu_sema_free(&A.adev, &fprivs[i].vm);
		check(owned_total() == 0, "release-all", "sweeps released every slot");
	}

	/* --- teardown ---------------------------------------------------- */
	loonggpu_hw_sema_mgr_fini(&A.adev);
	check(A.adev.hw_sema_mgr.lock.destroyed &&
	      owned_total() == 0,
	      "fini", "fini cleared the slots before destroying the lock");
	check(lock_balance == 0 && mutex_errors == 0,
	      "lock-balance", "no unbalanced or post-destroy locking");
	check(lockdep_errors == 0, "lockdep", "every reset happened under the lock");
	check(canary_intact(), "canary", "no out-of-range slot was ever written");

	printf("{\"case\":\"hw-sema-ownership\",\"result\":\"%s\",\"failures\":%d,"
	       "\"owned_at_end\":%u,\"lock_balance\":%d}\n",
	       failures ? "fail" : "pass", failures, owned_total(), lock_balance);
	return failures ? 1 : 0;
}
