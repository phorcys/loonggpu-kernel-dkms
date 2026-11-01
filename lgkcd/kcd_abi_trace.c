// SPDX-License-Identifier: GPL-2.0 OR MIT
/*
 * KCD HIQ/MQD ABI tracing.
 *
 * Diagnostic only: this file adds no control flow and changes no byte the
 * kernel emits.  It logs the exact MAP_PROCESS / MAP_QUEUE / UNMAP_QUEUE /
 * WB64 / DOORBELL packet words and the UPDATE_MQD image handed to the CPIPE
 * firmware, so they can be compared against another producer.  Off by
 * default, and every print site costs one branch when it is.
 *
 *   modprobe loonggpu kcd_abi_trace=1
 *   echo 1 > /sys/module/loonggpu/parameters/kcd_abi_trace
 *
 * Copyright 2016-2022 Advanced Micro Devices, Inc.
 */

#include <linux/moduleparam.h>
#include <linux/printk.h>
#include <linux/stddef.h>

#include "kcd_priv.h"

bool kcd_abi_trace;
module_param_named(kcd_abi_trace, kcd_abi_trace, bool, 0644);
MODULE_PARM_DESC(kcd_abi_trace,
	"Log exact LG200 KCD HIQ packets and MQD images (default 0)");

void kcd_abi_trace_packet(const char *name, const void *packet,
			  unsigned int dwords)
{
	if (!kcd_abi_trace || !packet || !dwords)
		return;

	print_hex_dump(KERN_INFO, "loonggpu kcd-abi packet ",
		       DUMP_PREFIX_OFFSET, 16, 4, packet,
		       dwords * sizeof(u32), false);
	pr_info("loonggpu kcd-abi packet-name=%s dwords=%u\n", name, dwords);
}

void kcd_abi_trace_mqd(const char *name, const void *mqd,
		       unsigned int dwords)
{
	if (!kcd_abi_trace || !mqd || !dwords)
		return;

	print_hex_dump(KERN_INFO, "loonggpu kcd-abi mqd ",
		       DUMP_PREFIX_OFFSET, 16, 4, mqd,
		       dwords * sizeof(u32), false);
	pr_info("loonggpu kcd-abi mqd-name=%s dwords=%u\n", name, dwords);
}
