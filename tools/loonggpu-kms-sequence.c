// SPDX-License-Identifier: MIT
/*
 * Check 64 CRTC sequence events per active output, without changing scanout.
 * Run on an idle device under an outer timeout. Each event wait is also
 * bounded to two seconds. Period/monotonicity checks do not calibrate the
 * timestamp's origin against the physical display signal.
 * Build: cc -O2 -Wall -Wextra -Werror tools/loonggpu-kms-sequence.c \
 *           $(pkg-config --cflags --libs libdrm) -o loonggpu-kms-sequence
 * Run: timeout 15 ./loonggpu-kms-sequence /dev/dri/cardN
 */
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

struct observation { bool done; uint64_t seq, ns, received; };

static uint64_t now(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static void event(int fd, uint64_t seq, uint64_t ns, uint64_t data)
{
	struct observation *o = (void *)(uintptr_t)data;
	(void)fd;
	o->received = now();
	o->seq = seq;
	o->ns = ns;
	o->done = true;
}

static int check(int fd, drmModeCrtc *crtc)
{
	drmEventContext ctx = { .version = 4, .sequence_handler = event };
	struct pollfd pfd = { .fd = fd, .events = POLLIN };
	uint64_t oldseq = 0, oldns = 0;
	uint64_t period = (uint64_t)crtc->mode.htotal * crtc->mode.vtotal * 1000000 /
		crtc->mode.clock;
	unsigned int failures = 0;

	for (unsigned int i = 0; i < 64; i++) {
		struct observation o = {};
		uint64_t queued, query_seq, query_ns, begin = now();
		int64_t delta = 0, lag;
		bool pass;

		if (drmCrtcQueueSequence(fd, crtc->crtc_id, DRM_CRTC_SEQUENCE_RELATIVE,
					1, &queued, (uintptr_t)&o)) {
			perror("queue");
			return 1;
		}
		while (!o.done) {
			uint64_t elapsed = now() - begin;
			int ret;

			if (elapsed >= 2000000000) {
				fprintf(stderr, "event timeout crtc=%u\n", crtc->crtc_id);
				return 1;
			}
			ret = poll(&pfd, 1, 2000 - elapsed / 1000000);
			if (ret < 0 && errno == EINTR)
				continue;
			if (ret <= 0 || !(pfd.revents & POLLIN) || drmHandleEvent(fd, &ctx)) {
				perror("event poll/read");
				return 1;
			}
		}
		if (drmCrtcGetSequence(fd, crtc->crtc_id, &query_seq, &query_ns)) {
			perror("query");
			return 1;
		}
		lag = (int64_t)o.received - (int64_t)o.ns;
		pass = o.seq == queued && o.ns && lag >= -1000000 &&
			query_seq >= o.seq && query_ns >= o.ns;
		if (i) {
			pass &= o.seq > oldseq && o.ns > oldns;
			delta = (int64_t)o.ns - (int64_t)oldns;
			if (o.seq > oldseq) {
				uint64_t expected = period * (o.seq - oldseq);

				/* Period check only; this cannot establish the scanout origin. */
				pass &= delta > (int64_t)(expected * 9 / 10) &&
					delta < (int64_t)(expected * 11 / 10);
			}
		}
		printf("%s crtc=%u case=%u queued=%" PRIu64 " seq=%" PRIu64
		       " ns=%" PRIu64 " lag=%" PRId64 " delta=%" PRId64
		       " period=%" PRIu64 " query=%" PRIu64 "/%" PRIu64 "\n",
		       pass ? "PASS" : "FAIL", crtc->crtc_id, i, queued, o.seq, o.ns,
		       lag, delta, period, query_seq, query_ns);
		failures += !pass;
		oldseq = o.seq;
		oldns = o.ns;
	}
	return !!failures;
}

int main(int argc, char **argv)
{
	int fd, result = 0, active = 0;
	drmModeRes *res;

	setvbuf(stdout, NULL, _IONBF, 0);
	if (argc != 2) {
		fprintf(stderr, "usage: %s /dev/dri/cardN\n", argv[0]);
		return 2;
	}
	fd = open(argv[1], O_RDWR | O_CLOEXEC);
	if (fd < 0)
		return 1;
	res = drmModeGetResources(fd);
	if (!res) {
		close(fd);
		return 1;
	}
	for (int i = 0; i < res->count_crtcs; i++) {
		drmModeCrtc *crtc = drmModeGetCrtc(fd, res->crtcs[i]);

		if (!crtc) {
			result = 1;
			break;
		}
		if (crtc->mode_valid && crtc->mode.clock > 0) {
			active++;
			result = check(fd, crtc);
		}
		drmModeFreeCrtc(crtc);
		if (result)
			break;
	}
	drmModeFreeResources(res);
	close(fd);
	return result || !active;
}
