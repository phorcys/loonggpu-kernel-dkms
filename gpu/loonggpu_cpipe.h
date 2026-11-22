/* SPDX-License-Identifier: MIT */
#ifndef _LOONGGPU_CPIPE_H_
#define _LOONGGPU_CPIPE_H_

#include <linux/types.h>

struct loonggpu_vm;
struct loonggpu_device;

/* LG200 has one admitted firmware process. The creator owns its reservation
 * until MAP and its error cleanup have finished under VM admission.
 */
enum loonggpu_mq_slot_state {
	LOONGGPU_MQ_SLOT_FREE,
	LOONGGPU_MQ_SLOT_CREATING,
	LOONGGPU_MQ_SLOT_LIVE,
	LOONGGPU_MQ_SLOT_RETIRING,
	LOONGGPU_MQ_SLOT_RETAINED,
};

int loonggpu_cpipe_suspend(struct loonggpu_device *adev);

/* The CPU owns the commands and producer index. Firmware writes only
 * the final page (consumer index and completion word). */
#define LOONGGPU_MQ_SIZE		(3 * LOONGGPU_PAGE_SIZE)
#define LOONGGPU_MQ_PRODUCER_OFFSET	LOONGGPU_PAGE_SIZE
#define LOONGGPU_MQ_KD_OFFSET		(LOONGGPU_MQ_PRODUCER_OFFSET + 64)
#define LOONGGPU_MQ_WRITEBACK_OFFSET	(2 * LOONGGPU_PAGE_SIZE)
#define LOONGGPU_MQ_CONSUMER_OFFSET	LOONGGPU_MQ_WRITEBACK_OFFSET
#define LOONGGPU_MQ_DISPATCH_SIGNAL_OFFSET (LOONGGPU_MQ_WRITEBACK_OFFSET + 64)
#define LOONGGPU_MQ_COMPLETION_OFFSET	(LOONGGPU_MQ_WRITEBACK_OFFSET + sizeof(u64))

/* Restore and publish hold reset read access, bind admission and VM/PT locks. */
int loonggpu_cpipe_open(struct loonggpu_vm *vm);
void loonggpu_cpipe_close(struct loonggpu_vm *vm);
int loonggpu_cpipe_retire(struct loonggpu_vm *vm);
int loonggpu_cpipe_switch_vm(struct loonggpu_vm *target);
int loonggpu_cpipe_restore(struct loonggpu_vm *vm);
int loonggpu_cpipe_publish(struct loonggpu_vm *vm, const u32 *stream,
			   u32 count, void (*issue)(void *), void *data);

#endif
