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
#include <string.h>

#include "../wildcat_3d_client.h"

/* Hardware-proved stream, 1280x1024, three vertices, colour-first packed. */
static const uint32_t proved[] = {
	0x1d000010, 0x3f800000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x3f800000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x3f800000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x3f800000,
	0x10808006, 0x44200000, 0x4594000a, 0x44000000, 0x4590000a,
	0x4effffff, 0x4effffff,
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

/*
 * AVP's main translucent state: GL_LEQUAL/write depth, GL_GREATER alpha test
 * at reference zero, and GL_SRC_ALPHA/GL_ONE additive blending.
 */
static const uint32_t proved_fragment_avp[] = {
	0x0040000a, 0x5b000002, 0x5a000000, 0x53000000,
	0x54ff00ff, 0x63000080, 0x80030400, 0x63000400,
	0x00001166, 0x61000001, 0x8ea01000, 0x00400002,
	0x5a000001, 0x5b000001,
	0x1080b005, 0x2000cb02, 0x2000cb02, 0x2000cb02,
	0x2000cb02, 0x2000cb00,
};

static const float rgba_vertices[3 * WC3C_RGBA_FLOATS_PER_VERTEX] = {
	1, 0, 0, 0.25f,   0.0f,  0.8f, 0,
	0, 1, 0, 0.50f,  -0.8f, -0.8f, 0,
	0, 0, 1, 0.75f,   0.8f, -0.8f, 0,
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
	{
		uint32_t words, iva;

		check(wc3c_vertex_layout_packed4(0, &words, &iva) &&
		      words == 5 && iva == 0x70007600u,
		      "XYZW packed colour layout is the vendor's five words");
		check(wc3c_vertex_layout_packed4(2, &words, &iva) &&
		      words == 7 && iva == 0x70017600u,
		      "XYZW ST packed colour layout is the vendor's seven words");
		check(!wc3c_vertex_layout_packed4(4, &words, &iva),
		      "XYZW refuses a two-unit packed layout");
	}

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

	/* GL_FLAT is a Tomcat clip-output function selection.  These are the
	 * exact __TC3ClipOutputFunctionsTable entries for the bounded untextured
	 * and texture-unit-0 states; later emitters must preserve the selection. */
	{
		struct wc3c_primitive_raster_state raster = {
			.primitive = WC3C_PRIMITIVE_TRIANGLES,
			.flatshade = 1,
		};
		const struct wc3c_texture_state tex = {
			.width = 1,
			.height = 1,
			.enabled = 1,
		};
		struct wc3c_polygon_offset_state po = {
			.fill_enabled = 1,
			.factor = 1.0f,
			.units = 1.0f,
		};
		uint32_t start, clip = 0;

		check(wc3c_emit_state_block_hw_primitive(
			&stream, 1280, 1024, NULL, NULL, &raster) == 0,
		      "flat-shaded state block builds");
		for (i = 0; i + 2 < stream.count; i++)
			if (words[i] == 0x1c40f002)
				clip = i;
		check(clip && words[clip + 1] == 0x92 &&
		      words[clip + 2] == 0x92,
		      "untextured GL_FLAT selects clip output 0x92");

		start = stream.count;
		wc3c_emit_texture_state_raster(&stream, &tex, NULL, &raster);
		clip = 0;
		for (i = start; i + 2 < stream.count; i++)
			if (words[i] == 0x1c40f002)
				clip = i;
		check(!stream.failed && clip && words[clip + 1] == 0x93 &&
		      words[clip + 2] == 0x93,
		      "textured GL_FLAT selects clip output 0x93");

		start = stream.count;
		wc3c_emit_polygon_offset_state_raster(
			&stream, &po, 1, &raster);
		clip = 0;
		for (i = start; i + 2 < stream.count; i++)
			if (words[i] == 0x1c40f002)
				clip = i;
		check(!stream.failed && clip && words[clip + 1] == 0x93 &&
		      words[clip + 2] == 0x93,
		      "polygon offset preserves the textured flat selector");
	}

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

	/* Mesa reserves the future payload in its host-order stream and packs
	 * directly into it.  Exercise that exact source-equals-destination path. */
	check(wc3c_emit_state_block(&stream, 1280, 1024) == 0,
	      "in-place primitive state block builds");
	{
		const uint32_t state_words = stream.count;
		uint32_t *payload = &words[state_words + 2];

		memcpy(payload, vertices, sizeof(vertices));
		wc3c_emit_triangles(&stream,
				    (const float *)(const void *)payload, 3);
		ok = !stream.failed && stream.count == state_words + 21;
		for (i = 0; ok && i < 21; i++) {
			if (words[state_words + i] != proved[state_words + i])
				ok = 0;
		}
		check(ok, "in-place primitive packet matches the proved packet");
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

	/*
	 * Blend and alpha test must be emitted together with depth: all three
	 * share the vendor's alpha/depth and geometry-mode registers.
	 */
	check(wc3c_emit_state_block(&stream, 1280, 1024) == 0,
	      "fragment-state base builds");
	{
		const struct wc3c_fragment_state fragment = {
			.depth_func = 3,	/* GL_LEQUAL */
			.alpha_func = 4,	/* GL_GREATER */
			.blend_func = WC3C_BLEND_ADD,
			.src_rgb = WC3C_BLEND_SRC_ALPHA,
			.dst_rgb = WC3C_BLEND_ONE,
			.src_alpha = WC3C_BLEND_SRC_ALPHA,
			.dst_alpha = WC3C_BLEND_ONE,
			.depth_write = 1,
			.depth_test = 1,
			.alpha_test = 1,
			.blend = 1,
		};
		const uint32_t fragment_start = stream.count;
		const uint32_t entry_start = stream.entry_count;

		wc3c_emit_fragment_state(&stream, &fragment);
		check(!stream.failed &&
		      stream.count == fragment_start +
				      sizeof(proved_fragment_avp) /
				      sizeof(proved_fragment_avp[0]) &&
		      stream.entry_count ==
			      entry_start + WC3C_FRAGMENT_STATE_ENTRIES_BASE,
		      "AVP fragment state has 20 words and two entries");
		ok = 1;
		for (i = 0; i < sizeof(proved_fragment_avp) /
				    sizeof(proved_fragment_avp[0]); i++) {
			if (words[fragment_start + i] == proved_fragment_avp[i])
				continue;
			ok = 0;
			printf("    fragment word %u: emitter %08x, vendor %08x\n",
			       i, words[fragment_start + i],
			       proved_fragment_avp[i]);
			break;
		}
		check(ok, "AVP fragment state matches the vendor producer");
		check(wc3c_fragment_needs_alpha(&fragment),
		      "AVP blend state selects alpha-producing vertices");

		wc3c_emit_triangles_rgba(&stream, rgba_vertices, 3);
		check(!stream.failed &&
		      words[fragment_start +
			    sizeof(proved_fragment_avp) /
			    sizeof(proved_fragment_avp[0]) + 1] == 0x74004403,
		      "RGBA triangle uses the proved 0x74004403 begin word");
		check(stream.entries[entry_start + 2].words ==
		      3 + 3 * WC3C_RGBA_FLOATS_PER_VERTEX,
		      "RGBA triangle carries seven floats per vertex");
	}

	{
		struct wc3c_fragment_state fragment = {
			.depth_func = 7,
			.alpha_func = 4,
			.blend_func = WC3C_BLEND_ADD,
			.alpha_test = 1,
		};
		uint32_t start;

		check(wc3c_emit_state_block(&stream, 1280, 1024) == 0,
		      "alpha-only base builds");
		start = stream.count;
		wc3c_emit_fragment_state(&stream, &fragment);
		check(!stream.failed && words[start + 6] == 0x00000400 &&
		      words[start + 8] == 0x80a01000 &&
		      words[start + 13] == 0x2000c302,
		      "GL_GREATER alpha test enables alpha geometry and RGBA modes");

		fragment.alpha_func = 0;	/* GL_NEVER */
		check(wc3c_emit_state_block(&stream, 1280, 1024) == 0,
		      "alpha-never base builds");
		start = stream.count;
		wc3c_emit_fragment_state(&stream, &fragment);
		check(!stream.failed && words[start + 6] == 0 &&
		      words[start + 8] == 0x80a01000 &&
		      words[start + 13] == 0x20004302 &&
		      !wc3c_fragment_needs_alpha(&fragment),
		      "GL_NEVER tests but does not request alpha vertex output");

		fragment.alpha_func = 7;	/* GL_ALWAYS */
		check(wc3c_emit_state_block(&stream, 1280, 1024) == 0,
		      "alpha-always base builds");
		start = stream.count;
		wc3c_emit_fragment_state(&stream, &fragment);
		check(!stream.failed && words[start + 6] == 0 &&
		      words[start + 8] == 0x80201000 &&
		      words[start + 13] == 0x20004302,
		      "GL_ALWAYS alpha test is optimized completely away");
	}

	{
		struct wc3c_fragment_state fragment = {
			.depth_func = 7,
			.alpha_func = 7,
			.blend_func = WC3C_BLEND_SUBTRACT,
			.src_rgb = WC3C_BLEND_INV_DST_COLOR,
			.dst_rgb = WC3C_BLEND_ZERO,
			.src_alpha = WC3C_BLEND_SRC_ALPHA,
			.dst_alpha = WC3C_BLEND_INV_SRC_ALPHA,
			.blend = 1,
		};
		uint32_t start;

		check(wc3c_emit_state_block(&stream, 1280, 1024) == 0,
		      "separate-factor base builds");
		start = stream.count;
		wc3c_emit_fragment_state(&stream, &fragment);
		check(!stream.failed && words[start + 8] == 0x10107065 &&
		      words[start + 10] == 0x8c201000,
		      "SUBTRACT packs independent RGB/alpha selectors exactly");

		fragment.blend_func = WC3C_BLEND_MIN;
		wc3c_emit_fragment_state(&stream, &fragment);
		check(!stream.failed && words[stream.count - 12] == 0x30301111,
		      "MIN uses the vendor's fixed blend-control word");
	}

	{
		static const struct {
			uint32_t src;
			uint32_t dst;
			uint32_t control;
		} avp_blends[] = {
			{ WC3C_BLEND_INV_SRC_ALPHA, WC3C_BLEND_SRC_ALPHA,
			  0x00006677 },
			{ WC3C_BLEND_ONE, WC3C_BLEND_ZERO, 0x00000011 },
			{ WC3C_BLEND_SRC_ALPHA, WC3C_BLEND_INV_SRC_ALPHA,
			  0x00007766 },
			{ WC3C_BLEND_ZERO, WC3C_BLEND_SRC_COLOR, 0x00002200 },
			{ WC3C_BLEND_ZERO, WC3C_BLEND_INV_SRC_COLOR,
			  0x00003300 },
			{ WC3C_BLEND_SRC_ALPHA, WC3C_BLEND_ONE, 0x00001166 },
			{ WC3C_BLEND_INV_DST_COLOR, WC3C_BLEND_ZERO,
			  0x00000055 },
			{ WC3C_BLEND_ZERO, WC3C_BLEND_ONE, 0x00001100 },
		};
		struct wc3c_fragment_state fragment = {
			.depth_func = 7,
			.alpha_func = 7,
			.blend_func = WC3C_BLEND_ADD,
			.blend = 1,
		};

		ok = 1;
		for (i = 0; i < sizeof(avp_blends) / sizeof(avp_blends[0]); i++) {
			uint32_t start;

			if (wc3c_emit_state_block(&stream, 1280, 1024)) {
				ok = 0;
				break;
			}
			fragment.src_rgb = avp_blends[i].src;
			fragment.dst_rgb = avp_blends[i].dst;
			fragment.src_alpha = avp_blends[i].src;
			fragment.dst_alpha = avp_blends[i].dst;
			start = stream.count;
			wc3c_emit_fragment_state(&stream, &fragment);
			if (stream.failed ||
			    words[start + 8] != avp_blends[i].control) {
				ok = 0;
				printf("    AVP blend %u: emitter %08x, expected %08x\n",
				       i, words[start + 8],
				       avp_blends[i].control);
				break;
			}
		}
		check(ok, "all eight AVP glBlendFunc pairs pack exactly");
	}

	/*
	 * ABI 1.29 constant colour/alpha.  The four selectors are exposed and
	 * bring the blend colour register with them; anything above them is not.
	 */
	{
		static const float half_grey[4] = { 0.25f, 0.0f, 1.0f, 0.75f };
		struct wc3c_fragment_state fragment = {
			.depth_func = 7,
			.alpha_func = 7,
			.blend_func = WC3C_BLEND_ADD,
			.src_rgb = WC3C_BLEND_ONE,
			.dst_rgb = WC3C_BLEND_CONSTANT_COLOR,
			.src_alpha = WC3C_BLEND_ONE,
			.dst_alpha = WC3C_BLEND_INV_CONSTANT_ALPHA,
			.blend = 1,
		};
		uint32_t start;

		/* gl-1.0-blend-func's own blend colour: 0.25, 0, 1, 0.75 */
		check(wc3c_pack_blend_color(half_grey) == 0xbfff0040,
		      "the blend colour packs red-low with UNORM8 rounding");

		fragment.blend_color = wc3c_pack_blend_color(half_grey);
		check(wc3c_emit_state_block(&stream, 1280, 1024) == 0,
		      "constant-blend base builds");
		start = stream.count;
		wc3c_emit_fragment_state(&stream, &fragment);
		check(!stream.failed, "a constant blend factor is accepted");
		check(words[start] == 0x0040000c,
		      "the payload count grows by the blend colour pair");
		check(words[start + 7] == 0x63000400 &&
		      words[start + 8] == 0x0000da11,
		      "the control word carries selectors 10 and 13");
		check(words[start + 9] == 0x63000800 &&
		      words[start + 10] == 0xbfff0040,
		      "the blend colour follows the control word");

		check(wc3c_emit_state_block(&stream, 1280, 1024) == 0,
		      "unexposed-blend base builds");
		fragment.dst_rgb = 15;	/* SRC1 needs dual-source colour */
		fragment.dst_alpha = WC3C_BLEND_ZERO;
		wc3c_emit_fragment_state(&stream, &fragment);
		check(stream.failed, "reject a still-unexposed blend factor");
	}

	{
		struct wc3c_fragment_state invalid = {
			.depth_func = 7,
			.alpha_func = 7,
			.blend_func = WC3C_BLEND_ADD,
			.src_rgb = WC3C_BLEND_ONE,
			.dst_rgb = WC3C_BLEND_ZERO,
			.src_alpha = WC3C_BLEND_ONE,
			.dst_alpha = WC3C_BLEND_ZERO,
			.blend = 1,
		};

		check(wc3c_emit_state_block(&stream, 1280, 1024) == 0,
		      "invalid-alpha base builds");
		invalid.blend = 0;
		invalid.src_rgb = WC3C_BLEND_ONE;
		invalid.alpha_ref = 256;
		wc3c_emit_fragment_state(&stream, &invalid);
		check(stream.failed, "reject an out-of-range alpha reference");
	}

	/* ABI 1.20 destination-alpha extension: exact mask/mode producer order. */
	{
		struct wc3c_fragment_state fragment = {
			.depth_func = 7,
			.alpha_func = 7,
			.blend_func = WC3C_BLEND_ADD,
			.src_rgb = WC3C_BLEND_ONE,
			.dst_rgb = WC3C_BLEND_ZERO,
			.src_alpha = WC3C_BLEND_ONE,
			.dst_alpha = WC3C_BLEND_ZERO,
			.color_write_mask = 0xffff00ff,
			.destination_alpha = 1,
			.alpha_buffer = 1,
		};
		uint32_t start;

		check(wc3c_emit_state_block(&stream, 1280, 1024) == 0,
		      "destination-alpha base builds");
		start = stream.count;
		wc3c_emit_fragment_state(&stream, &fragment);
		check(!stream.failed && stream.count == start + 22 &&
		      words[start] == 0x0040000c &&
		      words[start + 7] == 0x63008000 &&
		      words[start + 8] == 0xffff00ff &&
		      words[start + 9] == 0x64000200 &&
		      words[start + 10] == 0 &&
		      words[start + 11] == 0x61000001,
		      "RGBA mask and abstract alpha mode precede geometry mode");
		check(words[start + 21] == 0x2000c300 &&
		      wc3c_fragment_needs_alpha(&fragment),
		      "plain enabled alpha writes select RGBA vertex output");

		fragment.alpha_buffer = 0;
		fragment.color_write_mask = 0xff00ff00;
		check(wc3c_emit_state_block(&stream, 1280, 1024) == 0,
		      "destination X8 base builds");
		start = stream.count;
		wc3c_emit_fragment_state(&stream, &fragment);
		check(!stream.failed && words[start + 10] == 0x80000000 &&
		      words[start + 21] == 0x20004300 &&
		      !wc3c_fragment_needs_alpha(&fragment),
		      "X8 mode forces top mask on without requesting source alpha");

		fragment.alpha_buffer = 1;
		fragment.color_write_mask = 0xff00feff;
		check(wc3c_emit_state_block(&stream, 1280, 1024) == 0,
		      "invalid RGBA byte-mask base builds");
		wc3c_emit_fragment_state(&stream, &fragment);
		check(stream.failed, "reject a non-binary framebuffer mask byte");

		fragment.alpha_buffer = 0;
		fragment.color_write_mask = 0x00ffffff;
		check(wc3c_emit_state_block(&stream, 1280, 1024) == 0,
		      "invalid X8 top-mask base builds");
		wc3c_emit_fragment_state(&stream, &fragment);
		check(stream.failed, "reject an X8 frame whose top write byte is off");

		fragment.alpha_buffer = 1;
		fragment.color_write_mask = 0xffffffff;
		fragment.blend = 1;
		fragment.scissor = 1;
		fragment.scissor_min = 0x00020001;
		fragment.scissor_max = 0x00040003;
		check(wc3c_emit_state_block(&stream, 1280, 1024) == 0,
		      "destination-alpha blend/scissor base builds");
		start = stream.count;
		wc3c_emit_fragment_state(&stream, &fragment);
		check(!stream.failed && words[start] == 0x00400011 &&
		      words[start + 5] == 0x63000018 &&
		      words[start + 8] == 0x63000080 &&
		      words[start + 10] == 0x63000400 &&
		      words[start + 12] == 0x63008000 &&
		      words[start + 14] == 0x64000200 &&
		      words[start + 16] == 0x61000001,
		      "enhanced scissor, alpha/depth, blend, mask, mode and geometry order");
	}

	/*
	 * Texture sampling.  Every constant below is cited word-by-word in
	 * docs/11-textures.md section 11.6
	 * sections 5a-5i, 8 and 9.
	 */
	{
		static const uint32_t bind[] = {
			0x0040001b, 0x5b000002, 0x5a000000, 0x53000000,
			0x54ff00ff,
			0x6d00000f, 0x80021000, 0x00000021, 0x00000021,
			0x00000000,
			0x6d01000f, 0x00000000, 0x00000000, 0x00000000,
			0x00000000,
			0x5c000003, 0x62380007, 0x20001000,
			/* configuration: log2(64) | log2(64)<<4 -- the only
			 * place the sampler learns the extents. */
			0x00000066, 0x7c008400, 0x00000000, 0x00000000,
			0x00000000, 0x62000008, 0x00000000, 0x5c0000ff,
			0x61000001, 0x80221000, 0x00400002, 0x5a000001,
			0x5b000001,
		};
		const struct wc3c_texture_state tex = {
			.width = 64, .height = 64, .address = 0, .enabled = 1,
		};
		float st[3 * WC3C_ST_FLOATS_PER_VERTEX];
		uint32_t start, i;
		int ok = 1;

		for (i = 0; i < 3 * WC3C_ST_FLOATS_PER_VERTEX; i++)
			st[i] = (float)i;

		check(wc3c_build_draw_textured(&stream, 1280, 1024, &tex, NULL,
					       st, 3) == 0,
		      "textured draw builds");
		check(stream.entry_count == WC3C_STATE_ENTRIES +
		      WC3C_TEXTURE_STATE_ENTRIES + 2,
		      "textured draw uses the expected entry count");

		start = stream.entries[WC3C_STATE_ENTRIES].offset_words;
		check(stream.entries[WC3C_STATE_ENTRIES].type ==
		      WC3C_CMD_STATE_TEXTURE &&
		      stream.entries[WC3C_STATE_ENTRIES].words ==
		      sizeof(bind) / sizeof(bind[0]),
		      "the bind block is one 31-word STATE_TEXTURE entry");
		for (i = 0; i < sizeof(bind) / sizeof(bind[0]); i++) {
			if (words[start + i] != bind[i]) {
				printf("  texture bind word %u: %08x != %08x\n",
				       i, words[start + i], bind[i]);
				ok = 0;
			}
		}
		check(ok, "the bind block matches the vendor use-frame words");

		/* The eight geometry-side registers, in producer order. */
		start = stream.entries[WC3C_STATE_ENTRIES + 1].offset_words;
		check(words[start] == 0x1c453002 && words[start + 1] == 0x30 &&
		      words[start + 2] == 8, "wrap control is 0x30 plus its 8");
		check(words[start + 3] == 0x1c019801 && words[start + 4] == 0xa0,
		      "texcoord function is 0xa0");
		check(words[start + 5] == 0x1080b005 &&
		      words[start + 6] == 0x20064302 &&
		      words[start + 10] == 0x20064300,
		      "vertex modes carry the 0x60000 GL_TEXTURE_2D field");
		check(words[start + 11] == 0x1c016801 &&
		      words[start + 12] == 0xbe,
		      "vertex output function is 0xbe");
		check(words[start + 13] == 0x1c40f002 &&
		      words[start + 14] == 0x91 && words[start + 15] == 0x91,
		      "clip output function is 0x91");
		check(words[start + 16] == 0x1c01d001 &&
		      words[start + 17] == 0x1b,
		      "packed-vertex selector is 0x1b");
		check(words[start + 18] == 0x1c00d801 &&
		      words[start + 19] == 0x30,
		      "geometry lighting control takes the wrap nibble");
		check(words[start + 20] == 0x1c413002 &&
		      words[start + 21] == 0xc5 && words[start + 22] == 0xc5,
		      "cull functions follow vertex output 0xbe to 0xc5");

		/* The primitive: ST2+RGB3+XYZ3, 8 floats per vertex. */
		start = stream.entries[stream.entry_count - 2].offset_words;
		check(stream.entries[stream.entry_count - 2].type ==
		      WC3C_CMD_PRIM_TRIANGLES &&
		      words[start] == 0x6201433a &&
		      words[start + 1] == 0x74013403,
		      "textured begin word is 0x74013403");
		check(stream.entries[stream.entry_count - 2].words ==
		      3 + 3 * WC3C_ST_FLOATS_PER_VERTEX,
		      "textured vertices carry eight floats each");
		for (i = 0; i < 3 * WC3C_ST_FLOATS_PER_VERTEX; i++) {
			union { float f; uint32_t u; } bits;

			bits.f = st[i];
			if (words[start + 2 + i] != bits.u)
				ok = 0;
		}
		check(ok, "the s,t,r,g,b,x,y,z payload is emitted verbatim");
	}

	/*
	 * ABI 1.24 -- both units in one pass.  Every constant is cited in
	 * docs/11-textures.md section 11.11; the vertex
	 * LAYOUT is the one hypothesis under test there (section 9).
	 */
	{
		static const uint32_t bind2[] = {
			0x00400025, 0x5b000002, 0x5a000000, 0x53000000,
			/* dwTcStateWord00's route/mode field, 0xff -> 0x08. */
			0x540800ff,
			0x6d00000f, 0x80021000, 0x00000021, 0x00000021,
			0x00000000,
			/* Unit 1's two 4-bit source selectors carry 1, so it
			 * reads its own texture: 0x80021000 + 0x200 + 0x4000. */
			0x6d01000f, 0x80025200, 0x00000021, 0x00000021,
			0x00000000,
			0x5c000001, 0x62380007, 0x20001000, 0x00000066,
			0x7c008400, 0x00000000, 0x00000000, 0x00000000,
			0x62000008, 0x00000000,
			0x5c000002, 0x62380007, 0x20001000, 0x00000044,
			0x7c008400, 0x00000000, 0x00000000, 0x00000000,
			0x62000008, 0x00001000,
			0x5c0000ff, 0x61000001, 0x80221000,
			0x00400002, 0x5a000001, 0x5b000001,
		};
		const struct wc3c_texture_state tex0 = {
			.width = 64, .height = 64, .address = 0, .enabled = 1,
		};
		const struct wc3c_texture_state tex1 = {
			.width = 16, .height = 16, .address = 0x1000,
			.enabled = 1,
		};
		uint32_t start, i, first;
		int ok = 1;

		stream.count = 0;
		stream.entry_count = 0;
		stream.failed = 0;
		first = stream.entry_count;
		wc3c_emit_texture_state_units(&stream, &tex0, &tex1, NULL, NULL);
		check(!stream.failed, "the two-unit texture state builds");
		start = stream.entries[first].offset_words;
		check(stream.entries[first].type == WC3C_CMD_STATE_TEXTURE &&
		      stream.entries[first].words ==
		      sizeof(bind2) / sizeof(bind2[0]),
		      "the two-unit bind block is one 41-word STATE_TEXTURE entry");
		for (i = 0; i < sizeof(bind2) / sizeof(bind2[0]); i++) {
			if (words[start + i] != bind2[i]) {
				printf("  two-unit bind word %u: %08x != %08x\n",
				       i, words[start + i], bind2[i]);
				ok = 0;
			}
		}
		check(ok, "each unit's sampler group is routed to its own Cougar");

		/*
		 * ABI 1.94: a chain on each unit.  Unit 1's group follows unit
		 * 0's last address and carries its own top level, filters, LOD
		 * clamp, header and addresses (C3FillTextureFrame@00026220
		 * builds one frame per unit, each with its texture's chain).
		 */
		{
			struct wc3c_texture_state mip0 = tex0, mip1 = tex1;
			uint32_t want[44];

			mip0.levels = 3;
			mip0.level_address[1] = 0x400;
			mip0.level_address[2] = 0x800;
			mip0.min_filter = 2;	/* NEAREST_MIPMAP_NEAREST */
			mip0.min_lod = 0.0f;
			mip0.max_lod = 2.0f;
			mip1.levels = 2;
			mip1.level_address[1] = 0x1400;
			mip1.min_filter = 3;	/* LINEAR_MIPMAP_NEAREST */
			mip1.mag_filter = WC3C_TEXFILTER_LINEAR;
			mip1.min_lod = 0.0f;
			mip1.max_lod = 1.0f;
			memcpy(want, bind2, 23 * sizeof(want[0]));
			want[0] = 0x00400028;		/* 44 words */
			want[17] = 0x20001420;		/* top level 2, min 0x400 */
			want[19] = wc3c_tex_lod_clamp(0.0f, 2.0f);
			want[23] = 0x62000038;		/* slots 0..2 */
			want[24] = 0x00000000;
			want[25] = 0x00000400;
			want[26] = 0x00000800;
			memcpy(&want[27], &bind2[25], 8 * sizeof(want[0]));
			want[29] = 0x20001d10;		/* top 1, min 0x500, mag */
			want[31] = wc3c_tex_lod_clamp(0.0f, 1.0f);
			want[35] = 0x62000018;		/* slots 0..1 */
			want[36] = 0x00001000;
			want[37] = 0x00001400;
			memcpy(&want[38], &bind2[35], 6 * sizeof(want[0]));
			stream.count = 0;
			stream.entry_count = 0;
			stream.failed = 0;
			first = stream.entry_count;
			wc3c_emit_texture_state_units(&stream, &mip0, &mip1, NULL,
						      NULL);
			check(!stream.failed, "two units with a chain each build");
			start = stream.entries[first].offset_words;
			check(stream.entries[first].words == 44,
			      "two chains of 3 and 2 levels make a 44-word entry");
			ok = want[19] != WC3C_TEX_LOD_OPEN &&
			     want[31] != WC3C_TEX_LOD_OPEN;
			for (i = 0; i < 44 && stream.entries[first].words == 44; i++) {
				if (words[start + i] != want[i]) {
					printf("  two-chain bind word %u: %08x != %08x\n",
					       i, words[start + i], want[i]);
					ok = 0;
				}
			}
			check(ok, "unit 1's chain follows unit 0's last address");
			mip1.level_address[2] = 0x1800;
			stream.count = 0;
			stream.entry_count = 0;
			stream.failed = 0;
			wc3c_emit_texture_state_units(&stream, &mip0, &mip1, NULL,
						      NULL);
			check(stream.failed,
			      "an address past unit 1's level count is refused");
			/*
			 * ABI 1.96: the LOD bias in bits [23:15] of each unit's
			 * target-mode word, S4.4 truncated toward zero
			 * (__CG3ComputeLODBias@000f7082).
			 */
			check(wc3c_tex_lod_bias_bits(0.0f) == 0 &&
			      wc3c_tex_lod_bias_bits(1.0f) == 0x10u << 15 &&
			      wc3c_tex_lod_bias_bits(-1.0f) == 0x1f0u << 15 &&
			      wc3c_tex_lod_bias_bits(0.99f) == 0x0fu << 15 &&
			      wc3c_tex_lod_bias_bits(-0.99f) == 0x1f1u << 15 &&
			      wc3c_tex_lod_bias_bits(100.0f) == 0xffu << 15 &&
			      wc3c_tex_lod_bias_bits(-100.0f) == 0x101u << 15,
			      "the LOD bias is a truncated, clamped S4.4 at bits 23:15");
			/* The checks below read the single-level stream. */
			stream.count = 0;
			stream.entry_count = 0;
			stream.failed = 0;
			first = stream.entry_count;
			wc3c_emit_texture_state_units(&stream, &tex0, &tex1, NULL,
						      NULL);
			start = stream.entries[first].offset_words;
		}

		/*
		 * ABI 1.68: the whole two-unit state with GL_ADD on unit 1, as
		 * Quake III builds it -- unit 0 MODULATE over RGBA, unit 1 ADD
		 * over RGB.  Each stage record must carry its unit's triple.
		 * The per-triple tables above cannot catch an emitter that
		 * refuses the mode before it looks the words up.
		 */
		{
			struct wc3c_texture_state add1 = tex1;
			uint32_t save_count = stream.count;
			uint32_t save_entries = stream.entry_count;
			int unit0_ok = 0, unit1_ok = 0;

			add1.env_mode = WC3C_TEXENV_ADD;
			add1.base_format = WC3C_TEX_BASE_RGB;
			stream.failed = 0;
			wc3c_emit_texture_state_units(&stream, &tex0, &add1,
						      NULL, NULL);
			check(!stream.failed,
			      "a two-unit MODULATE x ADD texture state builds");
			for (i = save_count; i + 3 < stream.count; i++) {
				if (words[i] == 0x6d00000f)
					unit0_ok = words[i + 1] == 0x80021000 &&
						   words[i + 2] == 0x21 &&
						   words[i + 3] == 0x21;
				if (words[i] == 0x6d01000f)
					unit1_ok = words[i + 1] == 0x80001200 &&
						   words[i + 2] == 0x8281 &&
						   words[i + 3] == 0x81;
			}
			check(unit0_ok && unit1_ok,
			      "the stage records carry MODULATE/RGBA and ADD/RGB");
			stream.count = save_count;
			stream.entry_count = save_entries;
			stream.failed = 0;
		}

		/* CMD_STATE_TEXCOORD: unconditional once unit 1 is enabled. */
		start = stream.entries[first + 1].offset_words;
		check(stream.entries[first + 1].type == WC3C_CMD_STATE_TEXCOORD &&
		      stream.entries[first + 1].words == 44 &&
		      words[start] == 0x1d02f010 &&
		      words[start + 1] == 0x3f800000 &&
		      words[start + 17] == 0x10837004 &&
		      words[start + 18] == 0xa8 &&
		      words[start + 22] == 0x1d041010 &&
		      words[start + 23] == 0x3f800000 &&
		      words[start + 39] == 0x10849004 &&
		      words[start + 43] == 0xa8,
		      "both units' identity matrix and no-texgen blocks go out");

		/* The geometry-side deltas that two units force. */
		ok = 0;
		for (i = start; i + 1 < stream.count; i++) {
			if (words[i] == 0x1c019801)
				check(words[i + 1] == 0xa6,
				      "texcoord function is 0xa6 for two units");
			if (words[i] == 0x1080b005)
				check(words[i + 1] == 0x20064322 &&
				      words[i + 5] == 0x20064320,
				      "vertex modes add bit 0x20 for two units");
			if (words[i] == 0x1c40f002)
				check(words[i + 1] == 0x96 && words[i + 2] == 0x96,
				      "clip output is table[0x25] = 0x96");
			if (words[i] == 0x1c01d001)
				check(words[i + 1] == 0x21,
				      "packed-vertex selector is 0x21");
			if (words[i] == 0x1c453002) {
				check(words[i + 1] == 0x80000330 &&
				      words[i + 2] == 8,
				      "wrap control carries unit 1's nibble and bit 31");
				ok = 1;
			}
			if (words[i] == 0x1c00d801)
				check(words[i + 1] == 0x30,
				      "the lighting control still takes only unit 0's nibble");
		}
		check(ok, "the wrap-control packet is present");

		/* The four-coordinate layout, and its rejection above two units. */
		{
			uint32_t floats = 0, iva = 0;

			check(wc3c_vertex_layout(4, 1, &floats, &iva) &&
			      floats == WC3C_ST2_RGBA_FLOATS_PER_VERTEX &&
			      iva == 0x70024400,
			      "four coordinate floats select IVA 0x70024400");
			check(wc3c_vertex_layout(4, 0, &floats, &iva) &&
			      floats == WC3C_ST2_FLOATS_PER_VERTEX &&
			      iva == 0x70023400,
			      "four coordinate floats without alpha select 0x70023400");
			check(!wc3c_vertex_layout(5, 0, &floats, &iva),
			      "five coordinate floats are refused");
		}

		/*
		 * ABI 1.25: the per-attribute stream, the only one that carries
		 * two coordinate sets.  Same vertex layout as the packed form,
		 * different emission.
		 */
		{
			float v[3 * WC3C_ST2_FLOATS_PER_VERTEX];
			uint32_t start, k, w;
			int words_ok = 1;

			for (k = 0; k < 3 * WC3C_ST2_FLOATS_PER_VERTEX; k++)
				v[k] = (float)k;
			stream.count = 0;
			stream.entry_count = 0;
			stream.failed = 0;
			wc3c_emit_triangles_attr(&stream, v, 3, 0);
			check(!stream.failed &&
			      stream.entries[0].type ==
			      WC3C_CMD_PRIM_TRIANGLES_ATTR &&
			      stream.entries[0].words ==
			      wc3c_triangles_attr_words(3, 0) &&
			      stream.entries[0].words == 44,
			      "three per-attribute vertices are 44 words");
			start = stream.entries[0].offset_words;
			if (words[start] != 0x6201433a ||
			    words[start + 43] != 0x61c00000)
				words_ok = 0;
			for (k = 0; k < 3; k++) {
				uint32_t g = start + 1 + k * 14;
				union { float f; uint32_t u; } bits;

				if (words[g] != 0x30002002 ||
				    words[g + 3] != 0x3000f002 ||
				    words[g + 6] != 0x30004003 ||
				    words[g + 10] != 0x78000401)
					words_ok = 0;
				/* the ten floats, in order, unmodified */
				for (w = 0; w < 10; w++) {
					uint32_t at = w < 2 ? g + 1 + w :
						w < 4 ? g + 4 + (w - 2) :
						w < 7 ? g + 7 + (w - 4) :
							g + 11 + (w - 7);

					bits.f = v[k * 10 + w];
					if (words[at] != bits.u)
						words_ok = 0;
				}
			}
			check(words_ok,
			      "each vertex is tex0, tex1, colour, position with its floats verbatim");
			/* start is the begin word, so vertex 0's group starts at +1. */
			check(words[start + 11] == 0x78000401,
			      "the position word is execution routine 0x20, XYZ3, count 1");

			stream.count = 0;
			stream.entry_count = 0;
			stream.failed = 0;
			wc3c_emit_triangles_attr(&stream, v, 3, 1);
			check(!stream.failed &&
			      stream.entries[0].words ==
			      wc3c_triangles_attr_words(3, 1) &&
			      stream.entries[0].words == 47 &&
			      words[stream.entries[0].offset_words + 7] ==
			      0x30004004,
			      "vertex alpha selects colour command 0x30004004, 47 words");

			stream.count = 0;
			stream.entry_count = 0;
			stream.failed = 0;
			wc3c_emit_triangles_attr(&stream, v, 2, 0);
			check(stream.failed,
			      "a per-attribute vertex count that is not a multiple of three is refused");

			/*
			 * ABI 1.90: the same stream under the quads' and the
			 * quad strip's begin headers, in their own quanta.
			 */
			{
				float q[6 * 10];
				uint32_t qs;

				for (k = 0; k < 6 * 10; k++)
					q[k] = (float)k;
				stream.count = 0;
				stream.entry_count = 0;
				stream.failed = 0;
				wc3c_emit_attr_class(&stream, q, 4, 0,
						     WC3C_EXEC_FUNCTION_STR,
						     WC3C_CMD_PRIM_QUADS_ATTR);
				qs = stream.entries[0].offset_words;
				check(!stream.failed &&
				      stream.entries[0].type ==
				      WC3C_CMD_PRIM_QUADS_ATTR &&
				      stream.entries[0].words ==
				      wc3c_triangles_attr_words(4, 0) &&
				      words[qs] == 0x6201736f &&
				      words[qs + 1] == 0x30002002 &&
				      words[qs + 1 + 3 * 14 + 10] == 0x78000401 &&
				      words[qs + 4 * 14 + 1] == 0x61c00000,
				      "four per-attribute vertices under the QUADS header 0x6201736f");
				stream.count = 0;
				stream.entry_count = 0;
				stream.failed = 0;
				wc3c_emit_attr_class(&stream, q, 6, 0,
						     WC3C_EXEC_FUNCTION_STR,
						     WC3C_CMD_PRIM_QUAD_STRIP_ATTR);
				check(!stream.failed &&
				      stream.entries[0].type ==
				      WC3C_CMD_PRIM_QUAD_STRIP_ATTR &&
				      words[stream.entries[0].offset_words] ==
				      0x61818377,
				      "six per-attribute vertices under the QUAD_STRIP header 0x61818377");
				stream.count = 0;
				stream.entry_count = 0;
				stream.failed = 0;
				wc3c_emit_attr_class(&stream, q, 6, 0,
						     WC3C_EXEC_FUNCTION_STR,
						     WC3C_CMD_PRIM_QUADS_ATTR);
				check(stream.failed,
				      "a per-attribute quad list of six vertices is refused");
				stream.count = 0;
				stream.entry_count = 0;
				stream.failed = 0;
				wc3c_emit_attr_class(&stream, q, 3, 0,
						     WC3C_EXEC_FUNCTION_STR,
						     WC3C_CMD_PRIM_QUAD_STRIP_ATTR);
				check(stream.failed,
				      "a per-attribute quad strip of three vertices is refused");
			}

			/*
			 * ABI 1.27: the culling routine.  Only the position word
			 * changes -- 0x22 in bits [27:22] instead of 0x20 -- and
			 * every other word, including all ten floats, is the word
			 * the non-culling form emits.
			 */
			stream.count = 0;
			stream.entry_count = 0;
			stream.failed = 0;
			wc3c_emit_triangles_attr_exec(&stream, v, 3, 0,
						      WC3C_EXEC_FUNCTION_CULL_STR);
			start = stream.entries[0].offset_words;
			words_ok = !stream.failed &&
				stream.entries[0].words ==
				wc3c_triangles_attr_words(3, 0);
			for (k = 0; k < 3; k++) {
				uint32_t g = start + 1 + k * 14;

				if (words[g + 10] != 0x78800401)
					words_ok = 0;
			}
			check(words_ok,
			      "routine 0x22 emits position word 0x78800401, same 44 words otherwise");

			/* ABI 1.42: user clipping replaces the per-class routine with
			 * 0x24.  The per-attribute producer otherwise has the identical
			 * shape, including one position command per vertex. */
			stream.count = 0;
			stream.entry_count = 0;
			stream.failed = 0;
			wc3c_emit_triangles_attr_exec(&stream, v, 3, 0,
						      WC3C_EXEC_FUNCTION_CLIP);
			start = stream.entries[0].offset_words;
			words_ok = !stream.failed &&
				stream.entries[0].words ==
				wc3c_triangles_attr_words(3, 0);
			for (k = 0; k < 3; k++) {
				uint32_t g = start + 1 + k * 14;

				if (words[g + 10] != 0x79000401)
					words_ok = 0;
			}
			check(words_ok,
			      "routine 0x24 emits clipped position word 0x79000401");

			stream.count = 0;
			stream.entry_count = 0;
			stream.failed = 0;
			wc3c_emit_triangles_attr_exec(&stream, v, 3, 0,
						      WC3C_EXEC_FUNCTION);
			check(stream.failed,
			      "a per-attribute execution routine outside 0x20/0x21/0x22/0x24 is refused");
		}

		/* Two units are 2D-only, and unit 1 alone never reaches here. */
		{
			struct wc3c_texture_state cube = tex1;
			struct wc3c_texture_state off0 = tex0;

			cube.target = WC3C_TEX_TARGET_CUBE;
			stream.count = 0;
			stream.entry_count = 0;
			stream.failed = 0;
			wc3c_emit_texture_state_units(&stream, &tex0, &cube,
						      NULL, NULL);
			check(stream.failed, "a cube on unit 1 is refused");

			off0.enabled = 0;
			off0.width = 0;
			off0.height = 0;
			off0.address = 0;
			stream.count = 0;
			stream.entry_count = 0;
			stream.failed = 0;
			wc3c_emit_texture_state_units(&stream, &off0, &tex1,
						      NULL, NULL);
			check(stream.failed, "unit 1 without unit 0 is refused");
		}
		stream.count = 0;
		stream.entry_count = 0;
		stream.failed = 0;
	}

	{
		/* Texturing composes with depth on the shared registers. */
		const struct wc3c_texture_state tex = {
			.width = 32, .height = 128, .address = 0x200,
			.enabled = 1,
		};
		const struct wc3c_texture_state bank1 = {
			.width = 32, .height = 128, .address = 0x80000200,
			.enabled = 1,
		};
		struct wc3c_fragment_state frag = {
			.depth_func = 1,	/* GL_LESS */
			.depth_test = 1,
			.depth_write = 1,
			.alpha_func = 7,
			.texture = 1,
		};
		uint32_t start;

		check(wc3c_emit_state_block(&stream, 1280, 1024) == 0,
		      "textured+depth base builds");
		wc3c_emit_texture_state(&stream, &tex, &frag);
		start = stream.entries[WC3C_STATE_ENTRIES].offset_words;
		check(!stream.failed && words[start + 24] == 0x200 &&
		      words[start + 27] == 0x82221000,
		      "the bind block carries the allocation address and depth bit");
		/* Non-square: log2(32) | log2(128)<<4 = 5 | 7<<4 = 0x75. */
		check(words[start + 18] == 0x75,
		      "configuration encodes a non-square extent pair");

		check(wc3c_emit_state_block(&stream, 1280, 1024) == 0,
		      "bank-1 texture base builds");
		wc3c_emit_texture_state(&stream, &bank1, &frag);
		start = stream.entries[WC3C_STATE_ENTRIES].offset_words;
		check(!stream.failed && words[start + 24] == 0x80000200,
		      "the bind block preserves the bank-1 address encoding");

		wc3c_emit_fragment_state(&stream, &frag);
		check(!stream.failed &&
		      words[stream.count - 10] == 0x82221000 &&
		      words[stream.count - 6] == 0x1080b005 &&
		      words[stream.count - 5] == 0x20064b02 &&
		      words[stream.count - 1] == 0x20064b00,
		      "fragment state composes the same texture and depth bits");

		check(wc3c_emit_state_block(&stream, 1280, 1024) == 0,
		      "texture/fragment disagreement base builds");
		frag.texture = 0;
		wc3c_emit_texture_state(&stream, &tex, &frag);
		check(stream.failed,
		      "reject a fragment state that disagrees about texturing");
	}

	/* ABI 1.21 target forms proved by the closed RHEL3 producer chain. */
	{
		const struct wc3c_texture_state volume = {
			.width = 8, .height = 16, .depth = 32, .address = 0x100,
			.target = WC3C_TEX_TARGET_3D, .enabled = 1,
			.min_filter = WC3C_TEXFILTER_LINEAR,
			.mag_filter = WC3C_TEXFILTER_LINEAR,
			.wrap_s = WC3C_TEXWRAP_CLAMP_TO_BORDER,
			.wrap_t = WC3C_TEXWRAP_CLAMP_TO_EDGE,
			.wrap_r = WC3C_TEXWRAP_CLAMP,
			.border_color = 0x44332211,
		};
		const struct wc3c_texture_state cube = {
			.width = 16, .height = 16, .depth = 1, .address = 0x100,
			.cube_address = { 0x200, 0x300, 0x400, 0x500, 0x600 },
			.target = WC3C_TEX_TARGET_CUBE, .enabled = 1,
		};
		float str[3 * WC3C_STR_FLOATS_PER_VERTEX] = {0};
		uint32_t start, vmode, tri;

		check(wc3c_emit_state_block(&stream, 1280, 1024) == 0,
		      "3D texture base builds");
		wc3c_emit_texture_state(&stream, &volume, NULL);
		start = stream.entries[WC3C_STATE_ENTRIES].offset_words;
		vmode = stream.entries[WC3C_STATE_ENTRIES + 3].offset_words;
		check(!stream.failed &&
		      stream.entries[WC3C_STATE_ENTRIES].words == 31 &&
		      words[start + 17] == 0x20002900 &&
		      words[start + 18] == 0x00530543 &&
		      words[start + 22] == 0x44332211,
		      "3D bind carries target, W/H/D, STR wraps and border colour");
		check(words[vmode] == 0x1080b005 &&
		      words[vmode + 5] == 0x20074300,
		      "3D vertex modes carry the 0x70000 target field");
		check(words[stream.entries[WC3C_STATE_ENTRIES + 6].offset_words + 1] ==
		      0x21,
		      "3D target selects packed STR vertex function 0x21");
		tri = stream.count;
		wc3c_emit_triangles_layout(&stream, str, 3, 3, 0,
					   WC3C_EXEC_FUNCTION_STR);
		check(!stream.failed && words[tri + 1] == 0x7801b403 &&
		      stream.entries[stream.entry_count - 1].words ==
			3 + 3 * WC3C_STR_FLOATS_PER_VERTEX,
		      "3D triangles use STR3 RGB and execution function 0x20");

		check(wc3c_emit_state_block(&stream, 1280, 1024) == 0,
		      "cube texture base builds");
		wc3c_emit_texture_state(&stream, &cube, NULL);
		start = stream.entries[WC3C_STATE_ENTRIES].offset_words;
		vmode = stream.entries[WC3C_STATE_ENTRIES + 3].offset_words;
		check(!stream.failed &&
		      stream.entries[WC3C_STATE_ENTRIES].words == 36 &&
		      words[start] == 0x00400020 &&
		      words[start + 17] == 0x10001050 &&
		      words[start + 18] == 0x44 &&
		      words[start + 23] == 0x620001f8 &&
		      words[start + 24] == 0x100 && words[start + 25] == 0x200 &&
		      words[start + 26] == 0x300 && words[start + 27] == 0x400 &&
		      words[start + 28] == 0x500 && words[start + 29] == 0x600,
		      "cube bind carries the vendors' consecutive face slots "
		      "0..5 (0x620001f8; the old 0x62888888 sent faces 4 and 5 "
		      "to the colour key and setup control, since fixed)");
		check(words[vmode] == 0x1080b005 &&
		      words[vmode + 5] == 0x20034300,
		      "cube vertex modes carry the 0x30000 target field");
		check(words[stream.entries[WC3C_STATE_ENTRIES + 6].offset_words + 1] ==
		      0x21,
		      "cube target selects packed STR vertex function 0x21");
	}

	{
		/*
		 * The three transition-gated packets.  The vendor's own gates are
		 * in avp_texture_re_audit_.  (The claim that emitting
		 * them unconditionally broke a proven untextured triangle was
		 * retracted by p3_texture_sampling_hardware_ section 1 --
		 * that was a probe fence bug.  The gates stand on the RHEL3
		 * producer evidence.)
		 */
		const struct wc3c_texture_state virgin = { .enabled = 0 };
		const struct wc3c_texture_state turn_off = {
			.enabled = 0, .prev_enabled = 1,
		};
		const struct wc3c_texture_state turn_on = {
			.width = 64, .height = 64, .enabled = 1,
		};
		const struct wc3c_texture_state wrap_change = {
			.width = 64, .height = 64, .enabled = 1,
			.prev_enabled = 1, .prev_wrap = 0x30,
			.wrap_s = WC3C_TEXWRAP_CLAMP,
			.wrap_t = WC3C_TEXWRAP_CLAMP_TO_EDGE,
		};
		const struct wc3c_texture_state wrap_stable = {
			.width = 64, .height = 64, .enabled = 1,
			.prev_enabled = 1, .prev_wrap = 0,
			.wrap_s = WC3C_TEXWRAP_CLAMP,
			.wrap_t = WC3C_TEXWRAP_CLAMP_TO_EDGE,
		};
		const struct wc3c_texture_state bad = {
			.width = 63, .height = 64, .enabled = 1,
		};
		uint32_t start, i;
		int saw_wrap, saw_texcoord, saw_glc;

		/* Virgin: no wrap, no texcoord function, no lighting control. */
		check(wc3c_emit_state_block(&stream, 1280, 1024) == 0,
		      "virgin texture-off base builds");
		wc3c_emit_texture_state(&stream, &virgin, NULL);
		check(!stream.failed &&
		      stream.entry_count == WC3C_STATE_ENTRIES + 6,
		      "a never-textured context emits six texture entries");
		saw_wrap = saw_texcoord = saw_glc = 0;
		for (i = stream.entries[WC3C_STATE_ENTRIES].offset_words;
		     i < stream.count; i++) {
			if (words[i] == 0x1c453002)
				saw_wrap = 1;
			if (words[i] == 0x1c019801)
				saw_texcoord = 1;
			if (words[i] == 0x1c00d801)
				saw_glc = 1;
		}
		check(!saw_wrap && !saw_texcoord && !saw_glc,
		      "virgin emits none of the three transition-gated packets");
		start = stream.entries[WC3C_STATE_ENTRIES].offset_words;
		check(stream.entries[WC3C_STATE_ENTRIES].words == 10 &&
		      words[start] == 0x00400006 &&
		      words[start + 5] == 0x61000001 &&
		      words[start + 6] == 0x80201000,
		      "virgin still restores the geometry mode with bit 17 clear");

		/* on -> off: texcoord zero and the lighting control, but no wrap. */
		check(wc3c_emit_state_block(&stream, 1280, 1024) == 0,
		      "texture turn-off base builds");
		wc3c_emit_texture_state(&stream, &turn_off, NULL);
		check(!stream.failed &&
		      stream.entry_count == WC3C_STATE_ENTRIES + 8,
		      "turning texturing off emits eight texture entries");
		saw_wrap = saw_texcoord = saw_glc = 0;
		for (i = stream.entries[WC3C_STATE_ENTRIES].offset_words;
		     i < stream.count; i++) {
			if (words[i] == 0x1c453002)
				saw_wrap = 1;
			if (words[i] == 0x1c019801)
				saw_texcoord = words[i + 1] == 0 ? 1 : 2;
			if (words[i] == 0x1c00d801)
				saw_glc = words[i + 1] == 0 ? 1 : 2;
		}
		check(!saw_wrap, "turn-off never emits the wrap-control packet");
		start = stream.entries[WC3C_STATE_ENTRIES].offset_words;
		check(stream.entries[WC3C_STATE_ENTRIES].words == 20 &&
		      words[start] == 0x00400010 &&
		      words[start + 5] == 0x6d00000f &&
		      words[start + 6] == 0 && words[start + 7] == 0 &&
		      words[start + 8] == 0 && words[start + 9] == 0 &&
		      words[start + 10] == 0x6d01000f &&
		      words[start + 16] == 0x80201000,
		      "a real disable transition re-sends both 0x6d records zeroed");
		check(saw_texcoord == 1 && saw_glc == 1,
		      "turn-off restores texcoord function and lighting control to 0");

		/* off -> on emits all nine, including the wrap packet. */
		check(wc3c_emit_state_block(&stream, 1280, 1024) == 0,
		      "texture turn-on base builds");
		wc3c_emit_texture_state(&stream, &turn_on, NULL);
		check(!stream.failed &&
		      stream.entry_count == WC3C_STATE_ENTRIES +
		      WC3C_TEXTURE_STATE_ENTRIES,
		      "turning texturing on emits all nine texture entries");

		/* enabled REPEAT -> clamp changes register 27 even though the unit
		 * stays enabled.  A stable clamp state does not resend it. */
		check(wc3c_emit_state_block(&stream, 1280, 1024) == 0,
		      "texture wrap-change base builds");
		wc3c_emit_texture_state(&stream, &wrap_change, NULL);
		saw_glc = 0;
		for (i = stream.entries[WC3C_STATE_ENTRIES].offset_words;
		     i < stream.count; i++)
			if (words[i] == 0x1c00d801)
				saw_glc = words[i + 1] == 0 ? 1 : 2;
		check(!stream.failed && saw_glc == 1,
		      "REPEAT-to-clamp updates the coupled lighting-control nibble");

		check(wc3c_emit_state_block(&stream, 1280, 1024) == 0,
		      "stable texture-wrap base builds");
		wc3c_emit_texture_state(&stream, &wrap_stable, NULL);
		saw_glc = 0;
		for (i = stream.entries[WC3C_STATE_ENTRIES].offset_words;
		     i < stream.count; i++)
			if (words[i] == 0x1c00d801)
				saw_glc = 1;
		check(!stream.failed && !saw_glc,
		      "stable clamp state does not resend lighting control");

		{
			/* Textured + vertex alpha: 9-float ST_RGBA vertices.
			 * IVA 0x70014400 is the vendor's own V3fC4fT2f literal
			 * (findings docs/08-command-stream.md section 8.10). */
			static const float st_rgba_vertices[27];
			uint32_t tri_start = stream.count;

			wc3c_emit_triangles_st_rgba(&stream, st_rgba_vertices, 3);
			check(!stream.failed &&
			      words[tri_start] == 0x6201433a &&
			      words[tri_start + 1] == 0x74014403,
			      "ST_RGBA triangle uses the 0x74014403 begin word");
			check(stream.entries[stream.entry_count - 1].words ==
			      3 + 3 * WC3C_ST_RGBA_FLOATS_PER_VERTEX,
			      "ST_RGBA triangle carries nine floats per vertex");
		}

		/*
		 * Polygon offset: the AVP decal transition, word-exact against
		 * the __C3ValidateRasterizationRegisters production
		 * (avp_p4_rasterizer_re_audit / p4_polygon_offset_semantics).
		 */
		static const uint32_t proved_offset_avp[] = {
			/* Cougar registers, PassThrough-bracketed with routing
			 * like every other Cougar block -- a naked 0x61 load
			 * under geometry ucode wedged the engine on hardware. */
			0x00400009, 0x5b000002, 0x5a000000, 0x53000000,
			0x54ff00ff,
			0x61000080, 0x00800000,
			0x61006000, 0x00000000, 0xffffffe8,
			0x00400002, 0x5a000001, 0x5b000001,
			/* Tomcat records. */
			0x1c01d801, 0x00000000,
			0x1c40e002, 0x000000b9, 0x000000b4,
			0x1c40f002, 0x0000009b, 0x0000008f,
		};
		struct wc3c_polygon_offset_state po = {
			.fill_enabled = 1,
			.factor = 0.0f,
			.units = -0.09375f,
		};
		uint32_t po_start;
		unsigned po_i;
		int po_ok;

		check(wc3c_emit_state_block(&stream, 1280, 1024) == 0,
		      "polygon-offset base builds");
		po_start = stream.count;
		wc3c_emit_polygon_offset_state(&stream, &po, 0);
		po_ok = !stream.failed &&
		     stream.count == po_start + sizeof(proved_offset_avp) /
				     sizeof(proved_offset_avp[0]);
		for (po_i = 0; po_ok && po_i < sizeof(proved_offset_avp) /
					sizeof(proved_offset_avp[0]); po_i++)
			if (words[po_start + po_i] != proved_offset_avp[po_i]) {
				printf("    offset word %u: emitter %08x, "
				       "vendor %08x\n", po_i, words[po_start + po_i],
				       proved_offset_avp[po_i]);
				po_ok = 0;
			}
		check(po_ok, "AVP polygon-offset enable matches the vendor "
		      "producer word for word");

		po_start = stream.count;
		wc3c_emit_polygon_offset_state(&stream, &po, 1);
		check(!stream.failed && words[po_start + 19] == 0x0000009b &&
		      words[po_start + 20] == 0x00000091,
		      "textured offset keeps 0x9b and the 0x91 clip base");

		po.factor = 1.0f;
		po_start = stream.count;
		wc3c_emit_polygon_offset_state(&stream, &po, 0);
		check(!stream.failed && words[po_start + 6] == 0x00800000 &&
		      words[po_start + 16] == 0x000000b4 &&
		      words[po_start + 19] == 0x0000008f,
		      "factor exactly 1.0 arms the registers but keeps the "
		      "plain output routines");

		po.fill_enabled = 0;
		po.prev_armed = 1;
		po_start = stream.count;
		wc3c_emit_polygon_offset_state(&stream, &po, 0);
		check(!stream.failed && stream.count == po_start + 10 &&
		      words[po_start] == 0x00400006 &&
		      words[po_start + 5] == 0x61000080 &&
		      words[po_start + 6] == 0,
		      "disarming sends only the bracketed zeroed raster-mode "
		      "register");

		po.prev_armed = 0;
		po_start = stream.count;
		wc3c_emit_polygon_offset_state(&stream, &po, 0);
		check(!stream.failed && stream.count == po_start,
		      "never-armed offset emits nothing");

		po.fill_enabled = 1;
		po.factor = 0.0f;
		po.units = 0.0f;
		po_start = stream.count;
		wc3c_emit_polygon_offset_state(&stream, &po, 0);
		check(!stream.failed && stream.count == po_start,
		      "enable with zero factor and units stays unarmed");

		check(wc3c_emit_state_block(&stream, 1280, 1024) == 0,
		      "invalid-extent base builds");
		wc3c_emit_texture_state(&stream, &bad, NULL);
		check(stream.failed, "reject a non-power-of-two texture extent");
	}

	/*
	 * Polygon stipple, ABI 1.33.  Word-exact against the
	 * __C3ValidateRasterizationRegisters@001032c4 /
	 * __TC3ValidateRasterization@00138ccf production; see
	 * docs/10-fragment-pipeline.md section 10.12
	 */
	{
		struct wc3c_polygon_stipple_state stip;
		struct wc3c_polygon_offset_state po = {
			.fill_enabled = 1,
			.factor = 0.0f,
			.units = -0.09375f,
		};
		uint32_t start;
		unsigned i;
		int ok;

		memset(&stip, 0, sizeof(stip));
		check(wc3c_emit_state_block(&stream, 1280, 1024) == 0,
		      "polygon-stipple base builds");

		/* Never enabled: nothing at all, so every pre-1.33 stream is
		 * byte-identical. */
		start = stream.count;
		wc3c_emit_polygon_stipple_state(&stream, &stip, NULL);
		check(!stream.failed && stream.count == start,
		      "a stipple that was never live emits nothing");

		/* All-ones is not a stipple: both vendor validators compare the
		 * 32 words against 0xffffffff and take the disabled arm. */
		stip.enabled = 1;
		for (i = 0; i < 32; i++)
			stip.mask[i] = 0xffffffffu;
		start = stream.count;
		wc3c_emit_polygon_stipple_state(&stream, &stip, NULL);
		check(!stream.failed && stream.count == start,
		      "an all-ones mask is not a stipple");

		/* Live: the composed register, the bulk opcode and 32 words. */
		for (i = 0; i < 32; i++)
			stip.mask[i] = (i & 1u) ? 0xaaaaaaaau : 0x55555555u;
		start = stream.count;
		wc3c_emit_polygon_stipple_state(&stream, &stip, NULL);
		ok = !stream.failed && stream.count == start + 43 + 3 &&
		     words[start] == 0x00400027 &&
		     words[start + 1] == 0x5b000002 &&
		     words[start + 2] == 0x5a000000 &&
		     words[start + 3] == 0x53000000 &&
		     words[start + 4] == 0x54ff00ff &&
		     words[start + 5] == 0x61000080 &&
		     words[start + 6] == 0x400ffc00 &&
		     words[start + 7] == 0x67000000 &&
		     words[start + 40] == 0x00400002 &&
		     words[start + 41] == 0x5a000001 &&
		     words[start + 42] == 0x5b000001 &&
		     words[start + 43] == 0x1c41c002 &&
		     words[start + 44] == 0x00000000 &&
		     words[start + 45] == 0x400ffc00;
		for (i = 0; ok && i < 32; i++)
			if (words[start + 8 + i] != stip.mask[i])
				ok = 0;
		check(ok, "a live stipple sends 0x400ffc00, the 0x67 frame and "
		      "the geometry polygon-mode pair");

		/* Register 7 is shared with polygon offset, so the stipple write
		 * has to carry the armed bit or it would disarm the offset. */
		start = stream.count;
		wc3c_emit_polygon_stipple_state(&stream, &stip, &po);
		check(!stream.failed && words[start + 6] == 0x408ffc00 &&
		      words[start + 45] == 0x408ffc00,
		      "a live stipple composes polygon offset's armed bit");

		/* The live -> dead transition, with the offset still armed. */
		stip.enabled = 0;
		stip.prev_enabled = 1;
		start = stream.count;
		wc3c_emit_polygon_stipple_state(&stream, &stip, &po);
		check(!stream.failed && stream.count == start + 10 + 3 &&
		      words[start] == 0x00400006 &&
		      words[start + 5] == 0x61000080 &&
		      words[start + 6] == 0x00800000 &&
		      words[start + 7] == 0x00400002 &&
		      words[start + 10] == 0x1c41c002 &&
		      words[start + 12] == 0x00800000,
		      "the disable transition clears only the stipple field");

		/* ABI 1.103: smoothing shares the same persistent word.  It
		 * needs an emitter even when no stipple mask is live. */
		stip.prev_enabled = 0;
		stip.smooth = 1;
		start = stream.count;
		wc3c_emit_polygon_stipple_state(&stream, &stip, NULL);
		check(!stream.failed && stream.count == start + 10 + 3 &&
		      words[start + 6] == 0x90000000 &&
		      words[start + 12] == 0x90000000,
		      "polygon smooth sets both vendor bits without a mask");
		stip.prev_smooth = 1;
		stip.smooth = 0;
		start = stream.count;
		wc3c_emit_polygon_stipple_state(&stream, &stip, &po);
		check(!stream.failed && words[start + 6] == 0x00800000 &&
		      words[start + 12] == 0x00800000,
		      "smooth disable preserves polygon offset");

		/* The wire word: bit b is x = b, from an MSB-first row. */
		check(wc3c_polygon_stipple_wire_word(0x80000000u) == 0x00000001u &&
		      wc3c_polygon_stipple_wire_word(0x00000001u) == 0x80000000u &&
		      wc3c_polygon_stipple_wire_word(0xff000000u) == 0x000000ffu &&
		      wc3c_polygon_stipple_wire_word(0x12345678u) == 0x1e6a2c48u,
		      "the stipple wire word reverses all 32 bits");
	}

	/*
	 * Sampler selectors.  Filter codes from __CGValidateTexture@001007e0 and
	 * __CGTextureMag/MinFilterTable; wrap codes from __CGTextureWrapTable
	 * (GL_CLAMP->1, GL_REPEAT->0, GL_CLAMP_TO_EDGE->2) placed at shifts 16/19;
	 * the two combine equations from __C3ValidateTexturing's env switch over an
	 * RGBA base format.
	 */
	{
		struct wc3c_texture_state tex = {
			.width = 64, .height = 64, .address = 0, .enabled = 1,
		};
		static const struct {
			uint32_t env, base, combine, rgb, alpha;
		} env_cases[] = {
			{ WC3C_TEXENV_MODULATE, WC3C_TEX_BASE_ALPHA,
			  0x80020000, 0x81, 0x21 },
			{ WC3C_TEXENV_MODULATE, WC3C_TEX_BASE_RGB,
			  0x80001000, 0x21, 0x81 },
			{ WC3C_TEXENV_MODULATE, WC3C_TEX_BASE_LUMINANCE,
			  0x80001000, 0x21, 0x81 },
			{ WC3C_TEXENV_MODULATE, WC3C_TEX_BASE_RGBA,
			  0x80021000, 0x21, 0x21 },
			{ WC3C_TEXENV_MODULATE, WC3C_TEX_BASE_LUMINANCE_ALPHA,
			  0x80021000, 0x21, 0x21 },
			{ WC3C_TEXENV_MODULATE, WC3C_TEX_BASE_INTENSITY,
			  0x80021000, 0x21, 0x21 },
			{ WC3C_TEXENV_REPLACE, WC3C_TEX_BASE_ALPHA,
			  0x80020000, 0x81, 0x82 },
			{ WC3C_TEXENV_REPLACE, WC3C_TEX_BASE_RGB,
			  0x80001000, 0x82, 0x81 },
			{ WC3C_TEXENV_REPLACE, WC3C_TEX_BASE_LUMINANCE,
			  0x80001000, 0x82, 0x81 },
			{ WC3C_TEXENV_REPLACE, WC3C_TEX_BASE_RGBA,
			  0x80000108, 0x81, 0x81 },
			{ WC3C_TEXENV_REPLACE, WC3C_TEX_BASE_LUMINANCE_ALPHA,
			  0x80000108, 0x81, 0x81 },
			{ WC3C_TEXENV_REPLACE, WC3C_TEX_BASE_INTENSITY,
			  0x80000108, 0x81, 0x81 },
			/*
			 * ABI 1.35, __C3ValidateTexturing's envMode 0xbe2 arm.
			 * GL_BLEND over GL_ALPHA is the GL_MODULATE ALPHA triple
			 * unchanged -- GL defines the same equation for a base
			 * format with no colour -- so it is listed here too, and
			 * a change that split them would fail this case.
			 */
			{ WC3C_TEXENV_BLEND, WC3C_TEX_BASE_ALPHA,
			  0x80020000, 0x81, 0x21 },
			{ WC3C_TEXENV_BLEND, WC3C_TEX_BASE_RGB,
			  0x80081000, 0x183221, 0x81 },
			{ WC3C_TEXENV_BLEND, WC3C_TEX_BASE_LUMINANCE,
			  0x80081000, 0x183221, 0x81 },
			{ WC3C_TEXENV_BLEND, WC3C_TEX_BASE_RGBA,
			  0x800a1000, 0x183221, 0x21 },
			{ WC3C_TEXENV_BLEND, WC3C_TEX_BASE_LUMINANCE_ALPHA,
			  0x800a1000, 0x183221, 0x21 },
			{ WC3C_TEXENV_BLEND, WC3C_TEX_BASE_INTENSITY,
			  0x810a1000, 0x183221, 0x183221 },
			/*
			 * ABI 1.68, the envMode 0x104 arm: GL_MODULATE's
			 * equations with the ADD operand word.  GL_ADD over
			 * GL_ALPHA is the GL_MODULATE ALPHA triple unchanged.
			 */
			{ WC3C_TEXENV_ADD, WC3C_TEX_BASE_ALPHA,
			  0x80020000, 0x81, 0x21 },
			{ WC3C_TEXENV_ADD, WC3C_TEX_BASE_RGB,
			  0x80001000, 0x8281, 0x81 },
			{ WC3C_TEXENV_ADD, WC3C_TEX_BASE_LUMINANCE,
			  0x80001000, 0x8281, 0x81 },
			{ WC3C_TEXENV_ADD, WC3C_TEX_BASE_RGBA,
			  0x80021000, 0x8281, 0x21 },
			{ WC3C_TEXENV_ADD, WC3C_TEX_BASE_LUMINANCE_ALPHA,
			  0x80021000, 0x8281, 0x21 },
			{ WC3C_TEXENV_ADD, WC3C_TEX_BASE_INTENSITY,
			  0x80021000, 0x8281, 0x8281 },
			/*
			 * ABI 1.71, the envMode 0x2101 arm: over RGB the
			 * GL_REPLACE RGB triple, over RGBA its own.
			 */
			{ WC3C_TEXENV_DECAL, WC3C_TEX_BASE_RGB,
			  0x80001000, 0x82, 0x81 },
			{ WC3C_TEXENV_DECAL, WC3C_TEX_BASE_RGBA,
			  0x80601000, 0x183231, 0x81 },
		};
		/* Unit 1 is the same matrix with the two 4-bit source selectors
		 * carrying 1: +0x200 in the RGB one and +0x4000 in the alpha
		 * one, except the unshifted GL_REPLACE RGBA arm.  Listed rather
		 * than computed so a change to either side has to agree with a
		 * transcription. */
		static const struct {
			uint32_t env, base, combine;
		} unit1_cases[] = {
			{ WC3C_TEXENV_MODULATE, WC3C_TEX_BASE_ALPHA, 0x80024000 },
			{ WC3C_TEXENV_MODULATE, WC3C_TEX_BASE_RGB, 0x80001200 },
			{ WC3C_TEXENV_MODULATE, WC3C_TEX_BASE_RGBA, 0x80025200 },
			{ WC3C_TEXENV_REPLACE, WC3C_TEX_BASE_RGBA, 0x80000129 },
			{ WC3C_TEXENV_BLEND, WC3C_TEX_BASE_ALPHA, 0x80024000 },
			{ WC3C_TEXENV_BLEND, WC3C_TEX_BASE_RGB, 0x80081200 },
			{ WC3C_TEXENV_BLEND, WC3C_TEX_BASE_RGBA, 0x800a5200 },
			{ WC3C_TEXENV_BLEND, WC3C_TEX_BASE_INTENSITY,
			  0x810a5200 },
			{ WC3C_TEXENV_ADD, WC3C_TEX_BASE_ALPHA, 0x80024000 },
			{ WC3C_TEXENV_ADD, WC3C_TEX_BASE_RGB, 0x80001200 },
			{ WC3C_TEXENV_ADD, WC3C_TEX_BASE_RGBA, 0x80025200 },
			{ WC3C_TEXENV_ADD, WC3C_TEX_BASE_INTENSITY, 0x80025200 },
			{ WC3C_TEXENV_DECAL, WC3C_TEX_BASE_RGB, 0x80001200 },
			{ WC3C_TEXENV_DECAL, WC3C_TEX_BASE_RGBA, 0x80641200 },
		};
		uint32_t combine, rgb, alpha;
		uint32_t start;
		unsigned i;

		for (i = 0; i < sizeof(env_cases) / sizeof(env_cases[0]); i++) {
			check(wc3c_tex_env_words(env_cases[i].env, env_cases[i].base,
						   &combine, &rgb, &alpha) &&
			      combine == env_cases[i].combine &&
			      rgb == env_cases[i].rgb && alpha == env_cases[i].alpha &&
			      wc3c_tex_env_words_valid(combine, rgb, alpha),
			      "base-format texture-environment triple matches RHEL3");
		}
		for (i = 0; i < sizeof(unit1_cases) / sizeof(unit1_cases[0]); i++) {
			check(wc3c_tex_env_words_unit(unit1_cases[i].env,
						      unit1_cases[i].base, 1,
						      &combine, &rgb, &alpha) &&
			      combine == unit1_cases[i].combine &&
			      wc3c_tex_env_words_valid_unit(combine, rgb, alpha, 1),
			      "unit 1 texture-environment triple matches RHEL3");
		}
		check(!wc3c_tex_env_words_valid(0x80020000, 0x21, 0x21),
		      "reject a cross-combined texture-environment triple");
		/* The GL_BLEND equations are unit 0's; unit 1 must not accept
		 * them, and vice versa. */
		check(!wc3c_tex_env_words_valid_unit(0x800a1000, 0x183221, 0x21, 1) &&
		      !wc3c_tex_env_words_valid_unit(0x800a5200, 0x183221, 0x21, 0),
		      "a GL_BLEND triple is refused on the wrong unit");
		check(!wc3c_tex_env_words_valid(0x800a1000, 0x21, 0x21) &&
		      !wc3c_tex_env_words_valid(0x80021000, 0x183221, 0x21),
		      "reject a GL_BLEND equation with GL_MODULATE operands");
		/* The ADD operand word belongs to the GL_MODULATE equations
		 * only, and its alpha partner is fixed by the base format. */
		check(!wc3c_tex_env_words_valid(0x800a1000, 0x8281, 0x21) &&
		      !wc3c_tex_env_words_valid(0x80020000, 0x8281, 0x21) &&
		      !wc3c_tex_env_words_valid(0x80001000, 0x8281, 0x8281) &&
		      !wc3c_tex_env_words_valid(0x80021000, 0x8281, 0x81) &&
		      !wc3c_tex_env_words_valid_unit(0x80021000, 0x8281, 0x21, 1),
		      "reject a GL_ADD operand word outside its arms");
		/* GL_DECAL has arms for RGB and RGBA only, and its RGBA
		 * equation belongs to its own operand word and unit. */
		check(!wc3c_tex_env_words(WC3C_TEXENV_DECAL, WC3C_TEX_BASE_ALPHA,
					  &combine, &rgb, &alpha) &&
		      !wc3c_tex_env_words(WC3C_TEXENV_DECAL,
					  WC3C_TEX_BASE_LUMINANCE, &combine,
					  &rgb, &alpha) &&
		      !wc3c_tex_env_words(WC3C_TEXENV_DECAL,
					  WC3C_TEX_BASE_INTENSITY, &combine,
					  &rgb, &alpha),
		      "GL_DECAL has no arm for the undefined base formats");
		check(!wc3c_tex_env_words_valid(0x80601000, 0x183221, 0x81) &&
		      !wc3c_tex_env_words_valid(0x80021000, 0x183231, 0x81) &&
		      !wc3c_tex_env_words_valid(0x80601000, 0x183231, 0x21) &&
		      !wc3c_tex_env_words_valid_unit(0x80601000, 0x183231, 0x81, 1) &&
		      !wc3c_tex_env_words_valid_unit(0x80641200, 0x183231, 0x81, 0),
		      "reject a GL_DECAL word outside its arm");

		check(wc3c_emit_state_block(&stream, 1280, 1024) == 0,
		      "sampler-selector base builds");
		tex.min_filter = WC3C_TEXFILTER_LINEAR;
		tex.mag_filter = WC3C_TEXFILTER_LINEAR;
		wc3c_emit_texture_state(&stream, &tex, NULL);
		start = stream.entries[WC3C_STATE_ENTRIES].offset_words;
		check(!stream.failed && words[start + 17] == 0x20001900,
		      "LINEAR min and mag set target-mode bits 0x100 and 0x800");

		check(wc3c_emit_state_block(&stream, 1280, 1024) == 0,
		      "wrap base builds");
		tex.min_filter = tex.mag_filter = WC3C_TEXFILTER_NEAREST;
		tex.wrap_s = WC3C_TEXWRAP_CLAMP;
		tex.wrap_t = WC3C_TEXWRAP_CLAMP_TO_EDGE;
		wc3c_emit_texture_state(&stream, &tex, NULL);
		start = stream.entries[WC3C_STATE_ENTRIES].offset_words;
		/* 0x66 extents | CLAMP(1)<<16 | CLAMP_TO_EDGE(2)<<19. */
		check(!stream.failed && words[start + 18] == 0x00110066,
		      "wrap codes land at configuration shifts 16 and 19");

		/* Neither axis is REPEAT, so the register-166 mask is empty and
		 * packet C carries a zero nibble -- a different encoding from
		 * the configuration word's. */
		start = stream.entries[WC3C_STATE_ENTRIES + 1].offset_words;
		check(words[start] == 0x1c453002 && words[start + 1] == 0,
		      "non-REPEAT axes clear the register-166 repeat mask");

		/*
		 * ABI 1.93: the GL_COMBINE transcription against the fixed
		 * arms, which were transcribed separately from the same function
		 * and are hardware-proven.  Each fixed environment is a combiner
		 * state, and the combine arm must write the same three words for
		 * it: MODULATE and REPLACE over RGBA, ADD over RGB, and DECAL over
		 * RGBA, which is INTERPOLATE(previous, texture, 1 - texture alpha).
		 */
		{
			struct wc3c_tex_combine c;
			uint32_t w[3], fixed[3];
			const uint8_t P = WC3C_COMBINE_SRC_PREVIOUS;
			const uint8_t T = WC3C_COMBINE_SRC_TEXTURE0;

			memset(&c, 0, sizeof(c));
			c.rgb_func = WC3C_COMBINE_MODULATE;
			c.alpha_func = WC3C_COMBINE_MODULATE;
			c.rgb_source[1] = c.alpha_source[1] = T;
			c.alpha_operand[0] = c.alpha_operand[1] =
				c.alpha_operand[2] = WC3C_COMBINE_OP_ALPHA;
			c.rgb_scale = c.alpha_scale = 1;
			check(wc3c_tex_combine_words(&c, &w[0], &w[1], &w[2]) &&
			      wc3c_tex_env_words(WC3C_TEXENV_MODULATE,
						 WC3C_TEX_BASE_RGBA, &fixed[0],
						 &fixed[1], &fixed[2]) &&
			      !memcmp(w, fixed, sizeof(w)),
			      "COMBINE MODULATE(previous, texture) is the fixed MODULATE RGBA triple");
			c.rgb_func = c.alpha_func = WC3C_COMBINE_REPLACE;
			c.rgb_source[0] = c.alpha_source[0] = T;
			c.rgb_source[1] = c.alpha_source[1] = P;
			check(wc3c_tex_combine_words(&c, &w[0], &w[1], &w[2]) &&
			      wc3c_tex_env_words(WC3C_TEXENV_REPLACE,
						 WC3C_TEX_BASE_RGBA, &fixed[0],
						 &fixed[1], &fixed[2]) &&
			      !memcmp(w, fixed, sizeof(w)),
			      "COMBINE REPLACE(texture) is the fixed REPLACE RGBA triple");
			c.rgb_func = WC3C_COMBINE_ADD;
			c.rgb_source[0] = c.alpha_source[0] = P;
			c.rgb_source[1] = T;
			check(wc3c_tex_combine_words(&c, &w[0], &w[1], &w[2]) &&
			      wc3c_tex_env_words(WC3C_TEXENV_ADD, WC3C_TEX_BASE_RGB,
						 &fixed[0], &fixed[1], &fixed[2]) &&
			      !memcmp(w, fixed, sizeof(w)),
			      "COMBINE ADD(previous, texture), alpha previous, is the fixed ADD RGB triple");
			c.rgb_func = WC3C_COMBINE_INTERPOLATE;
			c.rgb_source[2] = T;
			c.rgb_operand[2] = WC3C_COMBINE_OP_ONE_MINUS_ALPHA;
			check(wc3c_tex_combine_words(&c, &w[0], &w[1], &w[2]) &&
			      wc3c_tex_env_words(WC3C_TEXENV_DECAL,
						 WC3C_TEX_BASE_RGBA, &fixed[0],
						 &fixed[1], &fixed[2]) &&
			      !memcmp(w, fixed, sizeof(w)),
			      "COMBINE INTERPOLATE(previous, texture, 1 - texture alpha) is the fixed DECAL RGBA triple");
			check(wc3c_tex_combine_word_valid(w[0], 1) &&
			      wc3c_tex_combine_operand_word_valid(w[1]) &&
			      !wc3c_tex_combine_operand_word_valid(0x00183221u) &&
			      !wc3c_tex_combine_word_valid(0x80001200u, 1) &&
			      wc3c_tex_combine_word_valid(0x80001200u, 2),
			      "combine words validate; a unit-1 source needs a second unit");
		}

		/* ABI 1.92: the map's textureMemoryFormat rides in bits
		 * [30:28], beside the extents and the wrap codes. */
		check(wc3c_emit_state_block(&stream, 1280, 1024) == 0,
		      "native texel format base builds");
		tex.memory_format = WC3C_TEX_MEMORY_LA8;
		wc3c_emit_texture_state(&stream, &tex, NULL);
		start = stream.entries[WC3C_STATE_ENTRIES].offset_words;
		check(!stream.failed && words[start + 18] == 0x30110066,
		      "a luminance-class map carries 0x30000000 in its configuration");
		check(wc3c_emit_state_block(&stream, 1280, 1024) == 0,
		      "bad texel format base builds");
		tex.memory_format = 0x50000000u;
		wc3c_emit_texture_state(&stream, &tex, NULL);
		check(stream.failed,
		      "a textureMemoryFormat outside the vendor's five classes fails");
		tex.memory_format = WC3C_TEX_MEMORY_RGBA8;

		check(wc3c_emit_state_block(&stream, 1280, 1024) == 0,
		      "alpha MODULATE base builds");
		tex.wrap_s = tex.wrap_t = WC3C_TEXWRAP_REPEAT;
		tex.base_format = WC3C_TEX_BASE_ALPHA;
		wc3c_emit_texture_state(&stream, &tex, NULL);
		start = stream.entries[WC3C_STATE_ENTRIES].offset_words;
		check(!stream.failed && words[start + 6] == 0x80020000 &&
		      words[start + 7] == 0x81 && words[start + 8] == 0x21,
		      "GL_ALPHA MODULATE preserves RGB and multiplies alpha");

		check(wc3c_emit_state_block(&stream, 1280, 1024) == 0,
		      "REPLACE base builds");
		tex.base_format = WC3C_TEX_BASE_RGBA;
		tex.env_mode = WC3C_TEXENV_REPLACE;
		wc3c_emit_texture_state(&stream, &tex, NULL);
		start = stream.entries[WC3C_STATE_ENTRIES].offset_words;
		check(!stream.failed && words[start + 6] == 0x80000108 &&
		      words[start + 7] == 0x81 && words[start + 8] == 0x81,
		      "GL_REPLACE selects combine 0x80000108 with operand 0x81");

		/*
		 * ABI 1.35.  The fifth word of each 0x6d record is the packed
		 * environment colour; it was a hardcoded zero before.  Both
		 * halves matter: a GL_BLEND stream carries it, and every other
		 * stream must still carry zero or a MODULATE draw is no longer
		 * byte-identical to what pre-1.35 emitted.
		 */
		check(wc3c_emit_state_block(&stream, 1280, 1024) == 0,
		      "GL_BLEND base builds");
		tex.env_mode = WC3C_TEXENV_BLEND;
		tex.base_format = WC3C_TEX_BASE_RGBA;
		tex.env_color = 0x8033cc19;
		wc3c_emit_texture_state(&stream, &tex, NULL);
		start = stream.entries[WC3C_STATE_ENTRIES].offset_words;
		check(!stream.failed && words[start + 5] == 0x6d00000f &&
		      words[start + 6] == 0x800a1000 &&
		      words[start + 7] == 0x00183221 &&
		      words[start + 8] == 0x00000021 &&
		      words[start + 9] == 0x8033cc19 &&
		      words[start + 10] == 0x6d01000f &&
		      words[start + 14] == 0x00000000,
		      "GL_BLEND sends the packed environment colour in stage 0 "
		      "register 3 and leaves the unbound stage 1 at zero");

		check(wc3c_emit_state_block(&stream, 1280, 1024) == 0,
		      "environment-colour zero base builds");
		tex.env_mode = WC3C_TEXENV_MODULATE;
		tex.env_color = 0;
		wc3c_emit_texture_state(&stream, &tex, NULL);
		start = stream.entries[WC3C_STATE_ENTRIES].offset_words;
		check(!stream.failed && words[start + 9] == 0x00000000 &&
		      words[start + 14] == 0x00000000,
		      "a GL_MODULATE stream still carries a zero environment "
		      "colour in both stage records");

		/* wc3c_pack_blend_color IS __glColorToULONG: red in the low
		 * byte, alpha in the high one, clamped and rounded. */
		{
			static const float rgba[4] = { 1.0f, 0.5f, 0.0f, -1.0f };

			check(wc3c_pack_blend_color(rgba) == 0x000080ff,
			      "the environment colour packs R low, A high, "
			      "clamped");
		}

		check(wc3c_emit_state_block(&stream, 1280, 1024) == 0,
		      "out-of-range selector base builds");
		tex.env_mode = WC3C_TEXENV_DECAL + 1;	/* the first mode not transcribed */
		wc3c_emit_texture_state(&stream, &tex, NULL);
		check(stream.failed, "reject an unsupported texture environment");

		check(wc3c_emit_state_block(&stream, 1280, 1024) == 0,
		      "out-of-range base-format selector builds");
		tex.env_mode = WC3C_TEXENV_MODULATE;
		tex.base_format = WC3C_TEX_BASE_INTENSITY + 1;
		wc3c_emit_texture_state(&stream, &tex, NULL);
		check(stream.failed, "reject an unsupported texture base format");
	}

	/*
	 * Scissor: the ABI 1.12 triple inside CMD_STATE_FRAGMENT.  The vendor
	 * emits 0x63000018 then bank-0x63 registers 3 and 4, after the blend
	 * pair and before the 0x61000001 geometry mode
	 * (__CGValidateFragmentRegisters@00100fb3).
	 */
	{
		struct wc3c_fragment_state frag;
		uint32_t start;

		memset(&frag, 0, sizeof(frag));
		frag.depth_func = 7;
		frag.alpha_func = 7;
		frag.scissor = 1;
		frag.scissor_min = (300u << 16) | 375u;
		frag.scissor_max = (599u << 16) | 874u;

		check(wc3c_emit_state_block(&stream, 1280, 1024) == 0,
		      "scissor base builds");
		start = stream.count;
		wc3c_emit_fragment_state(&stream, &frag);
		check(!stream.failed &&
		      words[start] == 0x0040000b &&
		      words[start + 7] == 0x63000018 &&
		      words[start + 8] == ((300u << 16) | 375u) &&
		      words[start + 9] == ((599u << 16) | 874u) &&
		      words[start + 10] == 0x61000001 &&
		      words[start + 11] == (0x80201000u | 0x00100000u),
		      "scissor triple sits before the geometry mode and sets "
		      "bit 0x00100000");

		/* With blend the triple moves two words later and the payload
		 * count becomes 8 + 2 + 3. */
		frag.blend = 1;
		frag.blend_func = WC3C_BLEND_ADD;
		frag.src_rgb = WC3C_BLEND_ONE;
		frag.dst_rgb = WC3C_BLEND_ZERO;
		frag.src_alpha = WC3C_BLEND_ONE;
		frag.dst_alpha = WC3C_BLEND_ZERO;
		check(wc3c_emit_state_block(&stream, 1280, 1024) == 0,
		      "scissor+blend base builds");
		start = stream.count;
		wc3c_emit_fragment_state(&stream, &frag);
		check(!stream.failed &&
		      words[start] == 0x0040000d &&
		      words[start + 7] == 0x63000400 &&
		      words[start + 9] == 0x63000018 &&
		      words[start + 12] == 0x61000001 &&
		      (words[start + 13] & 0x00100000u) == 0x00100000u,
		      "blend and scissor compose in the vendor's order");

		/* Scissor off must clear the bit again: it persists in the
		 * shared state block otherwise. */
		frag.scissor = 0;
		frag.blend = 0;
		check(wc3c_emit_state_block(&stream, 1280, 1024) == 0,
		      "scissor-off base builds");
		start = stream.count;
		wc3c_emit_fragment_state(&stream, &frag);
		check(!stream.failed &&
		      words[start] == 0x00400008 &&
		      words[start + 7] == 0x61000001 &&
		      (words[start + 8] & 0x00100000u) == 0,
		      "disabling the scissor drops the triple and clears the "
		      "geometry-mode bit");
	}

	/* ABI 1.19 native points and independent lines.  These literals are the
	 * closed RHEL3 producer words, not values recomputed by the test. */
	{
		static const uint32_t point_cougar[] = {
			0x00400006, 0x5b000002, 0x5a000000, 0x53000000,
			0x54ff00ff, 0x61000008, 0x00000004, 0x00400002,
			0x5a000001, 0x5b000001,
		};
		static const uint32_t line_cougar[] = {
			0x00400009, 0x5b000002, 0x5a000000, 0x53000000,
			0x54ff00ff, 0x61000030, 0x40006f03, 0x000000ff,
			0x61000040, 0x00000000, 0x00400002, 0x5a000001,
			0x5b000001,
		};
		struct wc3c_primitive_raster_state raster = {
			.primitive = WC3C_PRIMITIVE_POINTS,
			.point_size = 5.0f,
			.line_width = 1.0f,
			.line_stipple_factor = 1,
			.line_stipple_pattern = 0xffff,
		};
		uint32_t start, point_state = 0, raster_output = 0;

		check(wc3c_emit_state_block_hw_primitive(
			&stream, 1280, 1024, NULL, NULL, &raster) == 0,
		      "regular-point state block builds");
		check(stream.entry_count == WC3C_MAX_STATE_ENTRIES &&
		      entries[2].type == WC3C_CMD_STATE_PRIM_RASTER &&
		      entries[2].words == 10 &&
		      !memcmp(&words[entries[2].offset_words], point_cougar,
			      sizeof(point_cougar)),
		      "point size 5 emits the exact framed Cougar mode 4");
		for (i = 0; i + 2 < stream.count; i++) {
			if (words[i] == 0x1c421002)
				point_state = i;
			if (words[i] == 0x1c40e002)
				raster_output = i;
		}
		check(point_state && words[point_state + 1] == 0x40200000 &&
		      words[point_state + 2] == 0x0000000c,
		      "point size 5 emits Tomcat half-diameter 2.5, mode 0xc");
		check(raster_output && words[raster_output + 1] == 0xb4 &&
		      words[raster_output + 2] == 0xb4,
		      "regular point keeps raster output b4/b4");
		start = stream.count;
		wc3c_emit_points_layout(&stream, vertices, 2, 0, 0, &raster);
		check(!stream.failed && words[start] == 0x62810300 &&
		      words[start + 1] == 0x74003402 &&
		      entries[stream.entry_count - 1].type == WC3C_CMD_PRIM_POINTS &&
		      entries[stream.entry_count - 1].words == 15,
		      "two regular RGB points use the proved header/function/layout");

		raster.point_smooth = 1;
		raster.point_size = 9.0f;
		check(wc3c_emit_state_block_hw_primitive(
			&stream, 1280, 1024, NULL, NULL, &raster) == 0,
		      "smooth-point state block builds");
		point_state = raster_output = 0;
		for (i = 0; i + 2 < stream.count; i++) {
			if (words[i] == 0x1c421002)
				point_state = i;
			if (words[i] == 0x1c40e002)
				raster_output = i;
		}
		check(words[entries[2].offset_words + 6] == 0 && point_state &&
		      words[point_state + 1] == 0x3fc00000,
		      "smooth point clears Cougar size and clamps half-diameter to 1.5");
		check(raster_output && words[raster_output + 1] == 0xb6 &&
		      words[raster_output + 2] == 0xb6,
		      "smooth point selects raster output b6/b6");
		start = stream.count;
		wc3c_emit_points_layout(&stream, vertices, 2, 0, 0, &raster);
		check(!stream.failed && words[start + 1] == 0x76803402,
		      "smooth points select execution function 0x1a");
		check(wc3c_point_exec_function(&raster, 1) == 0x1b,
		      "textured smooth points select execution function 0x1b");
		check(wc3c_point_exec_function(&raster, 3) ==
		      WC3C_EXEC_FUNCTION_STR_POINT,
		      "STR smooth points select execution function 0x21");

		raster.primitive = WC3C_PRIMITIVE_LINES;
		raster.line_width = 3.7f;
		raster.line_stipple = 1;
		raster.line_stipple_factor = 4;
		raster.line_stipple_pattern = 0x00ff;
		check(wc3c_emit_state_block_hw_primitive(
			&stream, 1280, 1024, NULL, NULL, &raster) == 0,
		      "stippled-line state block builds");
		check(entries[2].type == WC3C_CMD_STATE_PRIM_RASTER &&
		      entries[2].words == 13 &&
		      !memcmp(&words[entries[2].offset_words], line_cougar,
			      sizeof(line_cougar)),
		      "line state includes exact Cougar words and default Tomcat "
		      "line mode");
		start = stream.count;
		wc3c_emit_lines_layout(&stream, vertices, 2, 0, 0);
		check(!stream.failed && words[start] == 0x62811315 &&
		      words[start + 1] == 0x74003402 &&
		      entries[stream.entry_count - 1].type == WC3C_CMD_PRIM_LINES &&
		      entries[stream.entry_count - 1].words == 15,
		      "one independent RGB line uses the proved header/function/layout");

		raster.line_smooth = 1;
		raster.line_stipple = 0;
		raster.line_stipple_pattern = 0xffff;
		check(wc3c_emit_state_block_hw_primitive(
			&stream, 1280, 1024, NULL, NULL, &raster) == 0,
		      "smooth-line state block builds");
		start = entries[2].offset_words;
		check(entries[2].words == 13 &&
		      words[start + 6] == 0x80000000 &&
		      words[start + 8] == 0x61000040 &&
		      words[start + 9] == 0x00000000,
		      "smooth line pairs the Cougar smooth bit with the DDX default quality "
		      "mode zero");

		check(wc3c_emit_state_block_hw_primitive(
			&stream, 1280, 1024, NULL, NULL, &raster) == 0,
		      "odd-line rejection base builds");
		wc3c_emit_lines_layout(&stream, vertices, 3, 0, 0);
		check(stream.failed, "reject an odd independent-line vertex count");
	}

	/*
	 * Hardware transform and culling (ABI 1.16).  Every value below is the
	 * one __TC3ValidateGeometry@001375b6 computes, and the cull cases are the
	 * ones tests/probe/wc3dcull.c ran on hardware: with front CCW and cull
	 * BACK the clockwise triangle vanished, and so on for all four
	 * combinations.
	 */
	{
		static const float mvp[16] = {
			2, 0, 0, 0.5f,
			0, 3, 0, 0,
			0, 0, 4, 0,
			0, 0, 0, 1,
		};
		struct wc3c_cull_state cull = { .front_ccw = 1 };
		float st[3 * WC3C_ST_FLOATS_PER_VERTEX];
		uint32_t trifn[3], start;

		for (i = 0; i < 3 * WC3C_ST_FLOATS_PER_VERTEX; i++)
			st[i] = (float)i;

		check(wc3c_emit_state_block_hw(&stream, 1280, 1024, mvp,
					       &cull) == 0,
		      "hardware-transform state block builds");
		check(words[0] == 0x1d000010 && words[1] == 0x40000000 &&
		      words[4] == 0x3f000000 && words[6] == 0x40400000 &&
		      words[11] == 0x40800000 && words[16] == 0x3f800000,
		      "the matrix reaches the stream in row order, m[3] the "
		      "x translation");

		/* No culling: exactly the words the proved stream carries. */
		check(wc3c_cull_control(&cull) == 0, "no cull -> control 0");
		wc3c_cull_triangle_functions(&cull, trifn);
		check(trifn[0] == 0xd0 && trifn[1] == 0xd1 && trifn[2] == 0xd1 &&
		      wc3c_cull_packed_functions(trifn) == 0x48,
		      "no cull -> d0/d1/d1 packed 0x48, the proved default");
		check(wc3c_cull_exec_function(&cull, 0) == WC3C_EXEC_FUNCTION &&
		      wc3c_cull_exec_function(&cull, 1) == WC3C_EXEC_FUNCTION,
		      "no cull -> execution function 0x10 either way");
		check(wc3c_target_exec_function(&cull, 1,
						WC3C_TEX_TARGET_3D) ==
		      WC3C_EXEC_FUNCTION_STR &&
		      wc3c_target_exec_function(&cull, 1,
						WC3C_TEX_TARGET_CUBE) ==
		      WC3C_EXEC_FUNCTION_STR,
		      "no cull + 3D/cube -> STR execution function 0x20");

		cull.enabled = 1;		/* cull BACK, front CCW */
		check(wc3c_cull_control(&cull) == 0x408150f8,
		      "cull BACK + front CCW -> 0x408150f8");
		wc3c_cull_triangle_functions(&cull, trifn);
		check(trifn[0] == 0xd0 && trifn[1] == 0xd3 && trifn[2] == 0xd3 &&
		      wc3c_cull_packed_functions(trifn) == 0xd8,
		      "cull BACK + front CCW -> d0/d3/d3 packed 0xd8");

		cull.cull_front = 1;		/* cull FRONT, front CCW */
		check(wc3c_cull_control(&cull) == 0x408040f8,
		      "cull FRONT + front CCW -> 0x408040f8");
		wc3c_cull_triangle_functions(&cull, trifn);
		check(trifn[0] == 0xd2 && trifn[1] == 0xd1 && trifn[2] == 0xd1,
		      "cull FRONT + front CCW -> d2/d1/d1");

		cull.front_ccw = 0;		/* cull FRONT, front CW */
		check(wc3c_cull_control(&cull) == 0xc00040f8,
		      "cull FRONT + front CW -> 0xc00040f8");
		wc3c_cull_triangle_functions(&cull, trifn);
		check(trifn[0] == 0xd1 && trifn[1] == 0xd2 && trifn[2] == 0xd1,
		      "cull FRONT + front CW -> d1/d2/d1");

		cull.cull_front = 0;		/* cull BACK, front CW */
		check(wc3c_cull_control(&cull) == 0xc00150f8,
		      "cull BACK + front CW -> 0xc00150f8");
		wc3c_cull_triangle_functions(&cull, trifn);
		check(trifn[0] == 0xd3 && trifn[1] == 0xd0 && trifn[2] == 0xd3,
		      "cull BACK + front CW -> d3/d0/d3");

		check(wc3c_cull_exec_function(&cull, 0) ==
		      WC3C_EXEC_FUNCTION_CULL &&
		      wc3c_cull_exec_function(&cull, 1) ==
		      WC3C_EXEC_FUNCTION_CULL_TEX,
		      "culling -> execution function 0x1a, 0x1b when textured");
		check(wc3c_target_exec_function(&cull, 1,
						WC3C_TEX_TARGET_3D) ==
		      WC3C_EXEC_FUNCTION_CULL_STR &&
		      wc3c_target_exec_function(&cull, 1,
						WC3C_TEX_TARGET_CUBE) ==
		      WC3C_EXEC_FUNCTION_CULL_STR,
		      "culling + 3D/cube -> STR execution function 0x22");

		/* The begin word must carry the cull execution function where
		 * the kernel validator looks for it, bits[27:22]. */
		check(wc3c_emit_state_block(&stream, 1280, 1024) == 0,
		      "cull-begin base builds");
		start = stream.count;
		wc3c_emit_triangles_layout(&stream, vertices, 3, 0, 0,
					   WC3C_EXEC_FUNCTION_CULL);
		check(!stream.failed && words[start] == 0x6201433a &&
		      words[start + 1] == 0x76803403,
		      "the cull begin word is 0x76803403: function 0x1a, "
		      "RGB3+XYZ3, three vertices");
		start = stream.count;
		wc3c_emit_triangles_layout(&stream, st, 3, 1, 0,
					   WC3C_EXEC_FUNCTION_CULL_TEX);
		check(!stream.failed && words[start + 1] == 0x76c13403,
		      "the textured cull begin word is 0x76c13403");
	}

	/* ---- ABI 1.34: colour logic operations and the stencil test ------ */
	{
		/*
		 * The GL enum's low nibble IS the hardware code, for all 16.
		 * This is the whole logic-op mapping, so assert it as a table
		 * rather than trust the arithmetic: GL_CLEAR..GL_SET at
		 * 0x1500..0x150f against the X11 GX order.
		 */
		static const uint32_t gx[16] = {
			WC3C_ROP_CLEAR, WC3C_ROP_AND, WC3C_ROP_AND_REVERSE,
			WC3C_ROP_COPY, WC3C_ROP_AND_INVERTED, WC3C_ROP_NOOP,
			WC3C_ROP_XOR, WC3C_ROP_OR, WC3C_ROP_NOR,
			WC3C_ROP_EQUIV, WC3C_ROP_INVERT, WC3C_ROP_OR_REVERSE,
			WC3C_ROP_COPY_INVERTED, WC3C_ROP_OR_INVERTED,
			WC3C_ROP_NAND, WC3C_ROP_SET,
		};
		struct wc3c_fragment_state frag;
		uint32_t start, entry_start, i;

		ok = 1;
		for (i = 0; i < 16; i++)
			if (wc3c_logicop_from_gl(0x1500u + i) != gx[i] ||
			    gx[i] != i)
				ok = 0;
		check(ok, "all 16 GL logic ops map to their GX code = enum & 0xf");
		check(wc3c_logicop_from_gl(0x14ffu) == 0x10u &&
		      wc3c_logicop_from_gl(0x1510u) == 0x10u,
		      "an out-of-range logic-op enum is refused, not wrapped");
		check(wc3c_logicop_control(0, WC3C_ROP_XOR) == 0x00330000u &&
		      wc3c_logicop_control(1, WC3C_ROP_COPY) == 0x00330000u,
		      "logic op off, and GL_COPY on, are both 0x00330000");
		check(wc3c_logicop_control(1, WC3C_ROP_XOR) == 0x00660000u &&
		      wc3c_logicop_control(1, WC3C_ROP_SET) == 0x00ff0000u,
		      "an enabled ROP is duplicated into bits 19:16 and 23:20");

		/*
		 * The bootstrap capture is the cross-check on the stencil field
		 * widths: 0x0e00ff00 must be exactly the OpenGL default state.
		 */
		check(wc3c_stencil_control(7, 0, 0xff, WC3C_STENCIL_KEEP,
					   WC3C_STENCIL_KEEP,
					   WC3C_STENCIL_KEEP) == 0x0e00ff00u,
		      "the GL default stencil state is the bootstrap's 0x0e00ff00");
		check(wc3c_stencil_control(0, 0, 0, WC3C_STENCIL_ZERO,
					   WC3C_STENCIL_KEEP,
					   WC3C_STENCIL_KEEP) == 0x00010000u &&
		      wc3c_stencil_control(0, 0, 0, WC3C_STENCIL_INVERT,
					   WC3C_STENCIL_KEEP,
					   WC3C_STENCIL_KEEP) == 0x00050000u &&
		      wc3c_stencil_control(0, 0, 0, WC3C_STENCIL_INCR_WRAP,
					   WC3C_STENCIL_KEEP,
					   WC3C_STENCIL_KEEP) == 0x10030000u &&
		      wc3c_stencil_control(0, 0, 0, WC3C_STENCIL_DECR_WRAP,
					   WC3C_STENCIL_KEEP,
					   WC3C_STENCIL_KEEP) == 0x10040000u,
		      "the four observed FAIL contributions match the vendor");
		check(wc3c_stencil_control(0, 0, 0, WC3C_STENCIL_KEEP,
					   WC3C_STENCIL_ZERO,
					   WC3C_STENCIL_KEEP) == 0x00080000u &&
		      wc3c_stencil_control(0, 0, 0, WC3C_STENCIL_KEEP,
					   WC3C_STENCIL_INVERT,
					   WC3C_STENCIL_KEEP) == 0x00280000u &&
		      wc3c_stencil_control(0, 0, 0, WC3C_STENCIL_KEEP,
					   WC3C_STENCIL_INCR_WRAP,
					   WC3C_STENCIL_KEEP) == 0x20180000u &&
		      wc3c_stencil_control(0, 0, 0, WC3C_STENCIL_KEEP,
					   WC3C_STENCIL_DECR_WRAP,
					   WC3C_STENCIL_KEEP) == 0x20200000u,
		      "the four observed ZFAIL contributions match the vendor");
		check(wc3c_stencil_control(0, 0, 0, WC3C_STENCIL_KEEP,
					   WC3C_STENCIL_KEEP,
					   WC3C_STENCIL_ZERO) == 0x00400000u &&
		      wc3c_stencil_control(0, 0, 0, WC3C_STENCIL_KEEP,
					   WC3C_STENCIL_KEEP,
					   WC3C_STENCIL_INVERT) == 0x01400000u &&
		      wc3c_stencil_control(0, 0, 0, WC3C_STENCIL_KEEP,
					   WC3C_STENCIL_KEEP,
					   WC3C_STENCIL_INCR_WRAP) == 0x40c00000u &&
		      wc3c_stencil_control(0, 0, 0, WC3C_STENCIL_KEEP,
					   WC3C_STENCIL_KEEP,
					   WC3C_STENCIL_DECR_WRAP) == 0x41000000u,
		      "the four observed ZPASS contributions match the vendor");
		check(wc3c_stencil_control(0, 0, 0, WC3C_STENCIL_REPLACE,
					   WC3C_STENCIL_INCR,
					   WC3C_STENCIL_DECR) == 0x011a0000u,
		      "REPLACE/INCR/DECR are the generic ((enum & 3) + 1) codes");
		check(wc3c_stencil_control(5, 0xa5, 0x3c, WC3C_STENCIL_KEEP,
					   WC3C_STENCIL_KEEP,
					   WC3C_STENCIL_KEEP) == 0x0a003ca5u,
		      "reference is bits 7:0, the value mask 15:8 and the "
		      "compare function 27:25");
		check(!wc3c_stencil_op_valid(6) && !wc3c_stencil_op_valid(7) &&
		      !wc3c_stencil_op_valid(WC3C_STENCIL_WRAP) &&
		      !wc3c_stencil_op_valid(WC3C_STENCIL_INVERT |
					     WC3C_STENCIL_WRAP),
		      "codes 6/7 and a wrap bit over anything but INCR/DECR are "
		      "refused");
		check(wc3c_stencil_write_word(0xff) == 0x0000ff00u &&
		      wc3c_stencil_write_word(0) == 0 &&
		      wc3c_stencil_clear_word(0x5a, 0xff) == 0x0000ff5au,
		      "CG_STEN puts the mask in 15:8 and only a clear sets 7:0");

		/*
		 * The emitted frame.  ABI 1.34 adds no ENTRY -- its three
		 * register pairs live inside the existing fragment frame -- so
		 * the entry count must be unchanged while the words grow.
		 */
		check(wc3c_emit_state_block(&stream, 1280, 1024) == 0,
		      "ABI 1.34 fragment base builds");
		memset(&frag, 0, sizeof(frag));
		frag.depth_func = 7;
		frag.alpha_func = 7;
		frag.blend_func = WC3C_BLEND_ADD;
		frag.src_rgb = frag.src_alpha = WC3C_BLEND_ONE;
		frag.dst_rgb = frag.dst_alpha = WC3C_BLEND_ZERO;
		frag.logicop = 1;
		frag.logicop_rop = WC3C_ROP_XOR;
		frag.stencil = 1;
		frag.stencil_func = 2;			/* GL_EQUAL */
		frag.stencil_ref = 0x12;
		frag.stencil_value_mask = 0xff;
		frag.stencil_write_mask = 0xff;
		frag.stencil_fail = WC3C_STENCIL_KEEP;
		frag.stencil_zfail = WC3C_STENCIL_KEEP;
		frag.stencil_zpass = WC3C_STENCIL_REPLACE;
		start = stream.count;
		entry_start = stream.entry_count;
		wc3c_emit_fragment_state(&stream, &frag);
		check(!stream.failed &&
		      stream.entry_count ==
			      entry_start + WC3C_FRAGMENT_STATE_ENTRIES_BASE,
		      "logic op + stencil add no entry, only words");
		check(words[start] == 0x0040000eu,
		      "the header counts 8 + 4 stencil + 2 logic op payload words");
		check(words[start + 5] == WC_CG_LOAD(0x63, CG_ADTSTCTRL) &&
		      words[start + 7] == WC_CG_LOAD(0x63, CG_STENCTRL) &&
		      words[start + 8] ==
			      wc3c_stencil_control(2, 0x12, 0xff,
						   WC3C_STENCIL_KEEP,
						   WC3C_STENCIL_KEEP,
						   WC3C_STENCIL_REPLACE) &&
		      words[start + 9] == WC_CG_LOAD(0x63, CG_STEN) &&
		      words[start + 10] == 0x0000ff00u &&
		      words[start + 11] == WC_CG_LOAD(0x63, CG_DLCTRL) &&
		      words[start + 12] == 0x00660000u,
		      "stencil follows alpha/depth and logic op follows it, in "
		      "ascending register order");
		check(words[start + 13] == WC_CG_LOAD(0x61, CG_GCR) &&
		      (words[start + 14] & 0x01000000u) == 0x01000000u &&
		      !(words[start + 14] & 0x10000000u),
		      "geometry mode sets the stencil bit 24 and never dither "
		      "bit 28");
		check(!wc3c_fragment_needs_alpha(&frag),
		      "logic op alone does not ask for alpha vertices");

		/* The transition frame: logic op off, but still emitted once. */
		frag.logicop = 0;
		frag.prev_logicop = 1;
		frag.stencil = 0;
		frag.stencil_func = frag.stencil_ref = 0;
		frag.stencil_value_mask = frag.stencil_write_mask = 0;
		frag.stencil_zpass = 0;
		start = stream.count;
		wc3c_emit_fragment_state(&stream, &frag);
		check(!stream.failed && words[start] == 0x0040000au &&
		      words[start + 7] == WC_CG_LOAD(0x63, CG_DLCTRL) &&
		      words[start + 8] == 0x00330000u &&
		      !(words[start + 10] & 0x01000000u),
		      "the disable transition still sends CG_DLCTRL, as COPY");

		frag.prev_logicop = 0;
		start = stream.count;
		wc3c_emit_fragment_state(&stream, &frag);
		check(!stream.failed && words[start] == 0x00400008u,
		      "once neither is set the frame is the pre-1.34 length again");

		/* Refusals. */
		frag.logicop = 1;
		frag.logicop_rop = WC3C_ROP_XOR;
		frag.blend = 1;
		stream.failed = 0;
		wc3c_emit_fragment_state(&stream, &frag);
		check(stream.failed,
		      "logic op with blending is refused, not silently ordered");
		frag.blend = 0;
		frag.stencil = 0;
		frag.stencil_ref = 1;
		stream.failed = 0;
		wc3c_emit_fragment_state(&stream, &frag);
		check(stream.failed, "stencil state with the test off is refused");
		frag.stencil_ref = 0;
		frag.stencil = 1;
		frag.stencil_zpass = 6;
		stream.failed = 0;
		wc3c_emit_fragment_state(&stream, &frag);
		check(stream.failed, "an unreachable stencil op code is refused");
	}

	/*
	 * Native 4x MSAA.  The control frame is the exact primary RHEL3
	 * __C3ValidateRasterizationRegisters image; the three function entries are
	 * the final __TC3ValidateFunctions overrides which must follow ordinary
	 * texture/fragment/offset state.
	 */
	{
		static const uint32_t control[43] = {
			0x00400027, 0x5b000002, 0x5a000000, 0x53000000,
			0x54ff00ff, 0x63010000, 0x800021ef, 0x6c000000,
			0, 0, 0, 0, 0, 0, 0, 0,
			0, 0, 0, 0, 0, 0, 0, 0,
			0, 0, 0, 0, 0, 0, 0, 0,
			0, 0, 0, 0, 0, 0, 0, 0,
			0x00400002, 0x5a000001, 0x5b000001,
		};
		static const uint32_t smooth_functions[] = {
			0x1c40e002, 0x000000b7, 0x000000b7,
			0x1c40f002, 0x0000009e, 0x0000009e,
			0x1c01d001, 0x0000001a,
		};
		struct wc3c_primitive_raster_state raster = {
			.primitive = WC3C_PRIMITIVE_TRIANGLES,
		};
		struct wc3c_texture_state texture_off = {
			.prev_enabled = 1,
		};
		struct wc3c_fragment_state frag = {
			.depth_func = 7,
			.alpha_func = 7,
		};
		float attr[3 * WC3C_ST2_FLOATS_PER_VERTEX] = {0};
		uint32_t start, vertex_mode = 0;
		unsigned j;

		stream.count = stream.entry_count = 0;
		stream.failed = 0;
		wc3c_emit_multisample_control(&stream, 1, WC3C_MSAA_MODE_4X);
		check(!stream.failed && stream.count == 43 &&
		      stream.entry_count == 1 &&
		      stream.entries[0].type == WC3C_CMD_STATE_MULTISAMPLE &&
		      !memcmp(words, control, sizeof(control)),
		      "4x MSCTRL and zero-dither frame matches RHEL3 exactly");
		wc3c_emit_texture_state_units(&stream, &texture_off, NULL, NULL,
					       &raster);
		check(!stream.failed && stream.entry_count > 1 &&
		      stream.entries[0].type == WC3C_CMD_STATE_MULTISAMPLE &&
		      stream.entries[1].type == WC3C_CMD_STATE_TEXTURE &&
		      words[stream.entries[1].offset_words] == 0x00400010u,
		      "RHEL3 orders MSCTRL before a required texture teardown");

		stream.count = stream.entry_count = 0;
		stream.failed = 0;
		wc3c_emit_multisample_control(
			&stream, 1,
			WC3C_MSAA_MODE_4X | WC3C_MSAA_ALPHA_TO_COVERAGE);
		check(!stream.failed && words[6] == 0x840021efu,
		      "live alpha-to-coverage is MSCTRL bit 26");

		check(!wc3c_fragment_needs_alpha(&frag),
		      "plain multisampling retains RGB vertices");
		frag.sample_alpha_to_coverage = 1;
		check(wc3c_fragment_needs_alpha(&frag),
		      "live alpha-to-coverage requires source alpha");
		stream.count = stream.entry_count = 0;
		stream.failed = 0;
		wc3c_emit_fragment_state(&stream, &frag);
		for (j = 0; j < stream.entry_count; j++) {
			start = stream.entries[j].offset_words;
			if (stream.entries[j].type == WC3C_CMD_STATE_VMODES)
				vertex_mode = words[start + 5];
		}
		check(!stream.failed && (vertex_mode & 0x00008000u),
		      "alpha-to-coverage selects the closed RGBA vertex mode");

		stream.count = stream.entry_count = 0;
		stream.failed = 0;
		wc3c_emit_multisample_functions(
			&stream, &raster, 0, WC3C_EXEC_FUNCTION_CULL);
		check(!stream.failed && stream.entry_count == 3 &&
		      stream.count == sizeof(smooth_functions) /
				      sizeof(smooth_functions[0]) &&
		      !memcmp(words, smooth_functions, sizeof(smooth_functions)),
		      "smooth MSAA selects b7/9e and packed function 0x1a");

		stream.count = stream.entry_count = 0;
		stream.failed = 0;
		raster.flatshade = 1;
		wc3c_emit_multisample_functions(
			&stream, &raster, 0, WC3C_EXEC_FUNCTION_CULL_TEX);
		check(!stream.failed && words[1] == 0xb8 && words[4] == 0x9e &&
		      words[7] == 0x1b,
		      "flat textured MSAA selects b8/9e and function 0x1b");

		stream.count = stream.entry_count = 0;
		stream.failed = 0;
		wc3c_emit_multisample_functions(
			&stream, &raster, 1, WC3C_EXEC_FUNCTION_STR_POINT);
		check(!stream.failed && words[1] == 0xb9 && words[4] == 0x9f &&
		      words[7] == 0x21,
		      "offset/complex MSAA selects b9/9f and function 0x21");

		stream.count = stream.entry_count = 0;
		stream.failed = 0;
		wc3c_emit_triangles_attr_exec(&stream, attr, 3, 0,
						      WC3C_EXEC_FUNCTION_STR_POINT);
		start = stream.entries[0].offset_words;
		check(!stream.failed && words[start + 11] == 0x78400401,
		      "MSAA two-unit attribute positions carry function 0x21");
	}

	/*
	 * Textured fog.  The first pass closes the pre-lit, one-unit 2D selector:
	 * fragment output 0xbf and packed-vertex selector 0x1b.  The same producer
	 * remains 0xbd without texture, while multitexture and 3D/cube targets are
	 * deliberately outside the closure.
	 */
	{
		struct wc3c_fragment_state frag;
		uint32_t output = 0, selector = 0;
		uint32_t entry_start;
		unsigned j;

		memset(&frag, 0, sizeof(frag));
		frag.depth_func = 7;
		frag.alpha_func = 7;
		frag.texture = 0x00060000u;
		frag.texture_units = 1;
		frag.fog = 1;
		frag.fog_mode = WC3C_FOG_LINEAR;
		frag.fog_color = 0;
		check(wc3c_fog_scale_bias(frag.fog_mode, 10.0f, 50.0f, 1.0f,
					  &frag.fog_scale, &frag.fog_bias) == 0,
		      "textured-fog scale and bias build");
		check(wc3c_emit_state_block(&stream, 1280, 1024) == 0,
		      "textured-fog base builds");
		entry_start = stream.entry_count;
		wc3c_emit_fragment_state(&stream, &frag);
		for (j = entry_start; j < stream.entry_count; j++) {
			uint32_t off = stream.entries[j].offset_words;

			if (words[off] == 0x1c016801u)
				output = words[off + 1];
			else if (words[off] == 0x1c01d001u)
				selector = words[off + 1];
		}
		check(!stream.failed && output == 0xbfu && selector == 0x1bu,
		      "one 2D texture plus fog emits vertex output 0xbf and "
		      "selector 0x1b");

		frag.texture = 0;
		frag.texture_units = 0;
		check(wc3c_emit_state_block(&stream, 1280, 1024) == 0,
		      "untextured-fog comparison base builds");
		entry_start = stream.entry_count;
		output = 0;
		wc3c_emit_fragment_state(&stream, &frag);
		for (j = entry_start; j < stream.entry_count; j++) {
			uint32_t off = stream.entries[j].offset_words;

			if (words[off] == 0x1c016801u)
				output = words[off + 1];
		}
		check(!stream.failed && output == 0xbdu,
		      "untextured fog retains vertex output 0xbd");

		/*
		 * ABI 1.41: one 3D or cube texture plus fog is the same producer
		 * arm as the 2D case -- __TC3ValidateFunctions@00139acc never
		 * reads the target in its fog arms -- so it builds and keeps
		 * vertex output 0xbf.
		 */
		for (j = 0; j < 2; j++) {
			uint32_t selector = 0, light_fn = ~0u;

			frag.texture = j ? 0x00030000u : 0x00070000u;
			frag.texture_units = 1;
			frag.light_function_emit = 1;
			stream.failed = 0;
			entry_start = stream.entry_count;
			output = 0;
			wc3c_emit_fragment_state(&stream, &frag);
			for (unsigned k = entry_start; k < stream.entry_count;
			     k++) {
				uint32_t off = stream.entries[k].offset_words;

				if (words[off] == 0x1c016801u)
					output = words[off + 1];
				else if (words[off] == 0x1c01d001u)
					selector = words[off + 1];
				else if (words[off] == 0x1c019001u)
					light_fn = words[off + 1];
			}
			check(!stream.failed && output == 0xbfu &&
			      selector == 0x21u && light_fn == 0x88u,
			      j ? "fog with a cube texture builds with vertex "
				  "output 0xbf, selector 0x21 and light "
				  "function 0x88 (ABI 1.41)" :
				  "fog with a 3D texture builds with vertex "
				  "output 0xbf, selector 0x21 and light "
				  "function 0x88 (ABI 1.41)");
		}
		/* Unfogged, the light function is re-armed to 0 on request. */
		frag.fog = 0;
		frag.texture = 0x00070000u;
		stream.failed = 0;
		entry_start = stream.entry_count;
		wc3c_emit_fragment_state(&stream, &frag);
		{
			uint32_t light_fn = ~0u;

			for (unsigned k = entry_start; k < stream.entry_count;
			     k++) {
				uint32_t off = stream.entries[k].offset_words;

				if (words[off] == 0x1c019001u)
					light_fn = words[off + 1];
			}
			check(!stream.failed && light_fn == 0,
			      "unfogged frame re-arms light function 0 (ABI 1.41)");
		}
		frag.light_function_emit = 0;
		frag.fog = 1;

		/* ABI 1.42: the clip block, enabled and disabled forms. */
		{
			struct wc3c_clip_state clip;
			uint32_t off, k;

			memset(&clip, 0, sizeof(clip));
			clip.enabled = 1;
			clip.enable_mask = 0x5u;	/* planes 0 and 2 */
			clip.planes[0][0] = 1.0f; clip.planes[0][3] = -2.5f;
			clip.planes[2][1] = -1.0f; clip.planes[2][3] = 0.25f;
			stream.failed = 0;
			entry_start = stream.entry_count;
			wc3c_emit_clip_state(&stream, &clip,
					     wc3c_clip_packed_ids(0x10u, 0x10u, 0x1bu));
			off = stream.entries[entry_start].offset_words;
			ok = !stream.failed &&
			     stream.entry_count == entry_start + WC3C_CLIP_STATE_ENTRIES &&
			     stream.entries[entry_start].type == WC3C_CMD_STATE_CLIPPLANES &&
			     stream.entries[entry_start].words == 25 &&
			     words[off] == 0x10854018u &&
			     words[off + 1] == 0x3f800000u && words[off + 4] == 0xc0200000u &&
			     words[off + 6] == 0xbf800000u && words[off + 8] == 0x3e800000u;
			for (k = 9; ok && k < 25; k++)
				ok = words[off + k] == 0;
			check(ok, "clip block loads the enabled planes first, "
				  "zero after (ABI 1.42)");
			off = stream.entries[entry_start + 1].offset_words;
			check(!stream.failed &&
			      words[off] == 0x1c010001u && words[off + 1] == 0xe4u &&
			      words[stream.entries[entry_start + 2].offset_words] ==
				      0x1c010801u &&
			      words[stream.entries[entry_start + 2].offset_words + 1] == 2 &&
			      words[stream.entries[entry_start + 3].offset_words] ==
				      0x1c014801u &&
			      words[stream.entries[entry_start + 3].offset_words + 1] ==
				      (0x10u | 0x10u << 6 | 0x1bu << 12 | 0x1bu << 18 |
				       0x1bu << 24),
			      "clip block sets mode 0xe4, count 2 and the packed ids");
			clip.enabled = 0;
			entry_start = stream.entry_count;
			wc3c_emit_clip_state(&stream, &clip, 0);
			off = stream.entries[entry_start].offset_words;
			check(!stream.failed &&
			      stream.entry_count == entry_start + 1 &&
			      words[off] == 0x1c010001u && words[off + 1] == 0xdau,
			      "disabled clip block is the 0xda mode register alone");
		}

		frag.texture = 0x00060000u;
		frag.texture_units = 2;
		stream.failed = 0;
		wc3c_emit_fragment_state(&stream, &frag);
		check(stream.failed,
		      "fog with two texture units remains refused");

		/* ABI 1.43: polygon mode GL_LINE / GL_POINT. */
		{
			struct wc3c_cull_state cull;
			struct wc3c_primitive_raster_state raster;
			uint32_t off, vm, k, vmodes = 0, praster = 0, pstate = 0;

			memset(&cull, 0, sizeof(cull));
			cull.front_ccw = 1;
			cull.polygon_front = WC3C_POLYGON_LINE;
			check(wc3c_cull_control(&cull) == 0x408001f8u &&
			      wc3c_cull_exec_function(&cull, 0) == WC3C_EXEC_FUNCTION_CULL &&
			      wc3c_cull_exec_function(&cull, 1) == WC3C_EXEC_FUNCTION_CULL_TEX,
			      "two-sided polygon mode sends the facing cull control "
			      "| 0x100 and selects the cull routine class (ABI 1.43)");
			cull.polygon_back = WC3C_POLYGON_LINE;
			check(wc3c_cull_control(&cull) == 0 &&
			      wc3c_cull_exec_function(&cull, 0) == WC3C_EXEC_FUNCTION,
			      "equal LINE faces keep cull control 0 and routine 0x10");
			cull.enabled = 1;
			cull.cull_front = 0;
			check(wc3c_cull_control(&cull) == 0x408150f8u,
			      "culling under a polygon mode keeps the cull selector");
			cull.enabled = 0;

			/* The fragment block's five words. */
			memset(&frag, 0, sizeof(frag));
			frag.depth_func = 1;
			frag.alpha_func = 7;
			frag.polygon_front = WC3C_POLYGON_LINE;
			frag.polygon_back = WC3C_POLYGON_POINT;
			stream.failed = 0;
			entry_start = stream.entry_count;
			wc3c_emit_fragment_state(&stream, &frag);
			for (k = entry_start; k < stream.entry_count; k++)
				if (stream.entries[k].type == WC3C_CMD_STATE_VMODES)
					vmodes = k;
			off = vmodes ? stream.entries[vmodes].offset_words : 0;
			vm = 0x20004300u;
			check(!stream.failed && vmodes &&
			      words[off] == 0x1080b005u &&
			      words[off + 1] == (vm | 0x00800001u) &&
			      words[off + 2] == (vm | 0x00800000u) &&
			      words[off + 3] == (vm | 0x00000001u) &&
			      words[off + 4] == vm &&
			      words[off + 5] == vm,
			      "LINE/POINT faces: words 1/2 carry 0x800001/0x800000, "
			      "3/4 drop bit 23, 5 is the base (ABI 1.43)");

			/* The state block: line registers for a LINE face, point
			 * registers plus the Tomcat point state for a POINT face. */
			memset(&raster, 0, sizeof(raster));
			raster.primitive = WC3C_PRIMITIVE_TRIANGLES;
			raster.line_width = 3.0f;
			raster.point_size = 4.0f;
			raster.line_stipple_factor = 1u;
			raster.line_stipple_pattern = 0xffffu;
			stream.count = 0;
			stream.entry_count = 0;
			stream.failed = 0;
			cull.polygon_front = WC3C_POLYGON_LINE;
			cull.polygon_back = WC3C_POLYGON_LINE;
			check(wc3c_append_state_block_hw_primitive_live_mv(
				      &stream, 640, 480, NULL, NULL, &cull, &raster, 0) == 0,
			      "a LINE-mode triangle state block builds");
			praster = 0;
			for (k = 0; k < stream.entry_count; k++)
				if (stream.entries[k].type == WC3C_CMD_STATE_PRIM_RASTER)
					praster = k + 1;
			off = praster ? stream.entries[praster - 1].offset_words : 0;
			check(praster && stream.entries[praster - 1].words == 13 &&
			      words[off] == 0x00400009u && words[off + 6] == 2u &&
			      words[off + 7] == 0xffffu,
			      "a LINE face carries the Cougar line block (width 3)");
			stream.count = 0;
			stream.entry_count = 0;
			stream.failed = 0;
			cull.polygon_front = WC3C_POLYGON_POINT;
			cull.polygon_back = WC3C_POLYGON_FILL;
			check(wc3c_append_state_block_hw_primitive_live_mv(
				      &stream, 640, 480, NULL, NULL, &cull, &raster, 0) == 0,
			      "a POINT-mode triangle state block builds");
			praster = 0;
			pstate = 0;
			for (k = 0; k < stream.entry_count; k++) {
				off = stream.entries[k].offset_words;
				if (stream.entries[k].type == WC3C_CMD_STATE_PRIM_RASTER)
					praster = k + 1;
				if (words[off] == 0x1c421002u)
					pstate = k + 1;
			}
			off = praster ? stream.entries[praster - 1].offset_words : 0;
			check(praster && stream.entries[praster - 1].words == 10 &&
			      words[off] == 0x00400006u && words[off + 6] == 3u,
			      "a POINT face carries the Cougar point block (size 4)");
			off = pstate ? stream.entries[pstate - 1].offset_words : 0;
			check(pstate && words[off + 1] == 0x40000000u &&
			      words[off + 2] == 0xcu,
			      "a POINT face sets the Tomcat point half-diameter 2.0, mode 0xc");
			cull.polygon_front = WC3C_POLYGON_FILL;
			stream.count = 0;
			stream.entry_count = 0;
			stream.failed = 0;
			check(wc3c_append_state_block_hw_primitive_live_mv(
				      &stream, 640, 480, NULL, NULL, &cull, &raster, 0) == 0,
			      "a FILL/FILL triangle state block builds");
			praster = 0;
			for (k = 0; k < stream.entry_count; k++)
				if (stream.entries[k].type == WC3C_CMD_STATE_PRIM_RASTER)
					praster = k + 1;
			check(!praster, "FILL/FILL triangles carry no point/line block");
		}

		/* ABI 1.44: lighting block and lit layouts. */
		{
			struct wc3c_lighting_state light;
			struct wc3c_cull_state cull;
			uint32_t off, k, floats = 0, iva = 0, lights = 0, mat = 0;
			uint32_t glc = 0, fn = 0;

			memset(&light, 0, sizeof(light));
			memset(&cull, 0, sizeof(cull));
			cull.front_ccw = 1;
			light.enabled = 1;
			light.count = 1;
			light.lights[0].dir[2] = 1.0f;
			light.lights[0].half[2] = 1.0f;
			light.lights[0].diffuse[0] = 1.0f;
			light.lights[0].diffuse[1] = 1.0f;
			light.lights[0].diffuse[2] = 1.0f;
			light.lights[0].ambient[0] = 0.25f;
			light.model_ambient[0] = 0.1f;
			light.model_ambient[1] = 0.1f;
			light.model_ambient[2] = 0.1f;
			light.color_material_mask = 0x0fu;	/* amb+dif both faces */
			light.ambient[0] = 0.5f;
			light.diffuse[0] = 0.5f;
			light.diffuse[3] = 1.0f;
			light.specular[1] = 0.25f;
			light.emission[2] = 0.125f;
			light.shininess = 4.0f;
			stream.count = 0;
			stream.entry_count = 0;
			stream.failed = 0;
			wc3c_emit_lighting_state(&stream, &light, 0x30u, 0, 1);
			check(!stream.failed &&
			      stream.entry_count == 11u &&
			      stream.count == 13 + 4 + 4 + 45 + 17 + 10 + 2 + 2 + 2 + 2 + 21,
			      "lighting block: eleven entries, one light padded to two (ABI 1.44)");
			for (k = 0; k < stream.entry_count; k++) {
				off = stream.entries[k].offset_words;
				if (stream.entries[k].type == WC3C_CMD_STATE_LIGHTS)
					lights = k + 1;
				if (stream.entries[k].type == WC3C_CMD_STATE_MATERIAL)
					mat = k + 1;
				if (words[off] == 0x1c00d801u)
					glc = k + 1;
				if (words[off] == 0x1c019001u)
					fn = k + 1;
			}
			off = lights ? stream.entries[lights - 1].offset_words : 0;
			ok = lights && words[off] == (0x10860000u | 44u) &&
			     words[off + 3] == 0x3f800000u &&	/* dir z */
			     words[off + 4] == 0 &&		/* w */
			     words[off + 7] == 0x3f800000u &&	/* half z */
			     words[off + 8] == 0 &&		/* exponent */
			     words[off + 9] == 0x3e800000u &&	/* ambient r */
			     words[off + 12] == 0xc0000000u &&	/* cos cutoff */
			     words[off + 13] == 0x3f800000u &&	/* diffuse r */
			     words[off + 16] == 0 &&		/* pad */
			     words[off + 20] == 0x3f800000u &&	/* constant att */
			     words[off + 21] == 0 && words[off + 22] == 0;
			for (k = 23; ok && k < 45; k++)
				ok = words[off + k] == 0;
			check(ok, "lights: direction, half vector, raw colours, pinned words, zero pad light");
			off = stream.entries[2].offset_words;
			check(words[stream.entries[0].offset_words] == 0x00400009u &&
			      words[stream.entries[0].offset_words + 5] == 0x6d02000fu &&
			      words[stream.entries[0].offset_words + 6] == 0x600u &&
			      words[stream.entries[0].offset_words + 7] == 0x8281u &&
			      words[stream.entries[0].offset_words + 8] == 0x81u,
			      "the Cougar lighting stage block leads (0x6d02000f, 0x600/0x8281/0x81/0)");
			check(words[stream.entries[1].offset_words] == 0x1c815003u &&
			      words[off] == 0x1c817003u &&
			      words[off + 1] == wc3c_float_bits(0.35f) &&
			      words[off + 2] == wc3c_float_bits(0.1f),
			      "model ambient, and scene ambient = model + light ambient");
			check(glc && words[stream.entries[glc - 1].offset_words + 1] ==
				      (0x30u | (1u << 11)),
			      "register 27 carries the wrap nibble and the light count");
			check(fn && words[stream.entries[fn - 1].offset_words + 1] == 0x81u,
			      "light function 0x81");
			off = mat ? stream.entries[mat - 1].offset_words : 0;
			check(mat && stream.entries[mat - 1].words == 21 &&
			      words[off] == 0x5100000fu && words[off + 1] == 0 &&
			      words[off + 2] == 0x30005603u &&	/* ambient rgb */
			      words[off + 3] == 0x3f000000u &&
			      words[off + 6] == 0x30006604u &&	/* diffuse rgba */
			      words[off + 7] == 0x3f000000u && words[off + 10] == 0x3f800000u &&
			      words[off + 11] == 0x30007603u &&	/* specular: id 7 */
			      words[off + 13] == 0x3e800000u &&
			      words[off + 15] == 0x30008603u &&	/* emission: id 8 */
			      words[off + 18] == 0x3e000000u &&
			      words[off + 19] == 0x30009601u && words[off + 20] == 0x40800000u,
			      "material block: control word, then ambient/diffuse/specular (id 7)/emission (id 8)/shininess");
			light.enabled = 0;
			stream.count = 0;
			stream.entry_count = 0;
			wc3c_emit_lighting_state(&stream, &light, 0x30u, 0, 1);
			check(stream.entry_count == 1 &&
			      words[stream.entries[0].offset_words] == 0x1c00d801u &&
			      words[stream.entries[0].offset_words + 1] == 0x30u,
			      "disabling emits register 27 with count 0 once");
			stream.count = 0;
			stream.entry_count = 0;
			wc3c_emit_lighting_state(&stream, &light, 0x30u, 0, 1);
			check(stream.entry_count == 0, "and nothing while it stays off");
			light.enabled = 1;
			light.color_material_mask = 0x06u;
			stream.failed = 0;
			wc3c_emit_lighting_state(&stream, &light, 0, 0, 1);
			check(stream.failed, "an unproducible colour-material mask is refused");

			/* ABI 1.48: the positional/attenuated form. */
			light.color_material_mask = 0x0fu;
			light.lights[0].positional = 1;
			light.lights[0].attenuated = 1;
			light.lights[0].atten[0] = 1.0f;
			light.lights[0].atten[2] = 0.5f;
			light.normalize = 1;
			stream.count = 0;
			stream.entry_count = 0;
			stream.failed = 0;
			wc3c_emit_lighting_state(&stream, &light, 0x30u, 0, 1);
			lights = glc = fn = 0;
			for (k = 0; k < stream.entry_count; k++) {
				off = stream.entries[k].offset_words;
				if (stream.entries[k].type == WC3C_CMD_STATE_LIGHTS)
					lights = k + 1;
				if (words[off] == 0x1c00d801u)
					glc = k + 1;
				if (words[off] == 0x1c019001u)
					fn = k + 1;
			}
			off = lights ? stream.entries[lights - 1].offset_words : 0;
			check(lights && words[off + 4] == 0xbf800000u &&
			      words[off + 20] == 0x3f800000u &&
			      words[off + 21] == 0 &&
			      words[off + 22] == 0x3f000000u,
			      "positional attenuated light: w -1.0, live attenuation words (ABI 1.48)");
			check(fn && words[stream.entries[fn - 1].offset_words + 1] == 0x85u,
			      "the attenuated row 0x85 outranks the positional row 0x83");
			check(glc && words[stream.entries[glc - 1].offset_words + 1] ==
				      (0x30u | (1u << 11) | 1u),
			      "register 27 carries the engine-normalize bit (ABI 1.48)");
			light.lights[0].positional = 0;
			light.lights[0].attenuated = 0;
			light.lights[0].atten[0] = 0.0f;
			light.lights[0].atten[2] = 0.0f;
			light.normalize = 0;

			/*
			 * ABI 1.74: the FOGGED lighting block.  The light
			 * function stays the lit row (the vendor table's fog
			 * half repeats it), register 45 keeps the texture rule,
			 * register 58 takes the "texture OR fog" row 0x1d even
			 * untextured, and the identity modelview is NOT
			 * reloaded -- the state block's real matrix is the
			 * engine's fog distance.
			 */
			{
				uint32_t sel = 0, vout = 0, mv = 0, nm = 0;

				stream.count = 0;
				stream.entry_count = 0;
				stream.failed = 0;
				wc3c_emit_lighting_state_fogged(&stream, &light, 0x30u,
								0, 1, 1);
				fn = 0;
				for (k = 0; k < stream.entry_count; k++) {
					off = stream.entries[k].offset_words;
					if (words[off] == 0x1c019001u)
						fn = k + 1;
					if (words[off] == 0x1c01d001u)
						sel = k + 1;
					if (words[off] == 0x1c016801u)
						vout = k + 1;
					if (stream.entries[k].type == WC3C_CMD_STATE_MODELVIEW)
						mv = k + 1;
					if (stream.entries[k].type == WC3C_CMD_STATE_NORMALMATRIX)
						nm = k + 1;
				}
				check(!stream.failed && stream.entry_count == 10u &&
				      fn && words[stream.entries[fn - 1].offset_words + 1] == 0x81u &&
				      sel && words[stream.entries[sel - 1].offset_words + 1] == 0x1du &&
				      vout && words[stream.entries[vout - 1].offset_words + 1] == 0xbdu &&
				      !mv && nm,
				      "fogged lighting block: function 0x81, selector 0x1d, output 0xbd, "
				      "no identity modelview, the normal matrix kept (ABI 1.74)");
				stream.count = 0;
				stream.entry_count = 0;
				wc3c_emit_lighting_state_fogged(&stream, &light, 0x30u,
								0, 0, 1);
				sel = mv = 0;
				for (k = 0; k < stream.entry_count; k++) {
					off = stream.entries[k].offset_words;
					if (words[off] == 0x1c01d001u)
						sel = k + 1;
					if (stream.entries[k].type == WC3C_CMD_STATE_MODELVIEW)
						mv = k + 1;
				}
				check(stream.entry_count == 11u && mv && sel &&
				      words[stream.entries[sel - 1].offset_words + 1] == 0x1cu,
				      "unfogged, the same emitter is the ABI 1.44 block byte for byte");
			}

			check(wc3c_vertex_layout_normal(0, 0, &floats, &iva) &&
			      floats == 9 && iva == 0x70003c00u &&
			      wc3c_vertex_layout_normal(2, 1, &floats, &iva) &&
			      floats == 12 && iva == 0x70014c00u &&
			      /* ABI 1.48: the complex lit layout. */
			      wc3c_vertex_layout_normal(3, 0, &floats, &iva) &&
			      floats == 12 && iva == 0x7001bc00u,
			      "lit layouts: IVA bit 0x800, three more floats, the 1.48 STR form");
			check(wc3c_lit_exec_function(&cull, 0) == 0x12u &&
			      wc3c_lit_exec_function(&cull, 1) == 0x13u,
			      "lit routines 0x12 / 0x13 without culling");
			cull.enabled = 1;
			check(wc3c_lit_exec_function(&cull, 0) == 0x18u &&
			      wc3c_lit_exec_function(&cull, 1) == 0x1du,
			      "lit routines 0x18 / 0x1d with culling");
			/*
			 * The per-face cull pair's base follows the vendor's
			 * vertex-output rule (__TC3ValidateSystem@001370a8):
			 * 0xc5 only for output 0xbe -- textured, unlit,
			 * unfogged -- and 0xc4 for every lit or fogged face.
			 */
			{
				uint32_t cf[2];

				cull.enabled = 0;
				wc3c_cull_functions_out(&cull, 1, 0, cf);
				ok = cf[0] == 0xc5u && cf[1] == 0xc5u;
				wc3c_cull_functions_out(&cull, 1, 1, cf);
				ok = ok && cf[0] == 0xc4u && cf[1] == 0xc4u;
				wc3c_cull_functions_out(&cull, 0, 0, cf);
				ok = ok && cf[0] == 0xc4u && cf[1] == 0xc4u;
				cull.enabled = 1;
				cull.front_ccw = 1;
				cull.cull_front = 0;
				wc3c_cull_functions_out(&cull, 1, 1, cf);
				ok = ok && cf[0] == 0xc4u && cf[1] == 0xc6u;
				cull.cull_front = 1;
				wc3c_cull_functions_out(&cull, 1, 0, cf);
				ok = ok && cf[0] == 0xc6u && cf[1] == 0xc5u;
				check(ok, "cull pair: base 0xc5 only for a textured unlit "
					  "unfogged face, 0xc6 in the culled slot");
				cull.cull_front = 0;
			}
			/* ABI 1.74: a fogged untextured lit draw passes
			 * texture-OR-fog and runs the textured rows. */
			{
				const int textured = 0, fogged = 1;

				cull.enabled = 0;
				check(wc3c_lit_exec_function(&cull, textured || fogged) == 0x13u,
				      "a fogged untextured lit draw runs routine 0x13 (ABI 1.74)");
			}
		}
	}

	/* ABI 1.50: the one-unit texgen blocks. */
	{
		struct wc3c_texture_state tex = {
			.width = 2,
			.height = 2,
			.enabled = 1,
			.texgen_codes = WC3C_TEXGEN_SPHERE |
					(WC3C_TEXGEN_SPHERE << 8) |
					(WC3C_TEXGEN_OFF << 16) |
					(WC3C_TEXGEN_OFF << 24),
		};
		uint32_t k, off, codes = 0, fn51 = 0, sel = 0;
		uint32_t start;
		float it[9] = { 1, 2, 3, 4, 5, 6, 7, 8, 9 };

		stream.count = 0;
		stream.entry_count = 0;
		stream.failed = 0;
		wc3c_emit_texture_state(&stream, &tex, NULL);
		for (k = 0; k < stream.entry_count; k++) {
			off = stream.entries[k].offset_words;
			if (words[off] == 0x1d02f010u &&
			    stream.entries[k].words == 22 &&
			    words[off + 17] == 0x10837004u)
				codes = off + 18;
			if (words[off] == 0x1c019801u)
				fn51 = off + 1;
			if (words[off] == 0x1c01d001u)
				sel = off + 1;
		}
		check(!stream.failed && codes &&
		      words[codes] == 0xabu && words[codes + 1] == 0xabu &&
		      words[codes + 2] == 0xa8u && words[codes + 3] == 0xa8u,
		      "one-unit texgen block: identity matrix + sphere codes (ABI 1.50)");
		check(fn51 && words[fn51] == 0xa4u,
		      "the S,T sphere pair takes the vendor fast path 0xa4");
		check(sel && words[sel] == 0x21u,
		      "texgen moves the packed-vertex selector to 0x21 on a 2D target");

		tex.texgen_codes = WC3C_TEXGEN_REFLECT |
				   (WC3C_TEXGEN_REFLECT << 8) |
				   (WC3C_TEXGEN_REFLECT << 16) |
				   (WC3C_TEXGEN_OFF << 24);
		stream.count = 0;
		stream.entry_count = 0;
		wc3c_emit_texture_state(&stream, &tex, NULL);
		fn51 = 0;
		for (k = 0; k < stream.entry_count; k++) {
			off = stream.entries[k].offset_words;
			if (words[off] == 0x1c019801u)
				fn51 = off + 1;
		}
		check(!stream.failed && fn51 && words[fn51] == 0xa5u,
		      "S,T,R reflection takes the general form 0xa5");

		/* The off-transition restores the no-texgen codes once. */
		tex.prev_texgen_codes = tex.texgen_codes;
		tex.texgen_codes = 0;
		stream.count = 0;
		stream.entry_count = 0;
		wc3c_emit_texture_state(&stream, &tex, NULL);
		codes = fn51 = 0;
		for (k = 0; k < stream.entry_count; k++) {
			off = stream.entries[k].offset_words;
			if (words[off] == 0x1d02f010u &&
			    stream.entries[k].words == 22 &&
			    words[off + 17] == 0x10837004u)
				codes = off + 18;
			if (words[off] == 0x1c019801u)
				fn51 = off + 1;
		}
		check(!stream.failed && codes &&
		      words[codes] == 0xa8u && words[codes + 1] == 0xa8u &&
		      words[codes + 2] == 0xa8u && words[codes + 3] == 0xa8u &&
		      fn51 && words[fn51] == 0xa0u,
		      "the texgen off-transition restores 0xa8 codes and 0xa0");

		/* ABI 1.80: an S,T object-linear pair sends the vendor's plane
		 * block between the matrix and the codes -- two rows, n = 8 --
		 * and takes register 51's object-linear pair, 0xa2. */
		tex.prev_texgen_codes = 0;
		tex.texgen_codes = WC3C_TEXGEN_OBJECT |
				   (WC3C_TEXGEN_OBJECT << 8) |
				   (WC3C_TEXGEN_OFF << 16) |
				   (WC3C_TEXGEN_OFF << 24);
		for (k = 0; k < 16; k++)
			tex.texgen_planes[k / 4][k % 4] = (float)(k + 1);
		stream.count = 0;
		stream.entry_count = 0;
		wc3c_emit_texture_state(&stream, &tex, NULL);
		codes = fn51 = sel = 0;
		for (k = 0; k < stream.entry_count; k++) {
			off = stream.entries[k].offset_words;
			if (words[off] == 0x1d02f010u &&
			    stream.entries[k].words == 31 &&
			    words[off + 17] == 0x10839008u &&
			    words[off + 18] == wc3c_float_bits(1.0f) &&
			    words[off + 25] == wc3c_float_bits(8.0f) &&
			    words[off + 26] == 0x10837004u)
				codes = off + 27;
			if (words[off] == 0x1c019801u)
				fn51 = off + 1;
			if (words[off] == 0x1c01d001u)
				sel = off + 1;
		}
		check(!stream.failed && codes &&
		      words[codes] == 0xa9u && words[codes + 1] == 0xa9u &&
		      words[codes + 2] == 0xa8u && words[codes + 3] == 0xa8u,
		      "object-linear S,T: matrix, 8 plane words (rows S,T), codes (ABI 1.80)");
		check(fn51 && words[fn51] == 0xa2u,
		      "the S,T object-linear pair takes register 51's 0xa2");
		check(sel && words[sel] == 0x21u,
		      "linear texgen keeps the packed-vertex selector at 0x21");

		/* A live matrix alone: the codes stay 0xa8, register 51 0xa1, the
		 * matrix goes out as given. */
		tex.texgen_codes = 0;
		tex.texture_matrix_live = 1;
		for (k = 0; k < 16; k++)
			tex.texture_matrix[k] = (float)k * 0.5f;
		stream.count = 0;
		stream.entry_count = 0;
		wc3c_emit_texture_state(&stream, &tex, NULL);
		codes = fn51 = 0;
		for (k = 0; k < stream.entry_count; k++) {
			off = stream.entries[k].offset_words;
			if (words[off] == 0x1d02f010u &&
			    stream.entries[k].words == 22 &&
			    words[off + 1] == wc3c_float_bits(0.0f) &&
			    words[off + 16] == wc3c_float_bits(7.5f) &&
			    words[off + 17] == 0x10837004u)
				codes = off + 18;
			if (words[off] == 0x1c019801u)
				fn51 = off + 1;
		}
		check(!stream.failed && codes &&
		      words[codes] == 0xa8u && words[codes + 3] == 0xa8u &&
		      fn51 && words[fn51] == 0xa1u,
		      "a live texture matrix alone: the matrix, 0xa8 codes, register 51 0xa1");

		/* Its off-transition restores the identity once. */
		tex.prev_texture_matrix_live = 1;
		tex.texture_matrix_live = 0;
		stream.count = 0;
		stream.entry_count = 0;
		wc3c_emit_texture_state(&stream, &tex, NULL);
		codes = fn51 = 0;
		for (k = 0; k < stream.entry_count; k++) {
			off = stream.entries[k].offset_words;
			if (words[off] == 0x1d02f010u &&
			    stream.entries[k].words == 22 &&
			    words[off + 1] == wc3c_float_bits(1.0f) &&
			    words[off + 2] == 0u)
				codes = off + 18;
			if (words[off] == 0x1c019801u)
				fn51 = off + 1;
		}
		check(!stream.failed && codes && fn51 && words[fn51] == 0xa0u,
		      "the live matrix's off-transition restores the identity and 0xa0");
		tex.prev_texture_matrix_live = 0;

		/* The normal matrix's vendor word order: row 0, row 1 rotated
		 * (z, x, y), row 2 -- two vendors. */
		start = stream.count;
		wc3c_emit_normal_matrix(&stream, it);
		check(!stream.failed &&
		      words[start] == 0x1082a009u &&
		      words[start + 1] == wc3c_float_bits(1.0f) &&
		      words[start + 2] == wc3c_float_bits(2.0f) &&
		      words[start + 3] == wc3c_float_bits(3.0f) &&
		      words[start + 4] == wc3c_float_bits(6.0f) &&
		      words[start + 5] == wc3c_float_bits(4.0f) &&
		      words[start + 6] == wc3c_float_bits(5.0f) &&
		      words[start + 7] == wc3c_float_bits(7.0f) &&
		      words[start + 8] == wc3c_float_bits(8.0f) &&
		      words[start + 9] == wc3c_float_bits(9.0f),
		      "normal matrix in the vendors' word order (row 1 rotated)");
	}

	/* ABI 1.51: the native n-gon classes. */
	{
		static const float quad[4 * WC3C_FLOATS_PER_VERTEX] = {
			1, 1, 1, -1, -1, 0,   1, 1, 1,  1, -1, 0,
			1, 1, 1,  1,  1, 0,   1, 1, 1, -1,  1, 0,
		};
		uint32_t floats, iva;
		uint32_t k, off = 0;

		check(wc3c_vertex_layout(0, 0, &floats, &iva) && floats == 6 &&
		      iva == 0x70003400u, "the n-gon arms use the RGB3+XYZ3 layout");

		stream.count = 0;
		stream.entry_count = 0;
		stream.failed = 0;
		wc3c_emit_quads_iva(&stream, quad, 4, floats, iva,
				    WC3C_EXEC_FUNCTION);
		check(!stream.failed && stream.entry_count == 1 &&
		      stream.entries[0].type == WC3C_CMD_PRIM_QUADS &&
		      words[0] == 0x6201736fu &&
		      words[1] == ((0x74000401u & 0x8ffffbfeu) | iva | 4u) &&
		      words[stream.count - 1] == 0x61c00000u,
		      "GL_QUADS: header 0x6201736f, begin | 4, terminator");

		stream.count = 0;
		stream.entry_count = 0;
		wc3c_emit_quad_strip_iva(&stream, quad, 4, floats, iva,
					 WC3C_EXEC_FUNCTION);
		check(!stream.failed && words[0] == 0x61818377u &&
		      stream.entries[0].type == WC3C_CMD_PRIM_QUAD_STRIP,
		      "GL_QUAD_STRIP: header 0x61818377");

		stream.count = 0;
		stream.entry_count = 0;
		wc3c_emit_polygon_iva(&stream, quad, 4, floats, iva, 0x25u);
		check(!stream.failed && words[0] == 0x62019252u &&
		      stream.entries[0].type == WC3C_CMD_PRIM_POLYGON &&
		      ((words[1] >> 22) & 0x3fu) == 0x25u,
		      "GL_POLYGON: header 0x62019252 and routine 0x25 in the begin word");
		/* The routine field of the begin word is the vendor's own
		 * dwPolygonExecAddress literal; the rest of the word is this
		 * primitive's IVA and vertex count. */
		off = words[1];
		check(((0x25u << 22) | 0x70000401u) == 0x79400401u &&
		      (off & 0x0fc00000u) == (0x79400401u & 0x0fc00000u),
		      "the polygon routine field is the vendor's 0x79400401");

		/* Each class's vertex quantum. */
		stream.count = 0;
		stream.entry_count = 0;
		stream.failed = 0;
		wc3c_emit_quads_iva(&stream, quad, 3, floats, iva,
				    WC3C_EXEC_FUNCTION);
		k = stream.failed;
		stream.count = 0;
		stream.entry_count = 0;
		stream.failed = 0;
		wc3c_emit_quad_strip_iva(&stream, quad, 3, floats, iva,
					 WC3C_EXEC_FUNCTION);
		k += stream.failed ? 2u : 0u;
		stream.count = 0;
		stream.entry_count = 0;
		stream.failed = 0;
		wc3c_emit_polygon_iva(&stream, quad, 2, floats, iva, 0x25u);
		k += stream.failed ? 4u : 0u;
		check(k == 7u,
		      "quantum refusals: quads %% 4, quad strips >= 4 and even, polygons >= 3");
		stream.failed = 0;

		/* ABI 1.108: strips and fans -- __TCBeginHeaders entries 5
		 * and 6, triangle-list framing, any count from 3 to 511. */
		stream.count = 0;
		stream.entry_count = 0;
		wc3c_emit_triangle_strip_iva(&stream, quad, 4, floats, iva,
					     WC3C_EXEC_FUNCTION);
		check(!stream.failed && stream.entry_count == 1 &&
		      stream.entries[0].type == WC3C_CMD_PRIM_TRIANGLE_STRIP &&
		      words[0] == 0x61815342u &&
		      words[1] == ((0x74000401u & 0x8ffffbfeu) | iva | 4u) &&
		      words[stream.count - 1] == 0x61c00000u,
		      "GL_TRIANGLE_STRIP: header 0x61815342, begin | 4, terminator");
		stream.count = 0;
		stream.entry_count = 0;
		wc3c_emit_triangle_fan_iva(&stream, quad, 3, floats, iva,
					   WC3C_EXEC_FUNCTION);
		check(!stream.failed && stream.entry_count == 1 &&
		      stream.entries[0].type == WC3C_CMD_PRIM_TRIANGLE_FAN &&
		      words[0] == 0x61816252u &&
		      words[1] == ((0x74000401u & 0x8ffffbfeu) | iva | 3u),
		      "GL_TRIANGLE_FAN: header 0x61816252, begin | 3 (an odd count)");
		stream.count = 0;
		stream.entry_count = 0;
		wc3c_emit_triangle_strip_iva(&stream, quad, 2, floats, iva,
					     WC3C_EXEC_FUNCTION);
		k = stream.failed;
		stream.count = 0;
		stream.entry_count = 0;
		stream.failed = 0;
		wc3c_emit_triangle_fan_iva(&stream, quad, 2, floats, iva,
					   WC3C_EXEC_FUNCTION);
		k += stream.failed ? 2u : 0u;
		check(k == 3u, "strip and fan refusals: fewer than 3 vertices");
		stream.failed = 0;

		/* ABI 1.109: line strips and loops -- __TCBeginHeaders
		 * entries 3 and 2, the line list's framing, 2..511 vertices,
		 * any count in between (no quantum). */
		stream.count = 0;
		stream.entry_count = 0;
		wc3c_emit_line_strip_layout_exec(&stream, quad, 3, 0, 0, 0,
						 WC3C_EXEC_FUNCTION);
		check(!stream.failed && stream.entry_count == 1 &&
		      stream.entries[0].type == WC3C_CMD_PRIM_LINE_STRIP &&
		      words[0] == 0x62813321u &&
		      words[1] == ((0x74000401u & 0x8ffffbfeu) | WC_TC_IVA_XYZ | 3u) &&
		      stream.count == 3u + 3u * 6u &&
		      words[stream.count - 1] == 0x61c00000u,
		      "GL_LINE_STRIP: header 0x62813321, begin | 3 (an odd count), terminator");
		stream.count = 0;
		stream.entry_count = 0;
		wc3c_emit_line_strip_layout_exec(&stream, quad, 2, 0, 0, 1,
						 WC3C_EXEC_FUNCTION);
		check(!stream.failed && stream.entry_count == 1 &&
		      stream.entries[0].type == WC3C_CMD_PRIM_LINE_LOOP &&
		      words[0] == 0x62812321u &&
		      words[1] == ((0x74000401u & 0x8ffffbfeu) | WC_TC_IVA_XYZ | 2u),
		      "GL_LINE_LOOP: header 0x62812321, begin | 2");
		stream.count = 0;
		stream.entry_count = 0;
		wc3c_emit_line_strip_layout_exec(&stream, quad, 1, 0, 0, 0,
						 WC3C_EXEC_FUNCTION);
		k = stream.failed;
		stream.count = 0;
		stream.entry_count = 0;
		stream.failed = 0;
		wc3c_emit_line_strip_layout_exec(&stream, quad, 1, 0, 0, 1,
						 WC3C_EXEC_FUNCTION);
		k += stream.failed ? 2u : 0u;
		stream.count = 0;
		stream.entry_count = 0;
		stream.failed = 0;
		wc3c_emit_line_strip_layout_exec(&stream, quad, 512, 0, 0, 0,
						 WC3C_EXEC_FUNCTION);
		k += stream.failed ? 4u : 0u;
		check(k == 7u,
		      "line strip and loop refusals: fewer than 2 vertices, more than 511");
		stream.failed = 0;

		/* ABI 1.110: the edge-flagged polygon -- the per-attribute
		 * polygon on routine 0x25, an edge flag before every colour,
		 * and the current edge flag handed back as 1 after the end. */
		{
			static const uint8_t flags4[4] = { 1, 0, 2, 0 };
			const uint32_t vs = 2u + 4u + 4u;

			stream.count = 0;
			stream.entry_count = 0;
			wc3c_emit_polygon_edge(&stream, quad, flags4, 4, 0);
			check(!stream.failed && stream.entry_count == 1 &&
			      stream.entries[0].type == WC3C_CMD_PRIM_POLYGON_EDGE &&
			      stream.count == wc3c_polygon_edge_words(4, 0) &&
			      stream.count == 1u + 4u * vs + 3u &&
			      words[0] == 0x62019252u &&
			      words[1] == 0x30003001u && words[2] == 1u &&
			      words[3] == 0x30004003u &&
			      words[7] == 0x79400401u &&
			      words[1 + vs] == 0x30003001u && words[2 + vs] == 0u &&
			      words[2 + 2 * vs] == 1u &&
			      words[8] == wc3c_float_bits(-1.0f) &&
			      words[stream.count - 3] == 0x61c00000u &&
			      words[stream.count - 2] == 0x30003001u &&
			      words[stream.count - 1] == 1u,
			      "edge polygon: 0x62019252, {0x30003001 f, 0x30004003 rgb, 0x79400401 xyz}, end, {0x30003001 1}");
			stream.count = 0;
			stream.entry_count = 0;
			stream.failed = 0;
			wc3c_emit_polygon_edge(&stream, quad, flags4, 2, 0);
			check(stream.failed, "edge polygon refusal: fewer than 3 vertices");
			stream.failed = 0;
		}
		/* The vendor's split (__glim_DrawArrays@000a1422): with a
		 * packet limit of 5, a 12-vertex polygon is [0,5) + {0}[4,8)
		 * + {0}[7,11) + {0}[10,12); the hub and each closing vertex
		 * flag 0 except the polygon's own last vertex. */
		{
			uint32_t idx[8], total = 0, pk, m, edges = 0, j;
			uint8_t fl[8], drawn[12] = { 0 };
			int ok_split = 1;
			static const uint32_t want_first[4] = { 0, 4, 7, 10 };
			static const uint32_t want_n[4] = { 5, 5, 5, 3 };

			for (pk = 0; (m = wc3c_polygon_edge_split(12, 5, pk, NULL,
								    idx, fl)); pk++) {
				if (pk >= 4 || m != want_n[pk] ||
				    (pk && (idx[0] != 0 || fl[0])) ||
				    idx[pk ? 1 : 0] != want_first[pk])
					ok_split = 0;
				for (j = 0; j < m; j++)
					if (fl[j]) {
						/* the edge idx[j] -> next */
						if (drawn[idx[j]]++)
							ok_split = 0;
						edges++;
					}
				if (fl[m - 1] && idx[m - 1] != 11)
					ok_split = 0;
				total++;
			}
			check(ok_split && total == 4 && edges == 12,
			      "edge split: 12 vertices in packets of 5, every edge flagged once");
			check(wc3c_polygon_edge_split(5, 5, 0, NULL, idx, fl) == 5 &&
			      fl[4] == 1 &&
			      !wc3c_polygon_edge_split(5, 5, 1, NULL, idx, fl),
			      "edge split: a polygon that fits is one packet, all flags kept");
		}
	}

	printf("== %s: %d failure(s) ==\n", failures ? "FAIL" : "PASS",
	       failures);
	return failures ? 1 : 0;
}
