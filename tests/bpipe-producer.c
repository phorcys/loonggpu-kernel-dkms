// SPDX-License-Identifier: MIT
/* Real fork/pipes/source writes; only the timeline increment ioctl is mocked. */
#include <assert.h>
#include <stdarg.h>
#include <sys/ioctl.h>

static int fake_ioctl(int fd, unsigned long request, ...);
#define ioctl fake_ioctl
#define main runner_main
#include "../tools/loonggpu-bpipe-lifecycle.c"
#undef main
#undef ioctl

static unsigned int *signals;
static int mode;

static int fake_ioctl(int fd, unsigned long request, ...)
{
	va_list args;
	uint32_t *value;

	assert(fd == 321 && request == SW_SYNC_IOC_INC);
	va_start(args, request);
	value = va_arg(args, uint32_t *);
	assert(*value == 1);
	va_end(args);
	(*signals)++;
	if (mode == 3) {
		errno = EIO;
		return -1;
	}
	return 0;
}

int main(void)
{
	uint8_t expected[BO_SIZE];
	uint8_t *map = mmap(NULL, BO_SIZE + 4096, PROT_READ | PROT_WRITE,
			    MAP_SHARED | MAP_ANONYMOUS, -1, 0);

	assert(map != MAP_FAILED);
	signals = (unsigned int *)(map + BO_SIZE);
	memset(expected, 0x3c, BO_SIZE);
	for (mode = 0; mode < 6; mode++) {
		struct producer_result result;
		int command[2], report[2], status;
		int drm = open("/dev/null", O_RDONLY);
		struct pollfd p;
		pid_t pid;
		char token = 'g';

		assert(drm >= 0 && !pipe(command) && !pipe(report));
		memset(map, 0x17, BO_SIZE);
		*signals = 0;
		pid = fork();
		assert(pid >= 0);
		if (!pid) {
			close(command[1]);
			close(report[0]);
			produce(drm, 321, command[0], report[1], mode == 4 ? NULL : map,
				mode >= 4 ? NULL : expected);
		}
		close(command[0]);
		close(report[1]);
		if (mode == 0 || mode >= 3)
			assert(write(command[1], &token, 1) == 1);
		if (mode == 1)
			close(command[1]);
		p = (struct pollfd){ .fd = report[0], .events = POLLIN };
		assert(poll(&p, 1, 5000) == 1);
		assert(read(report[0], &result, sizeof(result)) == sizeof(result));
		assert(waitpid(pid, &status, 0) == pid &&
		       WIFEXITED(status) && !WEXITSTATUS(status));
		assert(*signals == 1);
		assert(result.forced == (mode == 1 || mode == 2));
		assert(result.error == (mode == 3 ? EIO : mode == 5 ? EINVAL : 0));
		for (unsigned int i = 0; i < BO_SIZE; i++)
			assert(map[i] == (result.forced || mode >= 4 ? 0x17 : 0x3c));
		if (mode != 1)
			close(command[1]);
		close(report[0]);
		close(drm);
	}
	munmap(map, BO_SIZE + 4096);
	puts("PASS: producer release, EOF, timeout, increment error, gate-only and invalid pair");
	return 0;
}
