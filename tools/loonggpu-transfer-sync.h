/* SPDX-License-Identifier: MIT */
#ifndef LOONGGPU_TRANSFER_SYNC_H
#define LOONGGPU_TRANSFER_SYNC_H

#include <signal.h>
#include <sys/wait.h>
#include <time.h>

struct sw_sync_create_fence_data {
	uint32_t value;
	char name[32];
	int32_t fence;
};

#define SW_SYNC_IOC_CREATE_FENCE _IOWR('W', 0, struct sw_sync_create_fence_data)
#define SW_SYNC_IOC_INC _IOW('W', 1, uint32_t)

struct producer_result {
	int forced, error;
};

struct producer {
	pid_t pid;
	int command, report, fence;
};

static int64_t monotonic_ms(void)
{
	struct timespec t;

	if (clock_gettime(CLOCK_MONOTONIC, &t))
		fail("clock_gettime");
	return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static int sync_status(int fd)
{
	struct sync_file_info info = {0};

	call(fd, SYNC_IOC_FILE_INFO, &info, "SYNC_IOC_FILE_INFO");
	return info.status;
}

/* A blocked EXEC must not stop the independent process releasing its input. */
static void produce(int drm, int timeline, int command, int report,
		    uint8_t *map, const uint8_t *source)
{
	struct producer_result result = {0};
	struct pollfd p = { .fd = command, .events = POLLIN };
	uint32_t increment = 1;
	char token;
	int ret;

	close(drm);
	signal(SIGALRM, SIG_DFL);
	alarm(4);
	ret = poll(&p, 1, 2000);
	if (ret == 1 && (p.revents & POLLIN) && read(command, &token, 1) == 1 && token == 'g') {
		/* A NULL mapping requests gate-only operation, without CPU writes. */
		if (map && source)
			memcpy(map, source, BO_SIZE);
		else if (map || source)
			result.error = EINVAL;
	} else {
		result.forced = 1;
	}
	if (ioctl(timeline, SW_SYNC_IOC_INC, &increment))
		result.error = errno;
	if (write(report, &result, sizeof(result)) != sizeof(result))
		_exit(2);
	_exit(0);
}

static struct producer start_producer(int fd, uint32_t gate, struct buffer *source,
				      const uint8_t *expected)
{
	struct sw_sync_create_fence_data data = { .value = 1, .name = "LG200-transfer-input" };
	struct drm_syncobj_handle import = {
		.handle = gate, .flags = DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_IMPORT_SYNC_FILE,
	};
	struct producer p;
	int timeline, command[2], report[2];

	timeline = open("/sys/kernel/debug/sync/sw_sync", O_RDWR | O_CLOEXEC);
	if (timeline < 0)
		fail("sw_sync");
	call(timeline, SW_SYNC_IOC_CREATE_FENCE, &data, "create software fence");
	if (sync_status(data.fence)) {
		errno = EPROTO;
		fail("input fence must start pending");
	}
	import.fd = data.fence;
	call(fd, DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE, &import, "import input sync_file");
	if (pipe(command) || pipe(report))
		fail("producer pipes");
	p.pid = fork();
	if (p.pid < 0)
		fail("fork producer");
	if (!p.pid) {
		close(command[1]);
		close(report[0]);
		produce(fd, timeline, command[0], report[1], source->map, expected);
	}
	close(command[0]);
	close(report[1]);
	close(timeline);
	p.command = command[1];
	p.report = report[0];
	p.fence = data.fence;
	return p;
}

/* One or two published output fences must remain pending before release. */
static void wait_producer_pending(int fd, const uint32_t *outputs, unsigned int count,
				  struct producer *producer, int64_t elapsed)
{
	struct pollfd p[3];

	if (!count || count > 2) {
		errno = EINVAL;
		fail("output fence count");
	}
	for (unsigned int i = 0; i < count; i++) {
		struct drm_syncobj_handle h = {
			.handle = outputs[i],
			.flags = DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE,
		};

		call(fd, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &h, "export pending output");
		p[i] = (struct pollfd){ .fd = h.fd, .events = POLLIN };
	}
	p[count] = (struct pollfd){ .fd = producer->fence, .events = POLLIN };
	if (elapsed >= 1000 || poll(p, count + 1, 150) != 0) {
		errno = EPROTO;
		fail("EXEC blocked or completed before input release");
	}
	for (unsigned int i = 0; i <= count; i++) {
		if (sync_status(p[i].fd)) {
			errno = EPROTO;
			fail("fence must remain pending before producer release");
		}
	}
	printf("dependency: EXEC returned in %" PRId64
	       " ms; input/output pending for 150 ms; outputs=%u\n", elapsed, count);
	for (unsigned int i = 0; i < count; i++)
		close(p[i].fd);
}

static void finish_producer(struct producer *producer)
{
	struct producer_result result;
	struct pollfd p[1];
	int status;
	char token = 'g';

	if (write(producer->command, &token, 1) != 1)
		fail("release producer");
	p[0] = (struct pollfd){ .fd = producer->report, .events = POLLIN };
	if (poll(p, 1, 3000) != 1 ||
	    read(producer->report, &result, sizeof(result)) != sizeof(result) ||
	    waitpid(producer->pid, &status, 0) != producer->pid ||
	    !WIFEXITED(status) || WEXITSTATUS(status) || result.error || result.forced) {
		errno = EPROTO;
		fail("producer did not write and release normally");
	}
	printf("producer: released after pending check; forced=%d error=%d\n",
	       result.forced, result.error);
	close(producer->fence);
	close(producer->command);
	close(producer->report);
}

static inline void release_producer(int fd, const uint32_t *outputs, unsigned int count,
				    struct producer *producer, struct buffer *destination,
				    int64_t elapsed)
{
	wait_producer_pending(fd, outputs, count, producer, elapsed);
	for (size_t i = 0; i < BO_SIZE; i++) {
		if (destination->map[i] != 0x5a) {
			errno = EIO;
			fail("destination changed before input release");
		}
	}
	finish_producer(producer);
}

#endif
