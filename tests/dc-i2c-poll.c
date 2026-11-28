// SPDX-License-Identifier: MIT
/* Run actual DDC wait/STOP functions against delayed completion and errors. */
#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>

typedef uint8_t u8;
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define min_t(t, a, b) ((t)(a) < (t)(b) ? (t)(a) : (t)(b))
#define time_before(a, b) ((long)((a) - (b)) < 0)
#define time_after_eq(a, b) (!time_before(a, b))
#define msecs_to_jiffies(a) (a)
static unsigned long test_ticks;
#define jiffies test_ticks
struct loonggpu_dc_i2c { u8 *base; unsigned long deadline; };
static u8 regs[8], samples[16];
static unsigned int count, offset, reads, stops;
static u8 readb(u8 *addr)
{
	assert(addr == regs + 4 && count);
	reads++;
	return samples[offset < count - 1 ? offset++ : count - 1];
}
static void writeb(u8 value, u8 *addr)
{
	assert(addr == regs + 4 && value == 0x41);
	stops++;
}
static void usleep_range(int lo, int hi) { test_ticks++; }
#include "i2c-poll.inc"

static void test_deadlines(void)
{
	const unsigned long starts[] = { 0, 1000, ULONG_MAX - 20,
					ULONG_MAX - 5, ULONG_MAX };
	const unsigned long budgets[] = { 0, 1, 3, 10, 11, 500 };
	struct loonggpu_dc_i2c bus = { .base = regs };

	count = 1;
	for (unsigned int i = 0; i < ARRAY_SIZE(starts); i++) {
		for (unsigned int j = 0; j < ARRAY_SIZE(budgets); j++) {
			unsigned long start = starts[i], budget = budgets[j];
			unsigned long duration = budget < 10 ? budget : 10;

			bus.deadline = start + budget;
			test_ticks = start;
			assert(lg200_i2c_step_timeout(&bus, 10) == start + duration);
			samples[0] = 0;
			assert(lg200_i2c_wait_complete(&bus) == -ETIMEDOUT);
			assert(test_ticks - start == duration);
			test_ticks = start;
			stops = 0;
			assert(lg200_i2c_stop(&bus) == -ETIMEDOUT && stops == 1);
			assert(test_ticks - start == duration);
			/* Ready status cannot turn an exhausted transfer into success. */
			samples[0] = SR_IF;
			for (unsigned int late = 0; late < 2; late++) {
				test_ticks = bus.deadline + late;
				reads = stops = 0;
				assert(lg200_i2c_wait_complete(&bus) == -ETIMEDOUT);
				assert(lg200_i2c_stop(&bus) == -ETIMEDOUT);
				assert(!reads && stops == 1);
				assert(test_ticks == bus.deadline + late);
			}
			if (budget) {
				test_ticks = bus.deadline - 1;
				assert(lg200_i2c_wait_complete(&bus) == SR_IF);
				assert(!lg200_i2c_stop(&bus));
			}
		}
	}
	puts("DDC deadlines: ready/expired, step/transfer limits and unsigned wrap PASS");
}

int main(void)
{
	struct loonggpu_dc_i2c bus = { .base = regs, .deadline = 500 };

	/* Stale NACK before start, byte in flight, fresh ACK completion. */
	samples[0] = SR_NOACK;
	samples[1] = SR_TIP;
	samples[2] = SR_IF;
	count = 3;
	assert(lg200_i2c_wait_complete(&bus) == SR_IF && offset == 2);
	/* Fresh completion with a NACK must be returned to the caller. */
	offset = 0; count = 1; samples[0] = SR_IF | SR_NOACK;
	assert(lg200_i2c_wait_complete(&bus) == (SR_IF | SR_NOACK));
	samples[0] = 0; test_ticks = 0;
	assert(lg200_i2c_wait_complete(&bus) == -ETIMEDOUT && test_ticks == 10);
	samples[0] = SR_IF | SR_TIP; test_ticks = 0;
	assert(lg200_i2c_wait_complete(&bus) == -ETIMEDOUT);
	/* STOP must complete even when the bus looked idle before it started. */
	offset = 0; count = 3; test_ticks = 0;
	samples[0] = 0; samples[1] = SR_BUSY; samples[2] = SR_IF;
	assert(!lg200_i2c_stop(&bus) && offset == 2);
	offset = 0; count = 1; samples[0] = SR_IF | SR_BUSY; test_ticks = 0;
	assert(lg200_i2c_stop(&bus) == -ETIMEDOUT);
	bus.deadline = 3; test_ticks = 0; samples[0] = 0;
	assert(lg200_i2c_wait_complete(&bus) == -ETIMEDOUT && test_ticks == 3);
	test_deadlines();
	puts("DDC polling: stale status, fresh completion/NACK, STOP, bounded timeout PASS");
	return 0;
}
