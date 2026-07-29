// SPDX-License-Identifier: MIT
/*
 * Oracle for the portable client emitter in wildcat_3d_client.h.
 *
 * The reference vector is not recomputed from the emitter: it is the literal
 * 101-word, 17-entry stream that passed on Blade hardware (visibility 0xf and a
 * correctly interpolated triangle in IMAGE0).  Any drift in the emitter, in the
 * viewport arithmetic or in the producer ordering therefore fails here rather
 * than on the Blade.
 */
#include <stdio.h>

#include "../wildcat_3d_client.h"

/* Hardware-proved stream, 1280x1024, three vertices, colour-first packed. */
static const uint32_t proved[] = {
	0x1d000010, 0x3f800000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x3f800000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x3f800000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x3f800000,
	0x10808006, 0x44200000, 0x4594000a, 0x44000000, 0x4590000a,
	0x4e800000, 0x4e800000,
	0x0040000b, 0x5b000002, 0x5a000000, 0x61000006, 0xfffffc00,
	0xfffffc00, 0x64000001, 0x03ff0000, 0x61000001, 0x80201000,
	0x5a000001, 0x5b000001,
	0x1c010001, 0x000000da,
	0x1c012801, 0x00000000,
	0x1c811003, 0x000000d0, 0x000000d1, 0x000000d1,
	0x1c014001, 0x00000048,
	0x1c01d801, 0x00000000,
	0x1c41c002, 0x00000000, 0x00000000,
	0x1c421002, 0x3f000000, 0x0000000c,
	0x1080b005, 0x20004302, 0x20004302, 0x20004302, 0x20004302,
	0x20004300,
	0x1c016801, 0x000000bc,
	0x1c40e002, 0x000000b4, 0x000000b4,
	0x1c40f002, 0x0000008f, 0x0000008f,
	0x1c01d001, 0x0000001a,
	0x1c413002, 0x000000c4, 0x000000c4,
	0x6201433a, 0x74003403,
	0x3f800000, 0x00000000, 0x00000000, 0x00000000, 0x3f4ccccd,
	0x00000000,
	0x00000000, 0x3f800000, 0x00000000, 0xbf4ccccd, 0xbf4ccccd,
	0x00000000,
	0x00000000, 0x00000000, 0x3f800000, 0x3f4ccccd, 0xbf4ccccd,
	0x00000000,
	0x61c00000,
	0x00400006, 0x5b000002, 0x5a000000, 0x63800000, 0x00000000,
	0x5a000001, 0x5b000001,
};

/* The same three vertices the hardware test drew: colour then clip position. */
static const float vertices[3 * WC3C_FLOATS_PER_VERTEX] = {
	1, 0, 0,   0.0f,  0.8f, 0,	/* red   apex         */
	0, 1, 0,  -0.8f, -0.8f, 0,	/* green bottom-left  */
	0, 0, 1,   0.8f, -0.8f, 0,	/* blue  bottom-right */
};

/* Hardware-proved GL_LESS/write depth state and dependent vertex modes. */
static const uint32_t proved_depth_less[] = {
	0x00400008, 0x5b000002, 0x5a000000, 0x53000000,
	0x54ff00ff, 0x63000080, 0x80010000, 0x61000001,
	0x82201000, 0x00400002, 0x5a000001, 0x5b000001,
	0x1080b005, 0x20004b02, 0x20004b02, 0x20004b02,
	0x20004b02, 0x20004b00,
};

static int failures;

static void check(int condition, const char *what)
{
	printf("  [%s] %s\n", condition ? "PASS" : "FAIL", what);
	if (!condition)
		failures++;
}

int main(void)
{
	uint32_t words[256];
	struct wc3c_entry entries[WC3C_MAX_ENTRIES];
	struct wc3c_stream stream = {
		.words = words,
		.capacity = sizeof(words) / sizeof(words[0]),
		.entries = entries,
		.entry_capacity = WC3C_MAX_ENTRIES,
	};
	const uint32_t proved_words = sizeof(proved) / sizeof(proved[0]);
	uint32_t i, cursor = 0;
	int ok;

	printf("== portable client emitter vs the hardware-proved stream ==\n");
	check(wc3c_build_draw(&stream, 1280, 1024, vertices, 3) == 0,
	      "build succeeds");
	check(stream.count == proved_words, "word count is 101");
	if (stream.count != proved_words)
		printf("    got %u words, expected %u\n", stream.count,
		       proved_words);
	check(stream.entry_count == 17, "entry count is 17");

	ok = stream.count == proved_words;
	for (i = 0; i < proved_words && i < stream.count; i++) {
		if (words[i] == proved[i])
			continue;
		ok = 0;
		printf("    word %u: emitter %08x, hardware %08x\n", i,
		       words[i], proved[i]);
		break;
	}
	check(ok, "every word matches the hardware-proved stream");

	/* The validator requires the entries to tile the stream exactly and to
	 * end at the flush trailer; check that here rather than on the Blade. */
	ok = 1;
	for (i = 0; i < stream.entry_count; i++) {
		if (entries[i].offset_words != cursor || !entries[i].words ||
		    entries[i].flags) {
			ok = 0;
			printf("    entry %u does not tile: offset %u words %u flags %u (cursor %u)\n",
			       i, entries[i].offset_words, entries[i].words,
			       entries[i].flags, cursor);
			break;
		}
		cursor += entries[i].words;
	}
	check(ok && cursor == stream.count, "entries tile the whole stream");
	check(stream.entry_count &&
	      entries[stream.entry_count - 1].type == WC3C_CMD_FLUSH_TRAILER,
	      "stream ends at the flush trailer");

	/* Bad primitive sizes must be refused, not silently truncated. */
	check(wc3c_build_draw(&stream, 1280, 1024, vertices, 2) != 0,
	      "reject a vertex count that is not a multiple of three");
	check(wc3c_build_draw(&stream, 1280, 1024, vertices, 0) != 0,
	      "reject an empty primitive");
	check(wc3c_build_draw(&stream, 0, 1024, vertices, 3) != 0,
	      "reject a zero-width surface");

	/*
	 * The state block is what a multi-primitive submission shares.  It must
	 * be the proved stream's own prefix, and WC3C_STATE_ENTRIES must be the
	 * count the Mesa backend budgets its primitive entries against.
	 */
	check(wc3c_emit_state_block(&stream, 1280, 1024) == 0,
	      "state block builds");
	check(stream.entry_count == WC3C_STATE_ENTRIES,
	      "state block is WC3C_STATE_ENTRIES entries");
	{
		const uint32_t state_words = stream.count;

		ok = 1;
		for (i = 0; i < state_words; i++) {
			if (words[i] == proved[i])
				continue;
			ok = 0;
			printf("    state word %u: emitter %08x, hardware %08x\n",
			       i, words[i], proved[i]);
			break;
		}
		check(ok, "state block is the proved stream's prefix");

		/* Two primitives after one state block: the shape the draw
		 * module produces when a batch exceeds one begin packet. */
		wc3c_emit_triangles(&stream, vertices, 3);
		wc3c_emit_triangles(&stream, vertices, 3);
		wc3c_emit_flush_trailer(&stream);
		check(!stream.failed &&
		      stream.entry_count == WC3C_STATE_ENTRIES + 3,
		      "two primitives share one state block");

		cursor = 0;
		ok = 1;
		for (i = 0; i < stream.entry_count; i++) {
			if (entries[i].offset_words != cursor ||
			    !entries[i].words || entries[i].flags) {
				ok = 0;
				break;
			}
			cursor += entries[i].words;
		}
		check(ok && cursor == stream.count,
		      "the multi-primitive stream is tiled by its entries");

		/* Both primitive packets must be byte-identical to the proved
		 * one, which starts right after the state block. */
		ok = stream.count == state_words + 2 * 21 + 7;
		for (i = 0; ok && i < 21; i++) {
			if (words[state_words + i] != proved[state_words + i] ||
			    words[state_words + 21 + i] !=
			    proved[state_words + i])
				ok = 0;
		}
		check(ok, "each primitive packet matches the proved packet");
	}

	/*
	 * Depth is appended after the baseline state block.  The enabled LESS
	 * case is a literal hardware-proved vector; the disabled/degenerate cases
	 * gate the exact RHEL3 state transitions that prevent stale depth output.
	 */
	check(wc3c_emit_state_block(&stream, 1280, 1024) == 0,
	      "depth-state base builds");
	{
		const uint32_t depth_start = stream.count;
		const uint32_t entry_start = stream.entry_count;

		wc3c_emit_depth_state(&stream, 1, 1, 1);
		check(!stream.failed &&
		      stream.count == depth_start +
				      sizeof(proved_depth_less) /
				      sizeof(proved_depth_less[0]) &&
		      stream.entry_count == entry_start + 2,
		      "GL_LESS/write depth state has 18 words and two entries");
		ok = 1;
		for (i = 0; i < sizeof(proved_depth_less) /
				    sizeof(proved_depth_less[0]); i++) {
			if (words[depth_start + i] == proved_depth_less[i])
				continue;
			ok = 0;
			printf("    depth word %u: emitter %08x, hardware %08x\n",
			       i, words[depth_start + i],
			       proved_depth_less[i]);
			break;
		}
		check(ok, "GL_LESS/write matches the hardware-proved depth state");
	}

	check(wc3c_emit_state_block(&stream, 1280, 1024) == 0,
	      "disabled-depth base builds");
	wc3c_emit_depth_state(&stream, 7, 1, 0);
	check(!stream.failed && words[stream.count - 12] == 0x80000000 &&
	      words[stream.count - 10] == 0x80201000 &&
	      words[stream.count - 5] == 0x20004302,
	      "disabled depth restores geometry and default vertex modes");

	check(wc3c_emit_state_block(&stream, 1280, 1024) == 0,
	      "degenerate-depth base builds");
	wc3c_emit_depth_state(&stream, 0, 1, 1);
	check(!stream.failed && words[stream.count - 10] == 0x82201000 &&
	      words[stream.count - 5] == 0x20004302,
	      "GL_NEVER keeps depth geometry but needs no depth output");
	wc3c_emit_depth_state(&stream, 7, 0, 1);
	check(!stream.failed && words[stream.count - 12] == 0x00070000 &&
	      words[stream.count - 5] == 0x20004302,
	      "read-only GL_ALWAYS needs no depth output");

	check(wc3c_emit_state_block(&stream, 1280, 1024) == 0,
	      "invalid-depth base builds");
	wc3c_emit_depth_state(&stream, 8, 1, 1);
	check(stream.failed, "reject an out-of-range depth function");

	printf("== %s: %d failure(s) ==\n", failures ? "FAIL" : "PASS",
	       failures);
	return failures ? 1 : 0;
}
