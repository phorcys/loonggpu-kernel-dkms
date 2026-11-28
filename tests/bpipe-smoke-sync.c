// SPDX-License-Identifier: MIT
#include <assert.h>
#include <errno.h>
#include <linux/sync_file.h>
#include <poll.h>
#include <stdarg.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>
#include <drm/loonggpu_drm.h>

static int mode;
static int fake_ioctl(int fd, unsigned long request, ...)
{
	va_list args;
	void *data;

	va_start(args, request);
	data = va_arg(args, void *);
	va_end(args);
	if (request == DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD) {
		struct drm_syncobj_handle *h = data;

		assert(fd == 123 && h->handle == 7);
		assert(h->flags == DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE);
		if (mode == 6) {
			errno = EINVAL;
			return -1;
		}
		h->fd = 234;
	} else {
		struct sync_file_info *info = data;

		assert(fd == 234 && request == SYNC_IOC_FILE_INFO);
		info->status = mode == 2 ? 0 : mode == 3 ? -EIO : 1;
	}
	return 0;
}

static int fake_poll(struct pollfd *p, nfds_t count, int timeout)
{
	assert(count == 1 && p->fd == 234 && p->events == POLLIN && timeout == 10000);
	p->revents = mode == 4 ? POLLERR : mode == 5 ? POLLNVAL : POLLIN;
	return mode == 1 ? 0 : 1;
}

static int fake_close(int fd)
{
	assert(fd == 234);
	return 0;
}

#define main runner_main
#define ioctl fake_ioctl
#define poll fake_poll
#define close fake_close
#include "../tools/loonggpu-bpipe-smoke.c"
#undef main
#undef ioctl
#undef poll
#undef close

int main(void)
{
	for (mode = 0; mode < 7; mode++) {
		pid_t child = fork();
		int status;

		assert(child >= 0);
		if (!child) {
			sync_wait_success(123, 7, "host-shim");
			_exit(0);
		}
		assert(waitpid(child, &status, 0) == child && WIFEXITED(status));
		assert(WEXITSTATUS(status) == (mode ? 1 : 0));
	}
	puts("PASS: success only; timeout, pending, error fence, "
	     "poll errors and export failure refused");
	return 0;
}
