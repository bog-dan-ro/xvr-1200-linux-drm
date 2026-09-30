// SPDX-License-Identifier: MIT
/* W2.5: verify framing and the vendor packet's source/destination operands. */
#include <assert.h>
#include <stdio.h>
#include "../../wildcat_texcopy_probe.h"

static unsigned words[128], count;

static int put(void *unused, wc3d_u32 word)
{
	(void)unused;
	assert(count < 128);
	words[count++] = word;
	return 0;
}

int main(void)
{
	struct wc3d_target target;
	struct wc3d_writer writer = { .emit_word = put, .capacity = 128 };
	/* Packet boundaries come from the three vendor producers, in order. */
	const unsigned sizes[] = { 5, 22, 21, 3, 3, 11, 3 };
	unsigned i, off = 0;

	assert(!wc3d_plan_target(&target, 127, 73, 127, 2, 128u << 20, 0));
	assert(!wc3d_rebase_target(&target, 32u << 20, 128u << 20));
	assert(!wc3d_build_texcopy_probe(&writer, &target, 0x80000200,
					64, 64, 7, 9, 3, 5, 53, 39, 0x10, 1));
	assert(count == 68 && writer.count == count);
	for (i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
		assert(words[off] == (0x00400000 | (sizes[i] - 1)));
		off += sizes[i];
	}
	assert(off == count);
	assert(words[31] == 0x10f0 && words[32] == 0x66);
	assert(words[39] == 0x80000200 && words[42] == 0x80000200);
	assert(words[46] == 0x10);
	assert(words[55] == (target.route | 0xff00));
	assert(words[57] == 0x64080200 && words[58] == target.color_mode);
	assert(words[59] == target.pixel_pitch_base);
	assert(words[60] == 0x37000008);
	assert(words[61] == 0x00350003 && words[62] == 0x00270005);
	assert(words[63] == 0x10000 && words[64] == 0x002f0007);
	writer.count = count = 0;
	assert(!wc3d_build_texcopy_probe(&writer, &target, 0x80000200,
					64, 64, 7, 9, 3, 5, 53, 39, 0, 1));
	assert(count == 68 && words[46] == 0);
	writer.count = count = 0;
	assert(!wc3d_build_texcopy_probe(&writer, &target, 0x80000200,
					64, 64, 7, 9, 3, 5, 53, 39, 0, 0));
	assert(count == 46 && words[24] == 0 && words[38] == 0x37000008);
	writer.count = count = 0;
	assert(wc3d_build_texcopy_probe(&writer, &target, 0x80000200,
					64, 64, 7, 9, 3, 5, 53, 39, 1, 1));
	assert(!count);
	assert(wc3d_build_texcopy_probe(&writer, &target, 0,
					64, 64, ~0u, 0, 0, 0, 1, 1, 0x10, 1));
	assert(!count);
	assert(wc3d_build_texcopy_probe(&writer, &target, 0,
					64, 64, 0, 0, 63, 0, 2, 1, 0x10, 1));
	assert(!count);
	assert(wc3d_build_texcopy_probe(&writer, &target, 0,
					63, 64, 0, 0, 0, 0, 1, 1, 0x10, 1));
	assert(!count);
	puts("PASS: vendor CopyTex framing, GCR variants, both replica addresses, odd rectangle, bounds");
	return 0;
}
