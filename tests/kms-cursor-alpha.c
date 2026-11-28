// SPDX-License-Identifier: MIT
/* CPU oracle and geometry checks; no DRM device is opened. */
#define main kms_flip_main
#include "../tools/loonggpu-kms-flip.c"
#undef main
#include <assert.h>

int main(void)
{
	const unsigned int alphas[] = { 0, 64, 128, 255 };

	assert(alpha_composite(0, 0x123456) == 0x123456);
	assert(alpha_composite(0xffff0000, 0xffffff) == 0xff0000);
	assert(alpha_composite(0x80800000, 0x404040) == 0xa02020);
	assert(alpha_composite(0x40004000, 0xc0c0c0) == 0x90d090);
	assert(alpha_composite(0x80808080, 0xc0c0c0) == 0xe0e0e0);
	for (unsigned int y = 0; y < 64; y++) {
		for (unsigned int x = 0; x < 64; x++) {
			uint32_t fg = alpha_pixel(x, y);
			uint32_t bg = alpha_background(x, y);
			unsigned int a = alphas[x / 16];
			uint32_t expected = 0;

			assert(fg >> 24 == a);
			for (unsigned int channel = 0; channel < 3; channel++) {
				unsigned int shift = 16 - 8 * channel;
				unsigned int src = y / 16 == 0 || y / 16 == channel + 1 ? a : 0;
				double blend = src + ((bg >> shift) & 255) * (1.0 - a / 255.0);

				assert(((fg >> shift) & 255) == src);
				expected |= (unsigned int)(blend + 0.5) << shift;
			}
			assert(alpha_composite(fg, bg) == expected);
			/* HDMI geometry and eDP geometry use identical local pixels. */
			assert(alpha_chart(1920, 1080, 800 + x, 508 + y) == expected);
			assert(alpha_chart(1920, 1080, 928 + x, 508 + y) == bg);
			assert(alpha_chart(1920, 1200, 800 + x, 568 + y) == expected);
			assert(alpha_chart(1920, 1200, 928 + x, 568 + y) == bg);
		}
	}
	assert(alpha_chart(1920, 1080, 799, 508) == 0xffffff);
	assert(alpha_chart(1920, 1080, 992, 508) == 0xffffff);
	assert(alpha_chart(1920, 1080, 996, 508) == 0x202020);
	assert(alpha_chart(1920, 1080, 0, 0) == 0x202020);
	cursor_alpha = true;
	assert(cursor_pixel(3, 32, 48) == 0x80000080);
	cursor_alpha = false;
	assert(cursor_pixel(3, 32, 48) == 0xff00ffff);
	puts("KMS cursor alpha: premultiplied values, independent blend oracle "
	     "and paired geometry PASS");
	return 0;
}
