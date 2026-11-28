// SPDX-License-Identifier: MIT
/* Actual cursor producer; DMA heap, PRIME and CPU ownership calls are shims. */
#define main kms_flip_main
#define ioctl mock_ioctl
#define drmIoctl mock_drm_ioctl
#define drmPrimeFDToHandle mock_prime
#define mmap mock_mmap
#define munmap mock_munmap
#include "../tools/loonggpu-kms-flip.c"
#undef main
#undef ioctl
#undef drmIoctl
#undef drmPrimeFDToHandle
#undef mmap
#undef munmap
#include <assert.h>
#include <stdarg.h>

static int nullfd, buffer_fd, failure, stage, maps, imports, releases;
static unsigned char *memory;
static uint32_t observed[64 * 64];
static unsigned int pattern;

int mock_ioctl(int fd, unsigned long request, ...)
{
	va_list args;
	void *arg;

	va_start(args, request);
	arg = va_arg(args, void *);
	va_end(args);
	if (request == DMA_HEAP_IOCTL_ALLOC) {
		struct dma_heap_allocation_data *a = arg;

		assert(fd == cursor_heap && a->len == sizeof(observed));
		assert(a->fd_flags == (O_RDWR | O_CLOEXEC) && !a->heap_flags);
		if (failure == 1) {
			errno = ENOMEM;
			return -1;
		}
		buffer_fd = dup(nullfd);
		assert(buffer_fd >= 0);
		a->fd = buffer_fd;
		return 0;
	}
	assert(request == DMA_BUF_IOCTL_SYNC && fd == buffer_fd && maps == 1);
	{
		struct dma_buf_sync *s = arg;

		assert(s->flags == (DMA_BUF_SYNC_WRITE | (stage ? DMA_BUF_SYNC_END : 0)));
		if (failure == 3 + stage) {
			errno = EIO;
			return -1;
		}
		if (!stage) {
			for (size_t i = 0; i < sizeof(observed); i++)
				assert(memory[i] == 0xa5); /* No access before START. */
		}
		stage++;
	}
	return 0;
}

void *mock_mmap(void *addr, size_t size, int prot, int flags, int fd, off_t offset)
{
	assert(!addr && size == sizeof(observed) && fd == buffer_fd && !offset);
	assert(prot == (PROT_READ | PROT_WRITE) && flags == MAP_SHARED);
	if (failure == 2) {
		errno = ENOMEM;
		return MAP_FAILED;
	}
	memory = malloc(size + 32);
	assert(memory);
	memset(memory, 0xa5, size + 32);
	maps++;
	return memory;
}

int mock_munmap(void *addr, size_t size)
{
	assert(addr == memory && size == sizeof(observed) && maps == 1);
	for (size_t i = size; i < size + 32; i++)
		assert(memory[i] == 0xa5);
	memcpy(observed, memory, size);
	free(memory);
	memory = NULL;
	maps--;
	return 0;
}

int mock_prime(int fd, int dma_buf, uint32_t *handle)
{
	assert(fd == 10 && dma_buf == buffer_fd && stage == 2 && maps == 1);
	imports++;
	if (failure == 5) {
		errno = EIO;
		return -1;
	}
	*handle = 73;
	return 0;
}

int mock_drm_ioctl(int fd, unsigned long request, void *arg)
{
	struct drm_gem_close *c = arg;

	assert(fd == 10 && request == DRM_IOCTL_GEM_CLOSE && c->handle == 73);
	releases++;
	return 0;
}

static void check_pixels(void)
{
	const uint32_t edges[] = { 0xffffffff, 0xffffff00, 0xff00ff00 };
	const uint32_t crosses[] = { 0xff00ffff, 0xffff0000, 0xffff00ff };

	for (unsigned int y = 0; y < 64; y++) {
		for (unsigned int x = 0; x < 64; x++) {
			bool edge = x <= 3 || x >= 60 || y <= 3 || y >= 60;
			bool cross = x / 4 == 7 || x / 4 == 8 || y / 4 == 7 || y / 4 == 8;
			uint32_t expected = edge ? edges[pattern - 3] :
				(cross || pattern == 5) ? crosses[pattern - 3] : 0xff000000;

			assert(observed[y * 64 + x] == expected);
		}
	}
}

int main(void)
{
	nullfd = open("/dev/null", O_RDWR);
	assert(nullfd >= 0);
	cursor_heap = 991;
	for (pattern = 3; pattern <= 5; pattern++) {
		for (failure = 0; failure <= 5; failure++) {
			struct surface s = {};
			int ret;

			stage = maps = imports = releases = 0;
			buffer_fd = -1;
			ret = make_cursor(10, &s, pattern);
			assert(ret == (failure ? -1 : 0));
			assert(!maps && !memory);
			assert(buffer_fd < 0 || fcntl(buffer_fd, F_GETFD) == -1);
			assert(imports == (!failure || failure == 5));
			if (!failure) {
				assert(s.imported && s.handle == 73 && !s.fb && !s.alias);
				assert(s.pitch == 256 && s.size == sizeof(observed));
				check_pixels();
			} else {
				assert(!s.handle && !s.imported);
			}
			assert(!destroy_surface(10, &s));
			assert(releases == !failure && !s.handle && !s.imported);
			assert(!destroy_surface(10, &s) && releases == !failure);
		}
	}
	{
		struct surface s = {};

		assert(make_imported_cursor(10, &s, 2) == -1 && errno == EINVAL);
		assert(make_imported_cursor(10, &s, 6) == -1 && errno == EINVAL);
	}
	close(nullfd);
	puts("Imported cursor: ARGB pixels, CPU ownership, producer FD release and failures PASS");
	return 0;
}
