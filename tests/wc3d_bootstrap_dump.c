// SPDX-License-Identifier: GPL-2.0
/*
 * Host harness for the portable kernel-owned Wildcat bootstrap builder.
 *
 * stdout is the exact little-endian byte stream.  Machine-readable planner
 * metadata goes to stderr so the Python oracle can verify allocation fields
 * which do not appear directly in the command stream.
 */
#define _DEFAULT_SOURCE

#include <endian.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../wildcat_3d_bootstrap.h"

struct dump_state {
	uint32_t words[WC3D_MAX_PREAMBLE_WORDS];
	uint32_t count;
};

static int dump_emit_le(void *opaque, wc3d_u32 word)
{
	struct dump_state *state = opaque;

	if (state->count >= WC3D_MAX_PREAMBLE_WORDS)
		return -1;
	state->words[state->count++] = htole32(word);
	return 0;
}

int main(int argc, char **argv)
{
	enum {
		DUMP_FIRST_USE,
		DUMP_DYNAMIC,
		DUMP_PBUFFER_CLEAR,
		DUMP_FIRST_USE_CLEAR,
		DUMP_DEPTHVIS_RESET,
		DUMP_DEPTHVIS_FLUSH,
		DUMP_FIRST_USE_CLEAR_DEPTHVIS,
		DUMP_IFB_INIT,
		DUMP_IFB_INIT_FIRST,
		DUMP_IFB_INIT_FRAME_0,
		DUMP_IFB_INIT_FRAME_1,
		DUMP_IFB_INIT_FRAME_2,
		DUMP_IFB_INIT_FRAME_3,
		DUMP_READBACK_1X1,
		DUMP_READBACK_16X16,
		DUMP_READBACK_1280X16,
	} mode = DUMP_FIRST_USE;
	static const uint32_t frame_offset[] = { 0, 2, 27, 46 };
	static const uint32_t frame_words[] = { 2, 25, 19, 17 };
	struct wc3d_target target;
	struct dump_state state = { 0 };
	struct wc3d_writer writer = {
		.emit_word = dump_emit_le,
		.opaque = &state,
		.capacity = WC3D_MAX_PREAMBLE_WORDS,
	};
	size_t written;

	if (argc > 2)
		return 1;
	if (argc == 2) {
		if (!strcmp(argv[1], "dynamic"))
			mode = DUMP_DYNAMIC;
		else if (!strcmp(argv[1], "pbuffer-clear"))
			mode = DUMP_PBUFFER_CLEAR;
		else if (!strcmp(argv[1], "first-use-clear"))
			mode = DUMP_FIRST_USE_CLEAR;
		else if (!strcmp(argv[1], "depthvis-reset"))
			mode = DUMP_DEPTHVIS_RESET;
		else if (!strcmp(argv[1], "depthvis-flush"))
			mode = DUMP_DEPTHVIS_FLUSH;
		else if (!strcmp(argv[1], "first-use-clear-depthvis"))
			mode = DUMP_FIRST_USE_CLEAR_DEPTHVIS;
		else if (!strcmp(argv[1], "ifb-init"))
			mode = DUMP_IFB_INIT;
		else if (!strcmp(argv[1], "ifb-init-first"))
			mode = DUMP_IFB_INIT_FIRST;
		else if (!strcmp(argv[1], "ifb-init-frame-0"))
			mode = DUMP_IFB_INIT_FRAME_0;
		else if (!strcmp(argv[1], "ifb-init-frame-1"))
			mode = DUMP_IFB_INIT_FRAME_1;
		else if (!strcmp(argv[1], "ifb-init-frame-2"))
			mode = DUMP_IFB_INIT_FRAME_2;
		else if (!strcmp(argv[1], "ifb-init-frame-3"))
			mode = DUMP_IFB_INIT_FRAME_3;
		else if (!strcmp(argv[1], "readback-1x1"))
			mode = DUMP_READBACK_1X1;
		else if (!strcmp(argv[1], "readback-16x16"))
			mode = DUMP_READBACK_16X16;
		else if (!strcmp(argv[1], "readback-1280x16"))
			mode = DUMP_READBACK_1280X16;
		else
			return 1;
	}
	if (wc3d_plan_target(&target, 1280, 1024, 2048, 2, 0x08000000))
		return 2;
	if (mode == DUMP_PBUFFER_CLEAR) {
		if (wc3d_build_pbuffer_clear(&writer, &target, 0xff000000))
			return 3;
	} else if (mode == DUMP_FIRST_USE_CLEAR) {
		if (wc3d_build_preamble(&writer, &target, 1) ||
		    wc3d_build_pbuffer_clear(&writer, &target, 0xff000000) ||
		    wc3d_build_preamble(&writer, &target, 0))
			return 3;
	} else if (mode == DUMP_DEPTHVIS_RESET) {
		if (wc3d_build_depthvis_reset(&writer, 0x80000000))
			return 3;
	} else if (mode == DUMP_DEPTHVIS_FLUSH) {
		if (wc3d_build_depthvis_flush(&writer, 2))
			return 3;
	} else if (mode == DUMP_FIRST_USE_CLEAR_DEPTHVIS) {
		if (wc3d_build_preamble(&writer, &target, 1) ||
		    wc3d_build_pbuffer_clear(&writer, &target, 0xff000000) ||
		    wc3d_build_preamble(&writer, &target, 0) ||
		    wc3d_build_depthvis_reset(&writer, 0x80000000))
			return 3;
	} else if (mode == DUMP_IFB_INIT) {
		if (wc3d_put_ifb_init_orphan(&writer))
			return 3;
	} else if (mode == DUMP_READBACK_1X1) {
		if (wc3d_build_readback_setup(&writer, &target, 640, 512) ||
		    wc3d_build_readback_close(&writer))
			return 3;
	} else if (mode == DUMP_READBACK_16X16) {
		if (wc3d_build_readback_rect_setup(&writer, &target,
						    632, 504, 16, 16) ||
		    wc3d_build_readback_close(&writer))
			return 3;
	} else if (mode == DUMP_READBACK_1280X16) {
		if (wc3d_build_readback_rect_setup(&writer, &target,
						    0, 504, 1280, 16) ||
		    wc3d_build_readback_close(&writer))
			return 3;
	} else if (mode >= DUMP_IFB_INIT_FRAME_0) {
		uint32_t frame = mode - DUMP_IFB_INIT_FRAME_0;

		if (wc3d_put_array(&writer,
				   wc3d_ifb_init_orphan_state + frame_offset[frame],
				   frame_words[frame]))
			return 3;
	} else {
		if (mode == DUMP_IFB_INIT_FIRST &&
		    wc3d_put_ifb_init_orphan(&writer))
			return 3;
		if (wc3d_build_preamble(&writer, &target,
					 mode != DUMP_DYNAMIC))
			return 3;
	}
	if (writer.count != state.count)
		return 4;

	fprintf(stderr,
		"words=%u global_byte_offset=%08x per_cougar_byte_offset=%08x "
		"color_bytes_per_cougar=%08x accum_bytes_per_cougar=%08x "
		"total_bytes=%08x pitch32=%u pitch64=%u tile_rows=%u "
		"pixel_pitch_base=%08x accum_pitch_base=%08x\n",
		writer.count, target.global_byte_offset,
		target.per_cougar_byte_offset, target.color_bytes_per_cougar,
		target.accum_bytes_per_cougar, target.total_bytes,
		target.pitch32, target.pitch64, target.tile_rows,
		target.pixel_pitch_base, target.accum_pitch_base);

	written = fwrite(state.words, sizeof(state.words[0]), state.count,
			 stdout);
	if (written != state.count || fflush(stdout))
		return 5;
	return 0;
}
