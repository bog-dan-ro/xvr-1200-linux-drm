// SPDX-License-Identifier: MIT
/* Independent literal oracle for the RHEL3 multisample clear/state/cleanup
 * builders. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../wildcat_3d_bootstrap.h"

#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

struct emit_state {
	uint32_t words[128];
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
	printf("PASS: %s exact %zu-word RHEL3 image\n", name, count);
	return 0;
}

static void store_le32(uint8_t *dst, uint32_t value)
{
	dst[0] = value;
	dst[1] = value >> 8;
	dst[2] = value >> 16;
	dst[3] = value >> 24;
}

static int check_execute_transition(uint32_t function_id)
{
	uint8_t segment0[0xc00] = { 0 };
	uint32_t function_ids[WC3D_EXEC_FUNCTION_COUNT];
	uint32_t expected[WC3D_EXEC_ADDRESS_WORDS];
	struct emit_state state = { 0 };
	struct wc3d_writer writer = {
		.emit_word = emit_word,
		.opaque = &state,
		.capacity = ARRAY_SIZE(state.words),
	};
	char name[40];
	uint32_t half, slot, word, index = 0;

	for (half = 0; half < 2; half++) {
		uint32_t source = function_id * WC3D_EXEC_INSN_WORDS *
			sizeof(uint32_t) +
			half * WC3D_EXEC_SECOND_HALF_BYTES;

		for (word = 0; word < WC3D_EXEC_INSN_WORDS; word++)
			store_le32(segment0 + source + word * sizeof(uint32_t),
				   0x60000000u | (function_id << 16) |
				   (half << 8) | word);
	}
	for (slot = 0; slot < ARRAY_SIZE(function_ids); slot++)
		function_ids[slot] = function_id;

	if (wc3d_build_execute_address_table(&writer, segment0,
					      sizeof(segment0), function_ids)) {
		fprintf(stderr, "FAIL: execute table 0x%02x builder\n",
			function_id);
		return 1;
	}

	expected[index++] = 0x13c00001;
	expected[index++] = 0x00000000;
	for (slot = 0; slot < WC3D_EXEC_FUNCTION_COUNT; slot++) {
		expected[index++] = 0xa0000001u | ((0x28u + slot) << 12);
		for (word = 0; word < WC3D_EXEC_INSN_WORDS; word++)
			expected[index++] = 0x60000000u |
				(function_id << 16) | word;
		expected[index++] = 0xa0000001u | ((0x68u + slot) << 12);
		for (word = 0; word < WC3D_EXEC_INSN_WORDS; word++)
			expected[index++] = 0x60000000u |
				(function_id << 16) | 0x100u | word;
	}
	if (index != ARRAY_SIZE(expected)) {
		fprintf(stderr, "FAIL: execute table expected count %u\n",
			index);
		return 1;
	}
	snprintf(name, sizeof(name), "execute table function 0x%02x",
		 function_id);
	return check_words(name, &state, expected, ARRAY_SIZE(expected));
}

int main(void)
{
	static const uint32_t clear_expected[WC3D_MSAA_CLEAR_WORDS] = {
		0x0040001d, 0x5b000002, 0x5a000000, 0x54ff03ff,
		0x5c0000ff, 0x61081001, 0x00000000, 0xffffff00,
		0xff000000, 0x6301c280, 0x80000000, 0x00000000,
		0x00330000, 0xffffffff, 0x800021ef, 0x64000303,
		0x00000000, 0x00000000, 0x00030000, 0x02000004,
		0x54ff0303, 0x13800000, 0x00000200, 0x00200200,
		0x54ff03ff, 0x11000001, 0x00000200, 0x00200200,
		0x5a000001, 0x5b000001,
	};
	static const uint32_t state_expected[WC3D_MSAA_STATE_WORDS] = {
		0x00400027, 0x5b000002, 0x5a000000, 0x53000000,
		0x54ff00ff, 0x63010000, 0x800021ef, 0x6c000000,
		0, 0, 0, 0, 0, 0, 0, 0,
		0, 0, 0, 0, 0, 0, 0, 0,
		0, 0, 0, 0, 0, 0, 0, 0,
		0, 0, 0, 0, 0, 0, 0, 0,
		0x00400002, 0x5a000001, 0x5b000001,
	};
	static const uint32_t cleanup_expected[WC3D_MSAA_CLEANUP_WORDS] = {
		0x00400002, 0x5b000002, 0x5a000000,
		0x0040000f, 0x54ff00ff, 0x5c0000ff, 0x61000001,
		0x00000000, 0x6301c280, 0x80000000, 0x0000ff00,
		0x00330000, 0xffffffff, 0x8000004d, 0x64000303,
		0x00000000, 0x00000000, 0x00030000, 0x02000208,
		0x00400008, 0x54ff0303, 0x13800000, 0x00000000,
		0x00200400, 0x54ff03ff, 0x11000001, 0x00000000,
		0x00200400, 0x00400002, 0x63010000, 0x00000000,
		0x00400002, 0x5a000001, 0x5b000001,
	};
	struct wc3d_target target;
	struct wc3d_target target1280;
	struct wc3d_msaa_layout layout;
	struct emit_state state = { 0 };
	struct wc3d_writer writer = {
		.emit_word = emit_word,
		.opaque = &state,
		.capacity = ARRAY_SIZE(state.words),
	};
	int failures = 0;

	if (wc3d_plan_target(&target, 1024, 768, 1024, 2,
			     0x08000000, 1)) {
		fprintf(stderr, "FAIL: display target planning\n");
		return 1;
	}
	if (wc3d_plan_msaa_store(&layout, 1024, 768, 2, 4,
				 0x08000000, target.global_byte_offset) ||
	    layout.pitch != 43 || layout.tile_rows != 24 ||
	    layout.blocks_per_cougar != 2064 ||
	    layout.bytes_per_cougar != 0x02040000 ||
	    layout.total_bytes != 0x04080000 ||
	    layout.per_cougar_byte_offset != 0x01fc0000 ||
	    layout.global_byte_offset != 0x03f80000 ||
	    layout.base_tile != 0x7f0 || layout.base_word != 0x802b07f0) {
		fprintf(stderr, "FAIL: full-frame 1024x768 4x layout\n");
		return 1;
	}
	printf("PASS: full-frame 1024x768 4x high-tail layout\n");
	if (wc3d_plan_msaa_feature_store(&layout, 2, 0x08000000) ||
	    layout.global_byte_offset != 0x03f80000 ||
	    layout.base_word != 0x802b07f0 ||
	    layout.total_bytes != 0x04080000) {
		fprintf(stderr, "FAIL: mode-independent MSAA feature layout\n");
		return 1;
	}
	printf("PASS: mode-independent feature advertises the exact bounded layout\n");
	if (!wc3d_plan_msaa_feature_store(&layout, 2, 0x04000000)) {
		fprintf(stderr, "FAIL: undersized BAR0 advertised MSAA4\n");
		return 1;
	}
	printf("PASS: mode-independent feature fails closed on undersized BAR0\n");
	if (wc3d_plan_msaa_feature_store_at(&layout, 640, 480, 8, 2,
					0x08000000) ||
	    layout.global_byte_offset != 0x04d60000 ||
	    layout.total_bytes != 0x032a0000 ||
	    layout.samples != 8) {
		fprintf(stderr, "FAIL: bounded 640x480 8x layout\n");
		return 1;
	}
	printf("PASS: 640x480 8x layout fits above the target reservation\n");
	if (wc3d_plan_msaa_feature_store_at(&layout, 640, 480, 16, 2,
					0x08000000) ||
	    layout.global_byte_offset != 0x01ac0000 ||
	    layout.total_bytes != 0x06540000 ||
	    layout.samples != 16) {
		fprintf(stderr, "FAIL: bounded 640x480 16x layout\n");
		return 1;
	}
	printf("PASS: 640x480 16x layout fits above the target reservation\n");
	if (!wc3d_plan_msaa_feature_store_at(&layout, 1024, 768, 8, 2,
					 0x08000000)) {
		fprintf(stderr, "FAIL: impossible 1024x768 8x layout accepted\n");
		return 1;
	}
	printf("PASS: 1024x768 8x fails closed on 128-MiB BAR0\n");

	if (wc3d_plan_target(&target1280, 1280, 1024, 2048, 2,
			     0x08000000, 0)) {
		fprintf(stderr, "FAIL: 1280x1024 reservation planning\n");
		return 1;
	}
	if (!wc3d_plan_msaa_store(&layout, 1280, 1024, 2, 4,
				  0x08000000,
				  target1280.global_byte_offset)) {
		fprintf(stderr, "FAIL: overlapping 1280x1024 4x layout accepted\n");
		return 1;
	}
	printf("PASS: 1280x1024 4x layout fails closed on 128-MiB BAR0\n");

	if (wc3d_build_msaa_clear(&writer, &target, 0x54ff03ff,
				   0x54ff0303,
				   WC3D_CLEAR_COLOR | WC3D_CLEAR_DEPTH,
				   0xff000000, 0xffffff00, 0xffffffff, 0,
				   0x800021ef,
				   512, 0, 512, 32)) {
		fprintf(stderr, "FAIL: MS clear builder\n");
		return 1;
	}
	failures += check_words("CGClearMS", &state, clear_expected,
				ARRAY_SIZE(clear_expected));

	memset(&state, 0, sizeof(state));
	writer.count = 0;
	if (wc3d_build_msaa_state(&writer, 0x54ff00ff,
				     0x800021ef, NULL)) {
		fprintf(stderr, "FAIL: MS state builder\n");
		return 1;
	}
	failures += check_words("MSCTRL+dither", &state, state_expected,
				ARRAY_SIZE(state_expected));

	memset(&state, 0, sizeof(state));
	writer.count = 0;
	if (wc3d_build_msaa_cleanup(&writer, &target, 0x54ff03ff,
				     0x54ff0303, 0x8000004d,
				     0x02000208, 0, 0, 1024, 32)) {
		fprintf(stderr, "FAIL: MS cleanup builder\n");
		return 1;
	}
	failures += check_words("WCCleanupMsMemory complete chain", &state,
				cleanup_expected, ARRAY_SIZE(cleanup_expected));
	failures += check_execute_transition(0x1a);
	failures += check_execute_transition(0x10);

	return failures != 0;
}
