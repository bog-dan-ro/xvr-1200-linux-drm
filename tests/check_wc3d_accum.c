// SPDX-License-Identifier: MIT
/*
 * Independent literal oracle for the A10 accumulation producer: the exact
 * Solaris ogl_ifb_*_accum simple-screen stream (oglSUNWjfb.so.7) for all six
 * operations, bracketed as ogl_ifb_accum brackets it, with the kernel's
 * base/write-mask bind and ogl_ifb_eval_scissor frame.  The images were
 * transcribed independently of wildcat_3d_bootstrap.h.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../wildcat_3d_bootstrap.h"

#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

struct emit_state {
	uint32_t words[WC3D_FIRST_USE_WORDS + WC3D_ACCUM_MAX_WORDS];
	uint32_t count;
};

static int emit_word(void *opaque, wc3d_u32 word)
{
	struct emit_state *state = opaque;

	if (state->count >= ARRAY_SIZE(state->words))
		return -1;
	state->words[state->count++] = word;
	return 0;
}

static int check_words(const char *name, const struct emit_state *state,
		       const uint32_t *expected, size_t count)
{
	size_t i;

	if (state->count != count) {
		fprintf(stderr, "FAIL: %s count %u, expected %zu\n",
			name, state->count, count);
		return 1;
	}
	for (i = 0; i < count; i++) {
		if (state->words[i] == expected[i])
			continue;
		fprintf(stderr,
			"FAIL: %s word %zu is %08x, expected %08x\n",
			name, i, state->words[i], expected[i]);
		return 1;
	}
	printf("PASS: %s exact %zu-word image\n", name, count);
	return 0;
}

static int run_case(const char *name, const struct wc3d_target *target,
		    uint32_t op, uint32_t factor, const int32_t clear[4],
		    uint32_t mask, const uint32_t *expected, size_t count)
{
	struct emit_state state = { 0 };
	struct wc3d_writer writer = {
		.emit_word = emit_word,
		.opaque = &state,
		.capacity = ARRAY_SIZE(state.words),
	};

	if (wc3d_build_accum(&writer, target, op, factor, clear, mask,
				3, 5, 7, 11)) {
		fprintf(stderr, "FAIL: %s builder\n", name);
		return 1;
	}
	return check_words(name, &state, expected, count);
}

static int check_image_word(const char *name, unsigned int index,
			    uint32_t expected)
{
	if (wc3d_system_state[index] == expected) {
		printf("PASS: restore %s matches image [0x%03x] %08x\n",
		       name, index, expected);
		return 0;
	}
	fprintf(stderr,
		"FAIL: restore %s is %08x but image [0x%03x] is %08x\n",
		name, expected, index, wc3d_system_state[index]);
	return 1;
}

/*
 * Every restore value the Sun form emits must be the first-use image's own
 * word for that register: that image is the only shadow this kernel owns.
 */
static int check_restore_shadow(void)
{
	static const uint32_t identity[20] = {
		0x3f800000, 0, 0, 0,
		0, 0x3f800000, 0, 0,
		0, 0, 0x3f800000, 0,
		0, 0, 0, 0x3f800000,
		0, 0, 0, 0,
	};
	int failures = 0;
	unsigned int i;

	failures += check_image_word("CG_GCR", 0x001, WC3D_ACCUM_GCR_NORMAL);
	failures += check_image_word("CG_DEPTH", 0x00d,
				     WC3D_ACCUM_DEPTH_NORMAL);
	failures += check_image_word("foreground", 0x014,
				     WC3D_ACCUM_FG_NORMAL);
	failures += check_image_word("CG_ADTSTCTRL", 0x02d,
				     WC3D_ACCUM_ADTST_NORMAL);
	failures += check_image_word("CG_STEN", 0x02f,
				     WC3D_ACCUM_STEN_NORMAL);
	failures += check_image_word("CG_BLNDCTRL", 0x030,
				     WC3D_ACCUM_BLEND_NORMAL);
	failures += check_image_word("CG_DLCTRL", 0x034,
				     WC3D_ACCUM_DLCTRL_NORMAL);
	failures += check_image_word("stage 0", 0x291,
				     WC3D_ACCUM_STAGE01_NORMAL);
	failures += check_image_word("stage 1", 0x296,
				     WC3D_ACCUM_STAGE01_NORMAL);
	failures += check_image_word("stage 2", 0x29b,
				     WC3D_ACCUM_STAGE2_NORMAL);
	if (wc3d_system_state[0x079] != 0x66000000) {
		fprintf(stderr, "FAIL: image [0x079] is not the matrix load\n");
		failures++;
	}
	for (i = 0; i < 20; i++) {
		if (wc3d_system_state[0x07a + i] == identity[i])
			continue;
		fprintf(stderr,
			"FAIL: image matrix word %u is %08x, expected %08x\n",
			i, wc3d_system_state[0x07a + i], identity[i]);
		failures++;
	}
	if (!failures)
		printf("PASS: restore colour matrix matches image [0x07a..0x08d]\n");
	return failures;
}

int main(void)
{
	static const int32_t clear_zero[4] = { 0, 0, 0, 0 };
	static const int32_t clear_value[4] = { -32767, -2, 3, 32767 };
	/* Every image is for the 7x11 rectangle at bottom-origin (3,5) on a
	 * 1280x1024 two-Cougar target. */
	/* Exact RHEL3 ICDAccumHW private operation 0x99 for the same rectangle
	 * (3,5) 7x11, whose fill carries the accumulation surface's inverted
	 * row order: 1024 - 5 - 11 = 1008 = 0x3f0. */
	static const uint32_t clear_expected[WC3D_ACCUM_CLEAR_WORDS] = {
		0x00400019, 0x5b000002, 0x5a000000, 0x54ff00ff,
		0x5c0000ff, 0x61081001, 0x00000000, 0x7fff0003,
		0xfffe8001, 0x63010000, 0x00000000, 0x64000703,
		0x00000000, 0x00000000, 0x00030000, 0x82000118,
		0x000a0680, 0x54c00303, 0x5c0000ff, 0x63004000,
		0x00330000, 0x11000000, 0x03f00003, 0x000b0007,
		0x5a000001, 0x5b000001,
	};
	static const uint32_t load_expected[WC3D_ACCUM_WORDS] = {
		0x0040000a, 0x5b000002, 0x5a000000, 0x6d000001, 0x00000000,
		0x6d010001, 0x00000000, 0x6d020001, 0x00000000, 0x5a000001,
		0x5b000001, 0x00400008, 0x5b000002, 0x5a000000, 0x64000400,
		0x000a0680, 0x63008000, 0xffffffff, 0x5a000001, 0x5b000001,
		0x00400009, 0x5b000002, 0x5a000000, 0x61000001, 0x80301000,
		0x63000018, 0x00050003, 0x000f0009, 0x5a000001, 0x5b000001,
		0x00400028, 0x5b000002, 0x5a000000, 0x61081001, 0x0c301010,
		0x00000000, 0x00000000, 0x63004680, 0x00000700, 0x00000000,
		0x00000011, 0x00330000, 0x64000200, 0x82000118, 0x66000001,
		0x3f008000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
		0x3f008000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
		0x3f008000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
		0x3f008000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
		0x54ff0303, 0x33f01008, 0x00000000, 0x04000500, 0x03ff0000,
		0x54c00303, 0x00400022, 0x61081001, 0x80201000, 0x7fffffff,
		0xffffffff, 0x63004680, 0x00010700, 0x0000ff00, 0x00000011,
		0x00330000, 0x64000200, 0x82000104, 0x66000001, 0x3f800000,
		0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x3f800000,
		0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x3f800000,
		0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x3f800000,
		0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x5a000001,
		0x5b000001, 0x0040000a, 0x5b000002, 0x5a000000, 0x6d000001,
		0x00021021, 0x6d010001, 0x00021021, 0x6d020001, 0x00000000,
		0x5a000001, 0x5b000001, 0x00400006, 0x5b000002, 0x5a000000,
		0x63008000, 0xffffffff, 0x5a000001, 0x5b000001,
	};
	static const uint32_t accum_expected[WC3D_ACCUM_WORDS] = {
		0x0040000a, 0x5b000002, 0x5a000000, 0x6d000001, 0x00000000,
		0x6d010001, 0x00000000, 0x6d020001, 0x00000000, 0x5a000001,
		0x5b000001, 0x00400008, 0x5b000002, 0x5a000000, 0x64000400,
		0x000a0680, 0x63008000, 0xffffffff, 0x5a000001, 0x5b000001,
		0x00400009, 0x5b000002, 0x5a000000, 0x61000001, 0x80301000,
		0x63000018, 0x00050003, 0x000f0009, 0x5a000001, 0x5b000001,
		0x00400028, 0x5b000002, 0x5a000000, 0x61081001, 0x0c301010,
		0x00000000, 0x00000000, 0x63004680, 0x00000700, 0x00000000,
		0x00001111, 0x00330000, 0x64000200, 0x82000118, 0x66000001,
		0x3e810000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
		0x3e810000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
		0x3e810000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
		0x3e810000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
		0x54ff0303, 0x33f01008, 0x00000000, 0x04000500, 0x03ff0000,
		0x54c00303, 0x00400022, 0x61081001, 0x80201000, 0x7fffffff,
		0xffffffff, 0x63004680, 0x00010700, 0x0000ff00, 0x00000011,
		0x00330000, 0x64000200, 0x82000104, 0x66000001, 0x3f800000,
		0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x3f800000,
		0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x3f800000,
		0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x3f800000,
		0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x5a000001,
		0x5b000001, 0x0040000a, 0x5b000002, 0x5a000000, 0x6d000001,
		0x00021021, 0x6d010001, 0x00021021, 0x6d020001, 0x00000000,
		0x5a000001, 0x5b000001, 0x00400006, 0x5b000002, 0x5a000000,
		0x63008000, 0xffffffff, 0x5a000001, 0x5b000001,
	};
	static const uint32_t return_expected[WC3D_ACCUM_WORDS] = {
		0x0040000a, 0x5b000002, 0x5a000000, 0x6d000001, 0x00000000,
		0x6d010001, 0x00000000, 0x6d020001, 0x00000000, 0x5a000001,
		0x5b000001, 0x00400008, 0x5b000002, 0x5a000000, 0x64000400,
		0x000a0680, 0x63008000, 0xffffffff, 0x5a000001, 0x5b000001,
		0x00400009, 0x5b000002, 0x5a000000, 0x61000001, 0x80301000,
		0x63000018, 0x00050003, 0x000f0009, 0x5a000001, 0x5b000001,
		0x00400028, 0x5b000002, 0x5a000000, 0x61081001, 0x0c301010,
		0x00000000, 0x00000000, 0x63004680, 0x00000700, 0x00000000,
		0x00000011, 0x00330000, 0x64000200, 0x82000604, 0x66000001,
		0x3ffc0000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
		0x3ffc0000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
		0x3ffc0000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
		0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x437f0000,
		0x54ff0303, 0x33f01008, 0x00000000, 0x04000500, 0x03ff0000,
		0x54c00303, 0x00400022, 0x61081001, 0x80201000, 0x7fffffff,
		0xffffffff, 0x63004680, 0x00010700, 0x0000ff00, 0x00000011,
		0x00330000, 0x64000200, 0x82000104, 0x66000001, 0x3f800000,
		0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x3f800000,
		0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x3f800000,
		0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x3f800000,
		0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x5a000001,
		0x5b000001, 0x0040000a, 0x5b000002, 0x5a000000, 0x6d000001,
		0x00021021, 0x6d010001, 0x00021021, 0x6d020001, 0x00000000,
		0x5a000001, 0x5b000001, 0x00400006, 0x5b000002, 0x5a000000,
		0x63008000, 0xffffffff, 0x5a000001, 0x5b000001,
	};
	static const uint32_t return_alpha_expected[WC3D_ACCUM_WORDS] = {
		0x0040000a, 0x5b000002, 0x5a000000, 0x6d000001, 0x00000000,
		0x6d010001, 0x00000000, 0x6d020001, 0x00000000, 0x5a000001,
		0x5b000001, 0x00400008, 0x5b000002, 0x5a000000, 0x64000400,
		0x000a0680, 0x63008000, 0xff00ffff, 0x5a000001, 0x5b000001,
		0x00400009, 0x5b000002, 0x5a000000, 0x61000001, 0x80301000,
		0x63000018, 0x00050003, 0x000f0009, 0x5a000001, 0x5b000001,
		0x00400028, 0x5b000002, 0x5a000000, 0x61081001, 0x0c301010,
		0x00000000, 0x00000000, 0x63004680, 0x00000700, 0x00000000,
		0x00000011, 0x00330000, 0x64000200, 0x02000604, 0x66000001,
		0x3ffc0000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
		0x3ffc0000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
		0x3ffc0000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
		0x3ffc0000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
		0x54ff0303, 0x33f01008, 0x00000000, 0x04000500, 0x03ff0000,
		0x54c00303, 0x00400022, 0x61081001, 0x80201000, 0x7fffffff,
		0xffffffff, 0x63004680, 0x00010700, 0x0000ff00, 0x00000011,
		0x00330000, 0x64000200, 0x02000104, 0x66000001, 0x3f800000,
		0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x3f800000,
		0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x3f800000,
		0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x3f800000,
		0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x5a000001,
		0x5b000001, 0x0040000a, 0x5b000002, 0x5a000000, 0x6d000001,
		0x00021021, 0x6d010001, 0x00021021, 0x6d020001, 0x00000000,
		0x5a000001, 0x5b000001, 0x00400006, 0x5b000002, 0x5a000000,
		0x63008000, 0xffffffff, 0x5a000001, 0x5b000001,
	};
	static const uint32_t mult_expected[WC3D_ACCUM_WORDS] = {
		0x0040000a, 0x5b000002, 0x5a000000, 0x6d000001, 0x00000000,
		0x6d010001, 0x00000000, 0x6d020001, 0x00000000, 0x5a000001,
		0x5b000001, 0x00400008, 0x5b000002, 0x5a000000, 0x64000400,
		0x000a0680, 0x63008000, 0xffffffff, 0x5a000001, 0x5b000001,
		0x00400009, 0x5b000002, 0x5a000000, 0x61000001, 0x80301000,
		0x63000018, 0x00050003, 0x000f0009, 0x5a000001, 0x5b000001,
		0x00400028, 0x5b000002, 0x5a000000, 0x61081001, 0x0c301010,
		0x00000000, 0x00000000, 0x63004680, 0x00000700, 0x00000000,
		0x00000011, 0x00330000, 0x64000200, 0x82000618, 0x66000001,
		0xbf400000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
		0xbf400000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
		0xbf400000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
		0xbf400000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
		0x54ff0303, 0x33f01008, 0x00000000, 0x04000500, 0x03ff0000,
		0x54c00303, 0x00400022, 0x61081001, 0x80201000, 0x7fffffff,
		0xffffffff, 0x63004680, 0x00010700, 0x0000ff00, 0x00000011,
		0x00330000, 0x64000200, 0x82000104, 0x66000001, 0x3f800000,
		0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x3f800000,
		0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x3f800000,
		0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x3f800000,
		0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x5a000001,
		0x5b000001, 0x0040000a, 0x5b000002, 0x5a000000, 0x6d000001,
		0x00021021, 0x6d010001, 0x00021021, 0x6d020001, 0x00000000,
		0x5a000001, 0x5b000001, 0x00400006, 0x5b000002, 0x5a000000,
		0x63008000, 0xffffffff, 0x5a000001, 0x5b000001,
	};
	static const uint32_t add_expected[WC3D_ACCUM_WORDS] = {
		0x0040000a, 0x5b000002, 0x5a000000, 0x6d000001, 0x00000000,
		0x6d010001, 0x00000000, 0x6d020001, 0x00000000, 0x5a000001,
		0x5b000001, 0x00400008, 0x5b000002, 0x5a000000, 0x64000400,
		0x000a0680, 0x63008000, 0xffffffff, 0x5a000001, 0x5b000001,
		0x00400009, 0x5b000002, 0x5a000000, 0x61000001, 0x80301000,
		0x63000018, 0x00050003, 0x000f0009, 0x5a000001, 0x5b000001,
		0x00400028, 0x5b000002, 0x5a000000, 0x61081001, 0x0c301010,
		0x00000000, 0x00000000, 0x63004680, 0x00000700, 0x00000000,
		0x00000011, 0x00330000, 0x64000200, 0x82000618, 0x66000001,
		0x3f800000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
		0x3f800000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
		0x3f800000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
		0x3f800000, 0x42800000, 0x42800000, 0x42800000, 0x42800000,
		0x54ff0303, 0x33f01008, 0x00000000, 0x04000500, 0x03ff0000,
		0x54c00303, 0x00400022, 0x61081001, 0x80201000, 0x7fffffff,
		0xffffffff, 0x63004680, 0x00010700, 0x0000ff00, 0x00000011,
		0x00330000, 0x64000200, 0x82000104, 0x66000001, 0x3f800000,
		0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x3f800000,
		0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x3f800000,
		0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x3f800000,
		0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x5a000001,
		0x5b000001, 0x0040000a, 0x5b000002, 0x5a000000, 0x6d000001,
		0x00021021, 0x6d010001, 0x00021021, 0x6d020001, 0x00000000,
		0x5a000001, 0x5b000001, 0x00400006, 0x5b000002, 0x5a000000,
		0x63008000, 0xffffffff, 0x5a000001, 0x5b000001,
	};
	static const uint32_t pbuffer_return_expected[WC3D_ACCUM_WORDS] = {
		0x0040000a, 0x5b000002, 0x5a000000, 0x6d000001, 0x00000000,
		0x6d010001, 0x00000000, 0x6d020001, 0x00000000, 0x5a000001,
		0x5b000001, 0x00400008, 0x5b000002, 0x5a000000, 0x64000400,
		0x000a0680, 0x63008000, 0xff00ffff, 0x5a000001, 0x5b000001,
		0x00400009, 0x5b000002, 0x5a000000, 0x61000001, 0x80301000,
		0x63000018, 0x00050003, 0x000f0009, 0x5a000001, 0x5b000001,
		0x00400028, 0x5b000002, 0x5a000000, 0x61081001, 0x0c301010,
		0x00000000, 0x00000000, 0x63004680, 0x00000700, 0x00000000,
		0x00000011, 0x00330000, 0x64000200, 0x02002684, 0x66000001,
		0x40000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
		0x40000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
		0x40000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
		0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x437f0000,
		0x54ff0303, 0x33f01008, 0x00000000, 0x04000500, 0x03ff0000,
		0x54c00303, 0x00400022, 0x61081001, 0x80201000, 0x7fffffff,
		0xffffffff, 0x63004680, 0x00010700, 0x0000ff00, 0x00000011,
		0x00330000, 0x64000200, 0x02002184, 0x66000001, 0x3f800000,
		0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x3f800000,
		0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x3f800000,
		0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x3f800000,
		0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x5a000001,
		0x5b000001, 0x0040000a, 0x5b000002, 0x5a000000, 0x6d000001,
		0x00021021, 0x6d010001, 0x00021021, 0x6d020001, 0x00000000,
		0x5a000001, 0x5b000001, 0x00400006, 0x5b000002, 0x5a000000,
		0x63008000, 0xffffffff, 0x5a000001, 0x5b000001,
	};
	static const uint32_t pbuffer_mult_expected[WC3D_ACCUM_WORDS] = {
		0x0040000a, 0x5b000002, 0x5a000000, 0x6d000001, 0x00000000,
		0x6d010001, 0x00000000, 0x6d020001, 0x00000000, 0x5a000001,
		0x5b000001, 0x00400008, 0x5b000002, 0x5a000000, 0x64000400,
		0x000a0680, 0x63008000, 0xffffffff, 0x5a000001, 0x5b000001,
		0x00400009, 0x5b000002, 0x5a000000, 0x61000001, 0x80301000,
		0x63000018, 0x00050003, 0x000f0009, 0x5a000001, 0x5b000001,
		0x00400028, 0x5b000002, 0x5a000000, 0x61081001, 0x0c301010,
		0x00000000, 0x00000000, 0x63004680, 0x00000700, 0x00000000,
		0x00000011, 0x00330000, 0x64000200, 0x02002698, 0x66000001,
		0x3f000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
		0x3f000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
		0x3f000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
		0x3f000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
		0x54ff0303, 0x33f01008, 0x00000000, 0x04000500, 0x03ff0000,
		0x54c00303, 0x00400022, 0x61081001, 0x80201000, 0x7fffffff,
		0xffffffff, 0x63004680, 0x00010700, 0x0000ff00, 0x00000011,
		0x00330000, 0x64000200, 0x02002184, 0x66000001, 0x3f800000,
		0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x3f800000,
		0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x3f800000,
		0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x3f800000,
		0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x5a000001,
		0x5b000001, 0x0040000a, 0x5b000002, 0x5a000000, 0x6d000001,
		0x00021021, 0x6d010001, 0x00021021, 0x6d020001, 0x00000000,
		0x5a000001, 0x5b000001, 0x00400006, 0x5b000002, 0x5a000000,
		0x63008000, 0xffffffff, 0x5a000001, 0x5b000001,
	};

	struct wc3d_target display, display_alpha, pbuffer;
	struct emit_state state = { 0 };
	struct wc3d_writer writer = {
		.emit_word = emit_word,
		.opaque = &state,
		.capacity = ARRAY_SIZE(state.words),
	};
	int32_t bad_clear[4] = { 0, 0, 0, 32768 };
	int failures = 0;

	if (wc3d_plan_target(&display, 1280, 1024, 2048, 2,
			     0x08000000, 1) ||
	    wc3d_plan_target(&pbuffer, 1280, 1024, 2048, 2,
			     0x08000000, 0)) {
		fprintf(stderr, "FAIL: target planning\n");
		return 1;
	}
	display_alpha = display;
	display_alpha.alpha_buffer = 1;
	display_alpha.color_mode &= ~WC3D_FRAMEBUFFER_MODE_NO_ALPHA;
	display.alpha_buffer = 0;
	display.color_mode |= WC3D_FRAMEBUFFER_MODE_NO_ALPHA;
	pbuffer.alpha_buffer = 0;
	if (display.accum_pitch_base != 0x000a0680 ||
	    pbuffer.accum_pitch_base != 0x000a0680) {
		fprintf(stderr,
			"FAIL: RHEL3 pitch/tile base is %08x/%08x, expected 000a0680\n",
			display.accum_pitch_base, pbuffer.accum_pitch_base);
		failures++;
	} else {
		printf("PASS: RHEL3 pitch/tile accumulation base 000a0680\n");
	}
	if (display.window_extent != 0x03ff0000 ||
	    display.route != 0x54c00303 || display.num_cougars != 2 ||
	    display.color_mode != 0x82000104 ||
	    display_alpha.color_mode != 0x02000104 ||
	    pbuffer.color_mode != 0x02002184) {
		fprintf(stderr, "FAIL: target window/route/colour-mode words\n");
		failures++;
	}

	failures += check_restore_shadow();
	failures += run_case("accum clear (RHEL3 fill)", &display, WC3D_ACCUM_CLEAR, 0,
			     clear_value, 0, clear_expected,
			     ARRAY_SIZE(clear_expected));
	failures += run_case("sun accum load", &display, WC3D_ACCUM_LOAD,
			     0x3f008000, clear_zero, 0, load_expected,
			     ARRAY_SIZE(load_expected));
	failures += run_case("sun accum accumulate", &display,
			     WC3D_ACCUM_ACCUM, 0x3e810000, clear_zero, 0,
			     accum_expected, ARRAY_SIZE(accum_expected));
	failures += run_case("sun accum return (no alpha buffer)", &display,
			     WC3D_ACCUM_RETURN, 0x3ffc0000, clear_zero,
			     0xffffffff, return_expected,
			     ARRAY_SIZE(return_expected));
	failures += run_case("sun accum return (alpha buffer, masked)",
			     &display_alpha, WC3D_ACCUM_RETURN, 0x3ffc0000,
			     clear_zero, 0xff00ffff, return_alpha_expected,
			     ARRAY_SIZE(return_alpha_expected));
	failures += run_case("sun accum multiply", &display, WC3D_ACCUM_MULT,
			     0xbf400000, clear_zero, 0, mult_expected,
			     ARRAY_SIZE(mult_expected));
	failures += run_case("sun accum add", &display, WC3D_ACCUM_ADD,
			     0x42800000, clear_zero, 0, add_expected,
			     ARRAY_SIZE(add_expected));
	failures += run_case("pbuffer sun accum return", &pbuffer,
			     WC3D_ACCUM_RETURN, 0x40000000, clear_zero,
			     0xff00ffff, pbuffer_return_expected,
			     ARRAY_SIZE(pbuffer_return_expected));
	failures += run_case("pbuffer sun accum multiply", &pbuffer,
			     WC3D_ACCUM_MULT, 0x3f000000, clear_zero, 0,
			     pbuffer_mult_expected,
			     ARRAY_SIZE(pbuffer_mult_expected));

	memset(&state, 0, sizeof(state));
	writer.count = 0;
	writer.capacity = ARRAY_SIZE(state.words);
	if (wc3d_build_accum_submission(&writer, &display, 0,
					 WC3D_ACCUM_MULT, 0xbf400000,
					 clear_zero, 0, 3, 5, 7, 11)) {
		fprintf(stderr, "FAIL: submission wrapper\n");
		failures++;
	} else if (state.count != WC3D_DYNAMIC_PREAMBLE_DISPLAY_WORDS +
					   WC3D_ACCUM_WORDS ||
		   memcmp(state.words + WC3D_DYNAMIC_PREAMBLE_DISPLAY_WORDS,
			  mult_expected, sizeof(mult_expected)) != 0) {
		fprintf(stderr,
			"FAIL: submission is not preamble + exact stream\n");
		failures++;
	} else {
		printf("PASS: submission stops at the inline restore's close\n");
	}
	memset(&state, 0, sizeof(state));
	writer.count = 0;
	if (wc3d_build_accum_submission(&writer, &pbuffer, 1,
					 WC3D_ACCUM_MULT, 0x3f000000,
					 clear_zero, 0, 3, 5, 7, 11)) {
		fprintf(stderr, "FAIL: first-use submission wrapper\n");
		failures++;
	} else if (state.count != WC3D_FIRST_USE_WORDS + WC3D_ACCUM_WORDS ||
		   memcmp(state.words + WC3D_FIRST_USE_WORDS,
			  pbuffer_mult_expected,
			  sizeof(pbuffer_mult_expected)) != 0) {
		fprintf(stderr,
			"FAIL: first-use submission is not bootstrap + exact stream\n");
		failures++;
	} else {
		printf("PASS: first-use submission is bootstrap + exact stream\n");
	}

	memset(&state, 0, sizeof(state));
	writer.count = 0;
	check_words("capacity canary", &state, NULL, 0);
	writer.capacity = WC3D_ACCUM_WORDS - 1;
	if (!wc3d_build_accum(&writer, &display, WC3D_ACCUM_LOAD,
			      0x3f800000, clear_zero, 0, 3, 5, 7, 11)) {
		fprintf(stderr, "FAIL: undersized writer accepted\n");
		failures++;
	} else {
		printf("PASS: undersized writer rejected\n");
	}
	memset(&state, 0, sizeof(state));
	writer.count = 0;
	writer.capacity = ARRAY_SIZE(state.words);
	if (!wc3d_build_accum(&writer, &display, WC3D_ACCUM_LOAD,
			      0x3f800000, clear_zero, 0,
			      display.width - 2, 0, 3, 1)) {
		fprintf(stderr, "FAIL: out-of-bounds rectangle accepted\n");
		failures++;
	} else {
		printf("PASS: out-of-bounds rectangle rejected\n");
	}
	if (!wc3d_build_accum(&writer, &display, WC3D_ACCUM_ADD,
			      0x3f800000, clear_zero, 0,
			      0, display.height - 2, 1, 3)) {
		fprintf(stderr, "FAIL: out-of-bounds tall rectangle accepted\n");
		failures++;
	} else {
		printf("PASS: out-of-bounds tall rectangle rejected\n");
	}
	if (!wc3d_build_accum(&writer, &display, WC3D_ACCUM_MULT,
			      0x3f800000, clear_zero, 0x01000000,
			      0, 0, 1, 1)) {
		fprintf(stderr, "FAIL: MULT with a write mask accepted\n");
		failures++;
	} else {
		printf("PASS: MULT with a write mask rejected\n");
	}
	if (!wc3d_build_accum(&writer, &display, WC3D_ACCUM_RETURN,
			      0x3f800000, clear_zero, 0x01000000,
			      0, 0, 1, 1)) {
		fprintf(stderr, "FAIL: partial-byte RETURN mask accepted\n");
		failures++;
	} else {
		printf("PASS: partial-byte RETURN mask rejected\n");
	}
	if (!wc3d_build_accum(&writer, &display, WC3D_ACCUM_CLEAR, 0,
			      bad_clear, 0, 0, 0, 1, 1)) {
		fprintf(stderr, "FAIL: out-of-range clear value accepted\n");
		failures++;
	} else {
		printf("PASS: out-of-range clear value rejected\n");
	}
	if (!wc3d_build_accum(&writer, &display, WC3D_ACCUM_LOAD,
			      0x3f800000, clear_value, 0, 0, 0, 1, 1)) {
		fprintf(stderr, "FAIL: LOAD with clear values accepted\n");
		failures++;
	} else {
		printf("PASS: LOAD with clear values rejected\n");
	}

	printf("== A10 accumulation producer: %d failure(s) ==\n", failures);
	return failures ? 1 : 0;
}
