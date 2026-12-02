// SPDX-License-Identifier: MIT
/* Foreign-exporter CPU mapping test; no GPU commands or display changes. */
#define _FILE_OFFSET_BITS 64
#include <errno.h>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <xf86drm.h>
#include <drm/loonggpu_drm.h>

static uint32_t pattern(size_t word, uint32_t seed)
{
	return ((uint32_t)word * 0x9e3779b9u) ^ seed;
}

static void fill(uint32_t *map, size_t size, uint32_t seed)
{
	size_t i;

	for (i = 0; i < size / sizeof(*map); i++)
		map[i] = pattern(i, seed);
}

static int verify(const uint32_t *map, size_t size, uint32_t seed)
{
	size_t i;

	for (i = 0; i < size / sizeof(*map); i++) {
		if (map[i] != pattern(i, seed)) {
			fprintf(stderr, "mismatch at byte %zu: %08x != %08x\n",
				i * sizeof(*map), map[i], pattern(i, seed));
			errno = EIO;
			return -1;
		}
	}
	return 0;
}

static int cpu_sync(int fd, uint64_t flags)
{
	struct dma_buf_sync sync = { .flags = flags };
	int ret;

	do {
		ret = ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync);
	} while (ret < 0 && (errno == EINTR || errno == EAGAIN));
	return ret;
}

/* END must run even when the content comparison fails. */
static int access_buffer(int fd, uint32_t *map, size_t size,
			 uint32_t seed, int write)
{
	uint64_t direction = write ? DMA_BUF_SYNC_WRITE : DMA_BUF_SYNC_READ;
	int ret = 0, saved = 0;

	if (cpu_sync(fd, DMA_BUF_SYNC_START | direction))
		return -1;
	if (write) {
		fill(map, size, seed);
	} else if (verify(map, size, seed)) {
		ret = -1;
		saved = errno;
	}
	if (cpu_sync(fd, DMA_BUF_SYNC_END | direction))
		return -1;
	if (ret)
		errno = saved;
	return ret;
}

static int self_test(void)
{
	uint32_t words[32];
	size_t i;

	fill(words, sizeof(words), 0x5a1234ef);
	if (verify(words, sizeof(words), 0x5a1234ef))
		return 1;
	for (i = 0; i < sizeof(words) / sizeof(*words); i++) {
		words[i] ^= 1;
		if (!verify(words, sizeof(words), 0x5a1234ef))
			return 1;
		words[i] ^= 1;
	}
	puts("PASS: host pattern oracle detects each injected corruption (no DRM access)");
	return 0;
}

static int step_ok(int ok, const char *label, const char **stage)
{
	*stage = label;
	if (ok)
		printf("ok: %s\n", label);
	return ok;
}

int main(int argc, char **argv)
{
	const char *node = "/dev/dri/renderD128";
	const char *heap = "/dev/dma_heap/system";
	const char *stage = "open DRM node";
	struct dma_heap_allocation_data alloc = { .fd_flags = O_RDWR | O_CLOEXEC };
	struct drm_loonggpu_gem_mmap gm = { 0 };
	struct drm_gem_close gc = { 0 };
	uint32_t *direct = MAP_FAILED, *imported = MAP_FAILED;
	uint32_t *late = MAP_FAILED, *exported = MAP_FAILED;
	int drm = -1, hfd = -1, buf = -1, out = -1, result = 1;
	int is_loonggpu;
	long page = sysconf(_SC_PAGESIZE);
	drmVersionPtr version;
	size_t size;

	setvbuf(stdout, NULL, _IONBF, 0);
	if (argc == 2 && !strcmp(argv[1], "--self-test"))
		return self_test();
	if (argc > 3 || (argc > 1 && argv[1][0] == '-')) {
		fprintf(stderr, "Usage: %s [DRM-node [DMA-heap]] | --self-test\n", argv[0]);
		return argc == 2 && !strcmp(argv[1], "--help") ? 0 : 2;
	}
	if (argc > 1)
		node = argv[1];
	if (argc > 2)
		heap = argv[2];
	if (page <= 0 || page > 1024 * 1024)
		return 2;
	size = 4 * (size_t)page;
	alloc.len = size;
	/* Process timeout, not a recovery mechanism for an uninterruptible ioctl. */
	alarm(20);

	drm = open(node, O_RDWR | O_CLOEXEC);
	if (!step_ok(drm >= 0, "open DRM node", &stage))
		goto cleanup;
	version = drmGetVersion(drm);
	if (!step_ok(!!version, "DRM version", &stage))
		goto cleanup;
	is_loonggpu = version->name && !strcmp(version->name, "loonggpu");
	drmFreeVersion(version);
	if (!is_loonggpu)
		errno = ENODEV;
	if (!step_ok(is_loonggpu, "LoongGPU driver identity", &stage))
		goto cleanup;
	hfd = open(heap, O_RDWR | O_CLOEXEC);
	if (!step_ok(hfd >= 0, "open independent DMA heap", &stage))
		goto cleanup;
	if (!step_ok(!ioctl(hfd, DMA_HEAP_IOCTL_ALLOC, &alloc), "allocate four CPU pages", &stage))
		goto cleanup;
	buf = alloc.fd;
	direct = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, buf, 0);
	if (!step_ok(direct != MAP_FAILED, "exporter mapping", &stage))
		goto cleanup;
	if (!step_ok(!access_buffer(buf, direct, size, 0x1234abcd, 1),
		     "write exporter pattern", &stage))
		goto cleanup;
	if (!step_ok(!drmPrimeFDToHandle(drm, buf, &gc.handle), "import foreign dma-buf", &stage))
		goto cleanup;
	gm.handle = gc.handle;
	if (!step_ok(!ioctl(drm, DRM_IOCTL_LOONGGPU_GEM_MMAP, &gm),
		     "query importer mmap offset", &stage))
		goto cleanup;
	if (gm.offset > INT64_MAX)
		errno = EOVERFLOW;
	if (!step_ok(gm.offset <= INT64_MAX, "mmap offset representable", &stage))
		goto cleanup;
	imported = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, drm, gm.offset);
	if (!step_ok(imported != MAP_FAILED, "importer mapping", &stage))
		goto cleanup;
	if (!step_ok(!access_buffer(buf, imported, size, 0x1234abcd, 0),
		     "read exporter via importer", &stage))
		goto cleanup;
	if (!step_ok(!access_buffer(buf, imported, size, 0xfedc5678, 1),
		     "write via importer", &stage))
		goto cleanup;
	if (!step_ok(!access_buffer(buf, direct, size, 0xfedc5678, 0),
		     "read importer via exporter", &stage))
		goto cleanup;
	if (!step_ok(!drmPrimeHandleToFD(drm, gc.handle, DRM_CLOEXEC | DRM_RDWR, &out),
		     "re-export imported handle", &stage))
		goto cleanup;
	exported = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, out, 0);
	if (!step_ok(exported != MAP_FAILED, "re-export mapping", &stage))
		goto cleanup;
	if (!step_ok(!access_buffer(out, exported, size, 0xfedc5678, 0),
		     "re-export shares contents", &stage))
		goto cleanup;
	/* Leave this VMA untouched until the importer file and handle are gone. */
	late = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, drm, gm.offset);
	if (!step_ok(late != MAP_FAILED, "create untouched importer VMA", &stage))
		goto cleanup;
	if (!step_ok(!ioctl(drm, DRM_IOCTL_GEM_CLOSE, &gc), "close imported GEM handle", &stage))
		goto cleanup;
	gc.handle = 0;
	close(drm);
	drm = -1;
	close(buf);
	buf = -1;
	if (!step_ok(!access_buffer(out, late, size, 0xfedc5678, 0),
		     "first access to VMA after importer close", &stage))
		goto cleanup;
	if (!step_ok(!access_buffer(out, late, size, 0x87654321, 1), "write surviving VMA", &stage))
		goto cleanup;
	if (!step_ok(!access_buffer(out, direct, size, 0x87654321, 0),
		     "original VMA shares late writes", &stage))
		goto cleanup;
	if (!step_ok(!access_buffer(out, imported, size, 0x87654321, 0),
		     "imported VMA shares late writes", &stage))
		goto cleanup;
	if (!step_ok(!access_buffer(out, exported, size, 0x87654321, 0),
		     "re-export VMA shares late writes", &stage))
		goto cleanup;
	result = 0;
cleanup:
	if (result)
		fprintf(stderr, "FAIL: %s: %s\n", stage, strerror(errno));
	if (late != MAP_FAILED)
		munmap(late, size);
	if (exported != MAP_FAILED)
		munmap(exported, size);
	if (imported != MAP_FAILED)
		munmap(imported, size);
	if (direct != MAP_FAILED)
		munmap(direct, size);
	if (gc.handle && drm >= 0 && ioctl(drm, DRM_IOCTL_GEM_CLOSE, &gc)) {
		perror("cleanup GEM_CLOSE");
		result = 1;
	}
	if (out >= 0)
		close(out);
	if (buf >= 0)
		close(buf);
	if (hfd >= 0)
		close(hfd);
	if (drm >= 0)
		close(drm);
	if (!result)
		puts("PASS: foreign dma-buf CPU aliasing and importer VMA lifetime");
	return result;
}
