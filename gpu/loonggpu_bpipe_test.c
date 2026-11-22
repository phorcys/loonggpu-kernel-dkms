// SPDX-License-Identifier: MIT
/* Bounded, opt-in LG200 bring-up. No user queues or unowned addresses. */
#include <linux/module.h>
#include <linux/delay.h>

#include "loonggpu_bpipe.h"
#include "loonggpu_drv.h"
#include "loonggpu_reset.h"
#include "loonggpu_pte.h"
#include "loonggpu_ttm.h"
#include "loonggpu_vm.h"

static uint loonggpu_bpipe_test;
module_param_named(bpipe_test, loonggpu_bpipe_test, uint, 0444);
MODULE_PARM_DESC(bpipe_test,
	"BPIPE selftest: 0 off, 1 fence, 2 copies, 3 fills, 4 scale observations, 5 exact scales");

/* On uncertain completion retain the module and owned pages until reboot. */
static struct loonggpu_bo *loonggpu_bpipe_quarantine[3];

static int loonggpu_bpipe_test_prepare(struct loonggpu_device *adev, bool *pending)
{
	struct dma_fence *update = NULL;
	int ret = loonggpu_vm_prepare_kernel(adev, &update);

	*pending = update && dma_fence_get_status(update) <= 0;
	dma_fence_put(update);
	return ret;
}

static int loonggpu_bpipe_test_submit(struct loonggpu_ring *ring,
				      u64 ib_addr, u32 count, bool *pending)
{
	struct loonggpu_fence *raw;
	struct dma_fence *fence;
	long wait;
	int ret;

	loonggpu_reset_assert_held(ring->adev);
	*pending = false;
	raw = loonggpu_fence_alloc();
	if (!raw)
		return -ENOMEM;
	mutex_lock(&ring->emit_lock);
	ret = count ? loonggpu_ring_emit_ib(ring, ib_addr, count, 0) : 0;
	if (!ret)
		ret = loonggpu_ring_emit_fence(ring, ring->fence_drv.sync_seq + 1);
	if (ret) {
		loonggpu_ring_undo(ring);
		mutex_unlock(&ring->emit_lock);
		kfree(raw);
		return ret;
	}
	/* Stage first: an emit failure must not signal unrelated ring fences. */
	fence = loonggpu_fence_arm(ring, raw);
	/* Completion can interrupt immediately at kick. Own the waiter first. */
	dma_fence_get(fence);
	*pending = true;
	loonggpu_ring_kick(ring);
	mutex_unlock(&ring->emit_lock);

	wait = dma_fence_wait_timeout(fence, false, msecs_to_jiffies(1000));
	if (!wait) {
		/* Distinguish lost IH from a pipe which has not retired. */
		loonggpu_bo_dma_sync(ring->wb_bo, DMA_FROM_DEVICE);
		loonggpu_fence_process(ring);
		if (dma_fence_is_signaled(fence))
			dev_warn(ring->adev->drm.dev, "bpipe test: WB completed without IH\n");
	}
	ret = dma_fence_get_status(fence);
	if (ret > 0) {
		*pending = false;
		ret = 0;
	} else if (!ret) {
		ret = -ETIMEDOUT;
	}
	dma_fence_put(fence);
	return ret;
}

static u8 loonggpu_bpipe_test_byte(u32 offset)
{
	return (offset * 29 + (offset >> 8) * 17 + 3) & 0xff;
}

/* Six fixed source patterns for the vendor's 4x4 -> 8x8 magnification. */
static u8 loonggpu_bpipe_scale_byte(u32 offset, u32 c)
{
	u32 x, y, channel;

	if (offset < 256)
		return loonggpu_bpipe_test_byte(offset);
	x = ((offset - 256) / 4) % 8;
	y = (offset - 256) / 32;
	channel = offset & 3;
	if (x >= 4 || y >= 4)
		return loonggpu_bpipe_test_byte(offset);
	switch (c) {
	case 0:
		return 128;
	case 1:
		return x * 64;
	case 2:
		return y * 64;
	case 3:
		return x * 16 + y * 32 + channel * 8;
	case 4:
		return (x & 1) ? 255 : 0;
	default:
		return (y * 8 + x + 1) >> (8 * channel);
	}
}

/* Multiples of 16 keep the tested bilinear results integral at 2x and 4x. */
static u8 loonggpu_bpipe_scale_exact_byte(u32 offset, u32 pattern)
{
	u32 x, y, channel;

	if (offset < 256)
		return loonggpu_bpipe_test_byte(offset);
	x = ((offset - 256) / 4) % 8;
	y = (offset - 256) / 32;
	channel = offset & 3;
	if (x >= 4 || y >= 4)
		return loonggpu_bpipe_test_byte(offset);
	return ((x * 3 + y * 5 + channel * 7 + pattern * 11) % 16) * 16;
}

/* Independent rational bilinear oracle; no native coordinate/step encoding. */
static u8 loonggpu_bpipe_scale_expected(const struct loonggpu_bpipe_blit *b,
				       u32 x, u32 y, u32 channel, u32 pattern)
{
	u32 sx = (x - b->dst_x) * b->src_width;
	u32 sy = (y - b->dst_y) * b->src_height;
	u32 fx = sx % b->dst_width, fy = sy % b->dst_height;
	u32 x0 = b->src_x + sx / b->dst_width;
	u32 y0 = b->src_y + sy / b->dst_height;
	u32 x1 = min(x0 + 1, b->src.width - 1);
	u32 y1 = min(y0 + 1, b->src.height - 1);
	u32 a, v, sum;

	a = loonggpu_bpipe_scale_exact_byte(256 + (y0 * 8 + x0) * 4 + channel, pattern);
	v = loonggpu_bpipe_scale_exact_byte(256 + (y0 * 8 + x1) * 4 + channel, pattern);
	sum = (a * (b->dst_width - fx) + v * fx) * (b->dst_height - fy);
	a = loonggpu_bpipe_scale_exact_byte(256 + (y1 * 8 + x0) * 4 + channel, pattern);
	v = loonggpu_bpipe_scale_exact_byte(256 + (y1 * 8 + x1) * 4 + channel, pattern);
	sum += (a * (b->dst_width - fx) + v * fx) * fy;
	return sum / (b->dst_width * b->dst_height);
}

void loonggpu_bpipe_selftest(struct loonggpu_device *adev)
{
	static const struct {
		u32 sx, sy, dx, dy, width, height;
	} cases[] = {
		{ 3, 2, 7, 3, 31, 9 },
		{ 63, 15, 63, 15, 1, 1 },
		{ 0, 0, 0, 0, 64, 16 },
	};
	struct loonggpu_ring *ring = &adev->bpipe;
	struct loonggpu_bo *bos[3] = {}; /* IB, source, destination */
	struct loonggpu_bpipe_copy copy = {};
	struct loonggpu_bpipe_fill fill = {};
	struct loonggpu_bpipe_blit blit = {};
	const u32 guard = 256, bytes = 2 * LOONGGPU_PAGE_SIZE;
	bool pending = false;
	u32 i, c, x, y, num_cases;
	static const struct {
		u32 sx, sy, dx, dy, sw, sh, dw, dh;
	} scales[] = {
		{ 0, 0, 0, 0, 4, 4, 8, 8 },
		{ 0, 0, 7, 0, 4, 4, 16, 16 },
		{ 0, 0, 7, 3, 4, 4, 8, 4 },
		{ 0, 0, 7, 3, 4, 4, 4, 8 },
		{ 0, 0, 48, 8, 4, 4, 16, 8 },
		{ 1, 1, 7, 3, 2, 2, 4, 4 },
	};
	static const u32 fill_pixels[] = {
		0xffffffff, 0, 0xff, 0xff00, 0xff0000, 0xff000000,
		0xddbb7733, 0x80808080,
	};
	int ret, count;
	u8 *src, *dst;

	if (!loonggpu_bpipe_test)
		return;
	if (loonggpu_bpipe_test > 5) {
		dev_err(adev->drm.dev, "bpipe test: invalid case selector\n");
		return;
	}
	ret = loonggpu_reset_read_lock(adev);
	if (ret)
		return;
	if (!ring->ready) {
		ret = -ENODEV;
		goto out;
	}
	/* Even the fence-only control fetches ring/WB storage through VMID0. */
	ret = loonggpu_bpipe_test_prepare(adev, &pending);
	if (ret)
		goto out;
	ret = loonggpu_bpipe_test_submit(ring, 0, 0, &pending);
	dev_info(adev->drm.dev, "bpipe test: fence control ret %d wptr %u rptr %u wb %u\n",
		 ret, ring->wptr, loonggpu_ring_get_rptr(ring),
		 loonggpu_ring_fence_seq(ring));
	if (ret || loonggpu_bpipe_test == 1)
		goto out;

	for (i = 0; i < ARRAY_SIZE(bos); i++) {
		bos[i] = loonggpu_bo_create(adev, bytes, LOONGGPU_PAGE_SIZE,
					    LOONGGPU_GEM_DOMAIN_GART);
		if (IS_ERR(bos[i])) {
			ret = PTR_ERR(bos[i]);
			bos[i] = NULL;
			goto out;
		}
		ret = loonggpu_bo_pin(bos[i]);
		if (!ret)
			ret = loonggpu_bo_kmap_noresv(bos[i]);
		if (!ret)
			ret = loonggpu_bo_bind_gart(bos[i]);
		if (ret)
			goto out;
		if (bos[i]->is_iomem) {
			ret = -EINVAL;
			goto out;
		}
	}
	ret = loonggpu_bpipe_test_prepare(adev, &pending);
	if (ret)
		goto out;

	copy.src = (struct loonggpu_bpipe_surface) {
		.addr = loonggpu_bo_gpu_offset(bos[1]) + guard,
		.size = bytes - 2 * guard, .width = 64, .height = 16, .pitch = 80,
	};
	copy.dst = (struct loonggpu_bpipe_surface) {
		.addr = loonggpu_bo_gpu_offset(bos[2]) + guard,
		.size = bytes - 2 * guard, .width = 64, .height = 16, .pitch = 96,
	};
	src = bos[1]->kptr;
	dst = bos[2]->kptr;
	fill.dst = copy.dst;
	fill.x = 7;
	fill.y = 3;
	fill.width = 31;
	fill.height = 9;
	num_cases = ARRAY_SIZE(cases);
	if (loonggpu_bpipe_test == 3)
		num_cases = ARRAY_SIZE(fill_pixels) + 1280;
	if (loonggpu_bpipe_test == 4) {
		num_cases = 6;
		copy.src.width = copy.src.height = 4;
		copy.src.pitch = 8;
		copy.dst.width = copy.dst.height = copy.dst.pitch = 8;
		copy.width = copy.height = 8;
		blit = (struct loonggpu_bpipe_blit) {
			.src = copy.src, .dst = copy.dst,
			.src_width = 4, .src_height = 4, .dst_width = 8, .dst_height = 8,
		};
	}
	if (loonggpu_bpipe_test == 5) {
		num_cases = ARRAY_SIZE(scales) * 16;
		copy.src.width = copy.src.height = 4;
		copy.src.pitch = 8;
	}
	for (c = 0; c < num_cases; c++) {
		for (i = 0; i < bytes; i++)
			src[i] = loonggpu_bpipe_test == 5 ?
				 loonggpu_bpipe_scale_exact_byte(i, c / ARRAY_SIZE(scales)) :
				 loonggpu_bpipe_test == 4 ?
				 loonggpu_bpipe_scale_byte(i, c) : loonggpu_bpipe_test_byte(i);
		memset(dst, 0xa5, bytes);
		if (loonggpu_bpipe_test == 3) {
			u32 index = c - ARRAY_SIZE(fill_pixels);

			if (c < ARRAY_SIZE(fill_pixels))
				fill.pixel = fill_pixels[c];
			else if (index < 1024)
				fill.pixel = (index % 256) << (8 * (index / 256));
			else
				fill.pixel = (index - 1024) * 0x01010101u;
			fill.x = cases[c % ARRAY_SIZE(cases)].dx;
			fill.y = cases[c % ARRAY_SIZE(cases)].dy;
			fill.width = cases[c % ARRAY_SIZE(cases)].width;
			fill.height = cases[c % ARRAY_SIZE(cases)].height;
			copy.dst_x = fill.x;
			copy.dst_y = fill.y;
			copy.width = fill.width;
			copy.height = fill.height;
			count = loonggpu_bpipe_encode_fill(bos[0]->kptr, bytes / 4, &fill);
		} else if (loonggpu_bpipe_test == 5) {
			u32 k = c % ARRAY_SIZE(scales);

			blit = (struct loonggpu_bpipe_blit) {
				.src = copy.src, .dst = copy.dst,
				.src_x = scales[k].sx, .src_y = scales[k].sy,
				.dst_x = scales[k].dx, .dst_y = scales[k].dy,
				.src_width = scales[k].sw, .src_height = scales[k].sh,
				.dst_width = scales[k].dw, .dst_height = scales[k].dh,
			};
			copy.dst_x = blit.dst_x;
			copy.dst_y = blit.dst_y;
			copy.width = blit.dst_width;
			copy.height = blit.dst_height;
			count = loonggpu_bpipe_encode_blit(bos[0]->kptr, bytes / 4, &blit);
		} else if (loonggpu_bpipe_test == 4) {
			count = loonggpu_bpipe_encode_blit(bos[0]->kptr, bytes / 4, &blit);
		} else {
			copy.src_x = cases[c].sx;
			copy.src_y = cases[c].sy;
			copy.dst_x = cases[c].dx;
			copy.dst_y = cases[c].dy;
			copy.width = cases[c].width;
			copy.height = cases[c].height;
			count = loonggpu_bpipe_encode_copy(bos[0]->kptr, bytes / 4, &copy);
		}
		if (count < 0) {
			ret = count;
			goto out;
		}
		if (c < 8) {
			dev_info(adev->drm.dev,
				 "bpipe test: case %u ib %llx src %llx dst %llx bytes %u\n",
				 c, loonggpu_bo_gpu_offset(bos[0]), copy.src.addr,
				 copy.dst.addr, bytes);
			print_hex_dump(KERN_INFO, "bpipe test IB: ", DUMP_PREFIX_OFFSET,
				       16, 4, bos[0]->kptr, count * 4, false);
		}
		/* Publish IB and source/canaries before the ring doorbell. */
		wmb();
		for (i = 0; i < ARRAY_SIZE(bos); i++)
			loonggpu_bo_dma_sync(bos[i], DMA_TO_DEVICE);
		ret = loonggpu_bpipe_test_submit(ring, loonggpu_bo_gpu_offset(bos[0]),
						count, &pending);
		if (ret)
			goto out;
		loonggpu_bo_dma_sync(bos[1], DMA_FROM_DEVICE);
		loonggpu_bo_dma_sync(bos[2], DMA_FROM_DEVICE);
		/* Observe DMA data only after the completion record. */
		rmb();
		for (i = 0; i < bytes; i++) {
			u8 expected = 0xa5;
			u8 source = loonggpu_bpipe_test == 5 ?
				loonggpu_bpipe_scale_exact_byte(i, c / ARRAY_SIZE(scales)) :
				loonggpu_bpipe_test == 4 ?
				loonggpu_bpipe_scale_byte(i, c) : loonggpu_bpipe_test_byte(i);

			if (i >= guard) {
				x = ((i - guard) / 4) % copy.dst.pitch;
				y = (i - guard) / (4 * copy.dst.pitch);
				if (x >= copy.dst_x && x < copy.dst_x + copy.width &&
				    y >= copy.dst_y && y < copy.dst_y + copy.height) {
					if (loonggpu_bpipe_test == 5)
						expected = loonggpu_bpipe_scale_expected(
							&blit, x, y, i & 3, c / ARRAY_SIZE(scales));
					else if (loonggpu_bpipe_test == 4)
						/* Nonconstant pixels are observations only. */
						expected = c ? dst[i] : 128;
					else if (loonggpu_bpipe_test == 3)
						expected = fill.pixel >> (8 * (i & 3));
					else
						expected = loonggpu_bpipe_test_byte(guard +
						((y - copy.dst_y + copy.src_y) * copy.src.pitch +
						 x - copy.dst_x + copy.src_x) * 4 + (i & 3));
				}
			}
			if (dst[i] != expected || src[i] != source) {
				dev_err(adev->drm.dev,
					"bpipe test: case %u byte %u dst %02x expected %02x src %02x\n",
					c, i, dst[i], expected, src[i]);
				ret = -EIO;
				goto out;
			}
		}
		if (loonggpu_bpipe_test == 5) {
			dev_info(adev->drm.dev,
				 "bpipe scale exact: case %u pattern %u shape %u PASS\n",
				 c, c / (u32)ARRAY_SIZE(scales), c % (u32)ARRAY_SIZE(scales));
		} else if (loonggpu_bpipe_test == 4) {
			dev_info(adev->drm.dev,
				 "bpipe scale: case %u %s source/guards PASS; 8x8 pixels follow\n",
				 c, c ? "OBSERVED" : "constant PASS");
			print_hex_dump(KERN_INFO, "bpipe scale pixels: ", DUMP_PREFIX_OFFSET,
				       32, 4, dst + guard, 256, false);
		} else if (loonggpu_bpipe_test == 3)
			dev_info(adev->drm.dev,
				 "bpipe fill: case %u pixel %08x rect %u,%u %ux%u PASS\n",
				 c, fill.pixel, fill.x, fill.y, fill.width, fill.height);
		else
			dev_info(adev->drm.dev,
				 "bpipe copy: case %u %ux%u PASS\n", c, copy.width, copy.height);
	}
out:
	if (pending) {
		/* Error signaling alone is not proof of DMA retirement. */
		memcpy(loonggpu_bpipe_quarantine, bos, sizeof(bos));
		__module_get(THIS_MODULE);
		dev_err(adev->drm.dev,
			"bpipe test: completion unknown (%d), retaining module and BOs until reboot\n",
			ret);
		loonggpu_reset_read_unlock(adev);
		return;
	}
	for (i = 0; i < ARRAY_SIZE(bos); i++) {
		if (!bos[i])
			continue;
		loonggpu_bo_kunmap(bos[i]);
		loonggpu_bo_unpin(bos[i]);
		loonggpu_bo_free(bos[i]);
	}
	loonggpu_reset_read_unlock(adev);
	dev_info(adev->drm.dev, "bpipe test: finished ret %d\n", ret);
}
