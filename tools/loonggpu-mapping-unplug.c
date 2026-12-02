// SPDX-License-Identifier: MIT
/* CPU-only native/PRIME mappings across controlled unplug; no GPU submission. */
#define _FILE_OFFSET_BITS 64
#include <errno.h>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <xf86drm.h>
#include <drm/loonggpu_drm.h>

struct mapping {
	uint8_t *map;
	size_t size;
};

static void fail(const char *name)
{
	fprintf(stderr, "FAIL: %s: %s; no GPU submissions\n", name, strerror(errno));
	exit(1);
}

static void call(int fd, unsigned long request, void *arg, const char *name)
{
	if (ioctl(fd, request, arg))
		fail(name);
}

static uint8_t pattern(size_t offset, unsigned int index)
{
	return 1 + (offset * 7 + (offset / 4096) * 3 + index * 17) % 251;
}

static void snapshot(int dir, const char *phase, const struct mapping *m,
		     unsigned int index, int revoked)
{
	char name[64];
	size_t offset = 0;
	int fd;

	for (size_t i = 0; i < m->size; i++) {
		uint8_t expected = revoked ? 0 : pattern(i, index);

		if (m->map[i] != expected) {
			fprintf(stderr, "%s map=%u byte=%zu actual=%u expected=%u\n",
				phase, index, i, m->map[i], expected);
			errno = EIO;
			fail("full mapping comparison");
		}
	}
	snprintf(name, sizeof(name), "%s-%u.bin", phase, index);
	fd = openat(dir, name, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
	if (fd < 0)
		fail("open artifact");
	while (offset < m->size) {
		ssize_t n = write(fd, m->map + offset, m->size - offset);

		if (n <= 0)
			fail("write artifact");
		offset += n;
	}
	if (fsync(fd) || close(fd))
		fail("close artifact");
}

static void wait_command(char expected)
{
	struct pollfd command = {.fd = STDIN_FILENO, .events = POLLIN};
	char token;

	if (poll(&command, 1, 25000) != 1 || read(STDIN_FILENO, &token, 1) != 1 ||
	    token != expected) {
		errno = ETIMEDOUT;
		fail("bounded supervisor command");
	}
}

int main(int argc, char **argv)
{
	static const size_t sizes[] = {16384, 32768, 262144};
	struct mapping maps[6] = {0};
	int dir, prime;

	setvbuf(stdout, NULL, _IONBF, 0);
	alarm(70);
	if (argc != 4 || (strcmp(argv[3], "native") && strcmp(argv[3], "prime")))
		return 2;
	prime = !strcmp(argv[3], "prime");
	dir = open(argv[2], O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (dir < 0)
		fail("open artifact directory");
	for (unsigned int file = 0; file < 2; file++) {
		int fd = open(argv[1], O_RDWR | O_CLOEXEC);
		struct drm_loonggpu_device_query query = {.param = DRM_LOONGGPU_PARAM_FAMILY};

		if (fd < 0)
			fail("open render file");
		call(fd, DRM_IOCTL_LOONGGPU_DEVICE_QUERY, &query, "DEVICE_QUERY");
		if (query.value != 1) {
			errno = EOPNOTSUPP;
			fail("LG200 only");
		}
		for (unsigned int j = 0; j < 3; j++) {
			unsigned int index = file * 3 + j;
			struct mapping *m = &maps[index];
			struct drm_loonggpu_gem_create gem = {.size = sizes[j]};
			struct drm_loonggpu_gem_mmap mm = {0};
			struct drm_gem_close close_gem = {0};

			call(fd, DRM_IOCTL_LOONGGPU_GEM_CREATE, &gem, "GEM_CREATE");
			mm.handle = gem.handle;
			call(fd, DRM_IOCTL_LOONGGPU_GEM_MMAP, &mm, "GEM_MMAP");
			m->size = sizes[j];
			m->map = mmap(NULL, m->size, PROT_READ | PROT_WRITE,
				      MAP_SHARED, fd, mm.offset);
			if (m->map == MAP_FAILED)
				fail("native mmap");
			for (size_t i = 0; i < m->size; i++)
				m->map[i] = pattern(i, index);
			if (prime) {
				struct drm_prime_handle export = {
					.handle = gem.handle, .flags = DRM_CLOEXEC | DRM_RDWR,
				};
				struct dma_buf_sync sync = {
					.flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ,
				};
				uint8_t *map;

				call(fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &export, "PRIME export");
				map = mmap(NULL, m->size, PROT_READ | PROT_WRITE,
					   MAP_SHARED, export.fd, 0);
				if (map == MAP_FAILED)
					fail("PRIME mmap");
				if (munmap(m->map, m->size))
					fail("drop native mapping");
				m->map = map;
				call(export.fd, DMA_BUF_IOCTL_SYNC, &sync, "CPU read begin");
				snapshot(dir, "before", m, index, 0);
				sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
				call(export.fd, DMA_BUF_IOCTL_SYNC, &sync, "CPU read end");
				if (close(export.fd))
					fail("close export fd");
			} else {
				snapshot(dir, "before", m, index, 0);
			}
			close_gem.handle = gem.handle;
			call(fd, DRM_IOCTL_GEM_CLOSE, &close_gem, "close GEM handle");
			printf("MAP: index=%u bytes=%zu addr=%p mode=%s\n",
			       index, m->size, (void *)m->map, argv[3]);
		}
		if (close(fd))
			fail("close render fd");
	}
	puts("READY: six CPU mappings; handles/fds closed; no VM or GPU work");
	wait_command('q');
	/* DRM unplug revokes PTEs; TTM faults map independent zero dummy pages. */
	for (unsigned int i = 0; i < 6; i++)
		snapshot(dir, "revoked", &maps[i], i, 1);
	puts("REVOKED: six full mappings read zero; waiting to drop final VMA references");
	wait_command('r');
	for (unsigned int i = 0; i < 6; i++) {
		if (munmap(maps[i].map, maps[i].size))
			fail("drop final mapping");
	}
	if (close(dir))
		fail("close artifact directory");
	puts("PASS: mappings revoked and final VMA references released");
	return 0;
}
