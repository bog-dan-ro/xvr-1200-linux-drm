// SPDX-License-Identifier: MIT
/*
 * The depth DrawPixels stream, word for word against the RHEL3 producers
 * (__TCDrawPixelsDepth@0016282e, __TCCalculateTileSize@00164758,
 * __TCDrawPixelsTiles@00163fc6), for a 16x16 GL_UNSIGNED_INT rectangle at
 * unit zoom, scale 1, bias 0, under this driver's GCR-bit-1-clear stack.
 */
#include <assert.h>
#include <stdio.h>
#include "../wildcat_zs_write.h"

#define CAP 1024u

static unsigned words[CAP], count;

static int put(void *unused, wc3d_u32 word)
{
	(void)unused;
	assert(count < CAP);
	words[count++] = word;
	return 0;
}

int main(void)
{
	static const unsigned head[] = {
		/* ours: depth ALWAYS + write, colour planes masked */
		0x00400008, 0x5b000002, 0x5a000000, 0x53000000, 0x54ff00ff,
		0x63000080, 0x80070000, 0x63008000, 0x00000000,
		0x00400002, 0x5a000001, 0x5b000001,
		/* __TCDrawPixelsDepth: open ... 0x61080007 ... close */
		0x00400004, 0x5b000002, 0x5a000000, 0x53000000, 0x54ff00ff,
		0x00400005, 0x61080007, 0x82201000,
		40u * 2048 - 1024,		/* round((40 - 0.5) * 2048) */
		(1080u - 24 - 16) * 2048 - 1024, /* GL lower-left y 1040 */
		0xff00ff00,
		0x00400002, 0x5a000001, 0x5b000001,
		/* scale 1.0f, bias 0.0f, render depth */
		0x1c9f8003, 0x3f800000, 0x00000000, 0x38001300,
		/* packet A: anchor 4096.0f x2, 16.0f, 1.0f, 1<<16|16, 0, 16.0f */
		0x109f4007, 0x45800000, 0x45800000, 0x41800000, 0x3f800000,
		0x00010010, 0x00000000, 0x41800000,
		/* packet B: request | 16 dwords, 15 rows << 16 | 0 chunks */
		0xbf800010, 0x000f0000,
	};
	static const unsigned tail[] = {
		0x0040000a, 0x5b000002, 0x5a000000, 0x53000000, 0x54ff00ff,
		0x61000007, 0x80201000, 0xfffffc00, 0xfffffc00,
		0x5a000001, 0x5b000001,
		0x00400006, 0x5b000002, 0x5a000000, 0x63008000, 0xffffffff,
		0x5a000001, 0x5b000001,
	};
	const unsigned n_head = sizeof(head) / sizeof(head[0]);
	const unsigned n_tail = sizeof(tail) / sizeof(tail[0]);
	struct wc3d_target target;
	struct wc3d_writer writer = { .emit_word = put, .capacity = CAP };
	unsigned depth[16 * 16], i, r, c;

	for (r = 0; r < 16; r++)
		for (c = 0; c < 16; c++)
			depth[r * 16 + c] = (r + 1) << 24 | (c + 1) << 16 | 0xa500;
	assert(!wc3d_plan_target(&target, 1920, 1080, 1920, 2, 128u << 20, 1));
	assert(!wc3d_build_zs_write(&writer, &target, 40, 24, 16, 16, depth, 16, 0,
				    0xff00ff00));
	assert(count == writer.count);
	assert(count == wc3d_zs_write_words(16, 16));
	assert(n_head + 256 + n_tail == count);
	for (i = 0; i < n_head; i++)
		assert(words[i] == head[i]);
	/* Payload: GL image order, the bottom top-origin row first. */
	for (r = 0; r < 16; r++)
		for (c = 0; c < 16; c++)
			assert(words[n_head + r * 16 + c] ==
			       depth[(15 - r) * 16 + c]);
	for (i = 0; i < n_tail; i++)
		assert(words[n_head + 256 + i] == tail[i]);

	/* A sub-rectangle of a wider buffer: rows `stride` words apart, still
	 * sent bottom row first; a stride below the width is refused. */
	writer.count = count = 0;
	assert(!wc3d_build_zs_write(&writer, &target, 5, 7, 4, 2, depth + 3, 16,
				    0, 0));
	for (c = 0; c < 4; c++) {
		assert(words[40 + c] == depth[16 + 3 + c]);
		assert(words[44 + c] == depth[3 + c]);
	}
	assert(words[38] == (0xbf800000 | 4) && words[39] == 0x00010000);
	writer.count = count = 0;
	assert(wc3d_build_zs_write(&writer, &target, 5, 7, 4, 2, depth, 3, 0, 0));
	assert(!count);

	/* A 124-unit row is still one packet; 125 is refused, as are empty
	 * and out-of-target rectangles. */
	writer.count = count = 0;
	assert(!wc3d_build_zs_write(&writer, &target, 0, 0, 124, 1, depth, 124, 0, 0));
	assert(words[30] == 0x109f4007);
	assert(words[33] == 0x42f80000 && words[35] == 0x0001007c);
	assert(words[37] == 0x3f800000);
	assert(words[38] == (0xbf800000 | 124) && words[39] == 0);
	writer.count = count = 0;
	assert(wc3d_build_zs_write(&writer, &target, 0, 0, 125, 1, depth, 125, 0, 0));
	assert(wc3d_build_zs_write(&writer, &target, 0, 0, 0, 1, depth, 1, 0, 0));
	assert(wc3d_build_zs_write(&writer, &target, 1910, 0, 16, 1, depth, 16, 0, 0));
	assert(wc3d_build_zs_write(&writer, &target, 0, 1070, 16, 16, depth, 16, 0, 0));
	assert(wc3d_build_zs_write(&writer, &target, 0, 0, 16, 16, NULL, 16, 0, 0));
	assert(!count);
	puts("PASS: depth DrawPixels framing, raster position, packets A/B, bottom-first strided payload, bounds");
	return 0;
}
