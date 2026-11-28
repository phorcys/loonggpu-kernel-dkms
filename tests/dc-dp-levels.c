// SPDX-License-Identifier: MIT
/* Real training/PHY code with scripted AUX status and register storage. */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

typedef unsigned char u8;
typedef unsigned int u32;
#define BIT(n) (1u << (n))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define min_t(t, a, b) ((t)minimum(a, b))
#define DP_TRAIN_VOLTAGE_SWING_MASK 3
#define DP_TRAIN_PRE_EMPHASIS_MASK (3 << 3)
#define DP_TRAIN_PRE_EMPHASIS_SHIFT 3
#define DP_TRAIN_MAX_SWING_REACHED BIT(2)
#define DP_TRAIN_MAX_PRE_EMPHASIS_REACHED BIT(5)
#define DP_DPCD_REV_11 0x11
#define DP_SET_POWER 0x600
#define DP_SET_POWER_MASK 3
#define DP_SET_POWER_D0 1
#define DP_SET_POWER_D3 2
#define DRM_INFO(...) ((void)0)
#define DRM_WARN(...) ((void)0)
#include "../gpu/loonggpu_dc_reg.h"

struct loonggpu_dc_hw { const struct loonggpu_dc_regs *regs; };

static const struct loonggpu_dc_regs layout = {
	.dp = {{ .link_cfg0 = 0, .phy_cfg2 = 1, .phy_cfg7 = 2 }},
};

static const u8 expected_sets[16] = {
	0x00, 0x01, 0x02, 0x07, /* pre-emphasis 0 */
	0x08, 0x09, 0x0a, 0x0a, /* pre-emphasis 1: swing at most 2 */
	0x10, 0x11, 0x11, 0x11, /* pre-emphasis 2: swing at most 1 */
	0x38, 0x38, 0x38, 0x38, /* pre-emphasis 3: swing must be 0 */
};

static u32 mmio[3];
static u8 requests[2];
static int lanes, phase, writes[4][4], phy_updates, tps3, cr_fail, eq_fail;
static u8 revision = 0x12;
static u8 power_value, power_sequence[3];
static int power_accesses, power_writes, fail_power_at;
struct aux_op { u32 addr; bool read, diagnostic; u8 value; };
static struct aux_op trace[128];
static int aux_calls, fail_aux_at, aux_error, off_error;


static int loonggpu_dc_dp_index(struct loonggpu_dc_hw *hw, int link)
{
	assert(link == 0);
	return 0;
}

static u32 loonggpu_dc_read32(struct loonggpu_dc_hw *hw, u32 reg)
{
	assert(reg < 3);
	return mmio[reg];
}

static void loonggpu_dc_write32(struct loonggpu_dc_hw *hw, u32 reg, u32 val)
{
	assert(reg < 3);
	mmio[reg] = val;
	if (reg == 2)
		phy_updates++;
}

static int minimum(int a, int b) { return a < b ? a : b; }

static void msleep(int ms) { assert(ms >= 0 && ms <= 100); }

static void usleep_range(int min_us, int max_us)
{
	assert(min_us == 10000 && max_us == 11000);
}

static int lg200_aux_xfer_locked(struct loonggpu_dc_hw *hw, int link, bool read,
				 u32 addr, u8 len, u8 *buf)
{
	assert(link == 0 && (len == 1 || len == 2));
	assert(aux_calls < 128);
	trace[aux_calls++] = (struct aux_op) {
		.addr = addr, .read = read, .value = read ? 0 : *buf,
		.diagnostic = read && addr == 0x600 && power_writes == 3,
	};
	if (aux_calls == fail_aux_at)
		return aux_error;
	if (!read && addr == 0x102 && !*buf && off_error)
		return off_error;
	if (addr == 0x600) {
		assert(revision >= 0x11 && len == 1);
		power_accesses++;
		if (power_accesses == fail_power_at)
			return -ETIMEDOUT;
		if (read) {
			*buf = power_value;
		} else {
			assert((*buf & 0xfc) == 0xa0);
			assert(power_writes < 3);
			power_sequence[power_writes++] = *buf;
			power_value = *buf;
		}
		return 0;
	}
	if (read) {
		switch (addr) {
		case 0x000:
			*buf = revision;
			break;
		case 0x002:
			*buf = 0x84 | (tps3 ? 0x40 : 0);
			break;
		case 0x00e:
			*buf = 0;
			break;
		case 0x206:
			memcpy(buf, requests, len);
			break;
		case 0x202:
			memset(buf, cr_fail ? 0 : eq_fail && phase != 1 ? 0x11 : 0x77, len);
			break;
		case 0x204:
			*buf = 1;
			break;
		default:
			assert(false);
		}
		return 0;
	}
	if (addr == 0x102) {
		phase = *buf & 3;
	} else if (addr >= 0x103 && addr <= 0x106) {
		int lane = addr - 0x103;
		u8 request = (requests[lane / 2] >> (4 * (lane % 2))) & 15;
		u8 set = expected_sets[request];
		u8 swing = set & 3, emphasis = (set >> 3) & 3;

		assert(lane < lanes && phase > 0 && phy_updates);
		assert(*buf == set);
		/* The transmitter and DPCD must describe exactly the same levels. */
		assert(((mmio[1] >> (8 + 2 * lane)) & 3) == emphasis);
		assert(((mmio[2] >> (3 * lane)) & 7) == 4u - swing);
		writes[phase][lane]++;
	}
	return 0;
}

#include "dp-levels.inc"

static void reset(void)
{
	memset(writes, 0, sizeof(writes));
	mmio[0] = 0;
	mmio[1] = 0xa51234a0;
	mmio[2] = 0;
	phase = 0;
	phy_updates = 0;
	cr_fail = 0;
	eq_fail = 0;
	aux_calls = 0;
	fail_aux_at = 0;
	aux_error = -ETIMEDOUT;
	off_error = 0;
	power_value = 0xa2;
	power_accesses = 0;
	power_writes = 0;
	fail_power_at = 0;
}

static void test_success(struct loonggpu_dc_hw *hw,
			 struct lg200_dp_param *param, int target, int request)
{
	reset();
	/* Each other lane has an independent, legal request. */
	requests[0] = 0x49;
	requests[1] = 0x82;
	requests[target / 2] &= ~(15 << (4 * (target % 2)));
	requests[target / 2] |= request << (4 * (target % 2));
	assert(!lg200_dp_train_patterns(hw, 0, param));
	if (revision >= 0x11) {
		const u8 sequence[] = { 0xa2, 0xa1, 0xa1 };

		assert(power_writes == 3 && power_value == 0xa1);
		assert(!memcmp(power_sequence, sequence, sizeof(sequence)));
	} else {
		assert(!power_accesses);
	}
	assert(phy_updates == 2 && !phase);
	assert(mmio[0] == 0x3830038b);
	assert((mmio[1] & ~0xff0fu) == (0xa51234a0 & ~0xff0fu));
	assert((mmio[1] & 15) == 15);
	for (int lane = 0; lane < 4; lane++) {
		assert(writes[1][lane] == (lane < lanes));
		assert(writes[tps3 ? 3 : 2][lane] == (lane < lanes));
		assert(!writes[tps3 ? 2 : 3][lane]);
		if (lane >= lanes) {
			assert(!((mmio[1] >> (8 + 2 * lane)) & 3));
			assert(((mmio[2] >> (3 * lane)) & 7) == 4);
		}
	}
}

static void test_aux_errors(struct loonggpu_dc_hw *hw, struct lg200_dp_param *param)
{
	const int errors[] = { -ETIMEDOUT, -ENXIO, -EPROTO, -EIO };
	unsigned int cases = 0;

	for (lanes = 1; lanes <= 4; lanes *= 2) {
		param->link_lanes = lanes;
		for (int modern = 0; modern < 2; modern++) {
			struct aux_op baseline[128];
			int calls;

			revision = modern ? 0x12 : 0x10;
			tps3 = modern;
			reset();
			assert(!lg200_dp_train_patterns(hw, 0, param));
			calls = aux_calls;
			memcpy(baseline, trace, sizeof(trace));
			for (int op = 1; op <= calls; op++) {
				for (unsigned int e = 0; e < ARRAY_SIZE(errors); e++) {
					reset();
					fail_aux_at = op;
					aux_error = errors[e];
					cases++;
					if (baseline[op - 1].diagnostic) {
						assert(!lg200_dp_train_patterns(hw, 0, param));
						assert(aux_calls == calls && !phase);
						continue;
					}
					assert(lg200_dp_train_patterns(hw, 0, param) == errors[e]);
					if (op <= 2) {
						assert(aux_calls == op && !mmio[0]);
					} else {
						/* Only pattern OFF may follow failure. */
						assert(aux_calls == op + (op != calls));
						assert(trace[aux_calls - 1].addr == 0x102);
						assert(!trace[aux_calls - 1].read);
						assert(!trace[aux_calls - 1].value);
						assert(mmio[0] == 0x3830038b);
					}
				}
			}
		}
	}
	/* Loss of EQ is retryable only if leaving the training pattern succeeds. */
	revision = 0x12;
	lanes = 4;
	param->link_lanes = 4;
	for (int eq = 0; eq < 2; eq++) {
		reset();
		cr_fail = !eq;
		eq_fail = eq;
		assert(lg200_dp_train_patterns(hw, 0, param) == -EAGAIN);
		assert(phy_updates == DP_TRAIN_MAX_ATTEMPTS + eq && !phase);
		reset();
		cr_fail = !eq;
		eq_fail = eq;
		off_error = -ENXIO;
		assert(lg200_dp_train_patterns(hw, 0, param) == -ENXIO);
	}
	/* A second cleanup error cannot hide the original transport failure. */
	reset();
	fail_aux_at = 3;
	aux_error = -EPROTO;
	off_error = -ENXIO;
	assert(lg200_dp_train_patterns(hw, 0, param) == -EPROTO);
	printf("DP AUX: %u fault cases, cleanup and CR/EQ bounds PASS\n", cases);
}

int main(void)
{
	struct loonggpu_dc_hw hw = { .regs = &layout };
	struct lg200_dp_param param = { .link_rate = 0x0a, .pixclk_khz = 157250 };

	for (unsigned int request = 0; request < 256; request++)
		assert(lg200_dp_training_set(request) == expected_sets[request & 15]);
	for (lanes = 1; lanes <= 4; lanes *= 2) {
		param.link_lanes = lanes;
		for (int target = 0; target < lanes; target++) {
			for (int request = 0; request < 16; request++) {
				for (int config = 0; config < 4; config++) {
					revision = config < 2 ? 0x10 + config : 0x12;
					tps3 = config == 3;
					test_success(&hw, &param, target, request);
				}
			}
		}
	}
	reset();
	lanes = 4;
	param.link_lanes = 4;
	cr_fail = 1;
	assert(lg200_dp_train_patterns(&hw, 0, &param) == -EAGAIN);
	assert(phy_updates == DP_TRAIN_MAX_ATTEMPTS && !phase);
	for (int lane = 0; lane < lanes; lane++) {
		assert(writes[1][lane] == DP_TRAIN_MAX_ATTEMPTS);
		assert(!writes[2][lane] && !writes[3][lane]);
	}
	for (int failure = 1; failure <= 6; failure++) {
		reset();
		fail_power_at = failure;
		assert(lg200_dp_train_patterns(&hw, 0, &param) == -ETIMEDOUT);
		assert(power_accesses == failure && !phy_updates && !phase);
	}
	test_aux_errors(&hw, &param);
	puts("DP: level requests, lane isolation, TPS1/2/3 agreement and failed CR PASS");
	return 0;
}
